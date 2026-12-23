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


#include "pin_colstd.h"

/* PAL-60 before NTSC 4.43 (the same carrier): the chip does not lock to NTSC 4.43 when set to PAL-60
 * (measured); the other way round is not known. */
static const pinnacle_std_t g_order[PIN_COLSTD_N] = { PINNACLE_STD_NTSC, PINNACLE_STD_PAL_60, PINNACLE_STD_NTSC_443 };

static int order_of(pinnacle_std_t std)
{
    for (int i = 0; i < PIN_COLSTD_N; i++)
        if (g_order[i] == std)
            return i;
    return 0;
}

void pin_colstd_init(pin_colstd_t *t, pinnacle_std_t cur)
{
    t->cur = t->found = g_order[order_of(cur)];
    t->held = 0;
    t->tries = 0;
    t->since = -1;
}

int pin_colstd_poll(pin_colstd_t *t, double now, int locked, int colour, int capturing)
{
    if (!locked) {
        t->since = -1;   /* no signal: says nothing about the colour */
        return 0;
    }
    if (colour) {
        t->found = t->cur;
        t->held = 1;
        t->tries = 0;
        t->since = -1;
        return 0;
    }
    if (t->since < 0) {
        t->since = now;
        return 0;
    }
    int resting = t->tries >= PIN_COLSTD_ROUNDS * PIN_COLSTD_N;
    if (now - t->since < (resting ? PIN_COLSTD_REST_S : t->held ? PIN_COLSTD_LOST_S : PIN_COLSTD_TRY_S))
        return 0;
    if (resting) {
        if (capturing)
            return 0;
        t->tries = 0;
    }
    t->held = 0;
    t->since = now;
    t->tries++;
    pinnacle_std_t next = g_order[(order_of(t->cur) + 1) % PIN_COLSTD_N];
    if (t->tries >= PIN_COLSTD_ROUNDS * PIN_COLSTD_N)
        next = t->found;
    int change = next != t->cur;
    t->cur = next;
    return change;
}
