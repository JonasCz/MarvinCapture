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


/* The hardware decoder's (SAA7113) colour system on a 60 Hz source, for the standard "Auto": NTSC,
 * NTSC 4.43 or PAL-60. The chip finds 50 / 60 Hz by itself, not the colour system: it decodes the
 * one register 0x0e names, and its status byte (0x1f b0, RDCAP: all internal loops locked) says
 * whether the chroma loop holds with it. So the ones there are get tried in turn until one locks.
 * Pure: no I/O, the caller polls the chip and writes what this says (tests/engine/test_pin_colstd.c).
 *
 * A black and white source (no burst) locks none: after PIN_COLSTD_ROUNDS rounds it rests at the
 * last one that locked (NTSC to begin with) and tries again every PIN_COLSTD_REST_S, not while the
 * caller captures (each try changes the luma's notch filter a little). */
#ifndef PIN_COLSTD_H
#define PIN_COLSTD_H

#include "pinnacle_analog.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_COLSTD_TRY_S   0.7    /* how long each one gets to lock */
#define PIN_COLSTD_LOST_S  1.5    /* one that had locked: gone for so long before others are tried */
#define PIN_COLSTD_REST_S  20.0
#define PIN_COLSTD_ROUNDS  2
#define PIN_COLSTD_N       3      /* the systems tried */

typedef struct {
    pinnacle_std_t cur;       /* what the chip is set to */
    pinnacle_std_t found;     /* the last one that locked (NTSC to begin with): what a GUI shows */
    int held;                 /* cur has locked */
    int tries;                /* others tried since */
    double since;             /* start of the present wait; < 0: not waiting */
} pin_colstd_t;

/* cur: what the chip is set to (one that is not a 60 Hz colour system counts as NTSC). */
void pin_colstd_init(pin_colstd_t *t, pinnacle_std_t cur);

/* One poll at time now (seconds): locked = a 60 Hz signal is there (the line loop locked), colour
 * = RDCAP. capturing: no new rounds from rest. 1 = set the chip to t->cur, 0 = leave it. */
int pin_colstd_poll(pin_colstd_t *t, double now, int locked, int colour, int capturing);

#ifdef __cplusplus
}
#endif

#endif
