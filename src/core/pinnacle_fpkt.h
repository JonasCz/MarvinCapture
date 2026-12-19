/* Pinnacle Studio 500-USB open driver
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

/* Our own FPGA images (pinmon, dv, acap, aplay), USB side: bring-up (power-up when cold, the
 * image load, refused without a matching .lint file unless forced), the common registers at
 * I2C 0xf0 (docs/handoff/stream-format.md section 4) and the IN read loop that keeps transfers
 * queued on both EP 0x82 and EP 0x86 (alt 3). The packets go to the caller, which parses them
 * with src/engine/pin_fpkt.h. Works on every model that runs the vendor FX2 firmware (500/700). */

#ifndef PINNACLE_FPKT_H
#define PINNACLE_FPKT_H

#include "pinnacle_device.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_FPKT_I2C 0xf0
#define PINNACLE_FPKT_MAX_IO 60   /* bytes per register read / write (one EP1 packet) */

typedef struct {
    pinnacle_device_t *dev;
    uint8_t magic, design, version, revision;   /* registers 00-03 as read at open/attach */
} pinnacle_fpkt_t;

/* Load result details for the caller's messages. */
enum {
    PINNACLE_FPKT_OPEN_OK = 0,
    PINNACLE_FPKT_OPEN_LINT = 1,     /* refused: no matching .lint (see pin_fpkt_lint_check) */
    PINNACLE_FPKT_OPEN_FAILED = 2,   /* load or bring-up failed (st says why) */
    PINNACLE_FPKT_OPEN_NOT_OWN = 3,  /* loaded, but register 00 is not 0x4D */
    PINNACLE_FPKT_OPEN_DESIGN = 4,   /* loaded, but not the expected design id */
    PINNACLE_FPKT_OPEN_ALLOW = 5,    /* refused: expect_design is the pin monitor (0xD) and the
                                      * .lint allows pads beyond its own (pin_fpkt_lint_pinmon_ok) */
    PINNACLE_FPKT_OPEN_IMAGE = 6,    /* refused: not a bitstream this build ships (pin_images.h) */
};

/* pinnacle_fpkt_open flags */
#define PINNACLE_FPKT_FORCE     0x1u   /* load without a matching .lint (listed images only) */
#define PINNACLE_FPKT_DEV_IMAGE 0x2u   /* developer tool: an image not in the manifest, only with a
                                        * passing .lint (FORCE does not apply to it) */

/* The rule: register 04 b0 (streams on, FD driven) only while the interface is in alt 3. So
 * before any alt setting change: if a design is running (op 06) and register 00 at 0xf0 reads
 * 0x4D, register 04 = 0. A design that is not ours is left alone. *was_own (may be NULL) = 1 when
 * an own image was found. Changes no alt setting. */
pinnacle_status_t pinnacle_fpkt_quiesce(pinnacle_device_t *dev, int *was_own);

/* Power-up if cold (as pinnacle_rawcap), loads image (alt 0, pinnacle_fpga_load), alt 3, reads
 * registers 00-03 and checks the magic and, with expect_design != 0, the design id. The image must
 * first be listed in the manifest for expect_design (pin_image_verify_file; 0 = any of ours, the
 * listed design is then expected) unless flags has PINNACLE_FPKT_DEV_IMAGE; an unlisted image then
 * needs a passing .lint. Unless flags has PINNACLE_FPKT_FORCE, the image must pass
 * pin_fpkt_lint_check() (*lint_result gets its result; may be NULL).
 * With expect_design 0xD the .lint's pad lists must pass pin_fpkt_lint_pinmon_ok() (always when the
 * .lint has lists; force only skips it for a .lint without them). pinnacle_fpkt_quiesce() runs
 * before the load. *why (may be NULL) gets a PINNACLE_FPKT_OPEN_* value. The image's streams stay off. */
pinnacle_status_t pinnacle_fpkt_open(pinnacle_fpkt_t *f, pinnacle_device_t *dev, const char *image,
                                     unsigned expect_design, unsigned flags, int *lint_result, int *why);

/* For an image that is already running (loaded by an earlier run): alt 3, registers 00-03,
 * PINNACLE_ERR_NOT_READY if the magic is not 0x4D (no own image) or the design is not
 * expect_design (when != 0). */
pinnacle_status_t pinnacle_fpkt_attach(pinnacle_fpkt_t *f, pinnacle_device_t *dev, unsigned expect_design);

/* n (1..60) registers from reg on, one I2C transaction (the pointer auto-increments). */
pinnacle_status_t pinnacle_fpkt_read(pinnacle_fpkt_t *f, uint8_t reg, uint8_t *buf, unsigned n);
pinnacle_status_t pinnacle_fpkt_write(pinnacle_fpkt_t *f, uint8_t reg, const uint8_t *buf, unsigned n);
pinnacle_status_t pinnacle_fpkt_read_u32(pinnacle_fpkt_t *f, uint8_t reg, uint32_t *v);
pinnacle_status_t pinnacle_fpkt_write_reg(pinnacle_fpkt_t *f, uint8_t reg, uint8_t v);

/* Streams off (register 04 = ctrl_off), FX2 FIFO reset (config op 08), then register 04 =
 * ctrl. Queue the reads first (pinnacle_fpkt_read_loop on another thread) so the first packets
 * have somewhere to go. */
pinnacle_status_t pinnacle_fpkt_start(pinnacle_fpkt_t *f, uint8_t ctrl);
pinnacle_status_t pinnacle_fpkt_stop(pinnacle_fpkt_t *f);

/* Called from the read loop's thread per completed transfer: ep 0 = EP 0x82, 1 = EP 0x86; data is
 * whole 512-byte packets as received (len may have a remainder if the device sent a short packet).
 * Return nonzero to stop. The transfer is resubmitted after it returns. Not called for a transfer that
 * completed with no data: a zero-length packet (the dv image ends a transfer with one once the stream
 * is idle, docs/handoff/dv-image.md section 15) is counted (stats zero_length) and the read resubmitted. */
typedef int (*pinnacle_fpkt_data_cb)(void *user, unsigned ep, const uint8_t *data, size_t len);

typedef struct {
    unsigned transfers;        /* per endpoint (default 16) */
    unsigned transfer_bytes;   /* multiple of 512 (default 64 KB); a transfer completes when full,
                                * so small ones for slow streams (pinmon: 4-16 KB) */
    int ep2_only;              /* 1: no reads on EP 0x86 (single-endpoint mode, reg 05 b4) */
    /* Forced-stall test hook: every stall_every_ms, completed transfers are not resubmitted for
     * stall_ms (those still queued keep taking data; the stall bites once they are full). 0 = off. */
    unsigned stall_ms, stall_every_ms;
    /* Optional: called about every 100 ms from the loop's thread (timeouts, status). */
    void (*tick)(void *user);
} pinnacle_fpkt_loop_cfg_t;

typedef struct {
    uint64_t transfers[2], bytes[2];
    uint64_t zero_length[2];   /* transfers that completed with no data (a zero-length packet first) */
    uint64_t short_transfers[2];   /* completed with data but less than transfer_bytes (ended by a
                                    * zero-length or short packet: a 512-byte read never counts here) */
    uint64_t stalls;           /* forced stalls done */
    unsigned max_queue_empty_ms[2];  /* longest time an endpoint had no transfer queued */
    unsigned cancel_failed;    /* libusb_cancel_transfer errors at the exit */
    unsigned stuck_transfers;  /* cancelled transfers that never completed (left behind: the loop
                                * returns anyway, after 2 x PINNACLE_FPKT_CANCEL_MS) */
} pinnacle_fpkt_loop_stats_t;

#define PINNACLE_FPKT_CANCEL_MS 1000u

/* Runs until cb or *stop asks to stop or a transfer fails. stats may be NULL. It returns within about
 * 2 x PINNACLE_FPKT_CANCEL_MS of the stop even if a cancelled transfer never completes (counted in
 * stats->stuck_transfers; such transfers are left to libusb, not freed).
 * Buffering: the reads queued (transfers x transfer_bytes per endpoint) are what absorbs the time
 * the host does not read; past it the FX2 (4 KB), the image's FIFO and, for DV, the FW3226's 4 KB IR
 * FIFO hold ~3.3 ms more at 3.6 MB/s before the FW3226 overflows (docs/handoff/phase2-dv-capture.md
 * section 14). The default (16 x 64 KB per endpoint) covers ~0.5 s of DV. */
pinnacle_status_t pinnacle_fpkt_read_loop(pinnacle_fpkt_t *f, const pinnacle_fpkt_loop_cfg_t *cfg,
                                          pinnacle_fpkt_data_cb cb, void *user, volatile int *stop,
                                          pinnacle_fpkt_loop_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_FPKT_H */
