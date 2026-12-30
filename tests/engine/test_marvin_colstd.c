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


/* marvin_colstd: the search for the 60 Hz colour system against a model of the SAA7113. */
#include "marvin_colstd.h"
#include <stdio.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Polls every 0.25 s for secs; the chip locks 0.3 s after it was set to src (-1: black and white).
 * Returns the number of changes; *t_lock = when it locked. */
static double g_now;
static int run(marvin_colstd_t *t, int src, double secs, int capturing, double *t_lock)
{
    int changes = 0;
    double set = g_now, end = g_now + secs;
    if (t_lock) *t_lock = -1;
    for (; g_now < end; g_now += 0.25) {
        int colour = (int)t->cur == src && g_now - set >= 0.3;
        if (colour && t_lock && *t_lock < 0) *t_lock = g_now;
        if (marvin_colstd_poll(t, g_now, 1, colour, capturing)) {
            changes++;
            set = g_now;
        }
    }
    return changes;
}

int main(void)
{
    static const marvin_hw_std_t all[] = { MARVIN_HW_STD_NTSC, MARVIN_HW_STD_PAL_60, MARVIN_HW_STD_NTSC_443 };
    marvin_colstd_t t;
    double at;
    for (int from = 0; from < 3; from++)
        for (int src = 0; src < 3; src++) {
            marvin_colstd_init(&t, all[from]);
            double t0 = g_now;
            int n = run(&t, all[src], 10, 0, &at);
            CHECK(t.cur == all[src] && t.found == all[src], "from %d: source %d found", from, src);
            CHECK(at >= 0 && at - t0 < 3, "within 3 s (%.2f)", at - t0);
            CHECK(n == (src - from + 3) % 3, "%d changes from %d to %d", n, from, src);
        }

    /* the source changes to another one, also in a capture */
    marvin_colstd_init(&t, MARVIN_HW_STD_NTSC);
    run(&t, MARVIN_HW_STD_NTSC, 5, 0, NULL);
    run(&t, MARVIN_HW_STD_NTSC_443, 8, 1, NULL);
    CHECK(t.found == MARVIN_HW_STD_NTSC_443, "followed in a capture");

    /* a short loss of the colour (a dropout) changes nothing */
    for (int i = 0; i < 3; i++, g_now += 0.25)
        CHECK(!marvin_colstd_poll(&t, g_now, 1, 0, 0), "a short loss");
    CHECK(!run(&t, MARVIN_HW_STD_NTSC_443, 5, 0, NULL) && t.cur == MARVIN_HW_STD_NTSC_443, "still there");

    /* black and white: back to what it was, then quiet; found stays all the time */
    int n = run(&t, -1, 7, 0, NULL);
    CHECK(n > 0 && n <= MARVIN_COLSTD_ROUNDS * MARVIN_COLSTD_N, "%d tries", n);
    CHECK(t.cur == MARVIN_HW_STD_NTSC_443 && t.found == MARVIN_HW_STD_NTSC_443, "rests at the last one");
    CHECK(run(&t, -1, 60, 1, NULL) == 0, "no more tries in a capture");
    CHECK(run(&t, -1, 60, 0, NULL) > 0, "now and then outside one");
    CHECK(t.found == MARVIN_HW_STD_NTSC_443, "found kept");
    run(&t, MARVIN_HW_STD_PAL_60, 40, 0, NULL);
    CHECK(t.found == MARVIN_HW_STD_PAL_60, "colour after black and white");

    /* no signal: nothing, however long */
    for (int i = 0; i < 400; i++, g_now += 0.25)
        CHECK(!marvin_colstd_poll(&t, g_now, 0, 0, 0), "no signal");

    marvin_colstd_init(&t, MARVIN_HW_STD_PAL);
    CHECK(t.cur == MARVIN_HW_STD_NTSC, "PAL is none of them");
    printf(g_fail ? "%d failure(s)\n" : "ok\n", g_fail);
    return g_fail != 0;
}
