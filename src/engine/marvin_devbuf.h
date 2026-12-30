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

/*
 * marvin_devbuf - how full the unit's own buffers got, over the last 5 minutes (counted in frames).
 *
 * docs/reference/device-buffers.md. Polled about once a second. Each poll becomes, per buffer:
 *   - a bound on the peak fill in that interval, lo <= peak <= hi (percent), from overflow events and
 *     the acap / araw CDC high-water register 34;
 *   - a peak estimate `est` (percent, -1 none) and samples for the average (sum / n, percent x
 *     samples), from the fill quartile every packet header carries (dv, acap / araw:
 *     each quartile counts as its middle, 12 / 37 / 62 / 87 %, a dropped record as 100 %) and, on dv,
 *     the longest PCI Retry run (register 9c) as the FW3226 IR FIFO's fill;
 *   - "full": overflows (data dropped there).
 * MARVIN_DEVBUF_TOTAL is the one "device buffer" figure: analog the record FIFO; dv the FPGA's stream
 * FIFO and the FW3226 IR FIFO together (5 + 4 KB), added up here on the host (device-buffers.md says why).
 */
#ifndef MARVIN_DEVBUF_H
#define MARVIN_DEVBUF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MARVIN_DEVBUF_FX2 = 0,  /* FX2 EP2 + EP6 quad buffers (not readable) */
    MARVIN_DEVBUF_REC,      /* FPGA record / stream FIFO (acap 5.5 KB, araw 4 KB: register 33; dv 5 KB) */
    MARVIN_DEVBUF_CDC,      /* FPGA LLC-to-IFCLK FIFO (acap / araw, 256 words) */
    MARVIN_DEVBUF_IR,       /* FW3226 IR FIFO (dv, 4 KB) */
    MARVIN_DEVBUF_TOTAL,    /* the device buffer: analog REC; dv REC + IR */
    MARVIN_DEVBUF_COUNT
};

#define MARVIN_DEVBUF_FIFO_BYTES  4096u     /* araw's record FIFO, the FW3226's IR FIFO */
#define MARVIN_DEVBUF_DV_BYTES    5120u     /* dv's IR record FIFO (rec_fifo5k) */
/* the FW3226 IR FIFO's fill per 9c tick: 1024 IFCLK at 30 MHz (34.1 us) of DV / HDV at ~3.6 MB/s */
#define MARVIN_DEVBUF_IR_BYTES_TICK  123u

/* One interval's knowledge of one buffer; lo = -1 and est = -1 and n = 0: not observed. */
typedef struct {
    int lo, hi;             /* lo <= peak fill <= hi, percent (lo -1: no bound) */
    int est;                /* the peak estimate, percent, -1 none */
    uint32_t full;          /* overflows in the interval */
    uint64_t sum, n;        /* average samples: sum of percent, count */
} marvin_devbuf_obs_t;

#define MARVIN_DEVBUF_SLOTS 512u  /* intervals kept: 8.5 minutes of 1 s polls (> the window) */

typedef struct {
    uint64_t pos;           /* the frame position the interval ended at */
    marvin_devbuf_obs_t b[MARVIN_DEVBUF_COUNT];
} marvin_devbuf_slot_t;

typedef struct {
    uint64_t window;        /* frames (0: everything kept) */
    marvin_devbuf_slot_t slot[MARVIN_DEVBUF_SLOTS];
    unsigned head, n;       /* ring: the oldest at head */
    uint64_t first_pos;     /* the position of the first interval since the reset */
    int since_start[MARVIN_DEVBUF_COUNT];  /* highest exact fill (lo) since the reset, -1 none */
    /* the feeders' previous totals */
    int have_prev;
    int prev_cdc;
    uint64_t prev_vdrop, prev_dropped, prev_ir, prev_q[4];
} marvin_devbuf_t;

/* Empty, with a window of window_frames (marvin_devbuf_window_frames). */
void marvin_devbuf_reset(marvin_devbuf_t *b, uint64_t window_frames);
/* 5 minutes of frames: 7,500 at 25 fps, 8,991 at 29.97. */
uint64_t marvin_devbuf_window_frames(int is_60hz);
/* An observation that says nothing (to fill in). */
void marvin_devbuf_obs_none(marvin_devbuf_obs_t *o);

/* One interval ending at frame position pos (non-decreasing; an interval at the same position as the
 * last one is merged into it). */
void marvin_devbuf_add(marvin_devbuf_t *b, uint64_t pos, const marvin_devbuf_obs_t obs[MARVIN_DEVBUF_COUNT]);

/* The window ending at the last interval, per buffer: max lo .. max hi, max est, the samples and the
 * overflows summed; *span (may be NULL) the frames the window covers so far (< window early on). */
void marvin_devbuf_window(const marvin_devbuf_t *b, marvin_devbuf_obs_t out[MARVIN_DEVBUF_COUNT], uint64_t *span);
/* The window's average of o, percent rounded, -1 without samples. */
int marvin_devbuf_avg(const marvin_devbuf_obs_t *o);

/* acap / araw register 33: the record FIFO's size in bytes (b7 = 1, b6:0 x 512). 0 (a replay has no registers):
 * MARVIN_DEVBUF_FIFO_BYTES. */
unsigned marvin_devbuf_fifo_bytes(uint8_t r33);
/* acap / araw: how full the record FIFO is when a line's video is cut (VDROP), percent: the image writes
 * video as long as the record and 64 more bytes fit (docs/reference/fpga-acap.md). */
int marvin_devbuf_vdrop_pct(unsigned fifo_bytes);

/* The middle of fill quartile q (0-3), percent: 12, 37, 62, 87. */
int marvin_devbuf_quartile_pct(unsigned q);

/* An analog poll: register 34 now (-1: not read; words, 248 = full), the stream's VDROP lines, dropped
 * records and packets per fill quartile (fillq NULL: the image has no quartiles) (totals since the
 * stream started; a total going back = a new stream: the feeder restarts, the window does not),
 * vdrop_pct from marvin_devbuf_vdrop_pct. */
void marvin_devbuf_feed_analog(marvin_devbuf_t *b, uint64_t pos, int cdc, uint64_t vdrop, uint64_t dropped, int vdrop_pct,
                               const uint64_t *fillq);

/* A dv poll: the FW3226 IR FIFO overflows so far (9b events), the stream-1 packets per fill quartile
 * (NULL: none), the longest Retry run since the last poll in 9c ticks (-1: not read). */
void marvin_devbuf_feed_dv(marvin_devbuf_t *b, uint64_t pos, uint64_t ir_overflows, const uint64_t *fillq, int bp_ticks);

/* One buffer's bound text: "peak 12 %", "peak at least 60 %, full 3 times", "never full", "not known". */
int marvin_devbuf_peak_text(const marvin_devbuf_obs_t *o, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DEVBUF_H */
