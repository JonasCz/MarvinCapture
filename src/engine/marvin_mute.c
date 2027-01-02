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

/* Muted sound, see marvin_mute.h. */

#include "marvin_mute.h"
#include "dv_audio.h"
#include <string.h>

#define SOUND_BACK_MS 2     /* a shorter sound (a single odd sample) does not end a silence */
#define HEARD_MS 100        /* so much sound has to come before it */
#define CLOCK_JUMP_S 1.5    /* the clock has whole seconds: two readings are off by up to 1 */

int marvin_mute_silent_ms(const marvin_mute_unit_t *u)
{
    int n = 0;
    for (int k = 0; k < u->n; k++)
        n += (int)(u->zero[k >> 6] >> (k & 63) & 1);
    return n;
}

static void put_ms(marvin_mute_unit_t *u, int silent, int ms)
{
    for (; ms > 0 && u->n < MARVIN_MUTE_UNIT_MS; ms--, u->n++)
        if (silent)
            u->zero[u->n >> 6] |= (uint64_t)1 << (u->n & 63);
}

/* ---- DV --------------------------------------------------------------- */

void marvin_mute_dv(marvin_mute_unit_t *u, const uint8_t *frame, size_t len)
{
    dv_audio_pcm_t a;
    u->zero[0] = u->zero[1] = 0;
    u->n = 0;
    if (dv_audio_extract(frame, len, &a) != 0 || !a.valid || a.sample_rate <= 0 || a.pair1_samples <= 0)
        return;
    const int n = a.pair1_samples, ms = (int)((int64_t)n * 1000 / a.sample_rate);
    for (int k = 0; k < ms; k++) {
        const int from = (int)((int64_t)n * k / ms), to = (int)((int64_t)n * (k + 1) / ms);
        int any = 0;
        for (int i = from * 2; i < to * 2 && !any; i++)
            any = a.pair1[i] || (a.four_channel && a.pair2[i]);
        put_ms(u, !any, 1);
    }
}

/* ---- HDV: MPEG-1 Layer II --------------------------------------------- */

/* A scale factor of index i is 2^(1 - i/3), and no sample of its subband is larger: from here on that is 1/16 of a 16-bit
 * step. (HDV cameras write 62 for silence.) */
#define SCF_SILENT 60

typedef struct { const uint8_t *d; size_t bits, at; } bitr_t;
static unsigned bits(bitr_t *b, int n)
{
    unsigned v = 0;
    for (; n > 0; n--, b->at++)
        v = v << 1 | (b->at < b->bits ? b->d[b->at >> 3] >> (7 - (b->at & 7)) & 1u : 0u);
    return v;
}

/* The frame's length, kbit/s and Hz; 0: no MPEG-1 Layer II header. */
static size_t mp2_header(const uint8_t *f, int *kbps, int *rate)
{
    static const int br[16] = { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0 };
    static const int sr[4] = { 44100, 48000, 32000, 0 };
    if (f[0] != 0xff || (f[1] & 0xfe) != 0xfc)
        return 0;
    *kbps = br[f[2] >> 4];
    *rate = sr[f[2] >> 2 & 3];
    if (!*kbps || !*rate)
        return 0;
    return (size_t)(144000 * *kbps / *rate) + (f[2] >> 1 & 1);
}

int marvin_mute_mp2_silent(const uint8_t *f, size_t len)
{
    int kbps, rate;
    if (len < 6 || !mp2_header(f, &kbps, &rate))
        return -1;
    const int mode = f[3] >> 6, ch = mode == 3 ? 1 : 2;
    if (kbps / ch < 56)
        return -1;      /* (other allocation tables: HDV has 384 kbit/s) */
    const int sblimit = rate == 48000 || kbps / ch < 96 ? 27 : 30;
    int bound = mode == 1 ? 4 * ((f[3] >> 4 & 3) + 1) : sblimit;
    if (bound > sblimit)
        bound = sblimit;
    bitr_t b = { f, len * 8, f[1] & 1 ? 32 : 48 };
    uint8_t alloc[2][32] = { { 0 } }, scfsi[2][32] = { { 0 } };
    for (int sb = 0; sb < sblimit; sb++) {
        const int nbal = sb < 11 ? 4 : sb < 23 ? 3 : 2;
        for (int c = 0; c < ch; c++)
            alloc[c][sb] = (uint8_t)(c && sb >= bound ? alloc[0][sb] : bits(&b, nbal));
    }
    for (int sb = 0; sb < sblimit; sb++)
        for (int c = 0; c < ch; c++)
            if (alloc[c][sb])
                scfsi[c][sb] = (uint8_t)bits(&b, 2);
    static const int count[4] = { 3, 2, 1, 2 };
    for (int sb = 0; sb < sblimit; sb++)
        for (int c = 0; c < ch; c++)
            for (int k = 0; alloc[c][sb] && k < count[scfsi[c][sb]]; k++)
                if (bits(&b, 6) < SCF_SILENT)
                    return 0;
    return b.at <= b.bits ? 1 : -1;
}

void marvin_mute_hdv(marvin_mute_hdv_t *h, marvin_mute_unit_t *u, const uint8_t *ts, size_t n, int pid)
{
    u->zero[0] = u->zero[1] = 0;
    u->n = 0;
    if (pid <= 0)
        return;
    for (size_t i = 0; i < n; i++, ts += 188) {
        if (ts[0] != 0x47 || ((ts[1] & 0x1f) << 8 | ts[2]) != pid || !(ts[3] & 0x10))
            continue;
        const int cc = ts[3] & 15;
        if (h->cc && cc == h->cc - 1)
            continue;       /* sent twice */
        if ((h->cc && cc != (h->cc & 15)) || (ts[1] & 0x80))
            h->on = 0;      /* something is missing or wrong: from the next PES on */
        h->cc = cc + 1;
        size_t o = ts[3] & 0x20 ? 5u + ts[4] : 4u;
        if (ts[1] & 0x40) {
            if (o + 9 > 188 || ts[o] || ts[o + 1] || ts[o + 2] != 1) {
                h->on = 0;
                continue;
            }
            o += 9u + ts[o + 8];
            if (!h->on) {
                h->len = 0;
                h->on = 1;
            }
        }
        if (!h->on || o >= 188)
            continue;
        memcpy(h->buf + h->len, ts + o, 188 - o);   /* (there is room: less than one frame is left, below) */
        h->len += 188 - o;
        int kbps, rate;
        while (h->len >= 4) {
            const size_t fl = mp2_header(h->buf, &kbps, &rate);
            if (!fl || fl > sizeof(h->buf) - 188) {
                h->on = 0;
                h->len = 0;
                break;
            }
            if (h->len < fl)
                break;
            put_ms(u, marvin_mute_mp2_silent(h->buf, fl) == 1, 1152000 / rate);
            h->len -= fl;
            memmove(h->buf, h->buf + fl, h->len);
        }
    }
}

/* ---- the detector ----------------------------------------------------- */

void marvin_mute_reset(marvin_mute_t *m)
{
    const int64_t units = m->units;
    memset(m, 0, sizeof(*m));
    m->units = units;
}

static int clock_runs_on(int64_t c, int64_t pos, int64_t c0, int64_t pos0)
{
    const double d = (double)(c - c0) - (double)(pos - pos0) / 1000.0;
    return d >= -CLOCK_JUMP_S && d <= CLOCK_JUMP_S;
}

/* A jump counts once two readings in a row agree on it: a dropout garbles single ones. */
static void feed_clock(marvin_mute_t *m, int64_t c)
{
    if (m->clock_valid && !clock_runs_on(c, m->pos, m->clock, m->clock_pos)) {
        if (!m->cand_valid || !clock_runs_on(c, m->pos, m->cand, m->cand_pos)) {
            m->cand_valid = 1;
            m->cand = c;
            m->cand_pos = m->pos;
            return;
        }
        m->cut_valid = 1;
        m->cut = m->cand_pos;
    }
    m->clock_valid = 1;
    m->clock = c;
    m->clock_pos = m->pos;
    m->cand_valid = 0;
}

static void silence_over(marvin_mute_t *m)
{
    const int64_t a = m->start, b = m->back_at;
    m->silent = 0;
    if (b - a > MARVIN_MUTE_MAX_MS)
        m->heard = m->back_n;
    else if (b - a >= MARVIN_MUTE_MIN_MS && m->heard - m->back_n >= HEARD_MS &&
             m->runs < (int)(sizeof(m->run) / sizeof(m->run[0]))) {
        m->run[m->runs].a = a;
        m->run[m->runs++].b = b;
    }
}

void marvin_mute_feed(marvin_mute_t *m, const marvin_mute_unit_t *u)
{
    if (u->clock_valid)
        feed_clock(m, u->clock);
    if (u->rec_start) {
        m->cut_valid = 1;
        m->cut = m->pos;
    }
    const int i = (int)(m->units++ % MARVIN_MUTE_UNITS);
    m->u[i].pos = m->pos;
    m->u[i].n = u->n;
    for (int k = 0; k < u->n; k++, m->pos++) {
        if (u->zero[k >> 6] >> (k & 63) & 1) {
            if (!m->silent) {
                m->silent = 1;
                m->start = m->pos;
            }
            m->back_n = 0;
            continue;
        }
        m->heard++;
        if (!m->silent)
            continue;
        if (!m->back_n++)
            m->back_at = m->pos;
        if (m->back_n >= SOUND_BACK_MS)
            silence_over(m);
    }
}

/* The number of the unit with this place in it, or the oldest one known. */
static int64_t unit_at(const marvin_mute_t *m, int64_t pos)
{
    int64_t k = m->units - 1;
    const int64_t oldest = m->units > MARVIN_MUTE_UNITS ? m->units - MARVIN_MUTE_UNITS : 0;
    while (k > oldest && m->u[k % MARVIN_MUTE_UNITS].pos > pos)
        k--;
    /* (a unit without sound has the place of the one after it) */
    return k;
}

/* So much of a unit, at least a fifth, makes it one of the silence's: one that only its first or last samples reach into is not.
 * 20 ms over two PAL frames are in at least one of them. */
static int is_in(const marvin_mute_t *m, int64_t k, int64_t a, int64_t b)
{
    const int64_t p = m->u[k % MARVIN_MUTE_UNITS].pos;
    const int n = m->u[k % MARVIN_MUTE_UNITS].n;
    const int64_t from = p > a ? p : a, to = p + n < b ? p + n : b;
    return n > 0 && to > from && (to - from) * 5 >= n;
}

int marvin_mute_next(marvin_mute_t *m, marvin_mute_run_t *out)
{
    while (m->runs && m->pos >= m->run[0].b + MARVIN_MUTE_SETTLE_MS) {
        const int64_t a = m->run[0].a, b = m->run[0].b;
        memmove(&m->run[0], &m->run[1], (size_t)--m->runs * sizeof(m->run[0]));
        if (m->cut_valid && m->cut >= a - MARVIN_MUTE_SETTLE_MS && m->cut <= b + MARVIN_MUTE_SETTLE_MS)
            continue;       /* a recording starts there */
        int64_t first = unit_at(m, a), last = unit_at(m, b);
        while (first < last && !is_in(m, first, a, b))
            first++;
        while (last > first && !is_in(m, last, a, b))
            last--;
        if (!is_in(m, first, a, b))
            continue;
        out->first = first;
        out->last = last;
        out->ms = (int)(b - a);
        return 1;
    }
    return 0;
}

int64_t marvin_mute_undecided(const marvin_mute_t *m)
{
    if (m->runs)
        return unit_at(m, m->run[0].a);
    if (m->silent && m->heard - m->back_n >= HEARD_MS && m->pos - m->start <= MARVIN_MUTE_MAX_MS)
        return unit_at(m, m->start);
    return -1;
}
