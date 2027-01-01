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

/* SP, LP or DVCAM by the track numbers of the frames (marvin_tapespeed.h). */

#include "marvin_tapespeed.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

static int play(marvin_tapespeed_t *t, int from, int n, double step, int pal)
{
    int k = 0;
    for (int i = 0; i < n; i++)
        k = marvin_tapespeed_feed(t, 1, from + (int)(i * step), pal);
    return k;
}

int main(void)
{
    static const struct { double step; int pal, kind; } T[] = {
        { 12, 1, MARVIN_TAPESPEED_SP }, { 8, 1, MARVIN_TAPESPEED_LP }, { 18, 1, MARVIN_TAPESPEED_DVCAM },
        { 10, 0, MARVIN_TAPESPEED_SP }, { 20 / 3.0, 0, MARVIN_TAPESPEED_LP }, { 15, 0, MARVIN_TAPESPEED_DVCAM },
    };
    marvin_tapespeed_t t;
    for (int i = 0; i < 6; i++) {
        marvin_tapespeed_reset(&t);
        CHECK(play(&t, 5000, MARVIN_TAPESPEED_FRAMES, T[i].step, T[i].pal) == MARVIN_TAPESPEED_UNKNOWN, "not before enough frames");
        CHECK(play(&t, 9000, 30, T[i].step, T[i].pal) == T[i].kind, "each speed, PAL and NTSC");
    }
    marvin_tapespeed_reset(&t);
    play(&t, 0, 30, 12, 1);
    CHECK(play(&t, 90000, 40, -700, 1) == MARVIN_TAPESPEED_SP, "search pictures do not change it");
    CHECK(play(&t, 90000, 40, 0, 1) == MARVIN_TAPESPEED_SP, "nor a number that stands still");
    CHECK(play(&t, 0, 30, 8, 1) == MARVIN_TAPESPEED_LP, "another recording does");
    marvin_tapespeed_reset(&t);
    int k = 0;
    for (int i = 0; i < 40; i++)
        k = marvin_tapespeed_feed(&t, i % 3 == 0, 100 + 12 * i, 1);
    CHECK(k == MARVIN_TAPESPEED_SP, "frames without a number in between");
    marvin_tapespeed_reset(&t);
    for (int i = 0; i < 40; i++)
        k = marvin_tapespeed_feed(&t, 0, 0, 1);
    CHECK(k == MARVIN_TAPESPEED_UNKNOWN, "no numbers at all");
    CHECK(!strcmp(marvin_tapespeed_name(MARVIN_TAPESPEED_LP), "LP") && !marvin_tapespeed_name(0)[0] && !marvin_tapespeed_name(99)[0], "names");
    if (g_failures) {
        printf("%d failures\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
