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
 * Host side of our own FX2 firmware (fx2fw/, docs/reference/fx2-firmware.md):
 *
 *  1. the EP1 client for its protocol (section 5; constants from fx2fw/include/fx2fw_proto.h):
 *     tagged request/reply, replies with another op/tag read past (a stale vendor reply may
 *     sit in EP1 IN after the takeover), the PROBE that tells the vendor firmware (2-byte f8
 *     answer) from ours ("MCFW"), and one function per op. Every request is checked on the host
 *     first, mirroring the firmware's refuse-lists (defence in depth: a refused request is never
 *     sent): the opcode/I2C allow-list in marvin_hw_cfg_guard.h, lengths, and the port/line
 *     policy of fx2fw/src/board.h for the board the probe reported (both boards' intersection
 *     while it is unknown);
 *  2. the takeover (section 8): vendor probe, GUID read with the vendor firmware (section 12
 *     item 5, owner: default on), PID / HS power patched from the device's own live descriptors,
 *     the image's descriptor block compared with what the device returns for GET_DESCRIPTOR
 *     (refused on any difference: byte identity is what makes the no-re-enumeration takeover
 *     work), the info block, hold / write / read back / release (marvin_hw_fx2ram), then
 *     SET_CONFIGURATION + SET_INTERFACE and the probe of our firmware. Every failure after the
 *     first RAM write says "replug to restore the vendor firmware";
 *  3. the images embedded in the core (marvin_hw_fx2fw_images.c, generated C arrays committed in
 *     src/core/fx2fw_images/, owner 2026-12-18; cmake/fx2fw_images.cmake).
 *
 * The pure part works on callback structs, so it is unit tested without a device
 * (tests/test_fx2fw_client.c). The device glue at the bottom binds them to libusb.
 */

#ifndef MARVIN_HW_FX2FW_H
#define MARVIN_HW_FX2FW_H

#include "marvin_hw_device.h"
#include "marvin_hw_fx2ram.h"
#include "marvin_images.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* fx2fw/src/board.h ids, as the PROBE reports them */
#define MARVIN_HW_FX2FW_BOARD_MARVIN56 0  /* 500 / 510 / 700 / 710: takeover, no re-enumeration */
#define MARVIN_HW_FX2FW_BOARD_DELUXE  1   /* MovieBox Deluxe: our firmware re-enumerates */
#define MARVIN_HW_FX2FW_BOARD_UNKNOWN (-1)

#define MARVIN_HW_FX2FW_MINIMAL 0
#define MARVIN_HW_FX2FW_FULL   1

typedef enum {
    MARVIN_HW_FX2FW_OK = 0,
    MARVIN_HW_FX2FW_ERR_ARG,      /* refused on the host: bad argument (nothing sent) */
    MARVIN_HW_FX2FW_ERR_REFUSED,  /* refused on the host by the safety policy (nothing sent) */
    MARVIN_HW_FX2FW_ERR_IO,       /* an EP1 / control transfer failed */
    MARVIN_HW_FX2FW_ERR_TIMEOUT,  /* no reply carrying our op and tag */
    MARVIN_HW_FX2FW_ERR_PROTO,    /* a reply of the wrong length / shape */
    MARVIN_HW_FX2FW_ERR_STATUS,   /* the firmware answered with a status other than OK (see status) */
    MARVIN_HW_FX2FW_ERR_VENDOR,   /* probe: the vendor firmware answered (2-byte f8 reply) */
    MARVIN_HW_FX2FW_ERR_DESC,     /* takeover: the image's descriptors differ from the device's */
    MARVIN_HW_FX2FW_ERR_MODEL,    /* takeover: wrong PID / board / image for this unit */
    MARVIN_HW_FX2FW_ERR_LOAD,     /* takeover: the RAM load failed (see the report: maybe still held) */
    MARVIN_HW_FX2FW_ERR_NO_IMAGE, /* the wanted image is not embedded in this build */
    MARVIN_HW_FX2FW_ERR_IMAGE,    /* load_image: not a bitstream this build ships (marvin_images.h; nothing sent) */
} marvin_hw_fx2fw_err_t;

const char *marvin_hw_fx2fw_strerror(marvin_hw_fx2fw_err_t e);
/* "OK", "UNKNOWN_OP", ... "FPGA_FAIL", or "status xx" */
const char *marvin_hw_fx2fw_status_name(uint8_t status);

/* ------------------------------------------------------------------ EP1 client */

/* out: one bulk OUT packet on EP 0x01, 0 on success. in: one bulk IN packet from EP 0x81 into
 * buf (cap 64), *got = its length; 0 = a packet, 1 = timeout, -1 = error. */
typedef struct {
    int (*out)(void *user, const uint8_t *buf, int len, unsigned timeout_ms);
    int (*in)(void *user, uint8_t *buf, int cap, int *got, unsigned timeout_ms);
    /* optional: bulk OUT on EP 0x02 (the FPGA loader's EP2 path); NULL = not available */
    int (*ep2_out)(void *user, const uint8_t *buf, int len, unsigned timeout_ms);
    void *user;
} marvin_hw_fx2fw_io_t;

typedef struct {
    marvin_hw_fx2fw_io_t io;
    unsigned timeout_ms;       /* per IN read (default 1000; firmware waits are <= ~50 ms) */
    unsigned max_stale;        /* replies with another op/tag read past per request (default 8) */
    uint8_t tag;               /* the last tag used (never 0) */
    int board;                 /* MARVIN_HW_FX2FW_BOARD_*, from the last good PROBE; UNKNOWN before */
    int variant;               /* -1 unknown, else MARVIN_HW_FX2FW_MINIMAL / FULL */
    uint8_t last_status;       /* status byte of the last reply (0xff = none) */
    unsigned stale_seen;       /* replies read past so far (diagnostics, tests) */
    unsigned audio_seen;       /* audio packets (FX2FW_AUDIO_MARK) read past: no replies, not counted stale */
    /* last known device state, from replies (PROBE: IFCONFIG; port/line ops: the ports), for the
     * host mirror of the PRST# / IFCLK interlock */
    int ifc_known, ports_known;
    int features;              /* FX2FW_FEAT_* from the last good PROBE, -1 unknown */
    int power;                 /* FX2FW_PWR_* from the last PROBE / POWER reply, -1 unknown */
    unsigned power_settle_ms;  /* host wait after POWER_UP (default 250; the firmware's own
                                  250 ms come first; tests set 0) */
    void (*sleep_ms)(unsigned ms); /* NULL = real sleep (power settle / cycle waits) */
    uint8_t ifc;
    uint8_t ports[7];
} marvin_hw_fx2fw_t;

void marvin_hw_fx2fw_init(marvin_hw_fx2fw_t *c, const marvin_hw_fx2fw_io_t *io);

/* One exchange: req = [op] [tag] [args], the tag (req[1]) is replaced by a fresh one. Checked
 * against marvin_hw_fx2fw_request_forbidden() and the op's length rules first (ERR_REFUSED /
 * ERR_ARG, nothing sent). The reply's data (after op/tag/status) goes to data (cap bytes,
 * may be NULL), its length to *ndata, the status to *status (may be NULL). Returns OK when the
 * status is OK, ERR_STATUS (with *status) when the firmware refused, else a transport error. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_xfer(marvin_hw_fx2fw_t *c, uint8_t *req, int len,
                                           uint8_t *data, int cap, int *ndata, uint8_t *status);

/* Reads and drops whatever is armed in EP1 IN (up to max packets, timeout_ms each). Returns the
 * number dropped. */
unsigned marvin_hw_fx2fw_drain(marvin_hw_fx2fw_t *c, unsigned timeout_ms, unsigned max);

typedef struct {
    int ours;                  /* 1: our firmware; 0: the vendor's (vendor_version valid) */
    uint8_t vendor_version;    /* the vendor's f8 answer (65 = 700/500, 6f = Deluxe) */
    uint8_t proto_major, proto_minor, fw_major, fw_minor;
    uint8_t variant, board, usb_flags, config, alt, alt_mask, features, fpga_state;
    uint8_t ifconfig, i2ctl, cpucs, revid;
    uint8_t power;             /* 1.3: FX2FW_PWR_* (inherited state on the 500/700, NA on the Deluxe) */
    /* Deluxe: PC6 = USB 5 V (VBUS) through a divider (owner measured 2026-12-18): 1 present,
     * 0 absent, -1 = no VBUS sense (500/700). Informational only: the firmware already drops
     * the D+ pull-up without VBUS, as the vendor does (FX2FW_USBF_VBUS). */
    int vbus;
    int reply_len;             /* bytes of our tagged reply (0: none) */
    /* 1: a reply of ours ("MCFW", status OK) too short for this host's protocol (another build of
     * our firmware, e.g. fw 0.3 / protocol 1.2 answers 23 bytes); only the versions above are
     * filled, the probe returns ERR_PROTO. Used only by the reload path of the takeover (owner: no
     * backward compatibility otherwise). */
    int ours_other;
} marvin_hw_fx2fw_probe_t;

/* The shortest PROBE reply still taken as "ours" (header, magic, protocol and firmware
 * versions: 3 + 8 bytes), for the reload case only. */
#define MARVIN_HW_FX2FW_PROBE_MIN_LEN 11

/* f8 with a fresh tag. Our answer (op f8, our tag, status OK, "MCFW", 24 bytes) -> OK, fills p,
 * sets c->board / c->variant. A shorter answer of ours -> ERR_PROTO (p->ours_other when it is at
 * least MARVIN_HW_FX2FW_PROBE_MIN_LEN: another build of ours, versions filled). A 2-byte f8 answer is the vendor's: reading goes on for
 * vendor_wait_ms (our tagged reply may come after a stale vendor one); if none comes ->
 * ERR_VENDOR (p->vendor_version). Nothing -> ERR_TIMEOUT. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_probe(marvin_hw_fx2fw_t *c, unsigned vendor_wait_ms,
                                            marvin_hw_fx2fw_probe_t *p);

/* Every open of our firmware (hardware run 2, 2026-12-18): drain EP1 IN, PROBE, then PA3 high
 * (LINE fpga-blk: the FPGA's I2C block held, our images clear their outputs) before anything else.
 * The firmware raises PA3 on SET_CONFIGURATION and on a bus reset, but macOS answers an unchanged
 * SET_CONFIGURATION itself (docs/reference/fx2-firmware.md#pa3-policy), so the host guarantees it; callers that
 * stream lower it afterwards (LINE fpga-blk low). Not raised by the minimal image (no ports) or
 * while the FPGA / analog power is off (nothing is driven into the unpowered FPGA; the firmware's
 * own reset rule latches it). Before PA3: AUDIO off (marvin_hw_fx2fw_audio), if the firmware has it: a crashed
 * program may have left it on, and its packets then come between the replies (they are read past). Returns
 * the probe's result. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_open(marvin_hw_fx2fw_t *c, unsigned vendor_wait_ms, marvin_hw_fx2fw_probe_t *p);
/* The PA3 part of it (also the takeover's last step): 1 raised, 0 not applicable, -1 failed. */
int marvin_hw_fx2fw_raise_pa3(marvin_hw_fx2fw_t *c);

marvin_hw_fx2fw_err_t marvin_hw_fx2fw_echo(marvin_hw_fx2fw_t *c, const uint8_t *in, int n, uint8_t *out);
/* The 32-byte host info block (FX2FW_INFO_*). */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_info(marvin_hw_fx2fw_t *c, uint8_t info[32]);

/* The 1394 GUID, firmware-aware. *kind caches what runs (0 = not probed yet, 1 = vendor, 2 = ours):
 * unknown -> one cheap probe (200 ms per read, 20 ms vendor wait; c->timeout_ms is restored).
 * Ours: the GUID from the INFO block (8 bytes at FX2FW_INFO_OFF_GUID), returns 1; an all-zero or
 * unmarked block -> ERR_PROTO. Vendor: returns 0 and sends nothing more; the caller reads it with
 * its own op (80 03 08), which our firmware refuses (UNKNOWN_OP, a ~8 s wait on the host). A probe
 * that gets no answer returns 0 without caching, so the caller's vendor path decides. */
int marvin_hw_fx2fw_guid(marvin_hw_fx2fw_t *c, int *kind, uint8_t guid[8]);

/* The audio path of the acap / araw images through the FX2 (500 / 510 / 700 / 710; the CPU route,
 * docs/reference/fpga-acap.md): ON makes the firmware copy the image's 64-byte audio packets to EP 0x81, between
 * the replies. Only in alt 3 (else STATE), so after SET_INTERFACE and before register 04 b0; any later
 * SET_INTERFACE ends it. While it is on something must read EP 0x81 all the time: the read loop
 * (marvin_hw_fpkt.h, audio_transfers). At the stop OFF comes FIRST, then 04 b0 = 0, then alt 0: a stream that
 * stops while the CPU reads a packet off the bus leaves garbage behind a good header (hardware 2026-12-22, 6
 * of 45 stops; 0 of 45 with OFF first). What the ring still holds is dropped by OFF. */
typedef struct {
    int on;
    unsigned used, max;        /* packets in the firmware's ring now, and the most since the last call (of
                                * FX2FW_AUDIO_RING) */
} marvin_hw_fx2fw_audio_t;
/* arg FX2FW_AUDIO_OFF / _ON / _STATUS; st may be NULL. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_audio(marvin_hw_fx2fw_t *c, uint8_t arg, marvin_hw_fx2fw_audio_t *st);
/* 1 if the last PROBE was a build with it (500 / 510 / 700 / 710 full; the Deluxe has only the direct route). */
int marvin_hw_fx2fw_has_audio(const marvin_hw_fx2fw_t *c);

/* Port ids: 0 IOA, 1 IOD, 2 OEA, 3 OED, 4 IOE, 5 OEE, 6 IOC; ports[7] in that order. */
#define MARVIN_HW_FX2FW_NPORTS 7
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_port_read(marvin_hw_fx2fw_t *c, uint8_t ports[7]);
/* n triples (port, mask, value), 1..20; ports[7] after the writes (may be NULL). */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_port_write(marvin_hw_fx2fw_t *c, const uint8_t *triples, int n,
                                                 uint8_t ports[7]);
/* FX2FW_LINE_* and FX2FW_LEVEL_*; ports[7] after (may be NULL). */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_line(marvin_hw_fx2fw_t *c, uint8_t line, uint8_t level, uint8_t ports[7]);
/* sel: FX2FW_IFCLK_48MHZ | FX2FW_IFCLK_INVERT; *ifconfig = the new IFCONFIG (may be NULL). */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_ifclk(marvin_hw_fx2fw_t *c, uint8_t sel, uint8_t *ifconfig);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fifo_reset(marvin_hw_fx2fw_t *c);

/* I2C, 8-bit addresses 0x4A / 0x54 / 0xF0 only (else ERR_REFUSED, nothing sent); one read-only
 * exception on the Deluxe build: read of 0xA0 (its ID EEPROM) with nw = 1, nr <= 16
 * (marvin_hw_fx2fw_ee_read_ok), needing c->board from a PROBE.
 * write: 0..61 data bytes (0 = address probe), *acked = data bytes ACKed (may be NULL).
 * read: nw (0..8) bytes written first, then nr (1..61) read. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_i2c_write(marvin_hw_fx2fw_t *c, uint8_t addr8, const uint8_t *data, int n,
                                                int *acked);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_i2c_read(marvin_hw_fx2fw_t *c, uint8_t addr8, const uint8_t *w, int nw,
                                               uint8_t *buf, int nr);
/* fast: 0 = 100 kHz, 1 = 400 kHz; *i2ctl the new I2CTL (may be NULL). */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_i2c_speed(marvin_hw_fx2fw_t *c, int fast, uint8_t *i2ctl);

/* FPGA / analog power (protocol 1.3; docs/reference/fx2-firmware.md#fpga-and-analog-power-pa1). PA1 is the power enable
 * of the FPGA and the analog section on the 500/510/700/710 (active low; 700 measured, the rest
 * a guess); the Deluxe has none (PROBE without FX2FW_FEAT_POWER, the op answers NOT_BUILT).
 * action FX2FW_PWR_UP / DOWN / STATUS. UP is the vendor `0c 01` (the reply comes after the
 * firmware's 250 ms settle; the client then waits power_settle_ms more), DOWN the vendor
 * `0c 00` (outputs safe first, then the rail off). Both answer STATE in a streaming alt or
 * during an FPGA load; while the power is not on the firmware refuses LINE, PORT_WRITE, IFCLK
 * and FPGA_BEGIN (STATE). st (may be NULL): the reply. */
typedef struct {
    uint8_t state;            /* FX2FW_PWR_OFF / ON / UNKNOWN / NA */
    uint8_t ioa, oea, iod, oed;
} marvin_hw_fx2fw_power_t;
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_power(marvin_hw_fx2fw_t *c, uint8_t action, marvin_hw_fx2fw_power_t *st);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_power_up(marvin_hw_fx2fw_t *c, marvin_hw_fx2fw_power_t *st);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_power_down(marvin_hw_fx2fw_t *c, marvin_hw_fx2fw_power_t *st);
/* A full hardware reset of the FPGA and the analog section without a replug (owner idea
 * 2026-12-18): DOWN, off_ms with the rail off (0 = MARVIN_HW_FX2FW_POWER_OFF_MS), UP. The way out
 * of a stuck FPGA (FPGA_FAIL, nSTATUS low); the FPGA is unconfigured afterwards (load an image).
 * Also what a vendor-restore should call to cut the rail. */
#define MARVIN_HW_FX2FW_POWER_OFF_MS 500   /* (guess) long enough for the rails to discharge */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_power_cycle(marvin_hw_fx2fw_t *c, unsigned off_ms, marvin_hw_fx2fw_power_t *st);
/* 1 if the last PROBE reported the POWER op (FX2FW_FEAT_POWER). */
int marvin_hw_fx2fw_has_power(const marvin_hw_fx2fw_t *c);
/* 1 if the last PROBE reported ZEROLENIN in alt 3 (FX2FW_FEAT_ZEROLENIN): the dv image's zero-length
 * packets reach the host, so DV reads may be larger than 512 B. 0 otherwise (or c NULL / no PROBE). */
int marvin_hw_fx2fw_has_zerolenin(const marvin_hw_fx2fw_t *c);
/* "off", "on", "unknown", "n/a" */
const char *marvin_hw_fx2fw_power_name(uint8_t state);

/* FPGA passive-serial loader. */
typedef struct {
    uint8_t state, nstatus, conf_done, overrun;
    uint32_t remaining, shifted;
} marvin_hw_fx2fw_fpga_t;

marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_begin(marvin_hw_fx2fw_t *c, uint32_t len, uint8_t flags,
                                                 uint16_t pulse_us, uint8_t *nstatus, uint8_t *conf_done);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_data(marvin_hw_fx2fw_t *c, const uint8_t *d, int n, uint32_t *remaining);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_end(marvin_hw_fx2fw_t *c, uint16_t clocks, marvin_hw_fx2fw_fpga_t *st);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_status(marvin_hw_fx2fw_t *c, marvin_hw_fx2fw_fpga_t *st);
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_abort(marvin_hw_fx2fw_t *c);

#define MARVIN_HW_FX2FW_STAMP_LEN 16  /* FX2FW_STAMP_LEN */
/* FPGA_STAMP (proto 1.4): set NULL reads the stamp, else sets these MARVIN_HW_FX2FW_STAMP_LEN bytes
 * (refused with ERR_STATUS / last_status STATE while no image is configured or a load runs).
 * *valid (may be NULL) = 1 when the firmware holds a stamp for the image that runs now (it clears it
 * on every FPGA_BEGIN and POWER UP / DOWN); stamp (may be NULL) gets it, zeros when not valid. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_stamp(marvin_hw_fx2fw_t *c, const uint8_t *set, int *valid,
                                                 uint8_t stamp[MARVIN_HW_FX2FW_STAMP_LEN]);

/* A whole bitstream: BEGIN, the data over EP1 (62 bytes per round trip) or, with use_ep2, over
 * EP 0x02 (alt 0 at high speed; status polled until remaining = 0), END with clocks extra DCLKs.
 * ifclk_sel: the IFCLK the image runs at (FX2FW_IFCLK_* bits, marvin_hw_fx2fw_ifclk_for_design),
 * or -1 to leave it. It belongs to the image, not to the firmware (review 2026-12-18: the FW3226
 * PCLK is the IFCLK net, max 33 MHz, so PCI images run at 30 MHz; 48 MHz only for non-PCI images
 * with PRST# held), and it is switched while nCONFIG is low (fx2fw_begin_ifclk in the .c is the
 * one place that knows how the request carries it).
 * progress (may be NULL) gets bytes sent so far. On any failure after BEGIN: ABORT. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_fpga_load(marvin_hw_fx2fw_t *c, const uint8_t *data, uint32_t len,
                                                int use_ep2, int ifclk_sel, uint16_t pulse_us, uint16_t clocks,
                                                void (*progress)(void *user, uint32_t done, uint32_t total),
                                                void *progress_user, marvin_hw_fx2fw_fpga_t *st);

/* The IFCLK selector (FX2FW_IFCLK_*) for one of our images by its design id (marvin_fpkt.h
 * MARVIN_FPKT_DESIGN_*; numbers here so the core needs no engine header): dv 1 drives the FW3226's
 * PCI bus, whose PCLK is IFCLK (<= 33 MHz) -> 30 MHz; acap 2 / aplay 3 / araw 4 / usbtest 6 -> 48 MHz;
 * everything else (unknown) -> 30 MHz, the safe value. A table, so a new image only adds
 * a row. */
int marvin_hw_fx2fw_ifclk_for_design(unsigned design);
/* 1 if PRST# is released after that image is loaded (dv: the FW3226 is its PCI target), 0 if it
 * stays held (acap / aplay at 48 MHz, unknown designs). */
int marvin_hw_fx2fw_release_prst_for_design(unsigned design);

/* The IFCLK selector for one image and whether PRST# is released after its load: from the image's
 * manifest entry (marvin_images.h ifclk_mhz / release_prst: per IMAGE, not per design), or for an unlisted development image (listed NULL) from its design's row
 * above. Never a release at 48 MHz. */
int marvin_hw_fx2fw_image_clock(const marvin_image_entry_t *listed, unsigned design, int *release_prst);

/* The IFCLK selector (and PRST# release) for an UNLISTED development image (MarvinFpgaTool
 * --dev-image), which has no manifest entry: 30 MHz with PRST# held when its file name OR its
 * .lint's drive-table entry (marvin_fpkt_lint_t.drive, the image it was built as) says 30 MHz: a name
 * part (split at '_', '-', '.'; the directory and case ignored) ending in "30" (not "130") or
 * "30mhz": x30.rbf, acap_diag30.rbf, araw30_cvbs.rbf, drive=araw30. Else its design's row
 * (marvin_hw_fx2fw_image_clock with listed NULL). 30 MHz is the safe value: either source saying
 * 30 wins, so a 30 MHz build never loads at 48 MHz by a name suffix (round-13 review: araw30_cvbs
 * would have). name / lint_drive may be NULL. */
int marvin_hw_fx2fw_dev_image_clock(const char *name, const char *lint_drive, unsigned design, int *release_prst);

/* PRST# / IFCLK interlock (owner, 2026-12-18; enforced by the firmware, mirrored here): the
 * FW3226's PCLK is the IFCLK net (<= 33 MHz), so 48 MHz only while the FW3226 is held in reset
 * (PRST# = PD2 driven low), and PRST# is never released while IFCLK is 48 MHz. The client refuses
 * (ERR_REFUSED, nothing sent) an IFCLK 48 MHz request unless the last port read shows PD2 driven
 * low (it reads the ports first if it has no reading), and any LINE / PORT_WRITE that would
 * release PRST# (drive PD2 high or float it) unless IFCONFIG is known to be at 30 MHz (it probes
 * first if it does not know). 1 = PRST# known held. */
int marvin_hw_fx2fw_prst_held(const marvin_hw_fx2fw_t *c);

/* An image with the interlock order (IFCLK / PRST# per image: marvin_hw_fx2fw_image_clock): power on first if the board has a power
 * enable and it is not on (from cold the vendor boot leaves PA1 = 1: the FPGA is unpowered;
 * marvin_hw_fx2fw_power_up, its settle included), PRST# asserted, FPGA load with the image's
 * IFCLK (marvin_hw_fx2fw_ifclk_for_design, switched while nCONFIG is low), then PRST# released
 * only for images that need it (dv, at 30 MHz); a 48 MHz image never releases it.
 * Identity first (nothing sent otherwise): the bytes must be listed in the image manifest for
 * design (marvin_image_verify; design 0 = any of ours, the listed design is then used), else
 * ERR_IMAGE with the reason logged. dev_image (MarvinFpgaTool --dev-image only; the caller has
 * checked the image's .lint) loads an unlisted image as design. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_load_image(marvin_hw_fx2fw_t *c, unsigned design, int dev_image,
                                                 const uint8_t *data,
                                                 uint32_t len, int use_ep2, uint16_t pulse_us, uint16_t clocks,
                                                 void (*progress)(void *user, uint32_t done, uint32_t total),
                                                 void *progress_user, marvin_hw_fx2fw_fpga_t *st);
/* An unlisted development image (dev_image = 1; MarvinFpgaTool --dev-image, the caller has checked
 * its .lint) at the IFCLK of marvin_hw_fx2fw_dev_image_clock(name, lint_drive, design); a listed
 * image is loaded by its manifest entry as in marvin_hw_fx2fw_load_image. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_load_dev_image(marvin_hw_fx2fw_t *c, unsigned design, const char *name,
                                                     const char *lint_drive, const uint8_t *data, uint32_t len,
                                                     int use_ep2, uint16_t pulse_us, uint16_t clocks,
                                                     void (*progress)(void *user, uint32_t done, uint32_t total),
                                                     void *progress_user, marvin_hw_fx2fw_fpga_t *st);

/* The host mirror of the firmware's port policy (fx2fw/src/board.h; checked against it by the
 * tests). board UNKNOWN = both boards' intersection. */
uint8_t marvin_hw_fx2fw_port_writable(int board, uint8_t port);
/* 0 and *port / *bit for a line present on the board with a writable latch; -1 otherwise. */
int marvin_hw_fx2fw_line_map(int board, uint8_t line, uint8_t *port, uint8_t *bit);

/* ------------------------------------------------------------------ images */

typedef struct {
    const char *name;          /* "marvin56-minimal" */
    int board, variant;
    const uint8_t *data;       /* flat RAM image from 0x0000 (fx2fw.bin) */
    uint32_t len;
} marvin_hw_fx2fw_blob_t;

/* The images built into the core (NULL when this build has none: see cmake/fx2fw_images.cmake). */
const marvin_hw_fx2fw_blob_t *marvin_hw_fx2fw_embedded(int board, int variant);
int marvin_hw_fx2fw_embedded_count(void);

/* blob -> sparse image (every byte 0..len-1 used). ERR_ARG if it does not fit code_end or has no
 * LJMP at 0. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_image_from_blob(const marvin_hw_fx2fw_blob_t *b, uint16_t code_end,
                                                      marvin_hw_fx2ram_image_t *img);

/* Board of a model: the Deluxe (host-loaded vendor firmware) or the EEPROM-booted rest. */
int marvin_hw_fx2fw_board_for_model(const marvin_hw_model_t *m);

/* The descriptors in the image's block 0x0060-0x01AF, in order. index: the string index for
 * strings (0 = languages), for configurations 0 = the first (high speed), 1 = the second (full
 * speed). Returns the count, or -1 if the block is not a clean chain of descriptors ending at
 * 0x01B0 (device first). */
typedef struct {
    uint16_t addr, len;
    uint8_t type, index;
} marvin_hw_fx2fw_desc_t;
int marvin_hw_fx2fw_desc_walk(const marvin_hw_fx2ram_image_t *img, marvin_hw_fx2fw_desc_t *out, int max);

/* Patch points (FX2FW_PATCH_*) and the info block (FX2FW_INFO_*). guid may be NULL. */
void marvin_hw_fx2fw_patch(marvin_hw_fx2ram_image_t *img, uint16_t pid, uint8_t hs_attr, uint8_t hs_power);
void marvin_hw_fx2fw_fill_info(marvin_hw_fx2ram_image_t *img, uint8_t config, uint8_t alt,
                               const uint8_t guid[8], uint16_t pid);

/* The image's identity, stamped into the INFO block at the takeover so a later open can tell
 * whether the firmware that runs is exactly the build the host carries (no revision tracking:
 * app, firmware and bitstreams ship together). The INFO block is host-owned: the firmware never
 * reads bytes 18..31 and returns all 32 as loaded (fx2fw_proto.h), so this needs no firmware
 * change. The id is the first 8 bytes of SHA-256 over the image's used bytes (address order, each
 * as address hi, lo, value), the INFO block excluded; patch points are hashed as the unpatched
 * image has them, so the id is the same on every unit. */
#define MARVIN_HW_FX2FW_INFO_OFF_IMAGE_ID 24
#define MARVIN_HW_FX2FW_IMAGE_ID_LEN     8
void marvin_hw_fx2fw_image_id(const marvin_hw_fx2ram_image_t *img, uint8_t id[8]);
void marvin_hw_fx2fw_info_set_image_id(marvin_hw_fx2ram_image_t *img, const uint8_t id[8]);
/* 1 when the INFO block (as FX2FW_OP_INFO returns it) is ours and carries exactly id, else 0. */
int marvin_hw_fx2fw_info_has_image_id(const uint8_t info[32], const uint8_t id[8]);

/* What the device returns for a standard GET_DESCRIPTOR: bytes or -1. */
typedef int (*marvin_hw_fx2fw_getdesc_fn)(void *user, uint8_t type, uint8_t index, uint16_t langid,
                                          uint8_t *buf, int cap);

/* Compares every descriptor of the image's block with the device's: device, qualifier, the two
 * configurations (current speed as type 02, the other as 07: the type byte is the one the
 * firmware patches at run time, so only it is normalised), the strings. OK, ERR_DESC (first
 * difference in why), ERR_IO (a request failed). *compared = bytes compared (may be NULL). */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_desc_compare(const marvin_hw_fx2ram_image_t *img,
                                                   marvin_hw_fx2fw_getdesc_fn get, void *user, int high_speed,
                                                   unsigned *compared, char *why, size_t whylen);

/* The model's expected HS bmAttributes / bMaxPower (docs/reference/fx2-firmware.md#load-procedure), for a
 * warning only (the patch takes the live values): 0 and the values if known, -1 if not. */
int marvin_hw_fx2fw_expected_power(uint16_t pid, uint8_t *hs_attr, uint8_t *hs_power);

/* ------------------------------------------------------------------ takeover */

typedef struct {
    marvin_hw_fx2fw_getdesc_fn get_descriptor;
    int (*high_speed)(void *user);                  /* 1 / 0 / -1 unknown (taken as 1) */
    int (*read_guid)(void *user, uint8_t guid[8]);  /* with the vendor firmware; NULL = none */
    int (*reset_state)(void *user, int config, int alt); /* SET_CONFIGURATION + SET_INTERFACE; 0 ok */
    void (*sleep_ms)(void *user, unsigned ms);      /* NULL = real sleep */
    void *user;
} marvin_hw_fx2fw_host_io_t;

typedef struct {
    int board;                 /* the unit's board (marvin_hw_fx2fw_board_for_model) */
    int image_board;           /* the image's board (blob), UNKNOWN for a file: not checked */
    uint16_t pid;              /* the PID the unit enumerated with */
    int read_guid;             /* 1 (default): the GUID into the info block: read with the vendor firmware, or
                                  on a reload over ours taken from its INFO block (refused if that has none) */
    int load_config, load_alt; /* the state at load time, for the info block (default 1 / 0) */
    int want_alt;              /* SET_INTERFACE after the load (default 0) */
    int skip_reset_state;      /* 1: no SET_CONFIGURATION / SET_INTERFACE after the load */
    int compare_only;          /* 1: stop after the descriptor compare (read-only) */
    int reload;                /* 1: load even if our firmware already answers */
    int no_vendor_ok;          /* 1: go on when nothing answers the first probe (Deluxe without firmware) */
    int require_guid;          /* 1: refuse the load when the vendor firmware runs but gives no GUID (a unit
                                  without its GUID would publish a fallback one: duplicates on one bus) */
    int stamp_image_id;        /* 1 (default): marvin_hw_fx2fw_image_id of img into the INFO block */
    unsigned vendor_wait_ms;   /* default 150 */
    unsigned probe_tries;      /* after the load, default 5 */
    unsigned probe_gap_ms;     /* between them, default 100 */
} marvin_hw_fx2fw_takeover_opts_t;

void marvin_hw_fx2fw_takeover_defaults(marvin_hw_fx2fw_takeover_opts_t *o);

typedef enum {
    MARVIN_HW_FX2FW_STAGE_NONE = 0,
    MARVIN_HW_FX2FW_STAGE_PROBE_BEFORE,
    MARVIN_HW_FX2FW_STAGE_GUID,
    MARVIN_HW_FX2FW_STAGE_DESCRIPTORS,
    MARVIN_HW_FX2FW_STAGE_LOAD,
    MARVIN_HW_FX2FW_STAGE_RESET_STATE,
    MARVIN_HW_FX2FW_STAGE_PROBE_AFTER,
    MARVIN_HW_FX2FW_STAGE_DONE,
} marvin_hw_fx2fw_stage_t;

#define MARVIN_HW_FX2FW_GUID_FROM_NONE  0
#define MARVIN_HW_FX2FW_GUID_FROM_VENDOR 1  /* the vendor op 80 03 08 */
#define MARVIN_HW_FX2FW_GUID_FROM_INFO  2   /* reload: the running firmware's INFO block */

typedef struct {
    marvin_hw_fx2fw_stage_t stage;  /* the last stage entered */
    int vendor_before, ours_before;
    int ours_other;                /* ours_before: another build of ours (PROBE not this protocol;
                                      reload only), its versions: */
    uint8_t other_fw_major, other_fw_minor, other_proto_major, other_proto_minor;
    uint8_t vendor_version;
    int guid_ok;                   /* a non-zero GUID was found (an all-zero one is never stashed) */
    int guid_src;                  /* MARVIN_HW_FX2FW_GUID_FROM_* */
    uint8_t guid[8];
    int high_speed;
    uint16_t live_pid;
    uint8_t hs_attr, hs_power;     /* patched in, from the live HS configuration */
    int power_unexpected;          /* they differ from marvin_hw_fx2fw_expected_power */
    unsigned desc_bytes;
    int desc_ok;
    marvin_hw_fx2ram_report_t load;
    int vendor_gone;               /* the first RAM write may have happened: replug restores */
    int reenumerating;             /* Deluxe: our firmware re-enumerates, re-open the unit */
    int reset_state_ok;
    unsigned drained;
    int probe_ok;
    marvin_hw_fx2fw_probe_t probe;
    char msg[320];                 /* one line for the user on failure ("" on success) */
} marvin_hw_fx2fw_takeover_report_t;

/* The whole of section 8 on one unit. img is not modified (copied before patching). ram must be
 * attached to the same unit; its f8 probe callback is not used. */
marvin_hw_fx2fw_err_t marvin_hw_fx2fw_takeover(marvin_hw_fx2fw_t *c, marvin_hw_fx2ram_t *ram,
                                               const marvin_hw_fx2fw_host_io_t *hio,
                                               const marvin_hw_fx2ram_image_t *img,
                                               const marvin_hw_fx2fw_takeover_opts_t *o,
                                               marvin_hw_fx2fw_takeover_report_t *rep);

/* ------------------------------------------------------------------ device glue */

/* EP1 (and EP2) bulk transfers on an open, claimed device. */
void marvin_hw_fx2fw_attach(marvin_hw_fx2fw_t *c, marvin_hw_device_t *dev);
/* GET_DESCRIPTOR over control transfers, libusb's speed, the GUID with the vendor firmware
 * (marvin_hw_read_guid), reset_state = release interface, SET_CONFIGURATION, claim,
 * SET_INTERFACE (guess: whether every OS sends SET_CONFIGURATION for an unchanged value). */
void marvin_hw_fx2fw_host_io(marvin_hw_fx2fw_host_io_t *hio, marvin_hw_device_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_FX2FW_H */
