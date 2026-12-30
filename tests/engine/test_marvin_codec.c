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

/* marvin_codec (docs/reference/codec.md): round trip over every predictor x layer x block
 * size on synthetic lines (noise, edges, carriers, extremes), the worst-case bound and the raw
 * escapes, the per-line reset (a line codes the same whatever came before, lines decode out of
 * order), the header checks, a golden vector that freezes the format, and corrupted input
 * (random bit flips, truncation, garbage): the decoder must never crash, overrun or read past
 * its input. Build with -fsanitize=address,undefined to make the last part strict. */

#include "marvin_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
static long g_checks = 0;
#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        g_checks++;                                                                          \
        if (!(cond)) {                                                                       \
            if (g_failures < 30) {                                                           \
                printf("FAIL %s:%d: ", __FILE__, __LINE__);                                 \
                printf(__VA_ARGS__);                                                         \
                printf("\n");                                                                \
            }                                                                                \
            g_failures++;                                                                    \
        }                                                                                    \
    } while (0)

static uint32_t g_rng = 0x12345678u;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static int clip8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* synthetic content of type t for line y (smooth enough that consecutive lines correlate) */
static void gen_line(int t, unsigned y, uint8_t *x, unsigned n)
{
    static const signed char sinv[16] = {0, 38, 71, 92, 100, 92, 71, 38, 0, -38, -71, -92, -100, -92, -71, -38};
    for (unsigned i = 0; i < n; i++) {
        int v;
        int noise = (int)(rnd() % 7) - 3;
        switch (t) {
        case 0: v = (int)(rnd() & 255); break;                                  /* white noise */
        case 1: v = 60 + (int)((i * 3 + y) % 160) + noise; break;              /* ramps */
        case 2: v = ((i / 37 + y / 5) & 1) ? 200 + noise : 40 + noise; break;  /* edges */
        case 3: v = 128 + (sinv[(i * 16 / 3 + y) & 15] * (int)(40 + y % 50)) / 100 + noise; break; /* carrier */
        case 4: v = (i & 1) ? 255 : 0; break;                                   /* extremes */
        case 5: v = 128; break;                                                 /* flat: runs */
        case 6: v = (i % 97 == 0) ? (int)(rnd() & 255) : 100 + (noise > 2); break; /* spikes */
        default: v = (int)(16 + (i * 7 + y * 3) % 200) + noise * 4; break;
        }
        x[i] = (uint8_t)clip8(v);
    }
}

static const unsigned g_flag_sets[] = {
    0,
    MARVIN_CODEC_F_KCLASS,
    MARVIN_CODEC_F_RUN,
    MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN,
    MARVIN_CODEC_F_SWITCH,
    MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_SWITCH,
    MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN | MARVIN_CODEC_F_SWITCH,
};

static int switch_ok(unsigned pred)
{
    return marvin_codec_pred_is_2d(pred) == 1 && pred != MARVIN_CODEC_P_MED;
}

/* encode + decode one line; returns the coded size, or 0 on a failure (already counted) */
static size_t roundtrip(const marvin_codec_cfg *cfg, const uint8_t *x, unsigned n,
                        const uint8_t *prev, const char *what)
{
    static uint8_t buf[MARVIN_CODEC_MAX_N * 2 + 64], dec[MARVIN_CODEC_MAX_N + 16];
    size_t len = 0;
    int rc = marvin_codec_encode(cfg, x, n, prev, buf, sizeof buf, &len);
    CHECK(rc == MARVIN_CODEC_OK, "%s: encode rc %d", what, rc);
    if (rc)
        return 0;
    CHECK(len <= marvin_codec_bound(n, cfg->block_code), "%s: %zu bytes over the bound %zu", what,
          len, marvin_codec_bound(n, cfg->block_code));
    unsigned nd = 0;
    size_t used = 0;
    memset(dec, 0xA5, sizeof dec);
    rc = marvin_codec_decode(buf, len, prev, n, dec, n, &nd, &used);
    CHECK(rc == MARVIN_CODEC_OK && nd == n && used == len, "%s: decode rc %d n %u/%u used %zu/%zu",
          what, rc, nd, n, used, len);
    CHECK(memcmp(dec, x, n) == 0, "%s: samples differ", what);
    CHECK(dec[n] == 0xA5, "%s: wrote past n", what);
    return rc == MARVIN_CODEC_OK ? len : 0;
}

static void test_roundtrip_all(void)
{
    static uint8_t lines[6][MARVIN_CODEC_MAX_N];
    const unsigned ns[] = {1, 3, 64, 65, 864, 4095};   /* the block edges, a PAL line, the maximum */
    char what[160];
    for (unsigned pred = 0; pred < MARVIN_CODEC_P_COUNT; pred++)
        for (unsigned fs = 0; fs < sizeof g_flag_sets / sizeof g_flag_sets[0]; fs++) {
            unsigned flags = g_flag_sets[fs];
            if ((flags & MARVIN_CODEC_F_SWITCH) && !switch_ok(pred))
                continue;
            for (unsigned bc = 0; bc <= 7; bc++)
                for (unsigned ni = 0; ni < sizeof ns / sizeof ns[0]; ni++) {
                    unsigned n = ns[ni];
                    if (bc != 2 && n != 864 && n != 65 && n != 1)
                        continue; /* keep the matrix small: all sizes at the default block */
                    for (int t = 0; t < 8; t++) {
                        marvin_codec_cfg cfg = {(uint8_t)pred, (uint8_t)flags, (uint8_t)bc};
                        for (unsigned y = 0; y < 3; y++)
                            gen_line(t, y, lines[y], n);
                        for (unsigned y = 1; y < 3; y++) {
                            snprintf(what, sizeof what, "pred %s flags %02x block %u n %u type %d",
                                     marvin_codec_pred_name(pred), flags, bc, n, t);
                            roundtrip(&cfg, lines[y], n, lines[y - 1], what);
                        }
                    }
                }
        }
}

/* Every line of the matrix stays within the bound; white noise must hit the raw block escape,
 * spikes in a flat line the per-sample escape, and their sizes are checked against the format. */
static void test_escapes(void)
{
    uint8_t x[864], buf[2000];
    size_t len;
    marvin_codec_cfg cfg = {MARVIN_CODEC_P_SV_Y1D, MARVIN_CODEC_F_KCLASS, 2};
    gen_line(0, 0, x, 864);
    CHECK(marvin_codec_encode(&cfg, x, 864, NULL, buf, sizeof buf, &len) == MARVIN_CODEC_OK, "noise");
    /* 14 blocks (13 x 64 + 32): each flag + raw = 4 + (864*8 + 14 + 7)/8 */
    CHECK(len == marvin_codec_bound(864, 2), "noise: %zu, expected the bound %zu", len,
          marvin_codec_bound(864, 2));
    CHECK(len == 4 + 866, "noise: bound arithmetic %zu", len);
    /* the bitstream after the header: block flag 1, then the raw bytes shifted by one bit */
    CHECK((buf[4] >> 7) == 1, "noise: first block flag must be raw");
    CHECK((uint8_t)((buf[4] << 1) | (buf[5] >> 7)) == x[0], "noise: raw byte 0");

    /* spikes: flat line with single far values must use the 20-bit escape and stay coded */
    for (unsigned i = 0; i < 864; i++)
        x[i] = (i % 50 == 25) ? 250 : 100;
    cfg.pred = MARVIN_CODEC_P_LEFT;
    cfg.flags = 0;
    CHECK(marvin_codec_encode(&cfg, x, 864, NULL, buf, sizeof buf, &len) == MARVIN_CODEC_OK, "spikes");
    CHECK(len < 864 / 2, "spikes should code well below raw: %zu", len);
    roundtrip(&cfg, x, 864, NULL, "spikes");

    /* raw line mode: header + the samples, verbatim */
    cfg.block_code = MARVIN_CODEC_BLOCK_RAWLINE;
    gen_line(1, 0, x, 864);
    CHECK(marvin_codec_encode(&cfg, x, 864, NULL, buf, sizeof buf, &len) == MARVIN_CODEC_OK, "rawline");
    CHECK(len == 868 && memcmp(buf + 4, x, 864) == 0, "rawline layout");
    roundtrip(&cfg, x, 864, NULL, "rawline");

    /* output too small: ENOSPC, never an overrun */
    uint8_t small[40 + 8];
    memset(small, 0xEE, sizeof small);
    cfg.block_code = 2;
    gen_line(0, 0, x, 864);
    CHECK(marvin_codec_encode(&cfg, x, 864, NULL, small, 40, &len) == MARVIN_CODEC_ENOSPC, "enospc");
    for (unsigned i = 40; i < sizeof small; i++)
        CHECK(small[i] == 0xEE, "encoder wrote past out_cap");
}

/* The trace (golden vectors for the HDL) must describe the same coding as the bitstream. */
typedef struct {
    unsigned n, bad;
    const uint8_t *x;
} trace_ctx;
static void trace_cb(void *u, const marvin_codec_trace *t)
{
    trace_ctx *c = (trace_ctx *)u;
    int e = (int)t->x - t->p;
    e = ((e + 128) & 255) - 128;
    unsigned z = e >= 0 ? (unsigned)(2 * e) : (unsigned)(-2 * e - 1);
    if (t->i != c->n || t->x != c->x[t->i] || z != t->z || t->k > 7 || t->cls > 3)
        c->bad++;
    c->n++;
}
static void test_trace(void)
{
    uint8_t a[864], b[864], buf[2000];
    size_t len;
    gen_line(7, 0, a, 864);
    gen_line(7, 1, b, 864);
    marvin_codec_cfg cfg = {MARVIN_CODEC_P_SV_Y2D, MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN | MARVIN_CODEC_F_SWITCH, 2};
    trace_ctx c = {0, 0, b};
    CHECK(marvin_codec_encode_trace(&cfg, b, 864, a, buf, sizeof buf, &len, trace_cb, &c) == 0, "trace");
    CHECK(c.n == 864 && c.bad == 0, "trace: %u samples, %u bad", c.n, c.bad);
    size_t len2;
    uint8_t buf2[2000];
    marvin_codec_encode(&cfg, b, 864, a, buf2, sizeof buf2, &len2);
    CHECK(len == len2 && memcmp(buf, buf2, len) == 0, "trace changes the output");
}

/* Per-line reset: a line's coding does not depend on what was coded before it (only on its own
 * samples and, for 2-D, the previous line); 1-D lines decode in any order. */
static void test_line_reset(void)
{
    enum { L = 12, N = 864 };
    static uint8_t img[L][N], enc[L][1000], enc2[1000], dec[N];
    size_t len[L], len2;
    marvin_codec_cfg cfg = {MARVIN_CODEC_P_SV_Y1D, MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN, 2};
    for (unsigned y = 0; y < L; y++) {
        gen_line(y % 8, y, img[y], N);
        CHECK(marvin_codec_encode(&cfg, img[y], N, NULL, enc[y], sizeof enc[y], &len[y]) == 0, "enc");
    }
    /* encode them again in reverse order with other lines in between: same bytes */
    for (int y = L - 1; y >= 0; y--) {
        uint8_t junk[N];
        gen_line(0, 99, junk, N);
        marvin_codec_encode(&cfg, junk, N, NULL, enc2, sizeof enc2, &len2);
        marvin_codec_encode(&cfg, img[y], N, NULL, enc2, sizeof enc2, &len2);
        CHECK(len2 == len[y] && memcmp(enc2, enc[y], len2) == 0, "line %d codes differently", y);
    }
    /* decode in reverse order, and after a corrupt line: exact */
    for (int y = L - 1; y >= 0; y--) {
        uint8_t bad[1000];
        memcpy(bad, enc[(y + 3) % L], sizeof bad);
        bad[20] ^= 0x5a;
        unsigned nd;
        marvin_codec_decode(bad, len[(y + 3) % L], NULL, 0, dec, N, &nd, NULL);
        CHECK(marvin_codec_decode(enc[y], len[y], NULL, 0, dec, N, &nd, NULL) == 0 && nd == N &&
                  memcmp(dec, img[y], N) == 0,
              "line %d after a corrupt one", y);
    }
    /* 2-D: decodes given the right previous line; ENOREF without one or with a wrong length */
    cfg.pred = MARVIN_CODEC_P_SV_Y2D;
    CHECK(marvin_codec_encode(&cfg, img[5], N, NULL, enc2, sizeof enc2, &len2) == MARVIN_CODEC_ENOREF,
          "2-D without prev must fail");
    CHECK(marvin_codec_encode(&cfg, img[5], N, img[4], enc2, sizeof enc2, &len2) == 0, "2-D enc");
    unsigned nd;
    CHECK(marvin_codec_decode(enc2, len2, NULL, 0, dec, N, &nd, NULL) == MARVIN_CODEC_ENOREF, "noref");
    CHECK(marvin_codec_decode(enc2, len2, img[4], N - 1, dec, N, &nd, NULL) == MARVIN_CODEC_ENOREF,
          "prev of another length");
    CHECK(marvin_codec_decode(enc2, len2, img[4], N, dec, N, &nd, NULL) == 0 &&
              memcmp(dec, img[5], N) == 0,
          "2-D decode");
}

static void test_header(void)
{
    uint8_t x[100], buf[300], dec[100];
    size_t len;
    unsigned nd;
    marvin_codec_hdr h;
    gen_line(1, 0, x, 100);
    marvin_codec_cfg cfg = {MARVIN_CODEC_P_SV_C_PAL, MARVIN_CODEC_F_RUN, 2};
    marvin_codec_encode(&cfg, x, 100, NULL, buf, sizeof buf, &len);
    CHECK(marvin_codec_peek(buf, len, &h) == 0 && h.version == 1 && h.pred == 4 && h.n == 100 &&
              h.flags == MARVIN_CODEC_F_RUN && h.block_code == 2,
          "peek");
    CHECK(buf[0] == 0x14 && buf[1] == (uint8_t)(2 << 5 | 4) && buf[2] == 100 && buf[3] == 0,
          "header bytes %02x %02x %02x %02x", buf[0], buf[1], buf[2], buf[3]);
    uint8_t t[300];
    memcpy(t, buf, len);
    t[0] = 0x24; /* version 2 */
    CHECK(marvin_codec_decode(t, len, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_EHDR, "version");
    memcpy(t, buf, len);
    t[3] |= 0x10; /* NEAR = 1: reserved in version 1 */
    CHECK(marvin_codec_decode(t, len, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_EHDR, "near");
    memcpy(t, buf, len);
    t[1] |= MARVIN_CODEC_F_REF; /* REF on a 1-D predictor */
    CHECK(marvin_codec_decode(t, len, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_EHDR, "ref");
    memcpy(t, buf, len);
    t[1] |= MARVIN_CODEC_F_RESERVED3;
    CHECK(marvin_codec_decode(t, len, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_EHDR, "reserved");
    memcpy(t, buf, len);
    t[1] |= MARVIN_CODEC_F_SWITCH; /* SWITCH on chroma */
    CHECK(marvin_codec_decode(t, len, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_EHDR, "switch");
    memcpy(t, buf, len);
    t[0] = 0x1c; /* predictor 12: reserved */
    CHECK(marvin_codec_decode(t, len, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_EHDR, "pred");
    CHECK(marvin_codec_decode(buf, len, NULL, 0, dec, 99, &nd, NULL) == MARVIN_CODEC_ENOSPC, "nospc");
    CHECK(marvin_codec_decode(buf, 3, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_ETRUNC, "short");
    CHECK(marvin_codec_decode(buf, len - 5, NULL, 0, dec, 100, &nd, NULL) == MARVIN_CODEC_ETRUNC &&
              nd < 100 && memcmp(dec, x, nd) == 0,
          "truncated: the first %u samples must still be exact", nd);
}

static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* Golden vector: freezes format version 1. If this changes, the format changed: bump the
 * version, update docs/reference/codec.md and the HDL test vectors. */
#define GOLDEN_CRC 0xd2df82fdu
#define GOLDEN_BYTES 2959u
static void test_golden(void)
{
    static uint8_t img[4][864], buf[4][1000];
    uint32_t c = 0;
    size_t total = 0;
    g_rng = 0xC0DEC0DEu;
    for (unsigned y = 0; y < 4; y++)
        gen_line(7, y, img[y], 864);
    const marvin_codec_cfg cfgs[] = {
        {MARVIN_CODEC_P_SV_Y2D, MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN | MARVIN_CODEC_F_SWITCH, 2},
        {MARVIN_CODEC_P_SV_C_PAL, MARVIN_CODEC_F_RUN, 2},
        {MARVIN_CODEC_P_MED, 0, 3},
        {MARVIN_CODEC_P_CVBS_1D, MARVIN_CODEC_F_KCLASS, 1},
    };
    for (unsigned k = 0; k < 4; k++) {
        size_t len;
        marvin_codec_encode(&cfgs[k], img[k], 864, k ? img[k - 1] : img[3], buf[k], 1000, &len);
        c ^= crc32(buf[k], len) + k;
        total += len;
    }
    printf("golden: %zu bytes, crc 0x%08x\n", total, c);
    CHECK(c == GOLDEN_CRC && total == GOLDEN_BYTES, "golden vector changed: 0x%08x %zu", c, total);
}

/* Corrupted input: bit flips, truncation, garbage. Never a crash or an overrun; the result is
 * either OK with n samples, or an error with n_out <= n and the rest set to 0x80. */
static void test_corrupt(void)
{
    enum { N = 864 };
    static uint8_t img[2][N], buf[2000], bad[2000 + 64], dec[N + 64];
    const marvin_codec_cfg cfgs[] = {
        {MARVIN_CODEC_P_SV_Y2D, MARVIN_CODEC_F_KCLASS | MARVIN_CODEC_F_RUN | MARVIN_CODEC_F_SWITCH, 2},
        {MARVIN_CODEC_P_SV_C_NTSC, MARVIN_CODEC_F_RUN, 0},
        {MARVIN_CODEC_P_LEFT, MARVIN_CODEC_F_RUN, 6},
        {MARVIN_CODEC_P_CVBS_2D, MARVIN_CODEC_F_KCLASS, 2},
    };
    long errors = 0, oks = 0;
    for (int iter = 0; iter < 8000; iter++) {
        const marvin_codec_cfg *cfg = &cfgs[iter % 4];
        int t = (iter / 4) % 8;
        gen_line(t, 0, img[0], N);
        gen_line(t, 1, img[1], N);
        size_t len;
        if (marvin_codec_encode(cfg, img[1], N, img[0], buf, sizeof buf, &len))
            continue;
        size_t blen = len;
        memcpy(bad, buf, len);
        int mode = iter % 5;
        if (mode == 0) { /* flip 1..8 bits (keep the header mostly) */
            int f = 1 + (int)(rnd() % 8);
            for (int j = 0; j < f; j++) {
                size_t pos = 2 + rnd() % (len - 2);
                bad[pos] ^= (uint8_t)(1u << (rnd() % 8));
            }
        } else if (mode == 1) { /* truncate */
            blen = rnd() % len;
        } else if (mode == 2) { /* garbage payload after a valid header */
            for (size_t j = 4; j < len; j++)
                bad[j] = (uint8_t)rnd();
        } else if (mode == 3) { /* all-zero / all-one payload: escapes, long unary runs */
            memset(bad + 4, (iter & 8) ? 0xff : 0x00, len - 4);
        } else { /* random header too */
            for (size_t j = 0; j < 4; j++)
                bad[j] = (uint8_t)rnd();
            bad[0] = (uint8_t)(0x10 | (bad[0] & 15));
            bad[3] &= 0x0f;
        }
        /* the decoder gets an exact-size heap copy so ASan sees any read past len */
        uint8_t *in = (uint8_t *)malloc(blen ? blen : 1);
        memcpy(in, bad, blen);
        memset(dec, 0xA5, sizeof dec);
        unsigned nd = 12345;
        size_t used = 0;
        marvin_codec_hdr h;
        int hr = marvin_codec_peek(in, blen, &h);
        unsigned cap = N;
        int rc = marvin_codec_decode(in, blen, img[0], N, dec, cap, &nd, &used);
        free(in);
        CHECK(used <= blen, "consumed %zu > len %zu", used, blen);
        for (unsigned j = cap; j < sizeof dec; j++)
            if (dec[j] != 0xA5) {
                CHECK(0, "decoder wrote past out_cap (iter %d)", iter);
                break;
            }
        if (rc == 0) {
            oks++;
            CHECK(hr == 0 && nd == h.n, "ok but n_out %u", nd);
        } else {
            errors++;
            CHECK(nd <= cap, "n_out %u", nd);
            if (hr == 0 && h.n <= cap && rc != MARVIN_CODEC_ENOSPC)
                for (unsigned j = nd; j < h.n; j++)
                    if (dec[j] != 0x80) {
                        CHECK(0, "rest not 0x80 (iter %d rc %d)", iter, rc);
                        break;
                    }
            if (mode == 1 && hr == 0 && h.n == N)
                CHECK(memcmp(dec, img[1], nd) == 0, "truncated: first %u not exact", nd);
        }
    }
    printf("corrupt: %ld decoded (silently wrong is possible: the USB packets carry a CRC), "
           "%ld errors\n", oks, errors);
}


/* headerless bodies (acap) and the block-interleaved lane sets: equal to the per-lane streams cut at
 * their blocks; ENOREF on a 2-D lane leaves the other lanes decodable; corrupt input is safe */
static void test_body_ilv(void)
{
    static uint8_t a[4][864], b[4][864], buf[8192], buf2[8192], dec[3][864 + 8];
    for (unsigned t = 0; t < 8; t++) {
        g_rng = 1000 + t;
        for (unsigned y = 0; y < 4; y++)
            gen_line((int)t, y, a[y], 864);
        /* body == the coded line without its 4-byte header; force_raw: every block raw */
        for (unsigned fr = 0; fr < 2; fr++) {
            marvin_codec_cfg c = {MARVIN_CODEC_P_MED, (uint8_t)(fr ? MARVIN_CODEC_ENC_FORCE_RAW : 0), 1};
            size_t l1, l2;
            CHECK(marvin_codec_encode(&c, a[1], 864, a[0], buf, sizeof buf, &l1) == 0, "body: encode");
            CHECK(marvin_codec_encode_body(&c, a[1], 864, a[0], buf2, sizeof buf2, &l2, NULL, NULL) == 0, "body");
            CHECK(l2 + 4 == l1 && memcmp(buf + 4, buf2, l2) == 0, "body: equals the line minus its header");
            if (fr)
                CHECK(l2 == marvin_codec_body_bound(864, 1), "force_raw: exactly the bound (%zu)", l2);
            marvin_codec_hdr h;
            CHECK(marvin_codec_peek(buf, l1, &h) == 0, "body: peek");
            unsigned nd;
            size_t used;
            CHECK(marvin_codec_decode_body(&h, buf2, l2, a[0], 864, dec[0], 864, &nd, &used) == 0 && nd == 864 &&
                      used == l2 && memcmp(dec[0], a[1], 864) == 0, "body: decode");
        }
        /* interleaved: lanes Y (MED or LEFT), C (LS4 PAL), a third lane (LEFT) */
        for (unsigned nl = 1; nl <= 3; nl++) {
            for (unsigned twod = 0; twod < 2; twod++) {
                marvin_codec_cfg c[3] = {{(uint8_t)(twod ? MARVIN_CODEC_P_MED : MARVIN_CODEC_P_LEFT), 0, 1},
                                      {MARVIN_CODEC_P_SV_C_PAL, 0, 1},
                                      {MARVIN_CODEC_P_LEFT, MARVIN_CODEC_F_KCLASS, 1}};
                unsigned n = 100 + t * 97;
                const uint8_t *x[3] = {a[1], b[0], a[3]}, *pv[3] = {a[0], NULL, NULL};
                for (unsigned i = 0; i < 864; i++)
                    b[0][i] = (uint8_t)(a[2][i] ^ (uint8_t)(i * 13));
                size_t len;
                int rc = marvin_codec_encode_ilv(c, nl, x, n, pv, buf, sizeof buf, &len);
                CHECK(rc == 0, "ilv: encode %d", rc);
                CHECK(len <= marvin_codec_ilv_bound(nl, n, 1), "ilv: bound");
                /* bit length = sum of the per-lane bodies' bit lengths (bodies padded, so compare bytes
                 * only loosely): every lane's body decodes on its own too */
                size_t sum = 0;
                for (unsigned l = 0; l < nl; l++) {
                    size_t bl;
                    marvin_codec_encode_body(&c[l], x[l], n, pv[l], buf2, sizeof buf2, &bl, NULL, NULL);
                    sum += bl;
                }
                CHECK(len <= sum && len + nl > sum, "ilv: length %zu vs bodies %zu", len, sum);
                marvin_codec_hdr h[3];
                unsigned pn[3] = {n, 0, 0}, done[3];
                for (unsigned l = 0; l < nl; l++) {
                    h[l].version = 1;
                    h[l].pred = c[l].pred;
                    h[l].flags = c[l].flags | (marvin_codec_pred_is_2d(c[l].pred) == 1 ? MARVIN_CODEC_F_REF : 0);
                    h[l].block_code = 1;
                    h[l].n = n;
                    h[l].near_ = 0;
                }
                uint8_t *o[3] = {dec[0], dec[1], dec[2]};
                size_t used;
                memset(dec, 0xA5, sizeof dec);
                rc = marvin_codec_decode_ilv(h, nl, buf, len, pv, pn, o, 864, done, &used);
                CHECK(rc == 0 && used == len, "ilv: decode rc %d used %zu/%zu", rc, used, len);
                for (unsigned l = 0; l < nl; l++)
                    CHECK(done[l] == n && memcmp(dec[l], x[l], n) == 0 && dec[l][n] == 0xA5, "ilv: lane %u", l);
                if (twod) {
                    /* no reference for lane 0: ENOREF, the other lanes still come out right */
                    rc = marvin_codec_decode_ilv(h, nl, buf, len, NULL, NULL, o, 864, done, &used);
                    CHECK(rc == MARVIN_CODEC_ENOREF, "ilv: noref rc %d", rc);
                    for (unsigned l = 1; l < nl; l++)
                        CHECK(memcmp(dec[l], x[l], n) == 0, "ilv: lane %u without lane 0's reference", l);
                }
                /* corrupt: flips and truncation never crash or overrun */
                for (unsigned k = 0; k < 200; k++) {
                    memcpy(buf2, buf, len);
                    size_t cl = k % 5 == 0 ? rnd() % (len + 1) : len;
                    for (unsigned f = 0; f < 1 + k % 4 && cl; f++)
                        buf2[rnd() % cl] ^= (uint8_t)(1u << (rnd() % 8));
                    rc = marvin_codec_decode_ilv(h, nl, buf2, cl, pv, pn, o, 864, done, &used);
                    CHECK(used <= cl, "ilv corrupt: consumed past the input");
                    for (unsigned l = 0; l < nl; l++)
                        CHECK(dec[l][864] == 0xA5 || n == 864, "ilv corrupt: overrun");
                }
            }
        }
    }
}

int main(void)
{
    test_roundtrip_all();
    test_escapes();
    test_trace();
    test_line_reset();
    test_header();
    test_golden();
    test_corrupt();
    test_body_ilv();
    printf("%ld checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
