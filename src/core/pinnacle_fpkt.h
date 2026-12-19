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

/* Called per completed transfer: ep 0 = EP 0x82, 1 = EP 0x86; data is whole 512-byte packets as
 * received (len may have a remainder if the device sent a short packet). Return nonzero to stop.
 * Without cfg ring_bytes it runs on the USB thread (whichever thread handles libusb events) before the
 * transfer is resubmitted: then it must be bookkeeping only (a ring put), never file I/O, parsing or
 * logging (owner 2026-12-19: "the USB thread is only for USB"). With ring_bytes it runs on the loop's
 * worker thread, in arrival order, after the data went through a pin_usbring; the USB thread only
 * copies. Not called for a transfer that completed with no data: a zero-length packet (the dv image
 * ends a transfer with one once the stream is idle, docs/handoff/dv-image.md section 15) is counted
 * (stats zero_length) and the read resubmitted. The data of a read cancelled at the stop (partly filled)
 * is delivered too (stats cancelled_bytes; acap-image.md section 17.1: it used to be thrown away and
 * the other endpoint's packets past it were then counted lost). */
typedef int (*pinnacle_fpkt_data_cb)(void *user, unsigned ep, const uint8_t *data, size_t len);

typedef struct {
    unsigned transfers;        /* per endpoint (default 16) */
    unsigned transfer_bytes;   /* multiple of 512 (default 64 KB); a transfer completes when full,
                                * so small ones for slow streams (pinmon: 4-16 KB) */
    int ep2_only;              /* 1: no reads on EP 0x86 (single-endpoint mode, reg 05 b4) */
    /* Forced-stall test hook: every stall_every_ms, completed transfers are not resubmitted for
     * stall_ms (those still queued keep taking data; the stall bites once they are full). 0 = off. */
    unsigned stall_ms, stall_every_ms;
    /* Optional: called about every 100 ms (timeouts, status): on the loop's thread, or with
     * ring_bytes on the worker, when the ring is empty (all data that arrived was delivered, so a
     * pin_fpkt_poll there never gives up a packet that sits in the ring) or 1 s overdue. */
    void (*tick)(void *user);
    /* > 0: cb and tick run on a worker thread (normal priority) fed through a pin_usbring of this many
     * bytes; when it is full the transfer's data is thrown away and counted (ring_dropped_*), the USB
     * thread never waits. 0: cb on the USB thread. */
    size_t ring_bytes;
    int no_boost;              /* 1: leave the loop thread's priority alone (tests). Default: the loop
                                * thread runs boosted (pin_thread_boost: MMCSS / QoS / SCHED_FIFO,
                                * cpu_dma_latency 0 or a keep-busy core on Linux; docs/analog.md) */
} pinnacle_fpkt_loop_cfg_t;

typedef struct {
    uint64_t transfers[2], bytes[2];
    uint64_t zero_length[2];   /* transfers that completed with no data (a zero-length packet first) */
    uint64_t short_transfers[2];   /* completed with data but less than transfer_bytes (ended by a
                                    * zero-length or short packet: a 512-byte read never counts here) */
    uint64_t cancelled_bytes[2];   /* data of reads cancelled at the stop, delivered (in bytes[]) */
    uint64_t stalls;           /* forced stalls done */
    unsigned queued_at_start[2];   /* reads queued at the start (fewer than asked: a submit failed) */
    unsigned max_queue_empty_ms[2];  /* longest time an endpoint had no transfer queued (as the
                                      * completions see it: blind while the event thread is held) */
    /* A held USB thread (acap-image.md section 17): per endpoint the longest interval between two
     * completions of full transfers in a row (only while streaming: a stream that went idle ends a
     * transfer short or not at all), the longest time one completion took inside the handler (the
     * ring copy, or cb without a ring), and the longest interval between two returns of
     * libusb_handle_events on the loop thread. *_at: wall clock (ms since 1970) at its end. */
    unsigned max_gap_ms[2];
    int64_t max_gap_at[2];
    unsigned max_cb_us[2];
    int64_t max_cb_at[2];
    unsigned max_events_gap_ms;
    int64_t max_events_gap_at;
    /* The same, since the last pinnacle_fpkt_loop_window() (for a per-second status line). */
    unsigned win_gap_ms[2], win_cb_us[2], win_events_gap_ms;
    /* the worker's ring (ring_bytes > 0) */
    size_t ring_bytes, ring_max_used;
    uint64_t ring_dropped_transfers, ring_dropped_bytes;   /* thrown away: the ring was full */
    unsigned cancel_failed;    /* libusb_cancel_transfer errors at the exit */
    unsigned stuck_transfers;  /* cancelled transfers that never completed (left behind: the loop
                                * returns anyway, after 2 x PINNACLE_FPKT_CANCEL_MS) */
    int no_device;             /* a transfer ended with LIBUSB_TRANSFER_NO_DEVICE: the unit is gone */
    int raw_io;                /* WinUSB RAW_IO was on for the IN pipes (Windows) */
    char boost[64];            /* the loop thread's priority as pin_thread_boost_desc says */
} pinnacle_fpkt_loop_stats_t;

/* Reads and clears the win_* fields (for a per-second status line; the loop updates them as it runs,
 * so a value that lands during the call may count in the next window). Any argument may be NULL. */
void pinnacle_fpkt_loop_window(pinnacle_fpkt_loop_stats_t *s, unsigned gap_ms[2], unsigned cb_us[2],
                               unsigned *events_gap_ms);

/* "hh:mm:ss.mmm" local time of a *_at value ("-" for 0). */
const char *pinnacle_fpkt_wallclock(int64_t at_ms, char *buf, size_t cap);

/* One line for logs and summaries: the held-USB-thread values with their wall-clock times, the
 * thread's priority and, with a ring, its use and drops. Returns buf. */
const char *pinnacle_fpkt_loop_summary(const pinnacle_fpkt_loop_stats_t *s, char *buf, size_t cap);

/* A transfer status for a message ("completed", "timed out", "stall", "no device", ...). */
const char *pinnacle_fpkt_status_name(int libusb_transfer_status);

/* What a thread that runs libusb_handle_events* does with its return (vendor era: pinnacle_analog.c /
 * pinnacle_stream.c; the read loop here, the playout's OUT event threads): 0 go on (done,
 * LIBUSB_ERROR_INTERRUPTED: a signal, LIBUSB_ERROR_TIMEOUT), 1 stop: the stream has failed, nothing will
 * complete any more (*gone, may be NULL: 1 for LIBUSB_ERROR_NO_DEVICE, the unit unplugged). */
int pinnacle_usb_events_failed(int rc, int *gone);

#define PINNACLE_FPKT_CANCEL_MS 1000u

/* Runs until cb or *stop asks to stop or a transfer fails. stats may be NULL. It returns within about
 * 2 x PINNACLE_FPKT_CANCEL_MS of the stop even if a cancelled transfer never completes (counted in
 * stats->stuck_transfers; such transfers are left to libusb, not freed).
 * Buffering: the reads queued (transfers x transfer_bytes per endpoint) are what absorbs the time
 * the host does not read; past it the FX2 (4 KB), the image's FIFO and, for DV, the FW3226's 4 KB IR
 * FIFO hold ~3.3 ms more at 3.6 MB/s before the FW3226 overflows (docs/handoff/phase2-dv-capture.md
 * section 14). The default (16 x 64 KB per endpoint) covers ~0.5 s of DV.
 * With cfg ring_bytes, every transfer that arrived has been passed to cb (or counted as dropped) when
 * it returns: the worker drains the ring and is joined first. The loop's thread is boosted for its
 * duration (unless cfg no_boost) and restored before the return. */
pinnacle_status_t pinnacle_fpkt_read_loop(pinnacle_fpkt_t *f, const pinnacle_fpkt_loop_cfg_t *cfg,
                                          pinnacle_fpkt_data_cb cb, void *user, volatile int *stop,
                                          pinnacle_fpkt_loop_stats_t *stats);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_FPKT_H */
