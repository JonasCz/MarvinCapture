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

/* marvin_aplay_vcode: encoder -> C model of the FPGA decoder, bit-exact, on random, smooth, bars, ramp,
 * frame-counter-like, extreme (00 / FF) and worst-case (noise) lines, sequences with 2-D against the
 * reference, short / raw lines between coded ones, truncated records, the golden vector (format
 * freeze) and the size bound (never above raw). The writer with coding on, through the model, is
 * test_marvin_anaplay. */

#include "marvin_aplay.h"
#include "marvin_aplay_vcode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b);       \
        if (_a != _b) {                                                                      \
            printf("FAIL %s:%d: %s: %llu != %llu\n", __FILE__, __LINE__, msg, _a, _b);       \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

#define L MARVIN_APLAY_VC_LINE

static uint32_t g_rng = 13572468;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static uint8_t clipb(uint8_t v) { return v == 0 ? 1 : (v == 255 ? 254 : v); }

/* ------------------------------------------------------------------ line generators */

enum { G_NOISE, G_SMOOTH, G_BARS, G_RAMP, G_COUNTER, G_BLACK, G_EXTREME, G_SPARSE, G_GRAD, G_NKIND };

static void gen_line(int kind, unsigned row, uint8_t *x)
{
    static const uint8_t bars[8][3] = { { 180, 128, 128 }, { 162, 44, 142 }, { 131, 156, 44 }, { 112, 72, 58 },
                                        { 84, 184, 198 },  { 65, 100, 212 }, { 35, 212, 114 }, { 16, 128, 128 } };
    unsigned i;
    for (i = 0; i < L; i++) {
        unsigned px = i / 2, lane = i & 3;   /* 0 Cb, 1 Y, 2 Cr, 3 Y */
        switch (kind) {
        case G_NOISE: x[i] = (uint8_t)rnd(); break;
        case G_SMOOTH: {
            int v = (lane & 1) ? 60 + (int)((px * 3 + row * 2) % 140) + (int)(rnd() % 5) - 2
                               : 128 + (int)((px + row) % 40) - 20 + (int)(rnd() % 3) - 1;
            x[i] = (uint8_t)v;
            break;
        }
        case G_BARS: {
            const uint8_t *b = bars[(i / 180) & 7];
            x[i] = (lane & 1) ? b[0] : (lane == 0 ? b[1] : b[2]);
            break;
        }
        case G_RAMP: x[i] = (lane & 1) ? (uint8_t)(16 + (px * 78) / 256 * 1) : 128; break;
        case G_COUNTER: x[i] = (lane & 1) ? (((px / 45 + row) & 1) ? 235 : 16) : 128; break;
        case G_BLACK: x[i] = (lane & 1) ? 16 : 128; break;
        case G_EXTREME: x[i] = (rnd() & 1) ? 0 : 255; break;
        case G_SPARSE: x[i] = (rnd() % 50 == 0) ? (uint8_t)rnd() : ((lane & 1) ? 100 : 128); break;
        default: x[i] = (uint8_t)((lane & 1) ? (px + row * 3) : (128 + ((px >> 3) & 15))); break;
        }
    }
}

/* ------------------------------------------------------------------ tests */

/* one stream: encoder and decoder model side by side over a sequence of lines (some short / raw) */
static void stream_round_trip(unsigned lines, int kinds_mask, uint64_t *coded_bytes, uint64_t *raw_bytes,
                              uint64_t *n2d)
{
    marvin_aplay_venc_t e;
    marvin_aplay_vdec_t d;
    uint8_t x[L], c[L], out[L], want[L];
    unsigned r;
    memset(&e, 0, sizeof e);
    e.allow_2d = 1;
    marvin_aplay_venc_reset(&e);
    for (r = 0; r < L; r++) d.ref[r] = (uint8_t)rnd();   /* the FPGA's RAM: unknown at start */
    for (r = 0; r < lines; r++) {
        int kind, coding;
        size_t n = L, got, i;
        do kind = (int)(rnd() % G_NKIND); while (!((kinds_mask >> kind) & 1));
        gen_line(kind, r, x);
        if (rnd() % 23 == 0) n = rnd() % L;              /* a short line: raw, partial reference */
        got = marvin_aplay_venc_line(&e, x, n, c, &coding);
        CHECK(got <= n, "coded line longer than raw");
        for (i = 0; i < n; i++) want[i] = clipb(x[i]);
        if (coding == MARVIN_APLAY_VC_RAW) {
            CHECKEQ(got, n, "raw size");
            CHECK(memcmp(c, want, n) == 0, "raw bytes not clipped input");
            marvin_aplay_vdec_raw(&d, c, got);
        } else {
            size_t dn;
            CHECK(n == L, "short line coded");
            CHECK(got < L, "coded line not shorter than raw");
            CHECK(coding == MARVIN_APLAY_VC_1D || coding == MARVIN_APLAY_VC_2D, "coding value");
            dn = marvin_aplay_vdec_line(&d, coding, c, got, out);
            CHECKEQ(dn, L, "decoded length");
            if (memcmp(out, want, L) != 0) {
                printf("  line %u kind %d coding %d mismatch\n", r, kind, coding);
                g_failures++;
            }
            if (coding == MARVIN_APLAY_VC_2D && n2d) (*n2d)++;
        }
        if (coded_bytes) *coded_bytes += got;
        if (raw_bytes) *raw_bytes += n;
    }
}

static void test_round_trips(void)
{
    int k;
    uint64_t c, r;
    for (k = 0; k < G_NKIND; k++) {
        c = r = 0;
        stream_round_trip(300, 1 << k, &c, &r, NULL);
        printf("  kind %d: %.3fx\n", k, (double)r / (double)c);
    }
    c = r = 0;
    stream_round_trip(4000, (1 << G_NKIND) - 1, &c, &r, NULL);
    printf("  mixed: %.3fx\n", (double)r / (double)c);
    /* noise and extremes never get coded (no saving), bars / black / counter compress hard */
    c = r = 0;
    stream_round_trip(200, 1 << G_NOISE, &c, &r, NULL);
    CHECK(c == r, "noise should go raw");
    c = r = 0;
    stream_round_trip(200, 1 << G_BARS, &c, &r, NULL);
    CHECK(r > 8 * c, "bars should compress over 8x");
}

/* the worst case for the coder: every block needs width 8 somewhere: raw is chosen */
static void test_worst_case(void)
{
    uint8_t x[L], c[L + 256];
    size_t s;
    unsigned i;
    for (i = 0; i < L; i++) x[i] = (uint8_t)((i & 1) ? (i * 97 + 1) : (255 - i * 31)) | 1;
    for (i = 0; i < L; i++) x[i] = clipb(x[i]);
    s = marvin_aplay_venc_code(x, x, MARVIN_APLAY_VC_1D, c, sizeof c);
    CHECK(s <= (L * 8 + 180 * 6 + 7) / 8, "coded size bound");
    {
        marvin_aplay_venc_t e;
        int coding;
        memset(&e, 0, sizeof e);
        marvin_aplay_venc_reset(&e);
        size_t s1 = marvin_aplay_venc_size(x, x, MARVIN_APLAY_VC_1D);
        CHECK(s1 >= L, "this pattern does not pay as 1-D");
        s = marvin_aplay_venc_line(&e, x, L, c, &coding);
        CHECK(coding == MARVIN_APLAY_VC_RAW && s == L, "raw chosen, exactly 1440 bytes");
    }
}

/* a record cut short: the decoder keeps the bytes it could decode, as the FPGA does */
static void test_truncated(void)
{
    uint8_t x[L], c[L], out[L], ref[L];
    marvin_aplay_vdec_t d;
    size_t s, cut, dn, i;
    gen_line(G_SMOOTH, 5, x);
    for (i = 0; i < L; i++) x[i] = clipb(x[i]);
    memset(ref, 77, L);
    s = marvin_aplay_venc_code(x, ref, MARVIN_APLAY_VC_1D, c, sizeof c);
    for (cut = 0; cut < s; cut += 37) {
        memcpy(d.ref, ref, L);
        dn = marvin_aplay_vdec_line(&d, MARVIN_APLAY_VC_1D, c, cut, out);
        CHECK(dn < L, "truncated record decoded fully");
        CHECK(memcmp(out, x, dn) == 0, "truncated prefix differs");
        CHECK(memcmp(d.ref, x, dn) == 0 && memcmp(d.ref + dn, ref + dn, L - dn) == 0, "reference after truncation");
    }
    /* bytes after the line are ignored */
    {
        uint8_t big[L + 16];
        memcpy(big, c, s);
        memset(big + s, 0xa5, 16);
        dn = marvin_aplay_vdec_line(&d, MARVIN_APLAY_VC_1D, big, s + 16, out);
        CHECKEQ(dn, L, "extra bytes");
        CHECK(memcmp(out, x, L) == 0, "extra bytes changed the line");
    }
}

/* format freeze: the coded bytes of fixed lines (changes need the HDL and the doc to change too) */
static uint32_t fnv(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

static void test_golden(void)
{
    uint8_t a[L], b[L], c[L + 256];
    size_t s1, s2;
    uint32_t h1, h2;
    unsigned i;
    for (i = 0; i < L; i++) {
        a[i] = clipb((uint8_t)((i & 1) ? 16 + (i * 7) % 200 : 128 + ((i >> 4) % 17)));
        b[i] = clipb((uint8_t)(a[i] + ((i % 5) == 0 ? 3 : 0)));
    }
    s1 = marvin_aplay_venc_code(a, b, MARVIN_APLAY_VC_1D, c, sizeof c);
    h1 = fnv(c, s1);
    s2 = marvin_aplay_venc_code(b, a, MARVIN_APLAY_VC_2D, c, sizeof c);
    h2 = fnv(c, s2);
    printf("  golden: 1-D %zu bytes %08x, 2-D %zu bytes %08x\n", s1, (unsigned)h1, s2, (unsigned)h2);
    CHECKEQ(s1, 757, "golden 1-D size");
    CHECKEQ(h1, 0x8ffff625u, "golden 1-D hash");
    CHECKEQ(s2, 613, "golden 2-D size");
    CHECKEQ(h2, 0x9b38b860u, "golden 2-D hash");
    /* the first bytes, by hand: block 0 header and the first residuals of a 1-D black line */
    for (i = 0; i < L; i++) a[i] = (i & 1) ? 16 : 128;
    s1 = marvin_aplay_venc_code(a, a, MARVIN_APLAY_VC_1D, c, sizeof c);
    CHECKEQ(s1, 135, "black line: 180 x 6 bits");
    CHECKEQ(c[0], 0x00, "black line byte 0");
}

int main(void)
{
    test_golden();
    test_round_trips();
    test_worst_case();
    test_truncated();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_aplay_vcode: OK\n");
    return 0;
}
