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
 * Host side of our own FX2 firmware (fx2fw/, docs/handoff/fx2-own-firmware.md):
 *
 *  1. the EP1 client for its protocol (section 5; constants from fx2fw/include/fx2fw_proto.h):
 *     tagged request/reply, replies with another op/tag read past (a stale vendor reply may
 *     sit in EP1 IN after the takeover), the PROBE that tells the vendor firmware (2-byte f8
 *     answer) from ours ("MCFW"), and one function per op. Every request is checked on the host
 *     first, mirroring the firmware's refuse-lists (defence in depth: a refused request is never
 *     sent): the opcode/I2C allow-list in pinnacle_cfg_guard.h, lengths, and the port/line
 *     policy of fx2fw/src/board.h for the board the probe reported (both boards' intersection
 *     while it is unknown);
 *  2. the takeover (section 8): vendor probe, GUID read with the vendor firmware (section 12
 *     item 5, owner: default on), PID / HS power patched from the device's own live descriptors,
 *     the image's descriptor block compared with what the device returns for GET_DESCRIPTOR
 *     (refused on any difference: byte identity is what makes the no-re-enumeration takeover
 *     work), the info block, hold / write / read back / release (pinnacle_fx2ram), then
 *     SET_CONFIGURATION + SET_INTERFACE and the probe of our firmware. Every failure after the
 *     first RAM write says "replug to restore the vendor firmware";
 *  3. the images embedded in the core (pinnacle_fx2fw_images.c, generated C arrays committed in
 *     src/core/fx2fw_images/, owner 2026-12-18; cmake/fx2fw_images.cmake).
 *
 * The pure part works on callback structs, so it is unit tested without a device
 * (tests/test_fx2fw_client.c). The device glue at the bottom binds them to libusb.
 */

#ifndef PINNACLE_FX2FW_H
#define PINNACLE_FX2FW_H

#include "pinnacle_device.h"
#include "pinnacle_fx2ram.h"
#include "pin_images.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* fx2fw/src/board.h ids, as the PROBE reports them */
#define PINNACLE_FX2FW_BOARD_MARVIN56 0   /* 500 / 510 / 700 / 710: takeover, no re-enumeration */
#define PINNACLE_FX2FW_BOARD_DELUXE   1   /* MovieBox Deluxe: our firmware re-enumerates */
#define PINNACLE_FX2FW_BOARD_UNKNOWN  (-1)

#define PINNACLE_FX2FW_MINIMAL 0
#define PINNACLE_FX2FW_FULL    1

typedef enum {
    PINNACLE_FX2FW_OK = 0,
    PINNACLE_FX2FW_ERR_ARG,       /* refused on the host: bad argument (nothing sent) */
    PINNACLE_FX2FW_ERR_REFUSED,   /* refused on the host by the safety policy (nothing sent) */
    PINNACLE_FX2FW_ERR_IO,        /* an EP1 / control transfer failed */
    PINNACLE_FX2FW_ERR_TIMEOUT,   /* no reply carrying our op and tag */
    PINNACLE_FX2FW_ERR_PROTO,     /* a reply of the wrong length / shape */
    PINNACLE_FX2FW_ERR_STATUS,    /* the firmware answered with a status other than OK (see status) */
    PINNACLE_FX2FW_ERR_VENDOR,    /* probe: the vendor firmware answered (2-byte f8 reply) */
    PINNACLE_FX2FW_ERR_DESC,      /* takeover: the image's descriptors differ from the device's */
    PINNACLE_FX2FW_ERR_MODEL,     /* takeover: wrong PID / board / image for this unit */
    PINNACLE_FX2FW_ERR_LOAD,      /* takeover: the RAM load failed (see the report: maybe still held) */
    PINNACLE_FX2FW_ERR_NO_IMAGE,  /* the wanted image is not embedded in this build */
    PINNACLE_FX2FW_ERR_IMAGE,     /* load_image: not a bitstream this build ships (pin_images.h; nothing sent) */
} pinnacle_fx2fw_err_t;

const char *pinnacle_fx2fw_strerror(pinnacle_fx2fw_err_t e);
/* "OK", "UNKNOWN_OP", ... "FPGA_FAIL", or "status xx" */
const char *pinnacle_fx2fw_status_name(uint8_t status);

/* ------------------------------------------------------------------ EP1 client */

/* out: one bulk OUT packet on EP 0x01, 0 on success. in: one bulk IN packet from EP 0x81 into
 * buf (cap 64), *got = its length; 0 = a packet, 1 = timeout, -1 = error. */
typedef struct {
    int (*out)(void *user, const uint8_t *buf, int len, unsigned timeout_ms);
    int (*in)(void *user, uint8_t *buf, int cap, int *got, unsigned timeout_ms);
    /* optional: bulk OUT on EP 0x02 (the FPGA loader's EP2 path); NULL = not available */
    int (*ep2_out)(void *user, const uint8_t *buf, int len, unsigned timeout_ms);
    void *user;
} pinnacle_fx2fw_io_t;

typedef struct {
    pinnacle_fx2fw_io_t io;
    unsigned timeout_ms;       /* per IN read (default 1000; firmware waits are <= ~50 ms) */
    unsigned max_stale;        /* replies with another op/tag read past per request (default 8) */
    uint8_t tag;               /* the last tag used (never 0) */
    int board;                 /* PINNACLE_FX2FW_BOARD_*, from the last good PROBE; UNKNOWN before */
    int variant;               /* -1 unknown, else PINNACLE_FX2FW_MINIMAL / FULL */
    uint8_t last_status;       /* status byte of the last reply (0xff = none) */
    unsigned stale_seen;       /* replies read past so far (diagnostics, tests) */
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
} pinnacle_fx2fw_t;

void pinnacle_fx2fw_init(pinnacle_fx2fw_t *c, const pinnacle_fx2fw_io_t *io);

/* One exchange: req = [op] [tag] [args], the tag (req[1]) is replaced by a fresh one. Checked
 * against pinnacle_fx2fw_request_forbidden() and the op's length rules first (ERR_REFUSED /
 * ERR_ARG, nothing sent). The reply's data (after op/tag/status) goes to data (cap bytes,
 * may be NULL), its length to *ndata, the status to *status (may be NULL). Returns OK when the
 * status is OK, ERR_STATUS (with *status) when the firmware refused, else a transport error. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_xfer(pinnacle_fx2fw_t *c, uint8_t *req, int len,
                                         uint8_t *data, int cap, int *ndata, uint8_t *status);

/* Reads and drops whatever is armed in EP1 IN (up to max packets, timeout_ms each). Returns the
 * number dropped. */
unsigned pinnacle_fx2fw_drain(pinnacle_fx2fw_t *c, unsigned timeout_ms, unsigned max);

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
} pinnacle_fx2fw_probe_t;

/* The shortest PROBE reply still taken as "ours" (header, magic, protocol and firmware
 * versions: 3 + 8 bytes), for the reload case only. */
#define PINNACLE_FX2FW_PROBE_MIN_LEN 11

/* f8 with a fresh tag. Our answer (op f8, our tag, status OK, "MCFW", 24 bytes) -> OK, fills p,
 * sets c->board / c->variant. A shorter answer of ours -> ERR_PROTO (p->ours_other when it is at
 * least PINNACLE_FX2FW_PROBE_MIN_LEN: another build of ours, versions filled). A 2-byte f8 answer is the vendor's: reading goes on for
 * vendor_wait_ms (our tagged reply may come after a stale vendor one); if none comes ->
 * ERR_VENDOR (p->vendor_version). Nothing -> ERR_TIMEOUT. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_probe(pinnacle_fx2fw_t *c, unsigned vendor_wait_ms,
                                          pinnacle_fx2fw_probe_t *p);

/* Every open of our firmware (hardware run 2, 2026-12-18): drain EP1 IN, PROBE, then PA3 high
 * (LINE fpga-blk: the FPGA's I2C block held, our images clear their outputs) before anything else.
 * The firmware raises PA3 on SET_CONFIGURATION and on a bus reset, but macOS answers an unchanged
 * SET_CONFIGURATION itself (fx2-own-firmware.md 15.2), so the host guarantees it; callers that
 * stream lower it afterwards (LINE fpga-blk low). Not raised by the minimal image (no ports) or
 * while the FPGA / analog power is off (nothing is driven into the unpowered FPGA; the firmware's
 * own reset rule latches it). Returns the probe's result. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_open(pinnacle_fx2fw_t *c, unsigned vendor_wait_ms, pinnacle_fx2fw_probe_t *p);
/* The PA3 part of it (also the takeover's last step): 1 raised, 0 not applicable, -1 failed. */
int pinnacle_fx2fw_raise_pa3(pinnacle_fx2fw_t *c);

pinnacle_fx2fw_err_t pinnacle_fx2fw_echo(pinnacle_fx2fw_t *c, const uint8_t *in, int n, uint8_t *out);
/* The 32-byte host info block (FX2FW_INFO_*). */
pinnacle_fx2fw_err_t pinnacle_fx2fw_info(pinnacle_fx2fw_t *c, uint8_t info[32]);

/* The 1394 GUID, firmware-aware. *kind caches what runs (0 = not probed yet, 1 = vendor, 2 = ours):
 * unknown -> one cheap probe (200 ms per read, 20 ms vendor wait; c->timeout_ms is restored).
 * Ours: the GUID from the INFO block (8 bytes at FX2FW_INFO_OFF_GUID), returns 1; an all-zero or
 * unmarked block -> ERR_PROTO. Vendor: returns 0 and sends nothing more; the caller reads it with
 * its own op (80 03 08), which our firmware refuses (UNKNOWN_OP, a ~8 s wait on the host). A probe
 * that gets no answer returns 0 without caching, so the caller's vendor path decides. */
int pinnacle_fx2fw_guid(pinnacle_fx2fw_t *c, int *kind, uint8_t guid[8]);

/* Port ids: 0 IOA, 1 IOD, 2 OEA, 3 OED, 4 IOE, 5 OEE, 6 IOC; ports[7] in that order. */
#define PINNACLE_FX2FW_NPORTS 7
pinnacle_fx2fw_err_t pinnacle_fx2fw_port_read(pinnacle_fx2fw_t *c, uint8_t ports[7]);
/* n triples (port, mask, value), 1..20; ports[7] after the writes (may be NULL). */
pinnacle_fx2fw_err_t pinnacle_fx2fw_port_write(pinnacle_fx2fw_t *c, const uint8_t *triples, int n,
                                               uint8_t ports[7]);
/* FX2FW_LINE_* and FX2FW_LEVEL_*; ports[7] after (may be NULL). */
pinnacle_fx2fw_err_t pinnacle_fx2fw_line(pinnacle_fx2fw_t *c, uint8_t line, uint8_t level, uint8_t ports[7]);
/* sel: FX2FW_IFCLK_48MHZ | FX2FW_IFCLK_INVERT; *ifconfig = the new IFCONFIG (may be NULL). */
pinnacle_fx2fw_err_t pinnacle_fx2fw_ifclk(pinnacle_fx2fw_t *c, uint8_t sel, uint8_t *ifconfig);
pinnacle_fx2fw_err_t pinnacle_fx2fw_fifo_reset(pinnacle_fx2fw_t *c);

/* I2C, 8-bit addresses 0x4A / 0x54 / 0xF0 only (else ERR_REFUSED, nothing sent); one read-only
 * exception on the Deluxe build: read of 0xA0 (its ID EEPROM) with nw = 1, nr <= 16
 * (pinnacle_fx2fw_ee_read_ok), needing c->board from a PROBE.
 * write: 0..61 data bytes (0 = address probe), *acked = data bytes ACKed (may be NULL).
 * read: nw (0..8) bytes written first, then nr (1..61) read. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_i2c_write(pinnacle_fx2fw_t *c, uint8_t addr8, const uint8_t *data, int n,
                                              int *acked);
pinnacle_fx2fw_err_t pinnacle_fx2fw_i2c_read(pinnacle_fx2fw_t *c, uint8_t addr8, const uint8_t *w, int nw,
                                             uint8_t *buf, int nr);
/* fast: 0 = 100 kHz, 1 = 400 kHz; *i2ctl the new I2CTL (may be NULL). */
pinnacle_fx2fw_err_t pinnacle_fx2fw_i2c_speed(pinnacle_fx2fw_t *c, int fast, uint8_t *i2ctl);

/* FPGA / analog power (protocol 1.3; fx2-own-firmware.md section 5a). PA1 is the power enable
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
} pinnacle_fx2fw_power_t;
pinnacle_fx2fw_err_t pinnacle_fx2fw_power(pinnacle_fx2fw_t *c, uint8_t action, pinnacle_fx2fw_power_t *st);
pinnacle_fx2fw_err_t pinnacle_fx2fw_power_up(pinnacle_fx2fw_t *c, pinnacle_fx2fw_power_t *st);
pinnacle_fx2fw_err_t pinnacle_fx2fw_power_down(pinnacle_fx2fw_t *c, pinnacle_fx2fw_power_t *st);
/* A full hardware reset of the FPGA and the analog section without a replug (owner idea
 * 2026-12-18): DOWN, off_ms with the rail off (0 = PINNACLE_FX2FW_POWER_OFF_MS), UP. The way out
 * of a stuck FPGA (FPGA_FAIL, nSTATUS low); the FPGA is unconfigured afterwards (load an image).
 * Also what a vendor-restore should call to cut the rail. */
#define PINNACLE_FX2FW_POWER_OFF_MS 500    /* (guess) long enough for the rails to discharge */
pinnacle_fx2fw_err_t pinnacle_fx2fw_power_cycle(pinnacle_fx2fw_t *c, unsigned off_ms, pinnacle_fx2fw_power_t *st);
/* 1 if the last PROBE reported the POWER op (FX2FW_FEAT_POWER). */
int pinnacle_fx2fw_has_power(const pinnacle_fx2fw_t *c);
/* 1 if the last PROBE reported ZEROLENIN in alt 3 (FX2FW_FEAT_ZEROLENIN): the dv image's zero-length
 * packets reach the host, so DV reads may be larger than 512 B. 0 otherwise (or c NULL / no PROBE). */
int pinnacle_fx2fw_has_zerolenin(const pinnacle_fx2fw_t *c);
/* "off", "on", "unknown", "n/a" */
const char *pinnacle_fx2fw_power_name(uint8_t state);

/* FPGA passive-serial loader. */
typedef struct {
    uint8_t state, nstatus, conf_done, overrun;
    uint32_t remaining, shifted;
} pinnacle_fx2fw_fpga_t;

pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_begin(pinnacle_fx2fw_t *c, uint32_t len, uint8_t flags,
                                               uint16_t pulse_us, uint8_t *nstatus, uint8_t *conf_done);
pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_data(pinnacle_fx2fw_t *c, const uint8_t *d, int n, uint32_t *remaining);
pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_end(pinnacle_fx2fw_t *c, uint16_t clocks, pinnacle_fx2fw_fpga_t *st);
pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_status(pinnacle_fx2fw_t *c, pinnacle_fx2fw_fpga_t *st);
pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_abort(pinnacle_fx2fw_t *c);

/* A whole bitstream: BEGIN, the data over EP1 (62 bytes per round trip) or, with use_ep2, over
 * EP 0x02 (alt 0 at high speed; status polled until remaining = 0), END with clocks extra DCLKs.
 * ifclk_sel: the IFCLK the image runs at (FX2FW_IFCLK_* bits, pinnacle_fx2fw_ifclk_for_design),
 * or -1 to leave it. It belongs to the image, not to the firmware (review 2026-12-18: the FW3226
 * PCLK is the IFCLK net, max 33 MHz, so PCI images run at 30 MHz; 48 MHz only for non-PCI images
 * with PRST# held), and it is switched while nCONFIG is low (fx2fw_begin_ifclk in the .c is the
 * one place that knows how the request carries it).
 * progress (may be NULL) gets bytes sent so far. On any failure after BEGIN: ABORT. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_fpga_load(pinnacle_fx2fw_t *c, const uint8_t *data, uint32_t len,
                                              int use_ep2, int ifclk_sel, uint16_t pulse_us, uint16_t clocks,
                                              void (*progress)(void *user, uint32_t done, uint32_t total),
                                              void *progress_user, pinnacle_fx2fw_fpga_t *st);

/* The IFCLK selector (FX2FW_IFCLK_*) for one of our images by its design id (pin_fpkt.h
 * PIN_FPKT_DESIGN_*; numbers here so the core needs no engine header): dv 1 and pciprobe e drive
 * the FW3226's PCI bus, whose PCLK is IFCLK (<= 33 MHz) -> 30 MHz; acap 2 / aplay 3 / araw 4 -> 48 MHz;
 * everything else (pinmon d, unknown) -> 30 MHz, the safe value. A table, so a new image only adds
 * a row. */
int pinnacle_fx2fw_ifclk_for_design(unsigned design);
/* 1 if PRST# is released after that image is loaded (dv: the FW3226 is its PCI target), 0 if it
 * stays held (acap / aplay at 48 MHz, pinmon, pciprobe whose sessions drive PRST# themselves). */
int pinnacle_fx2fw_release_prst_for_design(unsigned design);

/* The IFCLK selector for one image and whether PRST# is released after its load: from the image's
 * manifest entry (pin_images.h ifclk_mhz / release_prst: per IMAGE, hardware run 2: aplay30 is
 * design 3 at 30 MHz), or for an unlisted development image (listed NULL) from its design's row
 * above. Never a release at 48 MHz. */
int pinnacle_fx2fw_image_clock(const pin_image_entry_t *listed, unsigned design, int *release_prst);

/* The IFCLK selector (and PRST# release) for an UNLISTED development image (MarvinFpgaTool
 * --dev-image), which has no manifest entry: 30 MHz with PRST# held when its file name OR its
 * .lint's drive-table entry (pin_fpkt_lint_t.drive, the image it was built as) says 30 MHz: a name
 * part (split at '_', '-', '.'; the directory and case ignored) ending in "30" (not "130") or
 * "30mhz": acap30.rbf, acap_diag30.rbf, araw30_cvbs.rbf, drive=araw30. Else its design's row
 * (pinnacle_fx2fw_image_clock with listed NULL). 30 MHz is the safe value: either source saying
 * 30 wins, so a 30 MHz build never loads at 48 MHz by a name suffix (round-13 review: araw30_cvbs
 * would have). name / lint_drive may be NULL. */
int pinnacle_fx2fw_dev_image_clock(const char *name, const char *lint_drive, unsigned design, int *release_prst);

/* PRST# / IFCLK interlock (owner, 2026-12-18; enforced by the firmware, mirrored here): the
 * FW3226's PCLK is the IFCLK net (<= 33 MHz), so 48 MHz only while the FW3226 is held in reset
 * (PRST# = PD2 driven low), and PRST# is never released while IFCLK is 48 MHz. The client refuses
 * (ERR_REFUSED, nothing sent) an IFCLK 48 MHz request unless the last port read shows PD2 driven
 * low (it reads the ports first if it has no reading), and any LINE / PORT_WRITE that would
 * release PRST# (drive PD2 high or float it) unless IFCONFIG is known to be at 30 MHz (it probes
 * first if it does not know). 1 = PRST# known held. */
int pinnacle_fx2fw_prst_held(const pinnacle_fx2fw_t *c);

/* An image with the interlock order (IFCLK / PRST# per image: pinnacle_fx2fw_image_clock): power on first if the board has a power
 * enable and it is not on (from cold the vendor boot leaves PA1 = 1: the FPGA is unpowered;
 * pinnacle_fx2fw_power_up, its settle included), PRST# asserted, FPGA load with the image's
 * IFCLK (pinnacle_fx2fw_ifclk_for_design, switched while nCONFIG is low), then PRST# released
 * only for images that need it (dv, at 30 MHz); a 48 MHz image never releases it.
 * Identity first (nothing sent otherwise): the bytes must be listed in the image manifest for
 * design (pin_image_verify; design 0 = any of ours, the listed design is then used), else
 * ERR_IMAGE with the reason logged. dev_image (MarvinFpgaTool --dev-image only; the caller has
 * checked the image's .lint) loads an unlisted image as design. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_load_image(pinnacle_fx2fw_t *c, unsigned design, int dev_image,
                                               const uint8_t *data,
                                               uint32_t len, int use_ep2, uint16_t pulse_us, uint16_t clocks,
                                               void (*progress)(void *user, uint32_t done, uint32_t total),
                                               void *progress_user, pinnacle_fx2fw_fpga_t *st);
/* An unlisted development image (dev_image = 1; MarvinFpgaTool --dev-image, the caller has checked
 * its .lint) at the IFCLK of pinnacle_fx2fw_dev_image_clock(name, lint_drive, design); a listed
 * image is loaded by its manifest entry as in pinnacle_fx2fw_load_image. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_load_dev_image(pinnacle_fx2fw_t *c, unsigned design, const char *name,
                                                   const char *lint_drive, const uint8_t *data, uint32_t len,
                                                   int use_ep2, uint16_t pulse_us, uint16_t clocks,
                                                   void (*progress)(void *user, uint32_t done, uint32_t total),
                                                   void *progress_user, pinnacle_fx2fw_fpga_t *st);

/* The host mirror of the firmware's port policy (fx2fw/src/board.h; checked against it by the
 * tests). board UNKNOWN = both boards' intersection. */
uint8_t pinnacle_fx2fw_port_writable(int board, uint8_t port);
/* 0 and *port / *bit for a line present on the board with a writable latch; -1 otherwise. */
int pinnacle_fx2fw_line_map(int board, uint8_t line, uint8_t *port, uint8_t *bit);

/* ------------------------------------------------------------------ images */

typedef struct {
    const char *name;          /* "marvin56-minimal" */
    int board, variant;
    const uint8_t *data;       /* flat RAM image from 0x0000 (fx2fw.bin) */
    uint32_t len;
} pinnacle_fx2fw_blob_t;

/* The images built into the core (NULL when this build has none: see cmake/fx2fw_images.cmake). */
const pinnacle_fx2fw_blob_t *pinnacle_fx2fw_embedded(int board, int variant);
int pinnacle_fx2fw_embedded_count(void);

/* blob -> sparse image (every byte 0..len-1 used). ERR_ARG if it does not fit code_end or has no
 * LJMP at 0. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_image_from_blob(const pinnacle_fx2fw_blob_t *b, uint16_t code_end,
                                                    pinnacle_fx2ram_image_t *img);

/* Board of a model: the Deluxe (host-loaded vendor firmware) or the EEPROM-booted rest. */
int pinnacle_fx2fw_board_for_model(const pinnacle_model_t *m);

/* The descriptors in the image's block 0x0060-0x01AF, in order. index: the string index for
 * strings (0 = languages), for configurations 0 = the first (high speed), 1 = the second (full
 * speed). Returns the count, or -1 if the block is not a clean chain of descriptors ending at
 * 0x01B0 (device first). */
typedef struct {
    uint16_t addr, len;
    uint8_t type, index;
} pinnacle_fx2fw_desc_t;
int pinnacle_fx2fw_desc_walk(const pinnacle_fx2ram_image_t *img, pinnacle_fx2fw_desc_t *out, int max);

/* Patch points (FX2FW_PATCH_*) and the info block (FX2FW_INFO_*). guid may be NULL. */
void pinnacle_fx2fw_patch(pinnacle_fx2ram_image_t *img, uint16_t pid, uint8_t hs_attr, uint8_t hs_power);
void pinnacle_fx2fw_fill_info(pinnacle_fx2ram_image_t *img, uint8_t config, uint8_t alt,
                              const uint8_t guid[8], uint16_t pid);

/* The image's identity, stamped into the INFO block at the takeover so a later open can tell
 * whether the firmware that runs is exactly the build the host carries (no revision tracking:
 * app, firmware and bitstreams ship together). The INFO block is host-owned: the firmware never
 * reads bytes 18..31 and returns all 32 as loaded (fx2fw_proto.h), so this needs no firmware
 * change. The id is the first 8 bytes of SHA-256 over the image's used bytes (address order, each
 * as address hi, lo, value), the INFO block excluded; patch points are hashed as the unpatched
 * image has them, so the id is the same on every unit. */
#define PINNACLE_FX2FW_INFO_OFF_IMAGE_ID 24
#define PINNACLE_FX2FW_IMAGE_ID_LEN      8
void pinnacle_fx2fw_image_id(const pinnacle_fx2ram_image_t *img, uint8_t id[8]);
void pinnacle_fx2fw_info_set_image_id(pinnacle_fx2ram_image_t *img, const uint8_t id[8]);
/* 1 when the INFO block (as FX2FW_OP_INFO returns it) is ours and carries exactly id, else 0. */
int pinnacle_fx2fw_info_has_image_id(const uint8_t info[32], const uint8_t id[8]);

/* What the device returns for a standard GET_DESCRIPTOR: bytes or -1. */
typedef int (*pinnacle_fx2fw_getdesc_fn)(void *user, uint8_t type, uint8_t index, uint16_t langid,
                                         uint8_t *buf, int cap);

/* Compares every descriptor of the image's block with the device's: device, qualifier, the two
 * configurations (current speed as type 02, the other as 07: the type byte is the one the
 * firmware patches at run time, so only it is normalised), the strings. OK, ERR_DESC (first
 * difference in why), ERR_IO (a request failed). *compared = bytes compared (may be NULL). */
pinnacle_fx2fw_err_t pinnacle_fx2fw_desc_compare(const pinnacle_fx2ram_image_t *img,
                                                 pinnacle_fx2fw_getdesc_fn get, void *user, int high_speed,
                                                 unsigned *compared, char *why, size_t whylen);

/* The model's expected HS bmAttributes / bMaxPower (fx2-own-firmware.md section 8), for a
 * warning only (the patch takes the live values): 0 and the values if known, -1 if not. */
int pinnacle_fx2fw_expected_power(uint16_t pid, uint8_t *hs_attr, uint8_t *hs_power);

/* ------------------------------------------------------------------ takeover */

typedef struct {
    pinnacle_fx2fw_getdesc_fn get_descriptor;
    int (*high_speed)(void *user);                  /* 1 / 0 / -1 unknown (taken as 1) */
    int (*read_guid)(void *user, uint8_t guid[8]);  /* with the vendor firmware; NULL = none */
    int (*reset_state)(void *user, int config, int alt); /* SET_CONFIGURATION + SET_INTERFACE; 0 ok */
    void (*sleep_ms)(void *user, unsigned ms);      /* NULL = real sleep */
    void *user;
} pinnacle_fx2fw_host_io_t;

typedef struct {
    int board;                 /* the unit's board (pinnacle_fx2fw_board_for_model) */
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
    int stamp_image_id;        /* 1 (default): pinnacle_fx2fw_image_id of img into the INFO block */
    unsigned vendor_wait_ms;   /* default 150 */
    unsigned probe_tries;      /* after the load, default 5 */
    unsigned probe_gap_ms;     /* between them, default 100 */
} pinnacle_fx2fw_takeover_opts_t;

void pinnacle_fx2fw_takeover_defaults(pinnacle_fx2fw_takeover_opts_t *o);

typedef enum {
    PINNACLE_FX2FW_STAGE_NONE = 0,
    PINNACLE_FX2FW_STAGE_PROBE_BEFORE,
    PINNACLE_FX2FW_STAGE_GUID,
    PINNACLE_FX2FW_STAGE_DESCRIPTORS,
    PINNACLE_FX2FW_STAGE_LOAD,
    PINNACLE_FX2FW_STAGE_RESET_STATE,
    PINNACLE_FX2FW_STAGE_PROBE_AFTER,
    PINNACLE_FX2FW_STAGE_DONE,
} pinnacle_fx2fw_stage_t;

#define PINNACLE_FX2FW_GUID_FROM_NONE   0
#define PINNACLE_FX2FW_GUID_FROM_VENDOR 1   /* the vendor op 80 03 08 */
#define PINNACLE_FX2FW_GUID_FROM_INFO   2   /* reload: the running firmware's INFO block */

typedef struct {
    pinnacle_fx2fw_stage_t stage;  /* the last stage entered */
    int vendor_before, ours_before;
    int ours_other;                /* ours_before: another build of ours (PROBE not this protocol;
                                      reload only), its versions: */
    uint8_t other_fw_major, other_fw_minor, other_proto_major, other_proto_minor;
    uint8_t vendor_version;
    int guid_ok;                   /* a non-zero GUID was found (an all-zero one is never stashed) */
    int guid_src;                  /* PINNACLE_FX2FW_GUID_FROM_* */
    uint8_t guid[8];
    int high_speed;
    uint16_t live_pid;
    uint8_t hs_attr, hs_power;     /* patched in, from the live HS configuration */
    int power_unexpected;          /* they differ from pinnacle_fx2fw_expected_power */
    unsigned desc_bytes;
    int desc_ok;
    pinnacle_fx2ram_report_t load;
    int vendor_gone;               /* the first RAM write may have happened: replug restores */
    int reenumerating;             /* Deluxe: our firmware re-enumerates, re-open the unit */
    int reset_state_ok;
    unsigned drained;
    int probe_ok;
    pinnacle_fx2fw_probe_t probe;
    char msg[320];                 /* one line for the user on failure ("" on success) */
} pinnacle_fx2fw_takeover_report_t;

/* The whole of section 8 on one unit. img is not modified (copied before patching). ram must be
 * attached to the same unit; its f8 probe callback is not used. */
pinnacle_fx2fw_err_t pinnacle_fx2fw_takeover(pinnacle_fx2fw_t *c, pinnacle_fx2ram_t *ram,
                                             const pinnacle_fx2fw_host_io_t *hio,
                                             const pinnacle_fx2ram_image_t *img,
                                             const pinnacle_fx2fw_takeover_opts_t *o,
                                             pinnacle_fx2fw_takeover_report_t *rep);

/* ------------------------------------------------------------------ vendor restore */

/* Brings the vendor firmware back without a replug (MarvinFpgaTool fx2-restore-vendor;
 * fx2-own-firmware.md section 17). vendor: the unit's own EEPROM C2 image
 * (pinnacle_fx2ram_eeprom_name by PID, parsed with pinnacle_fx2ram_parse_c2); its PID must be
 * o->pid (else ERR_MODEL, nothing sent). Steps: drain + PROBE; if our firmware (this protocol)
 * runs: POWER_DOWN (rail off, FPGA cleared, as a cold box; refused while streaming / loading:
 * nothing written) and I2C speed as the EEPROM boot loader sets it (C2 config bit 0); then
 * pinnacle_fx2ram_load of the C2 records (hold, write, read back, release; a failed write or
 * read-back leaves the 8051 held: replug). Another build of ours (PROBE ours_other) is not spoken
 * to; the vendor firmware is simply restarted; nothing answering is refused unless o->force.
 * Returns after CPUCS = 0: the vendor's start-up then re-enumerates by itself, so the caller
 * follows it (pinnacle_fx2ram_wait_back_dev) and probes f8 on the new handle; ram's version
 * callback should be NULL (the old handle dies). c's cached state is cleared on success. */
typedef struct {
    uint16_t pid;              /* the unit's PID (must equal the image's) */
    int force;                 /* 1: write the image even if nothing answers the probe */
    unsigned vendor_wait_ms;   /* default 150 */
} pinnacle_fx2fw_restore_opts_t;

void pinnacle_fx2fw_restore_defaults(pinnacle_fx2fw_restore_opts_t *o);

typedef struct {
    int ours_before, ours_other, vendor_before;
    pinnacle_fx2fw_probe_t probe;  /* the probe before */
    int powered_down;              /* our POWER_DOWN ran (power state in power) */
    pinnacle_fx2fw_power_t power;
    int i2ctl_set;                 /* I2CTL set to the boot loader's value */
    pinnacle_fx2ram_report_t load; /* load.released: CPUCS = 0 written, the vendor firmware runs */
    char msg[320];                 /* one line on failure ("" on success) */
} pinnacle_fx2fw_restore_report_t;

pinnacle_fx2fw_err_t pinnacle_fx2fw_restore_vendor(pinnacle_fx2fw_t *c, pinnacle_fx2ram_t *ram,
                                                   const pinnacle_fx2ram_image_t *vendor,
                                                   const pinnacle_fx2fw_restore_opts_t *o,
                                                   pinnacle_fx2fw_restore_report_t *rep);

/* ------------------------------------------------------------------ device glue */

/* EP1 (and EP2) bulk transfers on an open, claimed device. */
void pinnacle_fx2fw_attach(pinnacle_fx2fw_t *c, pinnacle_device_t *dev);
/* GET_DESCRIPTOR over control transfers, libusb's speed, the GUID with the vendor firmware
 * (pinnacle_read_guid), reset_state = release interface, SET_CONFIGURATION, claim,
 * SET_INTERFACE (guess: whether every OS sends SET_CONFIGURATION for an unchanged value). */
void pinnacle_fx2fw_host_io(pinnacle_fx2fw_host_io_t *hio, pinnacle_device_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_FX2FW_H */
