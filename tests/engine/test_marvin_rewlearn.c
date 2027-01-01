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

/* What the rewind before a capture teaches (marvin_rewlearn.h). */

#include "marvin_rewlearn.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

/* A deck that is at 100x, gets up to it in 3 s, and slows down over the last 400 s of tape, to 10x. */
#define FULL 100.0
#define START 2.0
static double speed(double since, double left)
{
    const double up = since < 3 ? 0.2 + 0.8 * since / 3 : 1, near_end = left < 400 ? 0.1 + 0.9 * left / 400 : 1;
    return FULL * up * near_end;
}

enum { TC = 1, TRACK = 2, BREAK = 4 /* another recording in the middle, its timecode from 0 */ };

/* Rewinds from `from` s of SP tape; x: s of SP tape in a second of the recording. */
static marvin_rewlearn_result_t rewind_from(marvin_dm_learned_t *l, double from, int what, double x)
{
    static marvin_rewlearn_t r;
    double left = from, t = 50, poll = 0;
    marvin_rewlearn_begin(&r, t);
    for (int k = 0; left > 0; t += 0.01) {
        if (t > 50 + START)
            left -= 0.01 * speed(t - 50 - START, left);
        if (t < poll || left <= 0)
            continue;
        poll = t + 0.37;
        const double at = (what & BREAK) && left > from / 2 ? left - from / 2 : left;
        if (k++ % 2 ? what & TC : 0)
            marvin_rewlearn_tc(&r, t, floor(at / x * 25) / 25);
        else if (what & TRACK)
            marvin_rewlearn_track(&r, t, (int32_t)(left * 300), 1);
    }
    return marvin_rewlearn_end(&r, t, l);
}

static double v_of(const marvin_dm_learned_t *l) { return l->way[MARVIN_DM_REW].v.mean; }

int main(void)
{
    marvin_dm_learned_t l;
    for (int what = TC; what <= (TC | TRACK | BREAK); what++) {
        if (!(what & (TC | TRACK)))
            continue;
        memset(&l, 0, sizeof(l));
        const marvin_rewlearn_result_t r = rewind_from(&l, 3000, what, 1);
        CHECK(r.speeds > 10 && r.by_track == !!(what & TRACK), "measured, by the track number if there is one");
        CHECK(fabs(v_of(&l) - FULL) < 0.08 * FULL && l.way[MARVIN_DM_REW].v.n >= 2 && l.way[MARVIN_DM_REW].ok == 1, "the full speed");
        CHECK(r.start > START - 1 && r.start < START + 1, "when it began to move");
        const marvin_dm_est_t *a = l.profile[0].ahead;
        CHECK(a[3].n && a[5].n && a[7].n && a[3].mean < 0.45 && a[3].mean < a[5].mean && a[5].mean < a[7].mean && a[7].mean > 0.9, "slower towards the tape's start");
        CHECK(l.profile[0].up[0].n && l.profile[0].up[0].mean < 0.75, "and at first");
        CHECK(!l.way[MARVIN_DM_REW].run_on.n && !l.way[MARVIN_DM_REW].miss.n, "nothing about what follows PLAY");
    }
    /* an LP tape: its track numbers count tape, its timecode does not */
    memset(&l, 0, sizeof(l));
    rewind_from(&l, 3000, TC | TRACK, 2 / 3.0);
    CHECK(fabs(v_of(&l) - FULL) < 0.08 * FULL, "LP");
    /* not far in: never at full speed */
    memset(&l, 0, sizeof(l));
    rewind_from(&l, 120, TC | TRACK, 1);
    CHECK(l.way[MARVIN_DM_REW].v.n < 2 && !l.profile[0].ahead[3].n, "a short one: no shares of a speed that is not the full one");
    const double was = FULL;
    memset(&l, 0, sizeof(l));
    l.way[MARVIN_DM_REW].v = (marvin_dm_est_t){ was, 1, 5 };
    rewind_from(&l, 120, TC | TRACK, 1);
    CHECK(v_of(&l) == was && l.profile[0].ahead[2].n, "... nor does it make the known one slower; the shares of that are known");
    /* saved values of another deck */
    memset(&l, 0, sizeof(l));
    l.way[MARVIN_DM_REW].v = (marvin_dm_est_t){ 30, 1, 5 };
    rewind_from(&l, 3000, TRACK, 1);
    CHECK(fabs(v_of(&l) - FULL) < 0.08 * FULL, "what was measured now counts");
    /* nothing to learn from */
    static marvin_rewlearn_t r;
    marvin_dm_learned_t none;
    memset(&none, 0, sizeof(none));
    memset(&l, 0, sizeof(l));
    CHECK(rewind_from(&l, 0.5, TC, 1).speeds == 0 && !memcmp(&l, &none, sizeof(l)), "at the start already");
    CHECK(rewind_from(&l, 3000, 0, 1).speeds == 0 && !memcmp(&l, &none, sizeof(l)), "no answers");
    marvin_rewlearn_begin(&r, 0);
    for (int i = 0; i < 2000; i++)
        marvin_rewlearn_track(&r, i * 0.4, 5000, 0);
    CHECK(marvin_rewlearn_end(&r, 800, &l).speeds == 0 && !memcmp(&l, &none, sizeof(l)), "a number that stands still");
    marvin_rewlearn_tc(&r, 801, 5);
    CHECK(marvin_rewlearn_end(&r, 801, &l).speeds == 0, "not active");
    if (g_failures) {
        printf("%d failures\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
