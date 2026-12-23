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

/* dv_slow: a tape played in slow motion comes out as it plays at normal speed, both ways decks do it:
 * the sound slowed down 2:1 (Sony), or every frame repeated whole 3 to 16 times (Canon, Panasonic);
 * and dv_audio_insert(), which writes the audio. */

#include "dv_slow.h"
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
                uint8_t s[5] = { DV_PACK_AAUX_SOURCE, 0xc0, (uint8_t)(fm->bits == 12 ? 0x10 : si >= nseq / 2),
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

static uint8_t g_f[16 * 8][MAXLEN], g_n[MAXOUT][MAXLEN];
static int16_t g_tone[2 * MAXOUT * 2048][2];

/* Tape frames as they play normally: g_n[k]. */
static void make_normal(const fmt_t *fm, int frames, int tc)
{
    long at = 0;
    int nominal = fm->pal ? fm->rate / 25 : (int)(fm->rate * 1001.0 / 30000 + 0.5);
    for (int k = 0; k < frames; k++) {
        make_frame(g_n[k], fm, k, 0xa0, 1, tc);
        CHECK(put_tone(g_n[k], fm, &at, W, nominal) == 0, "tone in");
    }
}

/* What a Sony sends: g_f[2k], g_f[2k+1] = frame k, its samples and between them the means. late: the
 * whole sound by so many of its samples. */
static void make_slowed(const fmt_t *fm, int frames, int late)
{
    static dv_audio_pcm_t p;
    int n = 0, nominal = fm->pal ? 1920 : 1602;
    make_normal(fm, frames, 1);
    for (int k = 0; k < frames; k++) {
        CHECK(dv_audio_extract(g_n[k], flen(fm), &p) == 0 && p.pair1_samples == nominal, "normal sound");
        for (int i = 0; i < nominal; i++, n++) {
            g_tone[n][0] = p.pair1[2 * i];
            g_tone[n][1] = p.pair1[2 * i + 1];
        }
    }
    for (int f = 0, at = -late; f < 2 * frames; f++) {
        make_frame(g_f[f], fm, f / 2, 0x90, f & 1, 1);
        for (int i = 0; i < nominal; i++, at++)
            for (int c = 0; c < 2; c++) {
                int a = at < 0 ? 0 : g_tone[at / 2][c], b = at < 0 ? 0 : g_tone[at / 2 + 1 < n ? at / 2 + 1 : n - 1][c];
                p.pair1[2 * i + c] = (int16_t)(at & 1 ? (a + b) / 2 : a);
            }
        CHECK(dv_audio_insert(g_f[f], flen(fm), &p) == 0, "slowed sound in");
    }
}

/* A Canon's or Panasonic's copy of a normal frame: whole, but for the packs. */
static void make_copy(uint8_t *f, const uint8_t *normal, const fmt_t *fm)
{
    memcpy(f, normal, flen(fm));
    for (size_t o = 0; o < flen(fm); o += 80) {
        size_t b = o / 80 % 150;
        if (b >= 6 && (b - 6) % 16 == 0 && f[o + 3] == DV_PACK_AAUX_SOURCE_CTRL)
            f[o + 5] = f[o + 6] = 0xff;
        if (fm->bits == 16 && b >= 6 && (b - 6) % 16 == 0 && f[o + 3] == DV_PACK_AAUX_SOURCE)
            f[o + 5] |= 0x0f;
        if (b >= 3 && b < 6 && f[o + 3 + 5 * 4] == DV_PACK_VAUX_SOURCE_CTRL)
            f[o + 3 + 5 * 4 + 3] = 0x3d;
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


static int audio_errors(const uint8_t *f, size_t len)
{
    dv_frame_errors_t e;
    dv_error_analyze(f, len, &e);
    return (int)e.audio_err;
}

/* The samples in the frames that came out, one after the other. */
static int all_samples(int16_t (*out)[2])
{
    static dv_audio_pcm_t p;
    int n = 0;
    for (int k = 0; k < g_o.n; k++) {
        if (dv_audio_extract(g_o.f[k], g_o.len[k], &p) != 0) return -1;
        for (int i = 0; i < p.pair1_samples; i++, n++) {
            out[n][0] = p.pair1[2 * i];
            out[n][1] = p.pair1[2 * i + 1];
        }
    }
    return n;
}

/* Slowed sound: the tape's samples, bit for bit, however the means fall. */
static void test_slowed(const fmt_t *fm, int late, const char *what)
{
    enum { N = 20 };
    static int16_t got[MAXOUT * 2048][2];
    dv_slow_t h;
    memset(&h, 0, sizeof(h));
    make_slowed(fm, N, late);
    for (int i = 0; i < 2 * N; i++)
        dv_slow_push(&h, g_f[i], flen(fm), collect, NULL);
    dv_slow_flush(&h, 1, collect, NULL);
    CHECK(g_o.n == N && !h.incomplete && !h.passed && h.audio == DV_SLOW_AUDIO_SLOWED, what);
    CHECK(fabs(dv_slow_speed(&h) - 0.5) < 0.01 && dv_slow_now(&h), "half speed");
    for (int k = 0; k < g_o.n; k++) {
        dv_frame_errors_t e;
        dv_error_analyze(g_o.f[k], g_o.len[k], &e);
        CHECK(video_is(g_o.f[k], fm, k) && !e.frame_error, "the tape's video, no errors");
        if (late == 0)
            CHECK(memcmp(g_o.f[k], g_n[k], flen(fm)) == 0, "the very frame of a normal play");
    }
    int n = all_samples(got), bad = 0, d = late / 2;
    for (int i = 100 + d; i < n - 4; i++)
        bad += memcmp(got[i], g_tone[i - d], 4) != 0;
    printf("%s: %d samples, %d differ\n", what, n, bad);
    CHECK(bad == 0, "every sample is one of the tape");
    drop_out();
    dv_slow_free(&h);
}

/* Whole frames repeated: the frames of a normal play, byte for byte. */
static void test_repeated(const fmt_t *fm, int lo, int hi, const char *what)
{
    enum { N = 14 };
    static uint8_t c[MAXLEN];
    dv_slow_t h;
    memset(&h, 0, sizeof(h));
    make_normal(fm, N, 1);
    int sent = 0;
    for (int k = 0; k < N; k++)
        for (int i = 0; i < lo + (k * 7) % (hi - lo + 1); i++, sent++) {
            make_copy(c, g_n[k], fm);
            if (k == 5 && i == 1) c[7 * 80 + 3] = 0xf9;         /* damage in one copy each */
            if (k == 6 && i == 0) for (int b = 0; b < 72; b++) c[22 * 80 + 8 + b] = fm->bits == 12 ? (b % 3 == 2 ? 0 : 0x80) : (b & 1) ? 0 : 0x80;
            if (k == 7 && i == 0) memset(c + 5 * DV_SEQ_SIZE, 0, DV_SEQ_SIZE);
            dv_slow_push(&h, c, flen(fm), collect, NULL);
        }
    dv_slow_flush(&h, 1, collect, NULL);
    int same = 0;
    for (int k = 0; k < g_o.n && k < N; k++)
        same += memcmp(g_o.f[k], g_n[k], flen(fm)) == 0;
    printf("%s: %d in, %d out, %d the same, speed %.2f\n", what, sent, g_o.n, same, dv_slow_speed(&h));
    CHECK(g_o.n == N && same == N && h.audio == DV_SLOW_AUDIO_REPEATED, what);
    CHECK(fabs(dv_slow_speed(&h) - 2.0 / (lo + hi)) < 0.03, "the speed");
    drop_out();
    dv_slow_free(&h);
}

static void test_lost_copies(void)
{
    dv_slow_t h;
    memset(&h, 0, sizeof(h));
    make_slowed(&PAL48, 8, 0);
    /* begins with the second copy of frame 0; a copy of frame 3 is lost; all of 5 is */
    for (int i = 1; i < 16; i++)
        if (i != 7 && i != 10 && i != 11)
            dv_slow_push(&h, g_f[i], MAXLEN, collect, NULL);
    dv_slow_flush(&h, 1, collect, NULL);
    CHECK(g_o.n == 6, "frames 1, 2, 3, 4, 6, 7: half a frame at the start is none");
    CHECK(g_o.n == 6 && video_is(g_o.f[2], &PAL48, 3) && audio_errors(g_o.f[2], MAXLEN) == 108,
          "a copy lost: the video, the audio marked");
    CHECK(g_o.n == 6 && video_is(g_o.f[3], &PAL48, 4) && audio_errors(g_o.f[3], MAXLEN) == 0, "in step again");
    CHECK(h.incomplete == 1, "counted");
    drop_out();
    dv_slow_free(&h);

    /* repeated sound: one copy is enough, also where the stream begins and ends */
    static uint8_t c[MAXLEN];
    memset(&h, 0, sizeof(h));
    make_normal(&PAL48, 8, 1);
    for (int k = 0; k < 8; k++)
        for (int i = 0; i < 3; i++) {
            if ((k == 0 && i < 2) || (k == 4 && i > 0) || (k == 7 && i > 0)) continue;
            make_copy(c, g_n[k], &PAL48);
            dv_slow_push(&h, c, MAXLEN, collect, NULL);
        }
    dv_slow_flush(&h, 1, collect, NULL);
    CHECK(g_o.n == 8 && !h.incomplete && memcmp(g_o.f[4], g_n[4], MAXLEN) == 0 && memcmp(g_o.f[7], g_n[7], MAXLEN) == 0,
          "each frame, whole");
    drop_out();
    dv_slow_free(&h);
}

static void test_without_timecode(void)
{
    static uint8_t c[MAXLEN];
    dv_slow_t h;
    memset(&h, 0, sizeof(h));
    make_normal(&NTSC48, 10, 0);
    for (int i = 0; i < 40; i++) {
        make_copy(c, g_n[i / 4], &NTSC48);
        dv_slow_push(&h, c, flen(&NTSC48), collect, NULL);
    }
    dv_slow_flush(&h, 1, collect, NULL);
    CHECK(g_o.n == 10 && fabs(dv_slow_speed(&h) - 0.25) < 0.01, "copies told by their video");
    drop_out();
    dv_slow_free(&h);
}

/* Played at normal speed: every frame as it is; a deck standing still is seen as such. */
static void test_normal(void)
{
    dv_slow_t h;
    memset(&h, 0, sizeof(h));
    make_normal(&PAL48, 10, 1);
    for (int i = 0; i < 10; i++)
        dv_slow_push(&h, g_n[i], MAXLEN, collect, NULL);
    CHECK(g_o.n == 9, "one frame later");
    dv_slow_flush(&h, 1, collect, NULL);
    CHECK(g_o.n == 10 && !dv_slow_now(&h) && fabs(dv_slow_speed(&h) - 1) < 0.01 && h.passed == 10, "every frame");
    for (int i = 0; i < g_o.n; i++)
        CHECK(memcmp(g_o.f[i], g_n[i], MAXLEN) == 0, "unchanged");
    drop_out();
    for (int i = 0; i < 100; i++)
        dv_slow_push(&h, g_n[9], MAXLEN, collect, NULL);
    CHECK(g_o.n > 30, "a still frame goes on arriving");
    drop_out();
    uint8_t junk[100] = { 0 };
    dv_slow_push(&h, junk, sizeof(junk), collect, NULL);
    CHECK(g_o.n >= 1 && g_o.len[g_o.n - 1] == sizeof(junk), "no whole frame: passed on");
    drop_out();
    dv_slow_free(&h);
}

/* Another speed in the middle (the trial of the modes): the frames are right all along. */
static void test_speed_change(void)
{
    static uint8_t c[MAXLEN];
    dv_slow_t h;
    memset(&h, 0, sizeof(h));
    make_normal(&PAL48, 24, 1);
    for (int k = 0; k < 24; k++) {
        if (k == 12) {
            CHECK(fabs(dv_slow_speed(&h) - 0.2) < 0.02, "1/5");
            dv_slow_restart_speed(&h);
        }
        for (int i = 0; i < (k < 12 ? 5 : 3); i++) {
            make_copy(c, g_n[k], &PAL48);
            dv_slow_push(&h, c, MAXLEN, collect, NULL);
        }
    }
    dv_slow_flush(&h, 1, collect, NULL);
    int same = 0;
    for (int k = 0; k < g_o.n; k++) same += memcmp(g_o.f[k], g_n[k], MAXLEN) == 0;
    CHECK(g_o.n == 24 && same == 24 && fabs(dv_slow_speed(&h) - 1.0 / 3) < 0.02, "then 1/3");
    drop_out();
    dv_slow_free(&h);
}

int main(void)
{
    test_insert(&PAL48, "PAL 48 kHz 16 bit");
    test_insert(&NTSC48, "NTSC 48 kHz 16 bit");
    test_insert(&PAL32, "PAL 32 kHz 12 bit 4 channels");
    test_slowed(&PAL48, 0, "slowed, PAL");
    test_slowed(&PAL48, 3841, "slowed, late by an odd number");
    test_slowed(&NTSC48, 0, "slowed, NTSC");
    test_repeated(&PAL48, 4, 6, "repeated 4 to 6 times (Panasonic)");
    test_repeated(&NTSC48, 3, 3, "repeated 3 times (Canon)");
    test_repeated(&PAL32, 13, 16, "repeated 13 to 16 times, 32 kHz");
    test_repeated(&PAL48, 2, 2, "repeated twice");
    test_lost_copies();
    test_without_timecode();
    test_normal();
    test_speed_change();
    printf(g_failures ? "%d FAILED\n" : "dv_slow: all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
