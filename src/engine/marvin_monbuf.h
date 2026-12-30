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
 * The audio monitor's buffer (marvin_monitor_read()): 48 kHz s16 stereo from the source's clock, in
 * blocks of a video frame or so that come with USB / decode jitter, to the sound card's clock.
 *
 * It keeps a reserve of MARVIN_MONBUF_TARGET frames on average, on top of `hold` (the preview's jitter
 * delay, which the sound follows). Playing starts, and starts again after the buffer ran dry, only
 * once the reserve is there. The reserve is kept by playing up to 0.5 % faster or slower, so clock
 * drift and a changing hold are never heard as a gap. What cannot be avoided is faded: the end when
 * the source stops (a gap), the start, and the cut when far too much is buffered (a jump).
 *
 * Not thread-safe: the caller locks. No clocks, no allocation after init (tests/engine/
 * test_marvin_monbuf.c). Only the live monitor: files get the source's samples.
 */

#ifndef MARVIN_MONBUF_H
#define MARVIN_MONBUF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_MONBUF_RATE 48000
#define MARVIN_MONBUF_CAP (MARVIN_MONBUF_RATE * 2)      /* capacity, frames */
#define MARVIN_MONBUF_TARGET (MARVIN_MONBUF_RATE * 80 / 1000) /* the reserve, on average */
#define MARVIN_MONBUF_MAX (MARVIN_MONBUF_RATE * 200 / 1000)  /* more than this: cut back to the target */
/* How much later than its picture the sound comes because of the reserve (seconds): the reserve just
 * before a block arrives, half a video frame below the average. The preview is delayed by it. */
#define MARVIN_MONBUF_LAG 0.060

typedef struct {
    int16_t *buf;       /* MARVIN_MONBUF_CAP frames */
    uint64_t wr;        /* frames written so far: the next write position */
    uint64_t rd;        /* read position, whole frames ... */
    double frac;        /* ... and the fraction, 0..1 */
    int playing;        /* 0: silent until the reserve is there */
    unsigned fade_in;   /* frames of the fade-in still to play */
    double level;       /* smoothed reserve, frames */
    uint64_t gaps;      /* times it ran dry */
    uint64_t jumps;     /* times sound was cut out */
} marvin_monbuf_t;

/* 0 on success, -1 without memory. */
int marvin_monbuf_init(marvin_monbuf_t *m);
void marvin_monbuf_free(marvin_monbuf_t *m);
/* Forgets what is buffered (the counters stay). */
void marvin_monbuf_reset(marvin_monbuf_t *m);

/* Appends interleaved stereo frames; pcm NULL = silence, for sound that was lost. */
void marvin_monbuf_write(marvin_monbuf_t *m, const int16_t *pcm, size_t frames);

/* Fills all of out (n frames) and returns n, or returns 0 with out untouched while silent. hold:
 * frames the sound is to be later by, besides the reserve. */
int marvin_monbuf_read(marvin_monbuf_t *m, int16_t *out, int n, unsigned hold);

/* Frames buffered beyond hold. */
int marvin_monbuf_available(const marvin_monbuf_t *m, unsigned hold);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_MONBUF_H */
