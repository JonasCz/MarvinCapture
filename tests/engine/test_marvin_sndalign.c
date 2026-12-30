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

/* marvin_sndalign: the late sound of a slow read is found again by the undamaged sound of the normal one, or
 * not at all; and samples go into a damaged frame without touching the rest of it. */

#include "marvin_sndalign.h"
#include "dv_audio.h"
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

#define N 1920
#define LEN 24000
#define FLEN ((size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE)

static int16_t noise(long i, int ch)
{
    uint32_t x = (uint32_t)i * 2654435761u + (uint32_t)ch * 40503u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return (int16_t)((int)(x % 20001) - 10000);
}

static int16_t g_slow[LEN], g_ref[N];

/* The reference starts at tape sample 6000; the slow read holds the tape from sample 0 on, `late` later. */
static void fill(int ch, int late)
{
    for (int i = 0; i < LEN; i++)
        g_slow[i] = noise(i - late, ch);
    for (int i = 0; i < N; i++)
        g_ref[i] = noise(6000 + i, ch);
}

static marvin_snd_match_t match(int *at)
{
    *at = -1;
    return marvin_snd_match(g_ref, N, g_slow, 0, LEN, 6000 - 960, 6000 + 9000, at);
}

static void test_match(void)
{
    static const int late[] = { 0, 2881, 1921, 4486, 3526, -100, 9000 };
    int at;
    for (int k = 0; k < 7; k++) {
        fill(k & 1, late[k]);
        CHECK(match(&at) == MARVIN_SND_MATCH && at == 6000 + late[k], "the exact delay");
    }
    fill(0, 9001);
    CHECK(match(&at) == MARVIN_SND_NONE, "further off than looked for");

    fill(0, 2881);
    for (int i = 0; i < N; i += 40) g_ref[i] ^= 0x55;
    CHECK(match(&at) == MARVIN_SND_MATCH && at == 6000 + 2881, "a few wrong samples");
    for (int i = 0; i < N; i += 8) g_ref[i] ^= 0x2a;
    CHECK(match(&at) == MARVIN_SND_NONE, "a damaged reference");

    fill(0, 2881);
    for (int i = 0; i < N; i++) g_ref[i] = noise(i, 7);
    CHECK(match(&at) == MARVIN_SND_NONE, "another sound");

    fill(0, 2881);
    CHECK(marvin_snd_match(g_ref, N, g_slow, 0, 6000 + 2881 + N - 1, 5000, 15000, &at) == MARVIN_SND_NONE &&
          marvin_snd_match(g_ref, N, g_slow, 6000 + 2882, LEN, 5000, 15000, &at) == MARVIN_SND_NONE,
          "only samples that may be used");
}

static void test_no_match(void)
{
    int at;
    memset(g_ref, 0, sizeof(g_ref));
    memset(g_slow, 0, sizeof(g_slow));
    CHECK(match(&at) == MARVIN_SND_AMBIGUOUS, "silence");
    for (int i = 0; i < N; i++) g_ref[i] = 77;
    for (int i = 0; i < LEN; i++) g_slow[i] = 77;
    CHECK(match(&at) == MARVIN_SND_AMBIGUOUS, "a constant value");
    for (int i = 0; i < N; i++) g_ref[i] = (int16_t)lrint(9000 * sin(2 * 3.14159265358979 * (i % 48) / 48));
    for (int i = 0; i < LEN; i++) g_slow[i] = (int16_t)lrint(9000 * sin(2 * 3.14159265358979 * (i % 48) / 48));
    CHECK(match(&at) == MARVIN_SND_AMBIGUOUS, "a tone of 1 kHz");
    /* nearly silent: one in 20 samples is not 0 */
    for (int i = 0; i < LEN; i++) g_slow[i] = i % 20 == noise(i / 20, 3) % 10 + 10;
    memcpy(g_ref, g_slow + 8000, sizeof(g_ref));
    CHECK(match(&at) == MARVIN_SND_AMBIGUOUS, "nearly silent");
}

/* A PAL frame: IDs, AAUX packs, noise from tape sample `at` on. */
static void make(uint8_t *f, int bits, int four, long at)
{
    static dv_audio_pcm_t p;
    memset(f, 0, FLEN);
    for (int s = 0; s < 12; s++) {
        int v = 0, a = 0;
        for (int b = 0; b < 150; b++) {
            uint8_t *q = f + s * DV_SEQ_SIZE + b * 80;
            int sct = b == 0 ? 0 : b < 3 ? 1 : b < 6 ? 2 : (b - 6) % 16 == 0 ? 3 : 4;
            q[2] = (uint8_t)(b == 0 ? 0 : b < 3 ? b - 1 : b < 6 ? b - 3 : sct == 3 ? a++ : v++);
            q[0] = (uint8_t)(sct << 5 | 0x1f);
            q[1] = (uint8_t)(s << 4 | 7);
            if (sct == 3) {
                q[3] = DV_PACK_AAUX_SOURCE;
                q[4] = 0xc0;
                q[5] = (uint8_t)(bits == 12 ? 0x10 : s >= 6);
                /* (STYPE 0 with 12 bit 32 kHz means four channels too: two are another STYPE) */
                q[6] = (uint8_t)(0xe0 | (four ? 2 : bits == 12 ? 1 : 0));
                q[7] = (uint8_t)(0xc0 | (bits == 12 ? 2 << 3 | 1 : 0));
            }
        }
    }
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.sample_rate = bits == 12 ? 32000 : 48000;
    p.four_channel = four;
    p.pair1_samples = bits == 12 ? 1280 : 1920;
    p.pair2_samples = four ? p.pair1_samples : 0;
    for (int i = 0; i < p.pair1_samples; i++)
        for (int c = 0; c < 2; c++) {
            p.pair1[2 * i + c] = noise(at + i, c);
            p.pair2[2 * i + c] = four ? noise(at + i, 2 + c) : 0;
        }
    CHECK(dv_audio_insert(f, FLEN, &p) == 0, "a frame with sound");
}

/* Damage in a group is mended with the group's samples of the clean frame: the frame is the clean one again. */
static void test_put(int bits, int four, int no_pack)
{
    uint8_t *clean = malloc(FLEN), *f = malloc(FLEN);
    static uint8_t hdr[MARVIN_SND_AUDIO_BLOCKS][8];
    static dv_audio_pcm_t p;
    marvin_snd_layout_t l;
    make(clean, bits, four, 5000);
    CHECK(marvin_snd_layout(clean, FLEN, &l) && l.bits == bits && l.four == four && l.n == (bits == 12 ? 1280 : 1920),
          "the layout");
    marvin_snd_headers(clean, FLEN, hdr);
    dv_audio_extract(clean, FLEN, &p);
    for (int g = 0; g < (four || bits == 16 ? 2 : 1); g++) {
        memcpy(f, clean, FLEN);
        for (int s = g * 6; s < g * 6 + 6; s++)
            for (int j = 0; j < 9; j++) {
                uint8_t *b = f + s * DV_SEQ_SIZE + (6 + j * 16) * 80;
                if (j % 3 == 0)
                    memset(b, 0, 80);           /* missing */
                else if (j % 3 == 1)
                    memset(b + 8, 0x80, 72);    /* damaged */
            }
        if (no_pack)
            for (int s = 0; s < 12; s++)
                for (int j = 0; j < 9; j++)
                    memset(f + s * DV_SEQ_SIZE + (6 + j * 16) * 80 + 3, 0xff, 5);
        static int16_t a[2048], b[2048];
        int ch[2], n = marvin_snd_group_channels(&l, g, ch);
        CHECK(n == (bits == 12 ? 2 : 1), "the group's channels");
        for (int i = 0; i < l.n; i++) {
            a[i] = (ch[0] >= 2 ? p.pair2 : p.pair1)[2 * i + (ch[0] & 1)];
            b[i] = n == 2 ? (ch[1] >= 2 ? p.pair2 : p.pair1)[2 * i + (ch[1] & 1)] : 0;
        }
        CHECK(marvin_snd_put(f, FLEN, g, NULL, a, n == 2 ? b : NULL, l.n) != 0, "missing blocks need headers");
        CHECK(marvin_snd_put(f, FLEN, g, (const uint8_t (*)[8])hdr, a, n == 2 ? b : NULL, l.n) == 0 &&
              memcmp(f, clean, FLEN) == 0, "the clean frame again");
    }
    free(clean);
    free(f);
}

static void test_mute(void)
{
    uint8_t *f = malloc(FLEN);
    uint8_t map[DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS];
    for (int bits = 12; bits <= 16; bits += 4) {
        make(f, bits, 0, 0);
        marvin_snd_mute(f, FLEN);
        CHECK(dv_error_block_map(f, FLEN, NULL, 0, map) == DV_BLOCK_ERROR, "the error code");
        int n = 0;
        for (int i = 0; i < DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS; i++) n += map[i] == DV_BLOCK_ERROR;
        CHECK(n == MARVIN_SND_AUDIO_BLOCKS, "in every audio block, and nowhere else");
    }
    free(f);
}

int main(void)
{
    test_match();
    test_no_match();
    test_put(16, 0, 0);
    test_put(16, 0, 1);
    test_put(12, 0, 0);
    test_put(12, 1, 0);
    test_mute();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("marvin_sndalign: OK\n");
    return 0;
}
