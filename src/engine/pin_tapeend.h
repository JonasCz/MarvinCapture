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
 *   - the deck reported PLAYING while units played forward arrived, for PIN_TAPEEND_PLAY_S (so
 *     the threading after PLAY, when a deck can still report "stopped", is over), and then
 *   - the deck reports STOPPED, REWINDING, FAST_FORWARD or NO_TAPE, or the units stop playing
 *     forward (pin_playdir: timecode going back or standing still) while it says PLAYING.
 * PAUSED is not an end: a pause is resumed. Each transport command this program sends starts
 * over (the retry's own winding, a script's --stop, the GUI's buttons).
 *
 * Pure, no I/O; test: tests/engine/test_pin_tapeend.c. */
#ifndef PIN_TAPEEND_H
#define PIN_TAPEEND_H

#include "../api/pin_api.h"

#define PIN_TAPEEND_SETTLE_S 3.0   /* after a command: its answer and the threading */
#define PIN_TAPEEND_PLAY_S 2.0     /* playing forward this long before a stop counts */

typedef struct {
    double cmd_t;           /* when the last transport command was sent (-1 none) */
    double play_since;      /* playing forward with units arriving since (-1 not) */
    int play_seen;          /* played forward for PIN_TAPEEND_PLAY_S since the command */
    int ended;              /* the deck left PLAY by itself */
    double ended_t;
} pin_tapeend_t;

void pin_tapeend_reset(pin_tapeend_t *t);
/* This program sent a transport command (PLAY, STOP, REW, a search...) at now. */
void pin_tapeend_command(pin_tapeend_t *t, double now);
/* One look: the deck's state as last reported, whether units played forward are arriving (one
 * in the last second or so), and whether what arrives is not played forward (pin_playdir
 * dropping). Returns ended. */
int pin_tapeend_observe(pin_tapeend_t *t, double now, pin_deck_state_t deck, int forward_units,
                        int not_forward);

#endif
