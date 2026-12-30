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

/* acap's line coder (marvin_acapline): round trips, golden vectors of an independent model, and damaged input.
 * Arguments: none (ctest, short), --fuzz N (N rounds of the fuzz part; for a sanitizer build), --speed. */

#include "marvin_acapline.h"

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

static uint32_t g_rng = 20261222;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

#define N 1440
#define CAP MARVIN_ACAPLINE_BOUND(MARVIN_ACAPLINE_MAX)

/* a second model, written from the format's text alone: bits as characters */
static size_t model(const uint8_t *x, unsigned n, uint8_t *out)
{
    static char bits[MARVIN_ACAPLINE_MAX * 20 + 8];
    size_t nb = 0;
    int A[2] = { 512, 512 }, prev[3] = { 128, 128, 128 };
    for (unsigned i = 0; i < n; i++) {
        int c = i % 2 ? 0 : 1 + (i % 4) / 2;
        int e = x[i] - prev[c];
        if (e > 127)
            e -= 256;
        if (e < -128)
            e += 256;
        prev[c] = x[i];
        int z = e >= 0 ? 2 * e : -2 * e - 1, *a = &A[c ? 1 : 0], k = 0;
        for (int b = 8; b <= 14; b++)
            if (*a >= 1 << b)
                k = b - 7;
        int q = z / (1 << k), len = 8;
        for (int j = 0; j < (q < 12 ? q : 12); j++)
            bits[nb++] = 0;
        if (q < 12) {
            bits[nb++] = 1;
            len = k;
        }
        for (int j = len - 1; j >= 0; j--)
            bits[nb++] = (char)(z >> j & 1);
        *a += 16 * z - *a / 8;
    }
    while (nb % 8)
        bits[nb++] = 0;
    for (size_t i = 0; i < nb / 8; i++) {
        out[i] = 0;
        for (int j = 0; j < 8; j++)
            out[i] = (uint8_t)(out[i] << 1 | bits[8 * i + j]);
    }
    return nb / 8;
}

/* kind 0 flat, 1 smooth + small noise, 2 uniform noise, 3 impulses, 4 extremes, 5 a ramp per component */
static void gen(uint8_t *x, unsigned n, unsigned kind)
{
    int v[3] = { (int)(rnd() & 255), 128, 128 };
    for (unsigned i = 0; i < n; i++) {
        int c = i % 2 ? 0 : 1 + (i % 4) / 2;
        switch (kind) {
        case 0: x[i] = i & 1 ? 16 : 128; break;
        case 1:
            v[c] += (int)(rnd() % 7) - 3;
            v[c] = v[c] < 1 ? 1 : v[c] > 254 ? 254 : v[c];
            x[i] = (uint8_t)v[c];
            break;
        case 2: x[i] = (uint8_t)rnd(); break;
        case 3: x[i] = rnd() % 40 ? (i & 1 ? 100 : 128) : (uint8_t)rnd(); break;
        case 4: x[i] = i / 4 % 2 ? 255 : 0; break;
        default: x[i] = (uint8_t)(i / 4 * (1 + (unsigned)c)); break;
        }
    }
}

static void test_round_trip(void)
{
    static uint8_t x[MARVIN_ACAPLINE_MAX], c[CAP], m[CAP], y[MARVIN_ACAPLINE_MAX + 1];
    size_t biggest = 0;
    for (unsigned t = 0; t < 600; t++) {
        unsigned n = t % 3 ? N : 1 + rnd() % MARVIN_ACAPLINE_MAX, kind = t % 6;
        gen(x, n, kind);
        size_t len = 0;
        CHECK(marvin_acapline_encode(x, n, c, sizeof(c), &len) == MARVIN_ACAPLINE_OK, "encode");
        CHECK(len <= MARVIN_ACAPLINE_BOUND(n), "the bound holds");
        size_t ml = model(x, n, m);
        CHECK(ml == len && !memcmp(c, m, len), "equal to the second model, bit for bit");
        y[n] = 0xa5;
        CHECK(marvin_acapline_decode(c, len, y, n) == MARVIN_ACAPLINE_OK && !memcmp(x, y, n), "round trip");
        CHECK(y[n] == 0xa5, "nothing written past the line");
        if (n == N && len > biggest)
            biggest = len;
        /* no room: refused, nothing written past cap */
        uint8_t keep = c[len - 1];
        size_t l2;
        c[len - 1] = 0x5a;
        CHECK(marvin_acapline_encode(x, n, c, len - 1, &l2) == MARVIN_ACAPLINE_EINVAL && c[len - 1] == 0x5a, "no room");
        c[len - 1] = keep;
    }
    printf("  round trips; the largest 1440-byte line %zu bytes\n", biggest);
    /* flat: every z = 0 but the first two; k falls to 0, then one bit a sample */
    gen(x, N, 0);
    size_t len;
    marvin_acapline_encode(x, N, c, sizeof(c), &len);
    CHECK(len >= N / 8 && len < N / 8 + 40, "flat line: about one bit a sample");
}

/* damaged input: lengths, padding, impossible codes */
static void test_damage(void)
{
    uint8_t x[N], y[N], c[CAP + 8];
    size_t len;
    gen(x, N, 1);
    marvin_acapline_encode(x, N, c, CAP, &len);
    CHECK(marvin_acapline_decode(c, len - 1, y, N) == MARVIN_ACAPLINE_ETRUNC, "a byte short");
    CHECK(marvin_acapline_decode(c, len - 30, y, N) == MARVIN_ACAPLINE_ETRUNC, "30 bytes short");
    CHECK(marvin_acapline_decode(c, 0, y, N) == MARVIN_ACAPLINE_ETRUNC, "no bytes");
    c[len] = 0;
    CHECK(marvin_acapline_decode(c, len + 1, y, N) == MARVIN_ACAPLINE_ETAIL, "a byte over");
    CHECK(marvin_acapline_decode(c, len, y, N - 1) != MARVIN_ACAPLINE_OK, "a line shorter than coded");
    CHECK(marvin_acapline_decode(c, len, y, 0) == MARVIN_ACAPLINE_EINVAL, "n = 0");
    CHECK(marvin_acapline_decode(c, len, y, MARVIN_ACAPLINE_MAX + 1) == MARVIN_ACAPLINE_EINVAL, "n too large");
    CHECK(marvin_acapline_decode(NULL, len, y, N) == MARVIN_ACAPLINE_EINVAL, "NULL");
    /* one sample, value 128: z = 0, k = 2 (A = 512): 1 00 + 5 bits of padding */
    uint8_t one = 128, p;
    marvin_acapline_encode(&one, 1, c, CAP, &len);
    CHECK(len == 1 && c[0] == 0x80, "one sample: 100 00000");
    for (unsigned b = 0; b < 5; b++) {
        uint8_t d = (uint8_t)(0x80 | 1u << b);
        CHECK(marvin_acapline_decode(&d, 1, &p, 1) == MARVIN_ACAPLINE_ETAIL, "padding bits must be zero");
    }
    /* z above 255: only a decoder can meet it (k = 7, q >= 2): 40 samples of z = 255 first (k rises to 7) */
    uint8_t line[41];
    for (unsigned i = 0; i < 40; i++) {
        /* the encoder's own codes for z = 255 (e = -128: x flips between v and v + 128) */
        line[i] = (uint8_t)(128 + 128 * (1 + (i / (i & 1 ? 2 : 4)) % 2));
    }
    size_t cl = 0;
    CHECK(marvin_acapline_encode(line, 40, c, CAP, &cl) == MARVIN_ACAPLINE_OK, "z = 255 throughout");
    unsigned l40 = (unsigned)cl & 0xffu;    /* 100 bytes at most */
    if (!l40)
        return;
    /* the 41st: find the code position by decoding one more sample from set bits patterns: 0001 + 7 bits
     * (q = 3, k = 7: z = 384 + ...) at each possible bit offset of the last byte */
    int seen = 0;
    for (unsigned off = 0; off < 8; off++) {
        uint8_t d[CAP];
        memcpy(d, c, l40);
        memset(d + l40, 0, 8);
        unsigned at = (l40 - 1) * 8 + off + 3;   /* the '1' of 0001 */
        d[at / 8] |= (uint8_t)(0x80 >> at % 8);
        for (unsigned l = l40; l < l40 + 3; l++)
            seen |= marvin_acapline_decode(d, l, line, 41) == MARVIN_ACAPLINE_ECODE;
    }
    CHECK(seen, "a code above 255 is refused");
}

/* Random damage and random bytes: any result but a crash (heap blocks of the exact size, so a sanitizer
 * sees an access outside them). A result of OK must encode back to the same bytes: one bitstream per line. */
static void test_fuzz(unsigned rounds)
{
    static uint8_t x[MARVIN_ACAPLINE_MAX], c[CAP + 64], e[CAP];
    unsigned ok = 0, bad = 0;
    for (unsigned t = 0; t < rounds; t++) {
        unsigned n = t & 1 ? N : 1 + rnd() % MARVIN_ACAPLINE_MAX;
        size_t len = 0;
        if (t % 4 == 3) {
            len = rnd() % (CAP + 1);
            unsigned mask = rnd() | rnd();
            for (size_t i = 0; i < len; i++)
                c[i] = (uint8_t)(rnd() & (mask >> (i & 3) * 8));
        } else {
            gen(x, n, rnd() % 6);
            marvin_acapline_encode(x, n, c, CAP, &len);
            for (unsigned k = rnd() % 4; k; k--)
                c[rnd() % len] ^= (uint8_t)(1u << (rnd() & 7));
            unsigned how = rnd() % 8;
            if (how == 0)
                len -= rnd() % len;
            else if (how == 1)
                for (unsigned k = 1 + rnd() % 60; k; k--)
                    c[len++] = (uint8_t)rnd();
            if (how == 2)
                n = 1 + rnd() % MARVIN_ACAPLINE_MAX;
        }
        uint8_t *in = malloc(len ? len : 1), *y = malloc(n);
        memcpy(in, c, len);
        int rc = marvin_acapline_decode(in, len, y, n);
        if (rc == MARVIN_ACAPLINE_OK) {
            size_t el = 0;
            ok++;
            if (marvin_acapline_encode(y, n, e, sizeof(e), &el) != 0 || el != len || memcmp(e, in, len)) {
                /* an escape used for a z that has a shorter code decodes too: same samples, other bytes */
                uint8_t *y2 = malloc(n);
                CHECK(marvin_acapline_decode(e, el, y2, n) == MARVIN_ACAPLINE_OK && !memcmp(y, y2, n), "re-encoded");
                free(y2);
            }
        } else {
            bad++;
        }
        free(in);
        free(y);
    }
    printf("  fuzz: %u lines, %u refused, %u decodable\n", rounds, bad, ok);
    CHECK(bad > rounds / 4 && ok > rounds / 20, "both kinds occurred");
}

static void speed(void)
{
    enum { L = 500 };
    static uint8_t x[L][N], c[L][CAP], y[N];
    static size_t len[L];
    static const char *name[] = { "flat", "smooth", "uniform noise" };
    for (unsigned k = 0; k < 3; k++) {
        size_t tot = 0;
        for (unsigned i = 0; i < L; i++) {
            gen(x[i], N, k);
            marvin_acapline_encode(x[i], N, c[i], CAP, &len[i]);
            tot += len[i];
        }
        struct timespec a, b;
        unsigned reps = 0;
        double s;
        clock_gettime(CLOCK_MONOTONIC, &a);
        do {
            for (unsigned i = 0; i < L; i++)
                if (marvin_acapline_decode(c[i], len[i], y, N))
                    g_failures++;
            reps++;
            clock_gettime(CLOCK_MONOTONIC, &b);
            s = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        } while (s < 0.5);
        double mc = (double)reps * L * N / s / 1e6;
        printf("  decoder, %s (%zu bytes a line): %.0f M samples/s, %.1fx what the stream needs (20.7 M)\n", name[k],
               tot / L, mc, mc / 20.7);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--speed")) {
        speed();
        return g_failures != 0;
    }
    test_round_trip();
    test_damage();
    test_fuzz(argc > 2 && !strcmp(argv[1], "--fuzz") ? (unsigned)strtoul(argv[2], NULL, 0) : 20000);
    if (g_failures) {
        printf("test_marvin_acapline: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_acapline: all passed\n");
    return 0;
}
