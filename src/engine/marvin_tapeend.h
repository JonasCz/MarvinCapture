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

/* Did the deck leave PLAY by itself? At the end of the tape a camcorder stops, or rewinds on its
 * own (the DV camcorder of 2026-12-09: REW in the TRANSPORT STATE answer, reverse search pictures,
 * then stopped); a deck also leaves PLAY when someone presses its own stop button. Nobody sent a
 * command for it.
 *
 * "Ended" needs, since the last transport command this program sent:
 *   - the deck reported PLAYING while units played forward arrived, for MARVIN_TAPEEND_PLAY_S (so
 *     the threading after PLAY, when a deck can still report "stopped", is over), and then
 *   - the deck reports STOPPED, REWINDING, FAST_FORWARD or NO_TAPE, or the units stop playing
 *     forward (marvin_playdir: timecode going back or standing still) while it says PLAYING.
 * PAUSED is not an end: a pause is resumed. Each transport command this program sends starts
 * over (the retry's own winding, a script's --stop, the GUI's buttons).
 *
 * That must last MARVIN_TAPEEND_SETTLE_S without a break before it counts: units played forward
 * arriving again (or PAUSED, or anything that is not "left") start the wait over. A damaged
 * stretch of tape can repeat one timecode often enough to look like a still frame for a few
 * dozen ms (2026-12-19, NV-GS17: 40 ms) while the camera plays on; a real end (still frame,
 * stop, rewind) stays that way for seconds. Once counted, `ended` latches (until a command).
 *
 * While the deck says that it plays, that wait is MARVIN_TAPEEND_PLAYING_S: a deck that cannot read
 * the tape repeats one frame for seconds and then goes on (Sony DSR deck on an HDV recording,
 * 2026-12-29: more than 3 s, 14 s before the recording's end).
 *
 * Pure, no I/O; test: tests/engine/test_marvin_tapeend.c. */
#ifndef MARVIN_TAPEEND_H
#define MARVIN_TAPEEND_H

#include "../api/marvin_api.h"

#define MARVIN_TAPEEND_SETTLE_S 3.0  /* after a command: its answer and the threading; and how
                                      long "left PLAY" must last before it is the end */
#define MARVIN_TAPEEND_PLAYING_S 15.0 /* the same while the deck says that it plays */
#define MARVIN_TAPEEND_PLAY_S 2.0  /* playing forward this long before a stop counts */

typedef struct {
    double cmd_t;           /* when the last transport command was sent (-1 none) */
    double play_since;      /* playing forward with units arriving since (-1 not) */
    int play_seen;          /* played forward for MARVIN_TAPEEND_PLAY_S since the command */
    double left_since;      /* seen leaving PLAY without a break since (-1 not) */
    int ended;              /* the deck left PLAY by itself, for MARVIN_TAPEEND_SETTLE_S */
    double ended_t;         /* when it left (the start of that wait) */
} marvin_tapeend_t;

void marvin_tapeend_reset(marvin_tapeend_t *t);
/* This program sent a transport command (PLAY, STOP, REW, a search...) at now. */
void marvin_tapeend_command(marvin_tapeend_t *t, double now);
/* One look: the deck's state as last reported, whether units played forward are arriving (one
 * in the last second or so), and whether what arrives is not played forward (marvin_playdir
 * dropping). Returns ended. */
int marvin_tapeend_observe(marvin_tapeend_t *t, double now, marvin_deck_state_t deck, int forward_units,
                           int not_forward);

#endif
