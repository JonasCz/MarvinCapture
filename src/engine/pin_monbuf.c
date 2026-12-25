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

#include "pin_monbuf.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FADE 240u               /* 5 ms: fade in, fade out, crossfade */
#define SMOOTH 24000.0          /* level smoothing, 0.5 s: evens out the blocks of a video frame */
#define CORRECT (48000.0 * 5)   /* a level error is played off with a time constant of 5 s ... */
#define MAX_SPEED 0.005         /* ... at 0.5 % at most (9 cents); a hold grows no faster (pin_pace.h) */
#define START_SLACK 1920        /* the reserve may start this much over the target (one PAL block) */
#define FIRST 4u                /* the first position: the interpolation reads one frame before it */

int pin_monbuf_init(pin_monbuf_t *m)
{
    memset(m, 0, sizeof(*m));
    m->wr = m->rd = FIRST;
    m->buf = calloc((size_t)PIN_MONBUF_CAP * 2, sizeof(int16_t));
    return m->buf ? 0 : -1;
}

void pin_monbuf_free(pin_monbuf_t *m)
{
    free(m->buf);
    m->buf = NULL;
}

void pin_monbuf_reset(pin_monbuf_t *m)
{
    m->rd = m->wr;
    m->frac = 0;
    m->playing = 0;
}

void pin_monbuf_write(pin_monbuf_t *m, const int16_t *pcm, size_t frames)
{
    for (size_t i = 0; i < frames; i++, m->wr++) {
        int16_t *d = m->buf + (m->wr % PIN_MONBUF_CAP) * 2;
        d[0] = pcm ? pcm[i * 2] : 0;
        d[1] = pcm ? pcm[i * 2 + 1] : 0;
    }
}

/* The sound at position i + f (cubic Hermite over frames i-1 .. i+2). */
static void sample_at(const pin_monbuf_t *m, uint64_t i, double f, double out[2])
{
    const int16_t *a = m->buf + ((i - 1) % PIN_MONBUF_CAP) * 2;
    const int16_t *b = m->buf + (i % PIN_MONBUF_CAP) * 2;
    const int16_t *c = m->buf + ((i + 1) % PIN_MONBUF_CAP) * 2;
    const int16_t *d = m->buf + ((i + 2) % PIN_MONBUF_CAP) * 2;
    for (int ch = 0; ch < 2; ch++) {
        double c1 = 0.5 * (c[ch] - a[ch]);
        double c2 = a[ch] - 2.5 * b[ch] + 2.0 * c[ch] - 0.5 * d[ch];
        double c3 = 0.5 * (d[ch] - a[ch]) + 1.5 * (b[ch] - c[ch]);
        out[ch] = ((c3 * f + c2) * f + c1) * f + b[ch];
    }
}

static int16_t to_s16(double v)
{
    return (int16_t)lrint(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
}

static double reserve(const pin_monbuf_t *m, unsigned hold)
{
    return (double)(m->wr - m->rd) - m->frac - (double)hold;
}

int pin_monbuf_read(pin_monbuf_t *m, int16_t *out, int n, unsigned hold)
{
    if (n <= 0)
        return 0;
    if (hold > PIN_MONBUF_CAP / 2)
        hold = PIN_MONBUF_CAP / 2;

    if (m->playing && m->wr - m->rd > PIN_MONBUF_CAP - 8) {
        /* nothing was read for so long that the position is overwritten: start over */
        m->playing = 0;
        m->jumps++;
    }
    double level = reserve(m, hold);
    unsigned xf = 0;            /* crossfade from the old position, frames */
    uint64_t old_rd = m->rd;
    double old_frac = m->frac;
    if (!m->playing) {
        if (level < PIN_MONBUF_TARGET)
            return 0;
        if (level > PIN_MONBUF_TARGET + START_SLACK) {
            m->rd = m->wr - hold - PIN_MONBUF_TARGET;
            m->frac = 0;
            level = PIN_MONBUF_TARGET;
        }
        m->playing = 1;
        m->fade_in = FADE;
        m->level = level;
    } else if (level > PIN_MONBUF_MAX) {
        m->rd = m->wr - hold - PIN_MONBUF_TARGET;
        m->frac = 0;
        m->level = PIN_MONBUF_TARGET;
        m->jumps++;
        xf = (unsigned)n < FADE ? (unsigned)n : FADE;
    } else {
        double k = n / SMOOTH;
        m->level += (level - m->level) * (k < 1 ? k : 1);
    }

    double adj = (m->level - PIN_MONBUF_TARGET) / CORRECT;
    double speed = 1.0 + (adj > MAX_SPEED ? MAX_SPEED : adj < -MAX_SPEED ? -MAX_SPEED : adj);

    /* Frames that can be made of what is there. The last FADE of them are kept back for the fade
     * out, so running dry is always known in time to end smoothly. */
    double left = (double)(m->wr - m->rd) - 3.0 - m->frac;
    long usable = left > 0 ? (long)(left / speed) : 0;
    int dry = usable < (long)n + (long)FADE;
    int len = usable < n ? (int)usable : n;
    int fade_out = len < (int)FADE ? len : (int)FADE;

    for (int i = 0; i < len; i++) {
        double v[2], g = 1.0;
        sample_at(m, m->rd, m->frac, v);
        if ((unsigned)i < xf) {
            double o[2], t = (i + 1.0) / (xf + 1.0);
            sample_at(m, old_rd + (unsigned)i, old_frac, o);
            v[0] = o[0] + (v[0] - o[0]) * t;
            v[1] = o[1] + (v[1] - o[1]) * t;
        }
        if (m->fade_in) {
            g = 1.0 - (double)m->fade_in / (FADE + 1.0);
            m->fade_in--;
        }
        if (dry && i >= len - fade_out)
            g *= (double)(len - i) / (fade_out + 1.0);
        out[i * 2] = to_s16(v[0] * g);
        out[i * 2 + 1] = to_s16(v[1] * g);
        m->frac += speed;
        unsigned whole = (unsigned)m->frac;
        m->rd += whole;
        m->frac -= whole;
    }
    if (dry) {
        memset(out + len * 2, 0, (size_t)(n - len) * 2 * sizeof(int16_t));
        pin_monbuf_reset(m);
        m->gaps++;
    }
    return n;
}

int pin_monbuf_available(const pin_monbuf_t *m, unsigned hold)
{
    double r = reserve(m, hold);
    return r <= 0 ? 0 : r > PIN_MONBUF_CAP ? PIN_MONBUF_CAP : (int)r;
}
