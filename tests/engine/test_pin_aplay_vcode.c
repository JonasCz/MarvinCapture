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

/* pin_aplay_vcode: encoder -> C model of the FPGA decoder, bit-exact, on random, smooth, bars, ramp,
 * frame-counter-like, extreme (00 / FF) and worst-case (noise) lines, sequences with 2-D against the
 * reference, short / raw lines between coded ones, truncated records, the golden vector (format
 * freeze), the size bound (never above raw), the writer -> parser model round trip with coding on,
 * and the encoder speed. With PIN_APLAY_VCODE_UYVY=file (720 x 576 UYVY frames) it also reports the
 * ratio on those frames (the measurements in docs/reference/fpga-aplay.md#video-line-coding). */

#include "pin_aplay.h"
#include "pin_aplay_vcode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

#define L PIN_APLAY_VC_LINE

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
    pin_aplay_venc_t e;
    pin_aplay_vdec_t d;
    uint8_t x[L], c[L], out[L], want[L];
    unsigned r;
    memset(&e, 0, sizeof e);
    e.allow_2d = 1;
    pin_aplay_venc_reset(&e);
    for (r = 0; r < L; r++) d.ref[r] = (uint8_t)rnd();   /* the FPGA's RAM: unknown at start */
    for (r = 0; r < lines; r++) {
        int kind, coding;
        size_t n = L, got, i;
        do kind = (int)(rnd() % G_NKIND); while (!((kinds_mask >> kind) & 1));
        gen_line(kind, r, x);
        if (rnd() % 23 == 0) n = rnd() % L;              /* a short line: raw, partial reference */
        got = pin_aplay_venc_line(&e, x, n, c, &coding);
        CHECK(got <= n, "coded line longer than raw");
        for (i = 0; i < n; i++) want[i] = clipb(x[i]);
        if (coding == PIN_APLAY_VC_RAW) {
            CHECKEQ(got, n, "raw size");
            CHECK(memcmp(c, want, n) == 0, "raw bytes not clipped input");
            pin_aplay_vdec_raw(&d, c, got);
        } else {
            size_t dn;
            CHECK(n == L, "short line coded");
            CHECK(got < L, "coded line not shorter than raw");
            CHECK(coding == PIN_APLAY_VC_1D || coding == PIN_APLAY_VC_2D, "coding value");
            dn = pin_aplay_vdec_line(&d, coding, c, got, out);
            CHECKEQ(dn, L, "decoded length");
            if (memcmp(out, want, L) != 0) {
                printf("  line %u kind %d coding %d mismatch\n", r, kind, coding);
                g_failures++;
            }
            if (coding == PIN_APLAY_VC_2D && n2d) (*n2d)++;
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
    s = pin_aplay_venc_code(x, x, PIN_APLAY_VC_1D, c, sizeof c);
    CHECK(s <= (L * 8 + 180 * 6 + 7) / 8, "coded size bound");
    {
        pin_aplay_venc_t e;
        int coding;
        memset(&e, 0, sizeof e);
        pin_aplay_venc_reset(&e);
        size_t s1 = pin_aplay_venc_size(x, x, PIN_APLAY_VC_1D);
        CHECK(s1 >= L, "this pattern does not pay as 1-D");
        s = pin_aplay_venc_line(&e, x, L, c, &coding);
        CHECK(coding == PIN_APLAY_VC_RAW && s == L, "raw chosen, exactly 1440 bytes");
    }
}

/* a record cut short: the decoder keeps the bytes it could decode, as the FPGA does */
static void test_truncated(void)
{
    uint8_t x[L], c[L], out[L], ref[L];
    pin_aplay_vdec_t d;
    size_t s, cut, dn, i;
    gen_line(G_SMOOTH, 5, x);
    for (i = 0; i < L; i++) x[i] = clipb(x[i]);
    memset(ref, 77, L);
    s = pin_aplay_venc_code(x, ref, PIN_APLAY_VC_1D, c, sizeof c);
    for (cut = 0; cut < s; cut += 37) {
        memcpy(d.ref, ref, L);
        dn = pin_aplay_vdec_line(&d, PIN_APLAY_VC_1D, c, cut, out);
        CHECK(dn < L, "truncated record decoded fully");
        CHECK(memcmp(out, x, dn) == 0, "truncated prefix differs");
        CHECK(memcmp(d.ref, x, dn) == 0 && memcmp(d.ref + dn, ref + dn, L - dn) == 0, "reference after truncation");
    }
    /* bytes after the line are ignored */
    {
        uint8_t big[L + 16];
        memcpy(big, c, s);
        memset(big + s, 0xa5, 16);
        dn = pin_aplay_vdec_line(&d, PIN_APLAY_VC_1D, big, s + 16, out);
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
    s1 = pin_aplay_venc_code(a, b, PIN_APLAY_VC_1D, c, sizeof c);
    h1 = fnv(c, s1);
    s2 = pin_aplay_venc_code(b, a, PIN_APLAY_VC_2D, c, sizeof c);
    h2 = fnv(c, s2);
    printf("  golden: 1-D %zu bytes %08x, 2-D %zu bytes %08x\n", s1, (unsigned)h1, s2, (unsigned)h2);
    CHECKEQ(s1, 757, "golden 1-D size");
    CHECKEQ(h1, 0x8ffff625u, "golden 1-D hash");
    CHECKEQ(s2, 613, "golden 2-D size");
    CHECKEQ(h2, 0x9b38b860u, "golden 2-D hash");
    /* the first bytes, by hand: block 0 header and the first residuals of a 1-D black line */
    for (i = 0; i < L; i++) a[i] = (i & 1) ? 16 : 128;
    s1 = pin_aplay_venc_code(a, a, PIN_APLAY_VC_1D, c, sizeof c);
    CHECKEQ(s1, 135, "black line: 180 x 6 bits");
    CHECKEQ(c[0], 0x00, "black line byte 0");
}

/* ------------------------------------------------------------------ writer -> model */

typedef struct {
    pin_aplay_model_t *m;
} feed_t;

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    feed_t *f = (feed_t *)user;
    pin_aplay_model_feed(f->m, ep, data, len);
}

typedef struct {
    unsigned lines, bad;
    uint32_t next_tl;
    uint8_t (*want)[L];
    size_t *want_n;
} sink_t;

static void on_line(void *user, uint32_t tl, const int16_t *lr, size_t ns, const uint8_t *pix, size_t npix)
{
    sink_t *s = (sink_t *)user;
    (void)lr;
    (void)ns;
    if (tl != s->next_tl || npix != s->want_n[tl] || memcmp(pix, s->want[tl], npix) != 0) s->bad++;
    s->next_tl = tl + 1;
    s->lines++;
}

static void test_writer_model(void)
{
    enum { NL = 1300 };
    pin_aplay_model_t m;
    pin_aplay_model_config_t mc;
    pin_aplay_writer_t w;
    pin_aplay_config_t wc;
    feed_t f;
    sink_t s;
    uint8_t (*want)[L] = malloc(sizeof(*want) * NL);
    size_t *want_n = calloc(NL, sizeof(size_t));
    uint8_t x[L];
    int16_t lr[8] = { 1, -1, 2, -2, 3, -3, 4, -4 };
    unsigned t, i;
    memset(&s, 0, sizeof s);
    s.want = want;
    s.want_n = want_n;
    memset(&mc, 0, sizeof mc);
    mc.chunk_packets = 2;
    mc.on_line = on_line;
    mc.user = &s;
    CHECK(pin_aplay_model_init(&m, &mc) == 0, "model init");
    f.m = &m;
    pin_aplay_config_default(&wc);
    CHECK(wc.vcode == 1, "coding on by default");
    wc.chunk_packets = 2;
    wc.on_chunk = on_chunk;
    wc.user = &f;
    CHECK(pin_aplay_init(&w, &wc) == 0, "writer init");
    for (t = 0; t < NL; t++) {
        size_t n = 0;
        unsigned line = t % 625;
        if ((line >= 22 && line < 310) || (line >= 335 && line < 623)) {
            gen_line((int)(rnd() % G_NKIND), t, x);
            n = (rnd() % 31 == 0) ? rnd() % L : L;
            for (i = 0; i < n; i++) want[t][i] = clipb(x[i]);
        }
        want_n[t] = n;
        CHECK(pin_aplay_add_line(&w, t, lr, 3 + (t & 1), n ? x : NULL, n) == 0, "add_line");
    }
    pin_aplay_flush(&w);
    CHECKEQ(s.lines, NL, "lines through the model");
    CHECKEQ(s.bad, 0, "lines differing after the model");
    CHECK(m.lines_coded > 300, "lines coded");
    CHECK(w.venc.lines_2d > 0 && w.venc.lines_1d > 0, "both codings used");
    printf("  writer: %llu raw, %llu 1-D, %llu 2-D lines, video %.3fx\n", (unsigned long long)w.venc.lines_raw,
           (unsigned long long)w.venc.lines_1d, (unsigned long long)w.venc.lines_2d,
           (double)w.venc.bytes_video / (double)w.venc.bytes_coded);
    /* a stream reset: the reference is unknown again, the first full line is not 2-D */
    pin_aplay_reset(&w);
    pin_aplay_model_reset(&m);
    s.next_tl = 0;
    gen_line(G_BARS, 0, x);
    for (i = 0; i < L; i++) want[0][i] = clipb(x[i]);
    want_n[0] = L;
    pin_aplay_add_line(&w, 0, lr, 3, x, L);
    CHECKEQ(w.venc.lines_2d, 0, "2-D right after a reset");
    pin_aplay_flush(&w);
    CHECKEQ(s.bad, 0, "after reset");
    pin_aplay_free(&w);
    pin_aplay_model_free(&m);
    free(want);
    free(want_n);
}

static double now_s(void)
{
    return (double)clock() / CLOCKS_PER_SEC;
}

static void test_speed(void)
{
    pin_aplay_venc_t e;
    uint8_t x[4][L], c[L];
    unsigned r, n = 6000;
    int coding;
    double t0, dt;
    memset(&e, 0, sizeof e);
    e.allow_2d = 1;
    pin_aplay_venc_reset(&e);
    for (r = 0; r < 4; r++) gen_line(r & 1 ? G_SMOOTH : G_GRAD, r, x[r]);
    t0 = now_s();
    for (r = 0; r < n; r++) pin_aplay_venc_line(&e, x[r & 3], L, c, &coding);
    dt = now_s() - t0;
    printf("  encoder: %.2f us per line (%.1f %% of a PAL line time of 64 us)\n", dt * 1e6 / n, dt * 1e6 / n / 64.0 * 100.0);
}

/* real frames (optional): PIN_APLAY_VCODE_UYVY = 720 x 576 UYVY frames, field-interleaved; lines in
 * playout order (field 0 rows, then field 1 rows, per frame) */
static void bench_frames(void)
{
    const char *fn = getenv("PIN_APLAY_VCODE_UYVY");
    FILE *f;
    uint8_t *fr, c[L], out[L];
    pin_aplay_venc_t e;
    pin_aplay_vdec_t d;
    long frames = 0;
    if (!fn || !(f = fopen(fn, "rb"))) return;
    fr = malloc((size_t)L * 576);
    memset(&e, 0, sizeof e);
    e.allow_2d = 1;
    pin_aplay_venc_reset(&e);
    memset(d.ref, 0, L);
    while (fread(fr, (size_t)L * 576, 1, f) == 1) {
        unsigned fi, r;
        for (fi = 0; fi < 2; fi++)
            for (r = fi; r < 576; r += 2) {
                int coding;
                size_t s = pin_aplay_venc_line(&e, fr + (size_t)r * L, L, c, &coding);
                if (coding) {
                    unsigned i;
                    size_t dn = pin_aplay_vdec_line(&d, coding, c, s, out);
                    for (i = 0; i < L; i++)
                        if (out[i] != clipb(fr[(size_t)r * L + i])) break;
                    CHECK(dn == L && i == L, "real frame line mismatch");
                } else {
                    pin_aplay_vdec_raw(&d, c, s);
                }
            }
        frames++;
    }
    fclose(f);
    free(fr);
    printf("  %s: %ld frames, %.3fx (lines raw %llu, 1-D %llu, 2-D %llu)\n", fn, frames,
           (double)e.bytes_video / (double)e.bytes_coded, (unsigned long long)e.lines_raw,
           (unsigned long long)e.lines_1d, (unsigned long long)e.lines_2d);
}

int main(void)
{
    test_golden();
    test_round_trips();
    test_worst_case();
    test_truncated();
    test_writer_model();
    test_speed();
    bench_frames();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_aplay_vcode: OK\n");
    return 0;
}
