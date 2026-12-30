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

#include "marvin_playdir.h"

#include <math.h>
#include <string.h>

void marvin_playdir_reset(marvin_playdir_t *p)
{
    memset(p, 0, sizeof(*p));
}

int marvin_playdir_feed(marvin_playdir_t *p, int key_valid, int64_t key, double per_s, int64_t step)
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
        if (d > 0 || (double)-d > MARVIN_PLAYDIR_WINDOW_S * per_s) {
            /* forward, or another recording */
            if (d > 0 && d <= step)
                p->unit_key = d;
            p->last = key;
            p->suspect = 0;
            p->rep = 0;
            return 1;
        }
        if (-d <= step) {
            /* the same timecode or a frame or two back: a garbled timecode on damaged tape is
             * still tape; the same picture over and over is a stopped deck's still frame */
            int64_t uk = p->unit_key > 0 ? p->unit_key : 1;
            double still = ceil(MARVIN_PLAYDIR_STILL_S * per_s / (double)uk);
            int need = still > MARVIN_PLAYDIR_REPEAT ? (int)still : MARVIN_PLAYDIR_REPEAT;
            if (++p->rep < need)
                return 1;
        } else if (!p->suspect) {
            /* one step back: a timecode reset at a new recording looks the same; only what
             * comes next tells */
            p->last = key;
            p->suspect = 1;
            p->rep = 0;
            return 1;
        }
        /* back again, or a still frame: rewinding, searching, stopped */
        p->dropping = 1;
        p->suspect = 0;
        p->rep = 0;
        p->run = 0;
    }
    /* not playing forward: until units follow each other forward again, from past where it was
     * or MARVIN_PLAYDIR_RUN in a row (the deck plays again from there) */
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
    if (p->run >= MARVIN_PLAYDIR_RUN) {
        p->last = key;
        p->dropping = 0;
        p->run = 0;
        return 1;
    }
    p->dropped++;
    return 0;
}
