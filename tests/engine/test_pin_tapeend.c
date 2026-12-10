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

/* The deck leaving PLAY by itself (pin_tapeend.h). */

#include "pin_tapeend.h"
#include <stdio.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* PLAY sent at 0, playing with units from 1 s to `until`. */
static void play(pin_tapeend_t *t, double until)
{
    pin_tapeend_reset(t);
    pin_tapeend_command(t, 0);
    for (double now = 0; now < until; now += 0.5)
        pin_tapeend_observe(t, now, now < 1 ? PIN_DECK_STOPPED : PIN_DECK_PLAYING, now >= 1, 0);
}

int main(void)
{
    pin_tapeend_t t;

    /* the camcorder rewinds by itself at the tape's end */
    play(&t, 60);
    CHECK(!t.ended, "playing: not ended");
    CHECK(pin_tapeend_observe(&t, 60, PIN_DECK_REWINDING, 0, 0), "REW by itself: ended");
    CHECK(t.ended_t == 60, "when it ended");
    CHECK(pin_tapeend_observe(&t, 61, PIN_DECK_STOPPED, 0, 0), "stays ended");

    /* it stops at the tape's end */
    play(&t, 60);
    CHECK(pin_tapeend_observe(&t, 60, PIN_DECK_STOPPED, 0, 0), "stopped by itself: ended");

    /* the state poll still says PLAYING, but the pictures go back (reverse search) */
    play(&t, 60);
    CHECK(pin_tapeend_observe(&t, 60, PIN_DECK_PLAYING, 1, 1), "pictures not forward: ended");

    /* paused on the camera: not the end */
    play(&t, 60);
    CHECK(!pin_tapeend_observe(&t, 60, PIN_DECK_PAUSED, 0, 0), "paused: not ended");

    /* "stopped" while PLAY is still threading: not the end */
    pin_tapeend_reset(&t);
    pin_tapeend_command(&t, 0);
    CHECK(!pin_tapeend_observe(&t, 0.5, PIN_DECK_STOPPED, 0, 0), "threading: stopped is no end");
    CHECK(!pin_tapeend_observe(&t, 3.5, PIN_DECK_PLAYING, 1, 0), "playing");
    CHECK(!pin_tapeend_observe(&t, 4.0, PIN_DECK_STOPPED, 0, 0), "too short a play: no end");

    /* playing into blank tape (no units): a stop then is not counted either */
    pin_tapeend_reset(&t);
    pin_tapeend_command(&t, 0);
    for (double now = 3; now < 20; now += 0.5)
        pin_tapeend_observe(&t, now, PIN_DECK_PLAYING, 0, 0);
    CHECK(!pin_tapeend_observe(&t, 20, PIN_DECK_STOPPED, 0, 0), "no units played: no end");

    /* our own command (a retry winding back, --stop) starts over */
    play(&t, 60);
    pin_tapeend_command(&t, 60);
    CHECK(!pin_tapeend_observe(&t, 61, PIN_DECK_REWINDING, 0, 0), "our REW: no end");
    CHECK(!pin_tapeend_observe(&t, 70, PIN_DECK_REWINDING, 0, 0), "our REW later: no end");

    /* nothing sent at all (a capture of a tape started on the camera): the same rules */
    pin_tapeend_reset(&t);
    for (double now = 0; now < 10; now += 0.5)
        pin_tapeend_observe(&t, now, PIN_DECK_PLAYING, 1, 0);
    CHECK(pin_tapeend_observe(&t, 10, PIN_DECK_REWINDING, 0, 0), "no command sent: REW ends it");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_tapeend: all passed\n");
    return 0;
}
