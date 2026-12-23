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

/* dv_half: a tape played at half speed (every frame twice, the audio slowed down 2:1) comes out as
 * it plays at normal speed; and dv_audio_insert(), which writes its audio. */

#include "dv_half.h"
#include "dv_error.h"
#include "dv_subcode.h"

#include <math.h>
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

#define MAXLEN (DV_SEQ_COUNT_PAL * DV_SEQ_SIZE)
#define W 0.05      /* the tone, radians per sample at normal speed (380 Hz) */
#define AMP 12000

typedef struct { int pal, rate, bits, chans; } fmt_t;
static const fmt_t PAL48 = { 1, 48000, 16, 2 }, NTSC48 = { 0, 48000, 16, 2 }, PAL32 = { 1, 32000, 12, 4 };

static size_t flen(const fmt_t *f) { return (size_t)(f->pal ? DV_SEQ_COUNT_PAL : DV_SEQ_COUNT_NTSC) * DV_SEQ_SIZE; }
static int bcd(int v) { return v / 10 * 16 + v % 10; }

/* Tape frame k; speed the AAUX speed byte, ff the VAUX FF flag. Without audio (zeros). */
static void make_frame(uint8_t *f, const fmt_t *fm, int k, int speed, int ff, int tc)
{
    int nseq = fm->pal ? DV_SEQ_COUNT_PAL : DV_SEQ_COUNT_NTSC, fps = fm->pal ? 25 : 30;
    memset(f, 0xff, flen(fm));
    for (int si = 0; si < nseq; si++) {
        int vdbn = 0, adbn = 0;
        for (int b = 0; b < 150; b++) {
            uint8_t *p = f + si * DV_SEQ_SIZE + b * 80;
            int sct = b == 0 ? 0 : b < 3 ? 1 : b < 6 ? 2 : (b - 6) % 16 == 0 ? 3 : 4;
            int dbn = b == 0 ? 0 : b < 3 ? b - 1 : b < 6 ? b - 3 : sct == 3 ? adbn++ : vdbn++;
            p[0] = (uint8_t)((sct << 5) | 0x1F);
            p[1] = (uint8_t)((si << 4) | 7);
            p[2] = (uint8_t)dbn;
            if (sct == 0) {
                p[3] = fm->pal ? 0xbf : 0x3f;
            } else if (sct == 1 && tc) {
                uint8_t t[5] = { DV_PACK_TIMECODE, (uint8_t)bcd(k % fps), (uint8_t)bcd(k / fps % 60),
                                 (uint8_t)bcd(k / fps / 60 % 60), 1 };
                memcpy(p + 6, t, 5);
            } else if (sct == 2) {
                uint8_t c[5] = { DV_PACK_VAUX_SOURCE_CTRL, 0x0f, 0xc8, (uint8_t)(ff ? 0xfd : 0x7d), 0xff };
                memcpy(p + 3 + 5 * 4, c, 5);
            } else if (sct == 3) {
                int fc = fm->rate == 48000 ? 0 : fm->rate == 44100 ? 1 : 2;
                uint8_t s[5] = { DV_PACK_AAUX_SOURCE, 0xc0, (uint8_t)(fm->bits == 12 ? 0x10 : 0),
                                 (uint8_t)(0xc0 | (fm->pal ? 0x20 : 0) | (fm->chans == 4 ? 2 : 0)),
                                 (uint8_t)(0xc0 | fc << 3 | (fm->bits == 12)) };
                uint8_t c[5] = { DV_PACK_AAUX_SOURCE_CTRL, 0x0f, 0xcf, (uint8_t)speed, 0xff };
                memcpy(p + 3, (si + dbn) % 2 ? s : c, 5);
                memset(p + 8, 0, 72);
            } else {
                p[3] = 0x09;
                for (int i = 4; i < 80; i++)
                    p[i] = (uint8_t)(k * 37 + si * 11 + b * 7 + i);
            }
        }
    }
}

static int put_tone(uint8_t *f, const fmt_t *fm, long *at, double w, int n)
{
    static dv_audio_pcm_t p;
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.sample_rate = fm->rate;
    p.four_channel = fm->chans == 4;
    p.pair1_samples = n;
    p.pair2_samples = p.four_channel ? n : 0;
    for (int i = 0; i < n; i++, ++*at) {
        p.pair1[2 * i] = (int16_t)lrint(AMP * sin(w * *at));
        p.pair1[2 * i + 1] = (int16_t)lrint(AMP / 2 * sin(w * *at));
        p.pair2[2 * i] = (int16_t)lrint(AMP * cos(w * *at));
        p.pair2[2 * i + 1] = (int16_t)(p.pair2[2 * i] / 3);
    }
    return dv_audio_insert(f, flen(fm), &p);
}

/* ---- what comes out ---- */

#define MAXOUT 64
static struct { int n; uint8_t *f[MAXOUT]; size_t len[MAXOUT]; } g_o;

static void collect(void *user, const uint8_t *f, size_t len)
{
    (void)user;
    if (g_o.n >= MAXOUT) return;
    g_o.f[g_o.n] = malloc(len);
    memcpy(g_o.f[g_o.n], f, len);
    g_o.len[g_o.n++] = len;
}
static void drop_out(void)
{
    for (int i = 0; i < g_o.n; i++) free(g_o.f[i]);
    g_o.n = 0;
}

static uint8_t g_f[2 * MAXOUT][MAXLEN];

/* The deck at half speed: g_f[2k], g_f[2k+1] = tape frame k. */
static void make_slow(const fmt_t *fm, int frames, int tc)
{
    long at = 0;
    int lo = 0, hi = 0;
    dv_audio_sample_range(fm->pal, fm->rate, fm->bits, &lo, &hi);
    int nominal = fm->pal ? fm->rate / 25 : (int)(fm->rate * 1001.0 / 30000 + 0.5);
    for (int i = 0; i < 2 * frames; i++) {
        make_frame(g_f[i], fm, i / 2, 0x90, i & 1, tc);
        CHECK(put_tone(g_f[i], fm, &at, W / 2, nominal + (i % 3) - 1) == 0, "tone in");
    }
}

static int video_is(const uint8_t *f, const fmt_t *fm, int k)
{
    static uint8_t want[MAXLEN];
    make_frame(want, fm, k, 0xa0, 1, 1);
    for (size_t o = 0; o < flen(fm); o += 80) {
        size_t b = o / 80 % 150;
        if ((b < 6 || (b - 6) % 16) && b > 2 && memcmp(f + o, want + o, 80) != 0)
            return 0;
    }
    return 1;
}

static int speed_of(const uint8_t *f)
{
    return f[6 * 80 + 3] == DV_PACK_AAUX_SOURCE_CTRL ? f[6 * 80 + 6] : f[DV_SEQ_SIZE + 6 * 80 + 6];
}

static void test_insert(const fmt_t *fm, const char *what)
{
    static uint8_t f[MAXLEN], g[MAXLEN];
    static dv_audio_pcm_t a, b;
    int lo, hi;
    CHECK(dv_audio_sample_range(fm->pal, fm->rate, fm->bits, &lo, &hi) == 0 && lo < hi, what);
    for (int n = lo; n <= hi; n += hi - lo) {
        long at = 5;
        make_frame(f, fm, 3, 0xa0, 1, 1);
        CHECK(put_tone(f, fm, &at, W, n) == 0, what);
        CHECK(dv_audio_extract(f, flen(fm), &a) == 0 && a.valid && a.pair1_samples == n &&
              a.four_channel == (fm->chans == 4), what);
        int worst = 0;
        for (int i = 0; i < n; i++) {
            int e = abs(a.pair1[2 * i] - (int)lrint(AMP * sin(W * (5 + i))));
            if (a.four_channel) e += abs(a.pair2[2 * i] - (int)lrint(AMP * cos(W * (5 + i))));
            if (e > worst) worst = e;
        }
        CHECK(worst <= (fm->bits == 12 ? 2 * 16 : 0), what);    /* the 12-bit code's step at this level: 32 */
        memcpy(g, f, sizeof(g));
        CHECK(dv_audio_insert(g, flen(fm), &a) == 0 && memcmp(f, g, flen(fm)) == 0, "extract, insert: the same frame");
        CHECK(dv_audio_extract(g, flen(fm), &b) == 0 && memcmp(&a, &b, sizeof(a)) == 0, what);
    }
    a.pair1_samples = hi + 1;
    CHECK(dv_audio_insert(g, flen(fm), &a) == -1, "too many samples");
}

static void test_slow(const fmt_t *fm, const char *what)
{
    enum { N = 20 };
    dv_half_t h;
    memset(&h, 0, sizeof(h));
    make_slow(fm, N, 1);
    for (int i = 0; i < 2 * N; i++)
        dv_half_push(&h, g_f[i], flen(fm), collect, NULL);
    CHECK(g_o.n == N && h.pairs == N && !h.singles && !h.passed && dv_half_slow(&h), what);
    static dv_audio_pcm_t p;
    long at = 0;
    double worst = 0;
    int nominal = fm->pal ? fm->rate / 25 : (int)(fm->rate * 1001.0 / 30000 + 0.5);
    for (int k = 0; k < g_o.n; k++) {
        dv_frame_errors_t e;
        dv_frame_info_t in;
        CHECK(video_is(g_o.f[k], fm, k), "the tape's video, FF flag as in a normal play");
        CHECK(speed_of(g_o.f[k]) == 0xa0, "normal speed");
        dv_subcode_parse_frame(g_o.f[k], g_o.len[k], &in);
        CHECK(in.timecode.valid && in.timecode.frame == k % (fm->pal ? 25 : 30), "timecode");
        dv_error_analyze(g_o.f[k], g_o.len[k], &e);
        CHECK(!e.frame_error, "no errors");
        CHECK(dv_audio_extract(g_o.f[k], g_o.len[k], &p) == 0 && p.valid &&
              abs(p.pair1_samples - nominal) <= 1, "samples of one frame");
        /* the tone at its own pitch and level, without a break, late by half the filter */
        for (int i = 0; i < p.pair1_samples; i++, at++) {
            if (at < DV_HALF_TAPS) continue;
            double t = W * (at - DV_HALF_TAPS / 2 / 2.0);
            double err = fabs(p.pair1[2 * i] - AMP * sin(t));
            if (fm->chans == 4) err = fmax(err, fabs(p.pair2[2 * i] - AMP * cos(t)));
            if (err > worst) worst = err;
        }
    }
    printf("%s: %ld samples, worst error %.1f of %d\n", what, at, worst, AMP);
    CHECK(worst < (fm->bits == 12 ? 60 : 12), "the audio of a normal play");
    drop_out();
    dv_half_free(&h);
}

static int audio_errors(const uint8_t *f, size_t len)
{
    dv_frame_errors_t e;
    dv_error_analyze(f, len, &e);
    return (int)e.audio_err;
}

static void test_damage(void)
{
    const fmt_t *fm = &PAL48;
    dv_half_t h;
    memset(&h, 0, sizeof(h));
    make_slow(fm, 6, 1);
    /* the stream begins with the second copy of frame 0; a video block of frame 1 is damaged in one
     * copy, an audio block of frame 2; a copy of frame 3 is lost; frame 4 whole */
    g_f[3][7 * 80 + 3] = 0xf9;
    memset(g_f[3] + 7 * 80 + 4, 0, 76);
    for (int i = 0; i < 72; i++) g_f[4][22 * 80 + 8 + i] = (i & 1) ? 0 : 0x80;
    for (int i = 1; i < 12; i++)
        if (i != 7 && i != 8 && i != 9)
            dv_half_push(&h, g_f[i], MAXLEN, collect, NULL);
    CHECK(g_o.n == 4, "frames 1, 2, 3, 5: half a frame at the start is none");
    CHECK(g_o.n == 4 && video_is(g_o.f[0], fm, 1), "the damaged block comes from the other copy");
    CHECK(g_o.n == 4 && audio_errors(g_o.f[0], MAXLEN) == 0 && audio_errors(g_o.f[1], MAXLEN) == 1,
          "a damaged audio block stays one");
    CHECK(g_o.n == 4 && video_is(g_o.f[2], fm, 3) && audio_errors(g_o.f[2], MAXLEN) == 108 &&
          speed_of(g_o.f[2]) == 0xa0, "one copy lost: the video, the audio marked");
    CHECK(g_o.n == 4 && video_is(g_o.f[3], fm, 5) && audio_errors(g_o.f[3], MAXLEN) == 0, "in step again");
    CHECK(h.singles == 1 && h.pairs == 3, "counts");
    drop_out();
    dv_half_free(&h);
}

static void test_pairs_without_timecode(void)
{
    dv_half_t h;
    memset(&h, 0, sizeof(h));
    make_slow(&NTSC48, 5, 0);
    for (int i = 0; i < 10; i++)
        if (i != 4)
            dv_half_push(&h, g_f[i], flen(&NTSC48), collect, NULL);
    /* by the video: 2 pairs, then 5 alone is not taken for 6's twin. (No timecode and all video
     * the same is not told apart, test frames differ.) */
    CHECK(h.pairs >= 3, "twins by their video");
    drop_out();
    dv_half_free(&h);
}

/* Played at normal speed: every frame as it is; a deck standing still is seen as such. */
static void test_normal(void)
{
    dv_half_t h;
    memset(&h, 0, sizeof(h));
    long at = 0;
    for (int i = 0; i < 10; i++) {
        make_frame(g_f[i], &PAL48, i, 0xa0, 1, 1);
        put_tone(g_f[i], &PAL48, &at, W, 1920);
        dv_half_push(&h, g_f[i], MAXLEN, collect, NULL);
    }
    dv_half_flush(&h, 1, collect, NULL);
    CHECK(g_o.n == 10 && !dv_half_slow(&h), "every frame");
    for (int i = 0; i < g_o.n; i++)
        CHECK(memcmp(g_o.f[i], g_f[i], MAXLEN) == 0, "unchanged");
    drop_out();
    for (int i = 0; i < 40; i++)
        dv_half_push(&h, g_f[9], MAXLEN, collect, NULL);
    CHECK(g_o.n > 5, "a still frame goes on arriving");
    drop_out();
    uint8_t junk[100] = { 0 };
    dv_half_push(&h, junk, sizeof(junk), collect, NULL);
    CHECK(g_o.n >= 1 && g_o.len[g_o.n - 1] == sizeof(junk), "no whole frame: passed on");
    drop_out();
    dv_half_free(&h);
}

int main(void)
{
    test_insert(&PAL48, "PAL 48 kHz 16 bit");
    test_insert(&NTSC48, "NTSC 48 kHz 16 bit");
    test_insert(&PAL32, "PAL 32 kHz 12 bit 4 channels");
    test_slow(&PAL48, "PAL 48 kHz");
    test_slow(&NTSC48, "NTSC 48 kHz");
    test_slow(&PAL32, "PAL 32 kHz 4 channels");
    test_damage();
    test_pairs_without_timecode();
    test_normal();
    printf(g_failures ? "%d FAILED\n" : "dv_half: all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
