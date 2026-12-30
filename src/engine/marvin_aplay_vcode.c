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

/* aplay line video coding: encoder + FPGA decoder model (marvin_aplay_vcode.h). */

#include "marvin_aplay_vcode.h"

#include <string.h>

#define N MARVIN_APLAY_VC_LINE

static const uint8_t g_hist[4] = { 128, 16, 128, 16 };   /* bytes -4..-1: Cb Y Cr Y */

static uint8_t clip(unsigned v)
{
    v &= 0xff;
    return v == 0x00 ? 0x01 : (v == 0xff ? 0xfe : (uint8_t)v);
}

/* byte i - d of a line (d = 2 for odd i, 4 for even i), with the virtual history before byte 0 */
static unsigned back(const uint8_t *l, unsigned i)
{
    unsigned d = (i & 1u) ? 2u : 4u;
    return i >= d ? l[i - d] : g_hist[4 + i - d];
}

static unsigned med(unsigned x1, unsigned a0, unsigned al)
{
    unsigned mx = x1 > a0 ? x1 : a0, mn = x1 < a0 ? x1 : a0;
    if (al >= mx) return mn;
    if (al <= mn) return mx;
    return x1 + a0 - al;
}

static unsigned predict(const uint8_t *x, const uint8_t *ref, int coding, unsigned i)
{
    unsigned left = back(x, i);
    if (coding != MARVIN_APLAY_VC_2D) return left;
    return med(left, ref[i], back(ref, i));
}

/* width code (0..6, 7 = 8 bits) of a residual, by (e + 128): its two's complement bits, 0 for e == 0 */
static const uint8_t g_wc[256] = {
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 5, 5, 5, 5, 5, 5, 5, 5, 4, 4, 4, 4, 3, 3, 2, 1,
    0, 2, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7
};

static unsigned code_w(unsigned c) { return c == 7 ? 8u : c; }

#define NB (N / MARVIN_APLAY_VC_BLOCK)

/* residuals (signed, -128..127), per-block width codes and the coded size in bits */
static size_t analyse(const uint8_t *x, const uint8_t *ref, int coding, int8_t *e, uint8_t *wc, uint8_t *wy)
{
    unsigned i, k;
    size_t bits = 0;
    for (i = 0; i < 4; i++) {
        unsigned p = predict(x, ref, coding, i);
        e[i] = (int8_t)(uint8_t)(x[i] - p);
    }
    if (coding == MARVIN_APLAY_VC_2D) {
        for (; i < N; i += 2) {           /* i even: chroma (4 back), i + 1: luma (2 back) */
            e[i] = (int8_t)(uint8_t)(x[i] - med(x[i - 4], ref[i], ref[i - 4]));
            e[i + 1] = (int8_t)(uint8_t)(x[i + 1] - med(x[i - 1], ref[i + 1], ref[i - 1]));
        }
    } else {
        for (; i < N; i += 2) {
            e[i] = (int8_t)(uint8_t)(x[i] - x[i - 4]);
            e[i + 1] = (int8_t)(uint8_t)(x[i + 1] - x[i - 1]);
        }
    }
    for (i = 0; i < NB; i++) {
        const int8_t *b = e + i * MARVIN_APLAY_VC_BLOCK;
        unsigned c = 0, y = 0;
        for (k = 0; k < MARVIN_APLAY_VC_BLOCK; k += 2) {
            unsigned a = g_wc[b[k] + 128], d = g_wc[b[k + 1] + 128];
            if (a > c) c = a;
            if (d > y) y = d;
        }
        wc[i] = (uint8_t)c;
        wy[i] = (uint8_t)y;
        bits += 6 + (MARVIN_APLAY_VC_BLOCK / 2) * (code_w(c) + code_w(y));
    }
    return bits;
}

size_t marvin_aplay_venc_size(const uint8_t *x, const uint8_t *ref, int coding)
{
    int8_t e[N];
    uint8_t wc[NB], wy[NB];
    return (analyse(x, ref, coding, e, wc, wy) + 7) / 8;
}

typedef struct {
    uint8_t *o;
    size_t cap, n;
    uint32_t acc;
    unsigned nb;
} bw_t;

static void put(bw_t *b, unsigned v, unsigned w)
{
    b->acc |= (v & ((1u << w) - 1u)) << b->nb;
    b->nb += w;
    while (b->nb >= 8) {
        if (b->n < b->cap) b->o[b->n] = (uint8_t)b->acc;
        b->n++;
        b->acc >>= 8;
        b->nb -= 8;
    }
}

static size_t pack(const int8_t *e, const uint8_t *wc, const uint8_t *wy, uint8_t *out, size_t cap)
{
    bw_t b = { out, cap, 0, 0, 0 };
    unsigned i, k;
    for (i = 0; i < NB; i++) {
        unsigned c = code_w(wc[i]), y = code_w(wy[i]);
        put(&b, (unsigned)wc[i] | ((unsigned)wy[i] << 3), 6);
        for (k = 0; k < MARVIN_APLAY_VC_BLOCK; k += 2) {
            put(&b, (unsigned)(uint8_t)e[i * MARVIN_APLAY_VC_BLOCK + k], c);
            put(&b, (unsigned)(uint8_t)e[i * MARVIN_APLAY_VC_BLOCK + k + 1], y);
        }
    }
    if (b.nb) put(&b, 0, 8 - b.nb);
    return b.n;
}

size_t marvin_aplay_venc_code(const uint8_t *x, const uint8_t *ref, int coding, uint8_t *out, size_t cap)
{
    int8_t e[N];
    uint8_t wc[NB], wy[NB];
    analyse(x, ref, coding, e, wc, wy);
    return pack(e, wc, wy, out, cap);
}

void marvin_aplay_venc_reset(marvin_aplay_venc_t *e)
{
    int allow = e->allow_2d;
    memset(e, 0, sizeof *e);
    e->allow_2d = allow;
}

size_t marvin_aplay_venc_line(marvin_aplay_venc_t *e, const uint8_t *pix, size_t n, uint8_t *out, int *coding)
{
    uint8_t x[N];
    int8_t e1[N], e2[N];
    uint8_t c1[NB], y1[NB], c2[NB], y2[NB];
    size_t i, s1, s2 = (size_t)-1, best;
    int c = MARVIN_APLAY_VC_RAW;
    if (n > N) n = N;
    for (i = 0; i < n; i++) x[i] = clip(pix[i]);
    e->bytes_video += n;
    if (n == N) {
        s1 = (analyse(x, e->ref, MARVIN_APLAY_VC_1D, e1, c1, y1) + 7) / 8;
        if (e->ref_known && e->allow_2d) s2 = (analyse(x, e->ref, MARVIN_APLAY_VC_2D, e2, c2, y2) + 7) / 8;
        best = s1 < s2 ? s1 : s2;
        if (best < N) c = s2 < s1 ? MARVIN_APLAY_VC_2D : MARVIN_APLAY_VC_1D;
    }
    if (c == MARVIN_APLAY_VC_RAW) {
        memcpy(out, x, n);
        best = n;
        e->lines_raw++;
    } else if (c == MARVIN_APLAY_VC_1D) {
        best = pack(e1, c1, y1, out, n);
        e->lines_1d++;
    } else {
        best = pack(e2, c2, y2, out, n);
        e->lines_2d++;
    }
    memcpy(e->ref, x, n);
    if (n == N) e->ref_known = 1;
    e->bytes_coded += best;
    *coding = c;
    return best;
}

/* ------------------------------------------------------------------ decoder model */

void marvin_aplay_vdec_raw(marvin_aplay_vdec_t *d, const uint8_t *pix, size_t n)
{
    if (n > N) n = N;
    memcpy(d->ref, pix, n);
}

size_t marvin_aplay_vdec_line(marvin_aplay_vdec_t *d, int coding, const uint8_t *in, size_t len, uint8_t *out)
{
    /* as aplay_dec.v: a step takes a w-bit field when the record still holds those bits (w = 0
     * always can); a header step every 8 bytes; stops at 1440 bytes or when a field is cut off */
    size_t pos = 0, avail = 8 * len;
    unsigned i = 0, wc = 0, wy = 0;
    uint8_t ref[N];
    memcpy(ref, d->ref, N);               /* the reference as it was (the FPGA overwrites in place) */
    while (i < N) {
        unsigned w, f, k;
        if ((i & 7u) == 0) {
            if (pos + 6 > avail) break;
            f = 0;
            for (k = 0; k < 6; k++, pos++) f |= ((in[pos >> 3] >> (pos & 7)) & 1u) << k;
            wc = f & 7u;
            wy = f >> 3;
        }
        w = code_w((i & 1u) ? wy : wc);
        if (pos + w > avail) break;
        f = 0;
        for (k = 0; k < w; k++, pos++) f |= ((in[pos >> 3] >> (pos & 7)) & 1u) << k;
        if (w && (f >> (w - 1)) & 1u) f |= 0xffu << w;          /* sign extension */
        {
            unsigned left = back(out, i), p = left;
            if (coding == MARVIN_APLAY_VC_2D) p = med(left, ref[i], back(ref, i));
            out[i] = clip(p + f);
        }
        i++;
    }
    memcpy(d->ref, out, i);
    return i;
}
