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

/* Levelling an analog file's streams at its end (marvin_av_level.h): the rounding at half a frame, the
 * NTSC frame length, the cap. That a captured file ends level is asserted end to end in
 * test_replay_analog. */

#include "marvin_av_level.h"
#include <stdio.h>

static int g_failures = 0;
#define CHECK_EQ(a, b)                                                                     \
    do {                                                                                   \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b);     \
        if (_a != _b) {                                                                    \
            printf("FAIL %s:%d: %s = %llu, want %llu\n", __FILE__, __LINE__, #a, _a, _b); \
            g_failures++;                                                                  \
        }                                                                                  \
    } while (0)

static void level(uint64_t frames, uint64_t samples, int is_60hz, uint64_t want_frames,
                  uint64_t want_samples)
{
    uint64_t f, s;
    marvin_av_level(frames, samples, is_60hz, &f, &s);
    CHECK_EQ(f, want_frames);
    CHECK_EQ(s, want_samples);
}

int main(void)
{
    level(751, 757 * 1920, 0, 6, 0);              /* the stop in a decoder silence, seen */
    level(751, 751 * 1920 + 959, 0, 0, 0);        /* under half a frame of audio more: stays */
    level(751, 751 * 1920 + 960, 0, 1, 0);
    level(752, 751 * 1920, 0, 0, 1920);           /* a frame more video: a frame of silence */
    level(752, 751 * 1920 + 1000, 0, 0, 920);
    level(10, 48000 * 3600, 0, 30000, 0);         /* capped */
    /* 60 Hz: 1601.6 samples a frame; 5 frames are 8008 */
    level(1000, 1601600, 1, 0, 0);
    level(1000, 1601600 + 6 * 1602, 1, 6, 0);
    level(1001, 1601600, 1, 0, 1602);             /* 1001 frames are 1603201.6 -> 1603202 */
    if (g_failures)
        return 1;
    printf("test_marvin_av_level: ok\n");
    return 0;
}
