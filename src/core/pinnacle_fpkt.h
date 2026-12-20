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

/* Our own FPGA images, USB side: the IN read loop that keeps transfers queued on both EP 0x82 and
 * EP 0x86 (alt 3, docs/handoff/stream-format.md). The packets go to the caller, which parses them with
 * src/engine/pin_fpkt.h. The image is loaded and its registers at I2C 0xf0 reached through our FX2
 * firmware (pinnacle_bringup.h); the developer tool's load over the vendor firmware is in
 * src/devtools/pinnacle_fpkt_vendor.h. */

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
                                * cpu_dma_latency 0 or a keep-busy core on Linux; docs/reference/analog.md) */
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
    unsigned ring_max_put_us, ring_max_put_wait_us;   /* pin_usbring_stats_t's */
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
