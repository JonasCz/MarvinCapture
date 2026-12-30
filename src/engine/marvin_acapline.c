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

/* acap's line coder (marvin_acapline.h). */

#include "marvin_acapline.h"

#include <pthread.h>

#define QMAX 12u                /* this many zeros: an escape */
#define TBITS 10u               /* bits the code table looks at */

/* k of a state A (15 bits): 0 below 256, else floor(log2 A) - 7 */
static unsigned k_of(unsigned A)
{
    return A < 256u ? 0u : 24u - (unsigned)__builtin_clz(A);
}

static unsigned next_a(unsigned A, unsigned z)
{
    return A + 16u * z - (A >> 3);
}

/* ------------------------------------------------------------------ reference encoder */

typedef struct {
    uint8_t *out;
    size_t cap, n;
    unsigned acc, bits;
    int full;
} bitw_t;

static void put_bits(bitw_t *w, unsigned v, unsigned n)   /* n <= 20, v < 2^n */
{
    w->acc = w->acc << n | v;
    w->bits += n;
    while (w->bits >= 8) {
        w->bits -= 8;
        if (w->n < w->cap)
            w->out[w->n++] = (uint8_t)(w->acc >> w->bits);
        else
            w->full = 1;
    }
    w->acc &= (1u << w->bits) - 1u;
}

int marvin_acapline_encode(const uint8_t *line, unsigned n, uint8_t *out, size_t cap, size_t *len)
{
    if (len)
        *len = 0;
    if (!line || !out || !len || n == 0 || n > MARVIN_ACAPLINE_MAX)
        return MARVIN_ACAPLINE_EINVAL;
    bitw_t w = { out, cap, 0, 0, 0, 0 };
    unsigned pred[3] = { 128, 128, 128 };   /* Cb, Cr, Y */
    unsigned A[2] = { 512, 512 };           /* C, Y */
    for (unsigned i = 0; i < n; i++) {
        unsigned comp = i & 1 ? 2 : (i & 3) == 2 ? 1 : 0, s = i & 1;
        unsigned e = (line[i] - pred[comp]) & 0xffu;
        unsigned z = ((e << 1) & 0xffu) ^ (e & 0x80u ? 0xffu : 0u);
        unsigned k = k_of(A[s]), q = z >> k;
        pred[comp] = line[i];
        if (q < QMAX) {
            put_bits(&w, 1u << k | (z & ((1u << k) - 1u)), q + 1 + k);
        } else {
            put_bits(&w, z, QMAX + 8);
        }
        A[s] = next_a(A[s], z);
    }
    if (w.bits)
        put_bits(&w, 0, 8 - w.bits);    /* padding */
    if (w.full)
        return MARVIN_ACAPLINE_EINVAL;
    *len = w.n;
    return MARVIN_ACAPLINE_OK;
}

/* ------------------------------------------------------------------ decoder */

/* code[k][the next TBITS bits] = length << 8 | z for the codes that fit, 0 for the longer ones */
static uint16_t g_code[8][1u << TBITS];
static uint8_t g_k[128];                    /* k by A >> 8 */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void tables(void)
{
    for (unsigned i = 0; i < 128; i++)
        g_k[i] = (uint8_t)k_of(i << 8);
    for (unsigned k = 0; k < 8; k++)
        for (unsigned v = 0; v < 1u << TBITS; v++) {
            unsigned q = 0;
            while (q < TBITS && !(v >> (TBITS - 1 - q) & 1u))
                q++;
            unsigned l = q + 1 + k;
            if (l > TBITS)
                continue;
            unsigned z = q << k | (v >> (TBITS - l) & ((1u << k) - 1u));
            if (z <= 255)
                g_code[k][v] = (uint16_t)(l << 8 | z);
        }
}

/* the codes the table does not have; w: the next bits at its top (at least 20). Returns length << 8 | z
 * and sets *bad for a z no encoder makes. */
static unsigned long_code(uint64_t w, unsigned k, unsigned *bad)
{
    unsigned v = (unsigned)(w >> 44), q = 0;    /* the next 20 bits */
    while (q < QMAX && !(v >> (19 - q) & 1u))
        q++;
    if (q == QMAX)
        return 20u << 8 | (v & 0xffu);
    unsigned l = q + 1 + k, z = q << k | (v >> (20 - l) & ((1u << k) - 1u));
    *bad |= z >> 8;
    return l << 8 | (z & 0xffu);
}

/* 64 bits from byte offset o on; zeros past the end */
static uint64_t load(const uint8_t *in, size_t len, size_t o)
{
    if (o + 8 <= len) {
        const uint8_t *p = in + o;
        return (uint64_t)p[0] << 56 | (uint64_t)p[1] << 48 | (uint64_t)p[2] << 40 | (uint64_t)p[3] << 32 |
               (uint64_t)p[4] << 24 | (uint64_t)p[5] << 16 | (uint64_t)p[6] << 8 | (uint64_t)p[7];
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v = v << 8 | (o + i < len ? in[o + i] : 0u);
    return v;
}

#define DECODE(A, pred, dst) do {                                   \
        unsigned k_ = g_k[(A) >> 8];                                \
        unsigned c_ = g_code[k_][w >> (64 - TBITS)];                \
        if (!c_)                                                    \
            c_ = long_code(w, k_, &bad);                            \
        unsigned l_ = c_ >> 8, z_ = c_ & 0xffu;                     \
        w <<= l_;                                                   \
        pos += l_;                                                  \
        (A) = next_a((A), z_);                                      \
        (pred) = ((pred) + ((z_ >> 1) ^ (0u - (z_ & 1u)))) & 0xffu; \
        (dst) = (uint8_t)(pred);                                    \
    } while (0)

int marvin_acapline_decode(const uint8_t *in, size_t len, uint8_t *line, unsigned n)
{
    if (!in || !line || n == 0 || n > MARVIN_ACAPLINE_MAX)
        return MARVIN_ACAPLINE_EINVAL;
    pthread_once(&g_once, tables);
    /* At most 57 valid bits after the shift: two codes (40 bits) per load. Nothing is checked on the way:
     * past the end come zeros, and the position says it all at the end. */
    size_t pos = 0;
    unsigned Ac = 512, Ay = 512, pb = 128, pr = 128, py = 128, bad = 0, i = 0;
    for (; i + 4 <= n; i += 4) {
        uint64_t w = load(in, len, pos >> 3) << (pos & 7);
        DECODE(Ac, pb, line[i]);
        DECODE(Ay, py, line[i + 1]);
        w = load(in, len, pos >> 3) << (pos & 7);
        DECODE(Ac, pr, line[i + 2]);
        DECODE(Ay, py, line[i + 3]);
    }
    for (; i < n; i++) {
        uint64_t w = load(in, len, pos >> 3) << (pos & 7);
        if (i & 1)
            DECODE(Ay, py, line[i]);
        else if (i & 2)
            DECODE(Ac, pr, line[i]);
        else
            DECODE(Ac, pb, line[i]);
    }
    if (pos > len * 8)
        return MARVIN_ACAPLINE_ETRUNC;
    if (bad)
        return MARVIN_ACAPLINE_ECODE;
    if (len * 8 - pos >= 8 || (pos & 7 && (in[pos >> 3] & (0xffu >> (pos & 7)))))
        return MARVIN_ACAPLINE_ETAIL;
    return MARVIN_ACAPLINE_OK;
}
