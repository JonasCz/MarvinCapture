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

/* Is the deck playing the tape forward? From the units' keys (DV: the subcode timecode in frames;
 * HDV: the DTS of a GOP's first picture, 90 kHz).
 *
 * A deck can leave PLAY on its own: at the end of the tape most camcorders rewind, sending reverse
 * search pictures (timecode going back) and then, stopped, the same still frame again and again.
 * Those are no tape to capture. Taken as frames they went into the file with every block an error,
 * and with retry each looked like fresh damage: a re-read played to the tape's end again, the deck
 * rewound again, and a new section opened, without end.
 *
 * A keyed unit that goes back (by more than `step`) within MARVIN_PLAYDIR_WINDOW_S of the last unit
 * played forward a second time in a row, or the same timecode for MARVIN_PLAYDIR_STILL_S in a row (at
 * least MARVIN_PLAYDIR_REPEAT units; damaged tape can repeat one timecode for several frames while the
 * deck plays on: 10 frames on the NV-GS17 of 2026-12-19),
 * is not tape, and neither are the keyless units after it. A frame or two back, or a repeat, is
 * still tape: damaged tape garbles its timecode, and those frames belong in the file. One step
 * back alone is tape: a new recording whose timecode was reset looks the same
 * (at the tape's end that lets one search picture through, within the seconds a retry ignores at
 * a recording's end). A jump back by more than the window is another recording: tape. After
 * units that are not tape, tape again: a unit past the last one played forward, or units that
 * follow each other forward MARVIN_PLAYDIR_RUN times in a row (the deck plays again from there).
 *
 * Pure, no I/O; test: tests/engine/test_marvin_playdir.c. */
#ifndef MARVIN_PLAYDIR_H
#define MARVIN_PLAYDIR_H

#include <stdint.h>

#define MARVIN_PLAYDIR_WINDOW_S 10.0
#define MARVIN_PLAYDIR_RUN 3
#define MARVIN_PLAYDIR_STILL_S 1.0 /* the same timecode this long in a row: a still frame ... */
#define MARVIN_PLAYDIR_REPEAT 10   /* ... and at least this many units (HDV: GOPs) */

typedef struct {
    int have;           /* a unit played forward was seen */
    int64_t last;       /* its key */
    int dropping;       /* the last keyed unit was not tape: keyless ones after it are not either */
    int suspect;        /* the last keyed unit was one step back (tape, or the deck going back) */
    int rep;            /* keyed units in a row at most `step` back from the last (or the same) */
    int run;            /* keyed units not tape so far that follow each other forward */
    int64_t run_last;
    int64_t unit_key;   /* how far the key goes from one unit to the next in forward play (0 not seen) */
    int64_t dropped;    /* units not taken since the last reset (for the log) */
} marvin_playdir_t;

void marvin_playdir_reset(marvin_playdir_t *p);

/* One unit. per_s: keys per second (DV: the frame rate, HDV: 90000); step: how far the key of a
 * unit that follows the one before goes at most (DV: 2 frames, HDV: a second). Returns 1 when it is tape
 * played forward, 0 when the deck is not playing forward (rewinding, searching, a still frame). */
int marvin_playdir_feed(marvin_playdir_t *p, int key_valid, int64_t key, double per_s, int64_t step);

#endif
