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
 * vendor firmware is running (docs/reference/fx2-firmware.md#ram-load-over-0xa0).
 * RAM only: nothing here can reach the boot EEPROM.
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
 * at the bottom builds that transport from an open marvin_hw_device_t.
 */

#ifndef MARVIN_HW_FX2RAM_H
#define MARVIN_HW_FX2RAM_H

#include "marvin_hw_device.h"
#include "marvin_hw_lock.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_HW_FX2RAM_REQ         0xA0u   /* the only bRequest this module ever sends */
#define MARVIN_HW_FX2RAM_CPUCS       0xE600u
#define MARVIN_HW_FX2RAM_CODE_END_LP 0x4000u /* FX2LP (CY7C68013A: 500/510/700/710) */
#define MARVIN_HW_FX2RAM_CODE_END_FX2 0x2000u /* original FX2 (CY7C68013-100AC, MovieBox Deluxe): 8 KB main RAM
                                              * (owner confirmed 2026-12-18, docs/reference/fx2-firmware.md) */
#define MARVIN_HW_FX2RAM_SCRATCH_LO  0xE000u
#define MARVIN_HW_FX2RAM_SCRATCH_END 0xE200u
#define MARVIN_HW_FX2RAM_CHUNK       512u    /* default bytes per transfer (as the vendor driver's loader) */
#define MARVIN_HW_FX2RAM_CHUNK_MAX   4096u
#define MARVIN_HW_FX2RAM_SETTLE_MS   50u     /* after each CPUCS write (vendor driver: 50 ms) */

typedef enum {
    MARVIN_HW_FX2RAM_OK = 0,
    MARVIN_HW_FX2RAM_ERR_ARG,      /* bad argument (NULL, zero length, chunk size) */
    MARVIN_HW_FX2RAM_ERR_RANGE,    /* outside the host-reachable RAM, or crosses a range end */
    MARVIN_HW_FX2RAM_ERR_ALIGN,    /* read from an odd address */
    MARVIN_HW_FX2RAM_ERR_NOT_HELD, /* RAM access without CPUCS = 1 written first */
    MARVIN_HW_FX2RAM_ERR_IO,       /* a control transfer failed */
    MARVIN_HW_FX2RAM_ERR_PARSE,    /* the image file is malformed */
    MARVIN_HW_FX2RAM_ERR_MISMATCH, /* RAM differs from the image */
    MARVIN_HW_FX2RAM_ERR_NO_ANSWER, /* the firmware did not answer the f8 version op after the release */
    MARVIN_HW_FX2RAM_ERR_BUSY,     /* another fx2ram session in this process holds a CPU */
} marvin_hw_fx2ram_err_t;

const char *marvin_hw_fx2ram_strerror(marvin_hw_fx2ram_err_t e);

/* ------------------------------------------------------------------ images */

/* A sparse 64 KB memory image: mem[a] is meaningful where used[a] != 0. Big (128 KB): allocate
 * it (marvin_hw_fx2ram_image_new). C2 EEPROM images and Intel HEX files both parse into it. */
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
} marvin_hw_fx2ram_image_t;

marvin_hw_fx2ram_image_t *marvin_hw_fx2ram_image_new(void); /* zeroed; free() it */
void marvin_hw_fx2ram_image_clear(marvin_hw_fx2ram_image_t *img);

/* Lowest used address and one past the highest (0, 0 for an empty image), optionally limited
 * to [lo, hi). */
void marvin_hw_fx2ram_extent(const marvin_hw_fx2ram_image_t *img, uint32_t lo, uint32_t hi,
                             uint32_t *first, uint32_t *end);

/* The next run of used bytes at or after *pos: returns 1 and sets *addr / *len (len <= 0x10000),
 * moves *pos past it; 0 when there is none. Runs are also split at the range ends 0x4000,
 * 0xE000, 0xE200 so a segment never spans two RAM ranges. */
int marvin_hw_fx2ram_next_segment(const marvin_hw_fx2ram_image_t *img, uint32_t *pos,
                                  uint16_t *addr, uint32_t *len);

/* 0 if [addr, addr+len) lies inside one host-reachable RAM range (0..code_end, scratch); len >= 1. */
int marvin_hw_fx2ram_range_ok(uint16_t code_end, uint32_t addr, uint32_t len);

/* Chunk i of the transfer [addr, addr+len) split into pieces of at most `chunk` bytes (chunk
 * even, 2..CHUNK_MAX): sets *caddr / *clen and returns 0, -1 past the end. With an even addr,
 * every chunk start is even (reads). */
int marvin_hw_fx2ram_chunk(uint32_t addr, uint32_t len, unsigned chunk, unsigned i,
                           uint16_t *caddr, uint16_t *clen);

/* One differing byte. */
typedef struct {
    uint16_t addr;
    uint8_t want, got;
    int expected;              /* addr is in the ignore list (a byte the firmware patches at run time) */
} marvin_hw_fx2ram_diff_t;

typedef struct {
    unsigned compared;         /* image bytes inside the dump */
    unsigned missing;          /* image bytes outside the dump (not compared) */
    unsigned mismatches;       /* all differing bytes */
    unsigned unexpected;       /* differing bytes not in the ignore list */
    unsigned ndiffs;           /* entries filled in diffs[] (the first ones, up to max_diffs) */
} marvin_hw_fx2ram_cmp_t;

/* Compares the image's used bytes in [base, base+dump_len) with dump (dump[0] = RAM at base).
 * ignore[] (n_ignore entries, may be NULL) lists addresses that may legitimately differ; they
 * are counted in mismatches but not in unexpected. Returns OK if unexpected == 0 (and at least
 * one byte was compared), else ERR_MISMATCH. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_compare(const marvin_hw_fx2ram_image_t *img, uint16_t base,
                                                const uint8_t *dump, uint32_t dump_len,
                                                const uint16_t *ignore, unsigned n_ignore,
                                                marvin_hw_fx2ram_diff_t *diffs, unsigned max_diffs,
                                                marvin_hw_fx2ram_cmp_t *out);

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
} marvin_hw_fx2ram_io_t;

typedef struct {
    marvin_hw_fx2ram_io_t io;
    uint16_t code_end;         /* CODE_END_LP or CODE_END_FX2 */
    unsigned chunk;            /* bytes per transfer, even, 2..CHUNK_MAX */
    unsigned settle_ms;        /* after each CPUCS write */
    unsigned version_tries;    /* f8 attempts after a release (one every 200 ms) */
    int held;                  /* this session wrote CPUCS = 1 and has not released */
    int in_use;                /* holds the process-wide fx2ram guard */
} marvin_hw_fx2ram_t;

/* Fills s with defaults (chunk 512, settle 50 ms, 5 f8 tries). */
void marvin_hw_fx2ram_init(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_io_t *io, uint16_t code_end);

/* CPUCS = 1. Takes the process-wide guard first (ERR_BUSY if another session in this process
 * holds a CPU). On a failed write the session counts as held anyway (the write may have landed):
 * only release clears it. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_hold(marvin_hw_fx2ram_t *s);
/* CPUCS = 0 (the 8051 runs from 0x0000), then the guard is dropped. ERR_NOT_HELD without a hold. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_release(marvin_hw_fx2ram_t *s);
/* RAM read / write, chunked; refused unless held, inside one RAM range, reads from an even address. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_read(marvin_hw_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len);
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_write(marvin_hw_fx2ram_t *s, uint16_t addr, const uint8_t *data, uint32_t len);

/* Result of verify / load. */
typedef struct {
    uint16_t first, end;       /* the range read back (end exclusive) */
    marvin_hw_fx2ram_cmp_t cmp;
    marvin_hw_fx2ram_diff_t diffs[16];
    int released;              /* CPUCS = 0 was written */
    int version_ok;            /* f8 answered after the release */
    uint8_t version;           /* its value */
} marvin_hw_fx2ram_report_t;

/* Step 1, read-only: hold, read the C2 image's code extent (from its records, even start),
 * compare (ignore[]: bytes allowed to differ, e.g. marvin_hw_fx2ram_vendor_volatile), release
 * (always, once held), then the f8 probe. OK only if the compare passed and f8 answered
 * (expect_version >= 0: with that value). */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_verify(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *c2,
                                               const uint16_t *ignore, unsigned n_ignore,
                                               int expect_version, marvin_hw_fx2ram_report_t *rep);

/* Hold, read [addr, addr+len), release (always). For dumps. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_dump(marvin_hw_fx2ram_t *s, uint16_t addr, uint8_t *buf, uint32_t len);

/* Steps 2-3: hold, write every segment of img, read each back and compare, release, f8 probe
 * (its value is reported; expect_version >= 0 makes a different value an error). On a write
 * or read-back failure the 8051 stays HELD (rep->released = 0): never run half-loaded code;
 * the unit needs a replug. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_load(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *img,
                                             int expect_version, marvin_hw_fx2ram_report_t *rep);

/* ------------------------------------------------------------------ after CPUCS = 0: following the unit */

/* After a release the vendor firmware runs its start-up again and RE-ENUMERATES by itself (measured
 * 2026-12-18 on the 500 and the 700: drops off USB, back after ~3 s under the same port-path id).
 * The handle from before is then dead, so an f8 probe on it fails although nothing is wrong; and
 * its start-up puts port D back to inputs: any FPGA image is lost. marvin_hw_fx2ram_wait_back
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
} marvin_hw_fx2ram_back_io_t;

typedef struct {
    int back;                  /* the unit answers f8 again */
    int reenumerated;          /* it left the bus / came back as a new device and was re-opened */
    int seen_gone;             /* it was off the bus at least once */
    int reopened;              /* the handle now in use is a new one (the old one is closed) */
    unsigned waited_ms;
    int version_ok;
    uint8_t version;
} marvin_hw_fx2ram_back_t;

#define MARVIN_HW_FX2RAM_BACK_TIMEOUT_MS 10000u
#define MARVIN_HW_FX2RAM_BACK_GRACE_MS   4000u
#define MARVIN_HW_FX2RAM_BACK_STEP_MS     250u

/* OK when the unit answers f8 again (out->back), ERR_NO_ANSWER after timeout_ms. old_address: the
 * unit's USB address before the release. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_wait_back(const marvin_hw_fx2ram_back_io_t *io, int old_address,
                                                  unsigned timeout_ms, unsigned grace_ms, unsigned step_ms,
                                                  marvin_hw_fx2ram_back_t *out);

/* ------------------------------------------------------------------ device glue */

/* Builds a session on an open device: 0xA0 control transfers on dev->handle, the f8 probe over
 * the EP1 config channel (marvin_hw_cfg_op), code_end from the model (FX2LP 16 KB; the Deluxe's
 * original FX2 8 KB). lock must be the caller's marvin_hw_lock for this unit (proof that no
 * other process uses it; it is set to PREPARING); NULL is refused. The caller must also make
 * sure nothing else in this process uses dev until the operation returns (no stream, no
 * session engine): while the 8051 is held, EP1/EP2 transfers would hang. ERR_ARG on a bad dev. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_attach(marvin_hw_fx2ram_t *s, marvin_hw_device_t *dev,
                                               marvin_hw_lock_t *lock);

/* marvin_hw_fx2ram_wait_back on an open device: id / old_address from marvin_hw_device_port, taken
 * BEFORE the release. dev->handle may change (re-opened at the same port path); on failure dev may
 * be left without a handle (marvin_hw_close is still safe). The caller keeps its marvin_hw_lock,
 * which is per port path, across it. */
marvin_hw_fx2ram_err_t marvin_hw_fx2ram_wait_back_dev(marvin_hw_device_t *dev, const char *id, int old_address,
                                                      unsigned timeout_ms, marvin_hw_fx2ram_back_t *out);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_FX2RAM_H */
