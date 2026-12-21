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
 * pin_devbuf - how full the unit's own buffers got, over the last 5 minutes (counted in frames).
 *
 * docs/reference/device-buffers.md. The sources (polled about once a second) give no fill level,
 * only events and one high-water mark, so each poll turns into a bound on the peak fill in that
 * interval, lo <= peak <= hi (percent), per buffer; the window's peak is max lo .. max hi. "full"
 * counts the times a buffer overflowed (data dropped). An HDL / firmware change that reports real
 * levels feeds the same pin_devbuf_add with lo == hi.
 */
#ifndef PIN_DEVBUF_H
#define PIN_DEVBUF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    PIN_DEVBUF_FX2 = 0,     /* FX2 EP2 + EP6 quad buffers (not readable yet) */
    PIN_DEVBUF_REC,         /* FPGA record FIFO (acap / araw rec_fifo, 4 KB) */
    PIN_DEVBUF_CDC,         /* FPGA LLC-to-IFCLK FIFO (acap / araw, 256 words) */
    PIN_DEVBUF_IR,          /* FW3226 IR FIFO (dv, 4 KB) */
    PIN_DEVBUF_COUNT
};

/* One interval's knowledge of one buffer: lo <= peak fill <= hi, percent; lo = -1: not observed. */
typedef struct {
    int lo, hi;
    uint32_t full;          /* overflows in the interval */
} pin_devbuf_obs_t;

#define PIN_DEVBUF_SLOTS 512u    /* intervals kept: 8.5 minutes of 1 s polls (> the window) */

typedef struct {
    uint64_t pos;           /* the frame position the interval ended at */
    pin_devbuf_obs_t b[PIN_DEVBUF_COUNT];
} pin_devbuf_slot_t;

typedef struct {
    uint64_t window;        /* frames (0: everything kept) */
    pin_devbuf_slot_t slot[PIN_DEVBUF_SLOTS];
    unsigned head, n;       /* ring: the oldest at head */
    uint64_t first_pos;     /* the position of the first interval since the reset */
    int since_start[PIN_DEVBUF_COUNT];  /* highest known fill since the reset, -1 none */
    /* the feeders' previous totals */
    int have_prev;
    int prev_cdc;
    uint64_t prev_vdrop, prev_dropped, prev_ir;
} pin_devbuf_t;

/* Empty, with a window of window_frames (pin_devbuf_window_frames). */
void pin_devbuf_reset(pin_devbuf_t *b, uint64_t window_frames);
/* 5 minutes of frames: 7,500 at 25 fps, 8,991 at 29.97. */
uint64_t pin_devbuf_window_frames(int is_60hz);

/* One interval ending at frame position pos (non-decreasing; an interval at the same position as the
 * last one is merged into it). */
void pin_devbuf_add(pin_devbuf_t *b, uint64_t pos, const pin_devbuf_obs_t obs[PIN_DEVBUF_COUNT]);

/* The window ending at the last interval: per buffer max lo .. max hi (lo -1: nothing observed) and
 * the overflows summed; *span (may be NULL) the frames the window covers so far (< window early on). */
void pin_devbuf_window(const pin_devbuf_t *b, pin_devbuf_obs_t out[PIN_DEVBUF_COUNT], uint64_t *span);

/* acap / araw: the VDROP admission threshold in percent of the 4 KB record FIFO (4096 - record - RESERVE
 * 128): record = 7 + payload bytes + 28 (7 audio samples), payload = line_len (acap) or the uncoded raw
 * bytes (araw; coded records are smaller, so this is the lowest threshold: a safe lower bound). */
int pin_devbuf_vdrop_pct(unsigned payload_bytes);

/* An analog poll: register 34 now (-1: not read; words, 248 = full), the stream's VDROP lines and
 * dropped records (totals since the stream started; a total going back = a new stream: the feeder
 * restarts, the window does not), vdrop_pct from pin_devbuf_vdrop_pct. */
void pin_devbuf_feed_analog(pin_devbuf_t *b, uint64_t pos, int cdc, uint64_t vdrop, uint64_t dropped, int vdrop_pct);

/* A dv poll: the FW3226 IR FIFO overflows so far (the IR watchdog's 9b events). */
void pin_devbuf_feed_dv(pin_devbuf_t *b, uint64_t pos, uint64_t ir_overflows);

/* One buffer's text: "peak 12 %", "peak at least 60 %, full 3 times", "peak below 100 %", "not
 * known". Returns the length (snprintf). */
int pin_devbuf_peak_text(const pin_devbuf_obs_t *o, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DEVBUF_H */
