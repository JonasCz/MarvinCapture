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

/* marvin_playdir: the deck's own rewind at the end of the tape (reverse search pictures, then a still
 * frame) is not tape; forward play, a timecode reset and forward play again after it are. */
#include "marvin_playdir.h"

#include <stdio.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

int main(void)
{
    marvin_playdir_t p;
    marvin_playdir_reset(&p);
    int ok = 1;
    for (int k = 1000; k < 1100; k++)
        ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
    CHECK(ok, "forward play is tape");
    CHECK(marvin_playdir_feed(&p, 0, 0, 25, 2) == 1, "a keyless unit in forward play is tape");

    /* the deck rewinds by itself: search pictures going back, then a still frame */
    int64_t search[] = { 1095, 1090, 1083, 1078, 1070 };
    int taken = 0;
    for (int i = 0; i < 5; i++)
        taken += marvin_playdir_feed(&p, 1, search[i], 25, 2);
    taken += marvin_playdir_feed(&p, 0, 0, 25, 2);
    for (int i = 0; i < 20; i++)
        taken += marvin_playdir_feed(&p, 1, 1065, 25, 2);
    CHECK(taken == 1, "reverse search pictures after the first, keyless units among them and a still frame are not tape");
    CHECK(p.dropped == 25, "dropped units counted");

    /* the deck plays forward again from a little before where it was: tape after
     * MARVIN_PLAYDIR_RUN units that follow each other */
    marvin_playdir_reset(&p);
    for (int k = 2000; k < 2010; k++) marvin_playdir_feed(&p, 1, k, 25, 2);
    marvin_playdir_feed(&p, 1, 1995, 25, 2);           /* searching back */
    marvin_playdir_feed(&p, 1, 1985, 25, 2);
    int r1 = marvin_playdir_feed(&p, 1, 1990, 25, 2);
    int r2 = marvin_playdir_feed(&p, 1, 1991, 25, 2);
    int r3 = marvin_playdir_feed(&p, 1, 1992, 25, 2);
    int r4 = marvin_playdir_feed(&p, 1, 1993, 25, 2);
    CHECK(!r1 && !r2 && r3 && r4, "forward play again after a search back: tape from the 3rd unit");
    CHECK(marvin_playdir_feed(&p, 1, 2050, 25, 2) == 1, "and on");

    /* a short recording, then one whose timecode starts again a little earlier: all tape */
    marvin_playdir_reset(&p);
    ok = 1;
    for (int k = 0; k < 50; k++) ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
    for (int k = 0; k < 15; k++) ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
    CHECK(ok, "a timecode reset 2 s back is another recording, every frame of it tape");

    /* damaged tape: a garbled timecode a frame back or repeated now and then is tape */
    marvin_playdir_reset(&p);
    ok = 1;
    for (int k = 500; k < 600; k++) {
        ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
        if (k % 7 == 0) ok &= marvin_playdir_feed(&p, 1, k - 1, 25, 2);
        if (k % 11 == 0) ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
    }
    CHECK(ok, "garbled timecodes on damaged tape are tape");

    /* a stopped deck's still frame: tape until it repeats for MARVIN_PLAYDIR_STILL_S (25 frames) */
    marvin_playdir_reset(&p);
    for (int k = 700; k < 750; k++) marvin_playdir_feed(&p, 1, k, 25, 2);
    taken = 0;
    for (int i = 0; i < 50; i++) taken += marvin_playdir_feed(&p, 1, 749, 25, 2);
    CHECK(taken == 24, "a still frame repeated is not tape after a second");
    CHECK(marvin_playdir_feed(&p, 1, 750, 25, 2) == 1, "playing on from it is tape again");

    /* damaged tape repeating one timecode for 10 frames while the deck plays on (NV-GS17,
     * 2026-12-19): all tape */
    marvin_playdir_reset(&p);
    ok = 1;
    for (int k = 800; k < 850; k++) ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
    for (int i = 0; i < 10; i++) ok &= marvin_playdir_feed(&p, 1, 849, 25, 2);
    for (int k = 850; k < 900; k++) ok &= marvin_playdir_feed(&p, 1, k, 25, 2);
    CHECK(ok && !p.dropping, "a timecode repeated for 10 frames on damaged tape is tape");

    /* a timecode reset (new recording at 00:00:00:00): tape at once */
    marvin_playdir_reset(&p);
    for (int k = 90000; k < 90050; k++) marvin_playdir_feed(&p, 1, k, 25, 2);
    CHECK(marvin_playdir_feed(&p, 1, 0, 25, 2) == 1, "a jump back by more than the window is another recording");
    CHECK(marvin_playdir_feed(&p, 1, 1, 25, 2) == 1, "and goes on as tape");

    /* HDV: keys on GOPs only (DTS, 90 kHz); the pictures in between follow the GOP's verdict */
    marvin_playdir_reset(&p);
    ok = 1;
    for (int g = 0; g < 20; g++) {
        ok &= marvin_playdir_feed(&p, 1, 900000 + g * 45045, 90000, 90000);
        for (int i = 0; i < 11; i++) ok &= marvin_playdir_feed(&p, 0, 0, 90000, 90000);
    }
    CHECK(ok, "HDV forward play is tape");
    marvin_playdir_feed(&p, 1, 900000 + 17 * 45045, 90000, 90000);  /* one step back: may be a reset */
    CHECK(marvin_playdir_feed(&p, 1, 900000 + 15 * 45045, 90000, 90000) == 0, "HDV GOP going back again is not tape");
    CHECK(marvin_playdir_feed(&p, 0, 0, 90000, 90000) == 0, "nor the pictures after it");
    CHECK(marvin_playdir_feed(&p, 1, 900000 + 20 * 45045, 90000, 90000) == 1, "a GOP past the last one is tape again");
    CHECK(marvin_playdir_feed(&p, 0, 0, 90000, 90000) == 1, "and the pictures after it");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all marvin_playdir tests passed\n");
    return 0;
}
