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

#include "pin_playdir.h"

#include <string.h>

void pin_playdir_reset(pin_playdir_t *p)
{
    memset(p, 0, sizeof(*p));
}

int pin_playdir_feed(pin_playdir_t *p, int key_valid, int64_t key, double per_s, int64_t step)
{
    if (step < 1)
        step = 1;
    if (per_s <= 0)
        per_s = 25.0;
    if (!key_valid) {
        if (p->dropping) {
            p->dropped++;
            return 0;
        }
        return 1;
    }
    if (!p->have) {
        p->have = 1;
        p->last = key;
        return 1;
    }
    int64_t d = key - p->last;
    if (!p->dropping) {
        if (d > 0 || (double)-d > PIN_PLAYDIR_WINDOW_S * per_s) {
            /* forward, or another recording */
            p->last = key;
            p->suspect = 0;
            return 1;
        }
        if (d < 0 && !p->suspect) {
            /* one step back: a timecode reset at a new recording looks the same; only what
             * comes next tells */
            p->last = key;
            p->suspect = 1;
            return 1;
        }
        /* back again, or the same timecode again: rewinding, searching, a still frame */
        p->dropping = 1;
        p->suspect = 0;
        p->run = 0;
    }
    /* not playing forward: until units follow each other forward again, from past where it was
     * or PIN_PLAYDIR_RUN in a row (the deck plays again from there) */
    if (d > 0) {
        p->last = key;
        p->dropping = 0;
        p->run = 0;
        return 1;
    }
    int64_t f = key - p->run_last;
    if (p->run > 0 && f > 0 && f <= step)
        p->run++;
    else
        p->run = 1;
    p->run_last = key;
    if (p->run >= PIN_PLAYDIR_RUN) {
        p->last = key;
        p->dropping = 0;
        p->run = 0;
        return 1;
    }
    p->dropped++;
    return 0;
}
