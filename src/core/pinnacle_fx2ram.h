/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * FX2 RAM access over the EZ-USB core's own "Firmware Load" request 0xA0, on a unit whose
 * vendor firmware is running (handoff-2026-12-17.md section 8.7; fx2-vendor-firmware.md
 * section 11). RAM only: nothing here can reach the boot EEPROM.
 *
 *   0x40 / 0xA0 wValue=addr   download (write) RAM; CPUCS (0xE600) is the only register it may write
 *   0xC0 / 0xA0 wValue=addr   upload (read) RAM, start address even
 *
 * Both are only defined while the 8051 is held in reset (CPUCS = 1) [TRM 3.8, 2.3.11]. The
 * host-reachable RAM is 0x0000-0x3FFF (program/data; 8 KB = 0x0000-0x1FFF on the original FX2)
 * and 0xE000-0xE1FF (scratch) [TRM 3.8].
 *
 * Rules enforced here, not left to callers:
 *  - a RAM write or read is refused unless this session wrote CPUCS = 1 first (held);
 *  - every transfer lies inside one host-reachable RAM range: never crosses into or touches
 *    0xE600 (or any other register); CPUCS is written only by hold / release, value 1 / 0;
 *  - reads start on an even address;
 *  - a load that fails (write or read-back) leaves the 8051 held: half-written code is never
 *    started; the user replugs (the vendor firmware comes back from the EEPROM).
 *
 * The pure part (image parsing, segments, chunking, compare, the session rules) works on a
 * transport struct, so it is unit tested without a device (tests/test_fx2ram.c). The device glue
 * at the bottom builds that transport from an open pinnacle_device_t.
 */

#ifndef PINNACLE_FX2RAM_H
#define PINNACLE_FX2RAM_H

#include "pinnacle_device.h"
#include "pinnacle_lock.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_FX2RAM_REQ          0xA0u   /* the only bRequest this module ever sends */
#define PINNACLE_FX2RAM_CPUCS        0xE600u
#define PINNACLE_FX2RAM_CODE_END_LP  0x4000u /* FX2LP (CY7C68013A: 500/510/700/710) */
#define PINNACLE_FX2RAM_CODE_END_FX2 0x2000u /* original FX2 (CY7C68013-100AC, MovieBox Deluxe): 8 KB main RAM
                                              * (owner confirmed 2026-12-18, fx2-own-firmware.md) */
#define PINNACLE_FX2RAM_SCRATCH_LO   0xE000u
#define PINNACLE_FX2RAM_SCRATCH_END  0xE200u
#define PINNACLE_FX2RAM_CHUNK        512u    /* default bytes per transfer (as the vendor driver's loader) */
#define PINNACLE_FX2RAM_CHUNK_MAX    4096u
#define PINNACLE_FX2RAM_SETTLE_MS    50u     /* after each CPUCS write (vendor driver: 50 ms) */

typedef enum {
    PINNACLE_FX2RAM_OK = 0,
    PINNACLE_FX2RAM_ERR_ARG,       /* bad argument (NULL, zero length, chunk size) */
    PINNACLE_FX2RAM_ERR_RANGE,     /* outside the host-reachable RAM, or crosses a range end */
    PINNACLE_FX2RAM_ERR_ALIGN,     /* read from an odd address */
    PINNACLE_FX2RAM_ERR_NOT_HELD,  /* RAM access without CPUCS = 1 written first */
    PINNACLE_FX2RAM_ERR_IO,        /* a control transfer failed */
    PINNACLE_FX2RAM_ERR_PARSE,     /* the image file is malformed */
    PINNACLE_FX2RAM_ERR_MISMATCH,  /* RAM differs from the image */
    PINNACLE_FX2RAM_ERR_NO_ANSWER, /* the firmware did not answer the f8 version op after the release */
    PINNACLE_FX2RAM_ERR_BUSY,      /* another fx2ram session in this process holds a CPU */
} pinnacle_fx2ram_err_t;

const char *pinnacle_fx2ram_strerror(pinnacle_fx2ram_err_t e);

/* ------------------------------------------------------------------ images */

/* A sparse 64 KB memory image: mem[a] is meaningful where used[a] != 0. Big (128 KB): allocate
 * it (pinnacle_fx2ram_image_new). C2 EEPROM images and Intel HEX files both parse into it. */
typedef struct {
    uint8_t mem[0x10000];
    uint8_t used[0x10000];
    /* C2 only (from the 8-byte header and the final record), zero for Intel HEX */
    int is_c2;
    uint16_t vid, pid, did;
    uint8_t config;
    int has_cpucs;             /* the C2 image ends with a CPUCS record (always, in a valid one) */
    uint8_t cpucs_value;       /* its value (0x00 = run) */
    unsigned nrecords;         /* C2 data records / Intel HEX data records */
} pinnacle_fx2ram_image_t;

pinnacle_fx2ram_image_t *pinnacle_fx2ram_image_new(void); /* zeroed; free() it */
void pinnacle_fx2ram_image_clear(pinnacle_fx2ram_image_t *img);

/* Parses a Cypress C2 EEPROM image (AN50963, TRM 3.4.3): header c2 VIDl VIDh PIDl PIDh DIDl DIDh
 * cfg, then records [lenH lenL addrH addrL data..], len bits 0-9 = byte count, bit 15 = last
 * record. Every data record must lie inside the host-reachable RAM (code_end as for the session);
 * the last record must be the 1-byte CPUCS write and is kept apart (has_cpucs / cpucs_value), not
 * in mem. Bytes after the last record (the rest of the EEPROM: GUID etc.) are ignored. Records
 * that overlap are refused. why (may be NULL) gets a one-line reason on error. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_parse_c2(const uint8_t *buf, size_t len, uint16_t code_end,
                                               pinnacle_fx2ram_image_t *img, char *why, size_t whylen);

/* Parses Intel HEX text (sdcc's .ihx): types 00 (data), 01 (EOF, required), 02/04 (extended
 * address: only 0 accepted, the FX2 is 16-bit), 03/05 (start address: ignored). Checksums are
 * checked, overlapping data with different values refused, every byte must lie inside the
 * host-reachable RAM (0x0000..code_end-1, 0xE000-0xE1FF). Anything that is not hex text (a C2
 * EEPROM image, a raw .bin) is refused. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_parse_ihx(const char *text, size_t len, uint16_t code_end,
                                                pinnacle_fx2ram_image_t *img, char *why, size_t whylen);

/* Lowest used address and one past the highest (0, 0 for an empty image), optionally limited
 * to [lo, hi). */
void pinnacle_fx2ram_extent(const pinnacle_fx2ram_image_t *img, uint32_t lo, uint32_t hi,
                            uint32_t *first, uint32_t *end);

/* The next run of used bytes at or after *pos: returns 1 and sets *addr / *len (len <= 0x10000),
 * moves *pos past it; 0 when there is none. Runs are also split at the range ends 0x4000,
 * 0xE000, 0xE200 so a segment never spans two RAM ranges. */
int pinnacle_fx2ram_next_segment(const pinnacle_fx2ram_image_t *img, uint32_t *pos,
                                 uint16_t *addr, uint32_t *len);

/* 0 if [addr, addr+len) lies inside one host-reachable RAM range (0..code_end, scratch); len >= 1. */
int pinnacle_fx2ram_range_ok(uint16_t code_end, uint32_t addr, uint32_t len);

/* Chunk i of the transfer [addr, addr+len) split into pieces of at most `chunk` bytes (chunk
 * even, 2..CHUNK_MAX): sets *caddr / *clen and returns 0, -1 past the end. With an even addr,
 * every chunk start is even (reads). */
int pinnacle_fx2ram_chunk(uint32_t addr, uint32_t len, unsigned chunk, unsigned i,
                          uint16_t *caddr, uint16_t *clen);

/* One differing byte. */
typedef struct {
    uint16_t addr;
    uint8_t want, got;
    int expected;              /* addr is in the ignore list (a byte the firmware patches at run time) */
} pinnacle_fx2ram_diff_t;

typedef struct {
    unsigned compared;         /* image bytes inside the dump */
    unsigned missing;          /* image bytes outside the dump (not compared) */
    unsigned mismatches;       /* all differing bytes */
    unsigned unexpected;       /* differing bytes not in the ignore list */
    unsigned ndiffs;           /* entries filled in diffs[] (the first ones, up to max_diffs) */
} pinnacle_fx2ram_cmp_t;

/* Compares the image's used bytes in [base, base+dump_len) with dump (dump[0] = RAM at base).
 * ignore[] (n_ignore entries, may be NULL) lists addresses that may legitimately differ; they
 * are counted in mismatches but not in unexpected. Returns OK if unexpected == 0 (and at least
 * one byte was compared), else ERR_MISMATCH. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_compare(const pinnacle_fx2ram_image_t *img, uint16_t base,
                                              const uint8_t *dump, uint32_t dump_len,
                                              const uint16_t *ignore, unsigned n_ignore,
                                              pinnacle_fx2ram_diff_t *diffs, unsigned max_diffs,
                                              pinnacle_fx2ram_cmp_t *out);

/* Bytes the vendor firmware rewrites in its own RAM while it runs, so a dump of a running
 * (then held) unit may differ there from the EEPROM: the descriptor type bytes 0x007D and
 * 0x0121, switched between 02 and 07 by the USBRESET / HISPEED ISRs (fx2-vendor-firmware.md
 * section 2). Extend when hardware shows more. */
extern const uint16_t pinnacle_fx2ram_vendor_volatile[];
extern const unsigned pinnacle_fx2ram_vendor_volatile_count;

/* The C2 image a model's EEPROM holds, by PID: "ee700.bin" (0x0212), "ee500.bin" (0x0213),
 * NULL where no dump exists (510 0x0223 / 710 0x0224: to be read out with MarvinFpgaTool ee-dump; ee500 / ee700 differ from
 * theirs at least in the PID (C2 header, device descriptor at 0x006A) and the 500 / 700 bMaxPower,
 * so neither stands in; Deluxe: no EEPROM firmware). */
const char *pinnacle_fx2ram_eeprom_name(uint16_t pid);

/* ------------------------------------------------------------------ session (transport level) */

/* The transport: three callbacks the device glue (or a test) supplies. Each returns 0 on
 * success. ctrl_out / ctrl_in are one control transfer each (bRequest 0xA0, wValue = addr,
 * wIndex 0), len <= CHUNK_MAX, and must move exactly len bytes. version sends the EP1 config
 * op "f8 00" and returns the reply's second byte; NULL skips the check. sleep_ms NULL = real
 * sleep. */
typedef struct {
    int (*ctrl_out)(void *user, uint16_t addr, const uint8_t *data, uint16_t len);
    int (*ctrl_in)(void *user, uint16_t addr, uint8_t *data, uint16_t len);
    int (*version)(void *user, uint8_t *ver);
    void (*sleep_ms)(void *user, unsigned ms);
    void *user;
} pinnacle_fx2ram_io_t;

typedef struct {
    pinnacle_fx2ram_io_t io;
    uint16_t code_end;         /* CODE_END_LP or CODE_END_FX2 */
    unsigned chunk;            /* bytes per transfer, even, 2..CHUNK_MAX */
    unsigned settle_ms;        /* after each CPUCS write */
    unsigned version_tries;    /* f8 attempts after a release (one every 200 ms) */
    int held;                  /* this session wrote CPUCS = 1 and has not released */
    int in_use;                /* holds the process-wide fx2ram guard */
} pinnacle_fx2ram_t;

/* Fills s with defaults (chunk 512, settle 50 ms, 5 f8 tries). */
void pinnacle_fx2ram_init(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_io_t *io, uint16_t code_end);

/* CPUCS = 1. Takes the process-wide guard first (ERR_BUSY if another session in this process
 * holds a CPU). On a failed write the session counts as held anyway (the write may have landed):
 * only release clears it. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_hold(pinnacle_fx2ram_t *s);
/* CPUCS = 0 (the 8051 runs from 0x0000), then the guard is dropped. ERR_NOT_HELD without a hold. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_release(pinnacle_fx2ram_t *s);
/* RAM read / write, chunked; refused unless held, inside one RAM range, reads from an even address. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_read(pinnacle_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len);
pinnacle_fx2ram_err_t pinnacle_fx2ram_write(pinnacle_fx2ram_t *s, uint16_t addr, const uint8_t *data, uint32_t len);

/* Result of verify / load. */
typedef struct {
    uint16_t first, end;       /* the range read back (end exclusive) */
    pinnacle_fx2ram_cmp_t cmp;
    pinnacle_fx2ram_diff_t diffs[16];
    int released;              /* CPUCS = 0 was written */
    int version_ok;            /* f8 answered after the release */
    uint8_t version;           /* its value */
} pinnacle_fx2ram_report_t;

/* Step 1, read-only: hold, read the C2 image's code extent (from its records, even start),
 * compare (ignore[]: bytes allowed to differ, e.g. pinnacle_fx2ram_vendor_volatile), release
 * (always, once held), then the f8 probe. OK only if the compare passed and f8 answered
 * (expect_version >= 0: with that value). */
pinnacle_fx2ram_err_t pinnacle_fx2ram_verify(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_image_t *c2,
                                             const uint16_t *ignore, unsigned n_ignore,
                                             int expect_version, pinnacle_fx2ram_report_t *rep);

/* Hold, read [addr, addr+len), release (always). For dumps. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_dump(pinnacle_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len);

/* Steps 2-3: hold, write every segment of img, read each back and compare, release, f8 probe
 * (its value is reported; expect_version >= 0 makes a different value an error). On a write
 * or read-back failure the 8051 stays HELD (rep->released = 0): never run half-loaded code;
 * the unit needs a replug. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_load(pinnacle_fx2ram_t *s, const pinnacle_fx2ram_image_t *img,
                                           int expect_version, pinnacle_fx2ram_report_t *rep);

/* ------------------------------------------------------------------ after CPUCS = 0: following the unit */

/* After a release the vendor firmware runs its start-up again and RE-ENUMERATES by itself (measured
 * 2026-12-18 on the 500 and the 700: drops off USB, back after ~3 s under the same port-path id).
 * The handle from before is then dead, so an f8 probe on it fails although nothing is wrong; and
 * its start-up puts port D back to inputs: any FPGA image is lost. pinnacle_fx2ram_wait_back
 * follows the unit: it polls the port every step until the unit is off the bus or shows up under
 * a new address (or the old handle stops answering), then re-opens it there and probes f8 on the
 * new handle; a unit that stays (same address, old handle alive) is probed on the old handle
 * once grace_ms have passed. Bounded by timeout_ms. */
typedef struct {
    int (*present)(void *user, int *usb_address);  /* 1: a unit is at the port path (and its address) */
    int (*old_alive)(void *user);                  /* 1: the handle from before the release answers */
    int (*reopen)(void *user);                     /* drop the handle, open the unit at the port path; 0 ok */
    int (*version)(void *user, uint8_t *ver);      /* f8 on the current handle; 0 ok */
    void (*sleep_ms)(void *user, unsigned ms);     /* NULL = real sleep */
    void *user;
} pinnacle_fx2ram_back_io_t;

typedef struct {
    int back;                  /* the unit answers f8 again */
    int reenumerated;          /* it left the bus / came back as a new device and was re-opened */
    int seen_gone;             /* it was off the bus at least once */
    int reopened;              /* the handle now in use is a new one (the old one is closed) */
    unsigned waited_ms;
    int version_ok;
    uint8_t version;
} pinnacle_fx2ram_back_t;

#define PINNACLE_FX2RAM_BACK_TIMEOUT_MS 10000u
#define PINNACLE_FX2RAM_BACK_GRACE_MS    4000u
#define PINNACLE_FX2RAM_BACK_STEP_MS      250u

/* OK when the unit answers f8 again (out->back), ERR_NO_ANSWER after timeout_ms. old_address: the
 * unit's USB address before the release. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_wait_back(const pinnacle_fx2ram_back_io_t *io, int old_address,
                                                unsigned timeout_ms, unsigned grace_ms, unsigned step_ms,
                                                pinnacle_fx2ram_back_t *out);

/* ------------------------------------------------------------------ device glue */

/* Builds a session on an open device: 0xA0 control transfers on dev->handle, the f8 probe over
 * the EP1 config channel (pinnacle_cfg_op), code_end from the model (FX2LP 16 KB; the Deluxe's
 * original FX2 8 KB). lock must be the caller's pinnacle_lock for this unit (proof that no
 * other process uses it; it is set to PREPARING); NULL is refused. The caller must also make
 * sure nothing else in this process uses dev until the operation returns (no stream, no
 * session engine): while the 8051 is held, EP1/EP2 transfers would hang. ERR_ARG on a bad dev. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_attach(pinnacle_fx2ram_t *s, pinnacle_device_t *dev,
                                             pinnacle_lock_t *lock);

/* pinnacle_fx2ram_wait_back on an open device: id / old_address from pinnacle_device_port, taken
 * BEFORE the release. dev->handle may change (re-opened at the same port path); on failure dev may
 * be left without a handle (pinnacle_close is still safe). The caller keeps its pinnacle_lock,
 * which is per port path, across it. */
pinnacle_fx2ram_err_t pinnacle_fx2ram_wait_back_dev(pinnacle_device_t *dev, const char *id, int old_address,
                                                    unsigned timeout_ms, pinnacle_fx2ram_back_t *out);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_FX2RAM_H */
