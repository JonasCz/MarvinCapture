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

/* The deck leaving PLAY by itself (marvin_tapeend.h). */

#include "marvin_tapeend.h"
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
static void play(marvin_tapeend_t *t, double until)
{
    marvin_tapeend_reset(t);
    marvin_tapeend_command(t, 0);
    for (double now = 0; now < until; now += 0.5)
        marvin_tapeend_observe(t, now, now < 1 ? MARVIN_DECK_STOPPED : MARVIN_DECK_PLAYING, now >= 1, 0);
}

/* The same look every 0.1 s from `from` for `secs`; returns the last answer. */
static int hold(marvin_tapeend_t *t, double from, double secs, marvin_deck_state_t deck, int fwd, int nf)
{
    int r = 0;
    int n = (int)(secs * 10 + 0.5);
    for (int i = 0; i <= n; i++)
        r = marvin_tapeend_observe(t, from + i / 10.0, deck, fwd, nf);
    return r;
}

int main(void)
{
    marvin_tapeend_t t;

    /* the camcorder rewinds by itself at the tape's end: counted once it lasted the settle time */
    play(&t, 60);
    CHECK(!t.ended, "playing: not ended");
    CHECK(!marvin_tapeend_observe(&t, 60, MARVIN_DECK_REWINDING, 0, 0), "REW by itself: not yet");
    CHECK(!hold(&t, 60.1, MARVIN_TAPEEND_SETTLE_S - 0.3, MARVIN_DECK_REWINDING, 0, 0), "REW: still settling");
    CHECK(hold(&t, 63.0, 0.2, MARVIN_DECK_REWINDING, 0, 0), "REW by itself for the settle time: ended");
    CHECK(t.ended_t == 60, "when it ended (it left PLAY then)");
    CHECK(marvin_tapeend_observe(&t, 64, MARVIN_DECK_STOPPED, 0, 0), "stays ended");
    CHECK(marvin_tapeend_observe(&t, 65, MARVIN_DECK_PLAYING, 1, 0), "latched: stays ended");

    /* it stops at the tape's end */
    play(&t, 60);
    CHECK(hold(&t, 60, MARVIN_TAPEEND_SETTLE_S, MARVIN_DECK_STOPPED, 0, 0), "stopped by itself: ended");

    /* the state poll still says PLAYING, but the pictures go back (reverse search) */
    play(&t, 60);
    CHECK(!hold(&t, 60, 5, MARVIN_DECK_PLAYING, 1, 1), "pictures not forward, says that it plays: not yet");
    CHECK(hold(&t, 65.1, MARVIN_TAPEEND_PLAYING_S - 5, MARVIN_DECK_PLAYING, 1, 1), "pictures not forward: ended");

    /* still frame at the end, then no pictures at all (dropping stays set): ended */
    play(&t, 60);
    CHECK(!hold(&t, 60, 1.0, MARVIN_DECK_PLAYING, 1, 1), "still frame: not yet");
    CHECK(hold(&t, 61.1, MARVIN_TAPEEND_PLAYING_S - 1, MARVIN_DECK_PLAYING, 0, 1), "still frame then nothing: ended");
    /* ... and the state says so at last: at once */
    play(&t, 60);
    CHECK(!hold(&t, 60, 5, MARVIN_DECK_PLAYING, 1, 1), "still frame for 5 s: not yet");
    CHECK(marvin_tapeend_observe(&t, 65.1, MARVIN_DECK_STOPPED, 0, 1), "then stopped: ended");

    /* 2026-12-29 (Sony DSR deck, a recording it cannot read): one frame for 8 s, then it plays on */
    play(&t, 60);
    CHECK(!hold(&t, 60, 8, MARVIN_DECK_PLAYING, 0, 1), "one frame for 8 s: not the end");
    CHECK(!hold(&t, 68.1, 5, MARVIN_DECK_PLAYING, 1, 0), "and on: not ended");

    /* 2026-12-19 (NV-GS17): a damaged stretch repeats one timecode, marvin_playdir calls it a still
     * frame for 40 ms, then the camera plays on forward: not the end */
    play(&t, 60);
    CHECK(!marvin_tapeend_observe(&t, 60.00, MARVIN_DECK_PLAYING, 0, 1), "blip: not yet");
    CHECK(!marvin_tapeend_observe(&t, 60.04, MARVIN_DECK_PLAYING, 1, 0), "forward again");
    CHECK(!hold(&t, 60.1, 10, MARVIN_DECK_PLAYING, 1, 0), "blip then forward play: not ended");
    CHECK(!t.ended, "blip: no latch left behind");

    /* a blip of under 1 s, twice, with play between: each starts the wait over */
    play(&t, 60);
    CHECK(!hold(&t, 60, 0.9, MARVIN_DECK_PLAYING, 1, 1), "blip 1");
    CHECK(!hold(&t, 61, 0.5, MARVIN_DECK_PLAYING, 1, 0), "play");
    CHECK(!hold(&t, 61.6, 0.9, MARVIN_DECK_PLAYING, 1, 1), "blip 2");
    CHECK(!hold(&t, 62.6, 5, MARVIN_DECK_PLAYING, 1, 0), "two short blips: not ended");

    /* a stray "stopped" poll answer while pictures play forward: not the end */
    play(&t, 60);
    CHECK(!hold(&t, 60, 5, MARVIN_DECK_STOPPED, 1, 0), "stopped poll, forward pictures: not ended");

    /* a short stopped poll, then playing again: not the end */
    play(&t, 60);
    CHECK(!hold(&t, 60, 1.0, MARVIN_DECK_STOPPED, 0, 0), "short stop");
    CHECK(!hold(&t, 61.1, 5, MARVIN_DECK_PLAYING, 1, 0), "short stop then play: not ended");

    /* paused on the camera: not the end */
    play(&t, 60);
    CHECK(!hold(&t, 60, 10, MARVIN_DECK_PAUSED, 0, 0), "paused: not ended");
    /* a pause breaks a "left PLAY" wait */
    play(&t, 60);
    CHECK(!hold(&t, 60, 2, MARVIN_DECK_STOPPED, 0, 0), "stopped 2 s");
    CHECK(!marvin_tapeend_observe(&t, 62.1, MARVIN_DECK_PAUSED, 0, 0), "paused");
    CHECK(!hold(&t, 62.2, 2, MARVIN_DECK_STOPPED, 0, 0), "stopped again: the wait starts over");

    /* "stopped" while PLAY is still threading: not the end */
    marvin_tapeend_reset(&t);
    marvin_tapeend_command(&t, 0);
    CHECK(!marvin_tapeend_observe(&t, 0.5, MARVIN_DECK_STOPPED, 0, 0), "threading: stopped is no end");
    CHECK(!marvin_tapeend_observe(&t, 3.5, MARVIN_DECK_PLAYING, 1, 0), "playing");
    CHECK(!hold(&t, 4.0, 5, MARVIN_DECK_STOPPED, 0, 0), "too short a play: no end");

    /* playing into blank tape (no units): a stop then is not counted either */
    marvin_tapeend_reset(&t);
    marvin_tapeend_command(&t, 0);
    for (double now = 3; now < 20; now += 0.5)
        marvin_tapeend_observe(&t, now, MARVIN_DECK_PLAYING, 0, 0);
    CHECK(!hold(&t, 20, 5, MARVIN_DECK_STOPPED, 0, 0), "no units played: no end");

    /* our own command (a retry winding back, --stop) starts over */
    play(&t, 60);
    marvin_tapeend_command(&t, 60);
    CHECK(!hold(&t, 61, 9, MARVIN_DECK_REWINDING, 0, 0), "our REW: no end");

    /* nothing sent at all (a capture of a tape started on the camera): the same rules */
    marvin_tapeend_reset(&t);
    for (double now = 0; now < 10; now += 0.5)
        marvin_tapeend_observe(&t, now, MARVIN_DECK_PLAYING, 1, 0);
    CHECK(hold(&t, 10, MARVIN_TAPEEND_SETTLE_S, MARVIN_DECK_REWINDING, 0, 0), "no command sent: REW ends it");

    /* a command while it waits to count the end: starts over */
    play(&t, 60);
    CHECK(!hold(&t, 60, 2, MARVIN_DECK_STOPPED, 0, 0), "stopped 2 s");
    marvin_tapeend_command(&t, 62);
    CHECK(!hold(&t, 62, 5, MARVIN_DECK_STOPPED, 0, 0), "our command: no end");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_tapeend: all passed\n");
    return 0;
}
