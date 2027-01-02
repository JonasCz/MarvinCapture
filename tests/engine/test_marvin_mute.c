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

/* marvin_mute.[ch]: silence in MP2 frames and DV frames, and which silences are mutes. */

#include "marvin_mute.h"
#include "dv_audio.h"
#include "dv_error.h"
#include "dv_subcode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); g_failures++; } } while (0)

/* --- the detector --- */

static marvin_mute_t g_m;
static marvin_mute_run_t g_run;
static int g_runs;
static int64_t g_clock_ms;      /* < 0: no clock */

/* n units of 40 ms */
static void units(int n, int silent)
{
    for (; n > 0; n--) {
        marvin_mute_unit_t u;
        memset(&u, 0, sizeof(u));
        u.n = 40;
        u.zero[0] = silent ? ~(uint64_t)0 : 0;
        if (g_clock_ms >= 0) {
            u.clock_valid = 1;
            u.clock = 1000000 + g_clock_ms / 1000;
            g_clock_ms += 40;
        }
        marvin_mute_feed(&g_m, &u);
        marvin_mute_run_t r;
        while (marvin_mute_next(&g_m, &r)) {
            g_run = r;
            g_runs++;
        }
    }
}

static void begin(void)
{
    marvin_mute_reset(&g_m);
    g_runs = 0;
    g_clock_ms = 0;
}

static void test_detector(void)
{
    begin();
    const int64_t u0 = g_m.units;
    units(50, 0);
    units(37, 1);
    CHECK(marvin_mute_undecided(&g_m) == u0 + 50 && !g_runs, "not known until the sound is back");
    units(4, 0);
    CHECK(!g_runs, "nor at once");
    units(20, 0);
    CHECK(g_runs == 1 && g_run.first == u0 + 50 && g_run.last == u0 + 86 && g_run.ms == 1480, "a mute and its units");
    CHECK(marvin_mute_undecided(&g_m) == -1, "decided");

    begin(); units(50, 0); units(1, 1); units(50, 0);
    CHECK(g_runs == 1 && g_run.first == g_run.last, "one frame");
    begin(); units(50, 0); units(125, 1); units(50, 0);
    CHECK(g_runs == 1, "5 s are a mute");
    begin(); units(50, 0); units(126, 1);
    CHECK(marvin_mute_undecided(&g_m) == -1, "more than 5 s: not waited for");
    units(50, 0);
    CHECK(g_runs == 0, "more than 5 s are silence");
    begin(); units(30, 1); units(50, 0);
    CHECK(g_runs == 0, "no sound before it");
    begin(); units(50, 0); units(30, 1);
    CHECK(g_runs == 0, "no sound after it");
    begin(); units(50, 0); units(200, 1); units(1, 0); units(50, 1); units(50, 0);
    CHECK(g_runs == 0, "a click in a long silence");

    /* a recording starts there */
    begin(); units(50, 0); g_clock_ms += 9000; units(17, 1); units(50, 0);
    CHECK(g_runs == 0, "a camera's mute at the start of a recording");
    begin(); units(50, 0); units(17, 1); units(3, 0); g_clock_ms += 9000; units(50, 0);
    CHECK(g_runs == 0, "at the end of one");
    begin(); units(50, 0); g_clock_ms += 9000; units(50, 0); units(17, 1); units(50, 0);
    CHECK(g_runs == 1, "a recording that began before does not explain it");
    begin(); units(50, 0); units(5, 1); g_clock_ms += 50000; units(1, 1); g_clock_ms -= 50000; units(5, 1); units(50, 0);
    CHECK(g_runs == 1, "one garbled clock is no new recording");
    begin(); g_clock_ms = -1; units(50, 0); units(17, 1); units(50, 0);
    CHECK(g_runs == 1, "without a clock");

    /* a part of a unit: the sound of one odd sample in the silence, silence over the edge of a frame */
    marvin_mute_unit_t u;
    begin(); units(50, 0); units(5, 1);
    memset(&u, 0, sizeof(u));
    u.n = 40;
    u.zero[0] = ~(uint64_t)0 ^ 1u << 20;
    marvin_mute_feed(&g_m, &u);
    units(5, 1); units(50, 0);
    CHECK(g_runs == 1 && g_run.ms == 440, "an odd sample does not end it");
    begin();
    const int64_t u1 = g_m.units;
    units(50, 0);
    u.zero[0] = (uint64_t)0x7 << 37;
    marvin_mute_feed(&g_m, &u);
    units(3, 1); units(50, 0);
    CHECK(g_runs == 1 && g_run.first == u1 + 51 && g_run.last == u1 + 53, "a unit it only reaches into is not one of it");
    u.zero[0] = (uint64_t)0x3ff << 30;
    begin(); units(50, 0); marvin_mute_feed(&g_m, &u); units(50, 0);
    CHECK(g_runs == 0, "10 ms are none");
}

/* --- MP2 --- */

/* A 384 kbit/s 48 kHz stereo frame with every subband allocated and the scale factors scf. */
static size_t mp2_frame(uint8_t *f, int scf)
{
    memset(f, 0, 1152);
    f[0] = 0xff; f[1] = 0xfd; f[2] = 0xe4; f[3] = 0x04;
    size_t at = 32;
#define PUT(v, n) do { for (int _i = (n) - 1; _i >= 0; _i--, at++) if ((v) >> _i & 1) f[at >> 3] |= (uint8_t)(0x80 >> (at & 7)); } while (0)
    for (int sb = 0; sb < 27; sb++)
        for (int c = 0; c < 2; c++)
            PUT(1, sb < 11 ? 4 : sb < 23 ? 3 : 2);
    for (int i = 0; i < 54; i++)
        PUT(2, 2);      /* one scale factor for the frame */
    for (int i = 0; i < 54; i++)
        PUT(i == 40 ? scf : 62, 6);
    while (at < 1152 * 8)
        PUT(0xa5, 8);
    return 1152;
}

static void test_mp2(void)
{
    uint8_t f[1152];
    const size_t n = mp2_frame(f, 62);
    CHECK(marvin_mute_mp2_silent(f, n) == 1, "silence");
    mp2_frame(f, 30);
    CHECK(marvin_mute_mp2_silent(f, n) == 0, "one subband with sound");
    f[1] = 0xfb;
    CHECK(marvin_mute_mp2_silent(f, n) == -1, "layer III");
    memset(f + 4, 0, sizeof(f) - 4);
    f[1] = 0xfd;
    CHECK(marvin_mute_mp2_silent(f, n) == 1, "nothing allocated");

    /* through a transport stream: PES of one frame each; a lost packet costs one frame */
    marvin_mute_hdv_t h;
    memset(&h, 0, sizeof(h));
    int cc = 0, silent = 0, ms = 0;
    for (int k = 0; k < 10; k++) {
        uint8_t pes[14 + 1152] = { 0, 0, 1, 0xC0, 0, 0, 0x80, 0x80, 5 };
        mp2_frame(pes + 14, k >= 4 && k < 7 ? 62 : 20);
        for (size_t o = 0; o < sizeof(pes);) {
            uint8_t p[188];
            size_t left = sizeof(pes) - o, room = 184;
            memset(p, 0xff, sizeof(p));
            p[0] = 0x47; p[1] = (uint8_t)(0x08 | (o ? 0 : 0x40)); p[2] = 0x14; p[3] = (uint8_t)(0x10 | cc);
            size_t at = 4;
            if (left < room) {
                p[3] |= 0x20;
                p[4] = (uint8_t)(183 - left);
                if (p[4]) p[5] = 0;
                at = 188 - left;
                room = left;
            }
            memcpy(p + at, pes + o, room);
            o += room;
            cc = (cc + 1) & 15;
            if (k == 5 && o > 400 && o < 600)
                continue;
            marvin_mute_unit_t u;
            marvin_mute_hdv(&h, &u, p, 1, 0x814);
            ms += u.n;
            silent += marvin_mute_silent_ms(&u);
        }
    }
    CHECK(ms == 9 * 24 && silent == 2 * 24, "frames out of a transport stream");
}

/* --- DV --- */

static void test_dv(void)
{
    const size_t len = DV_SEQ_COUNT_PAL * (size_t)DV_SEQ_SIZE;
    uint8_t *f = calloc(1, len);
    dv_audio_pcm_t *p = calloc(1, sizeof(*p));
    for (int s = 0; s < DV_SEQ_COUNT_PAL; s++)
        for (int i = 0; i < 150; i++) {
            const int j = i - 6, sct = !i ? 0 : i < 3 ? 1 : i < 6 ? 2 : j % 16 ? 4 : 3;
            uint8_t *b = f + s * DV_SEQ_SIZE + i * 80;
            b[0] = (uint8_t)(sct << 5 | 0x1f);
            b[1] = (uint8_t)(s << 4 | 7);
            b[2] = (uint8_t)(!i ? 0 : i < 3 ? i - 1 : i < 6 ? i - 3 : j % 16 ? j / 16 * 15 + j % 16 - 1 : j / 16);
            if (sct != 3)
                continue;
            b[3] = 0x50; b[4] = 0xc0; b[5] = (uint8_t)(s >= 6); b[6] = 0xe0; b[7] = 0xc0;
        }
    p->valid = 1;
    p->sample_rate = 48000;
    p->pair1_samples = 1920;
    marvin_mute_unit_t u;
    for (int i = 0; i < 1920; i++)
        p->pair1[2 * i + 1] = (int16_t)(i < 960 ? 1 : 0);    /* one channel, one step: that is sound */
    CHECK(dv_audio_insert(f, len, p) == 0, "insert");
    marvin_mute_dv(&u, f, len);
    CHECK(u.n == 40 && marvin_mute_silent_ms(&u) == 20 && !(u.zero[0] & 0xfffff), "the second half is silent");
    free(f);
    free(p);
}

int main(void)
{
    test_detector();
    test_mp2();
    test_dv();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all marvin_mute tests passed\n");
    return 0;
}
