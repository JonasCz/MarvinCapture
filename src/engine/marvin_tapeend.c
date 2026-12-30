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

#include "marvin_tapeend.h"

#include <string.h>

void marvin_tapeend_reset(marvin_tapeend_t *t)
{
    memset(t, 0, sizeof(*t));
    t->cmd_t = -1;
    t->play_since = -1;
    t->left_since = -1;
}

void marvin_tapeend_command(marvin_tapeend_t *t, double now)
{
    marvin_tapeend_reset(t);
    t->cmd_t = now;
}

int marvin_tapeend_observe(marvin_tapeend_t *t, double now, marvin_deck_state_t deck, int forward_units,
                           int not_forward)
{
    if (t->ended)
        return 1;
    if (t->cmd_t >= 0 && now - t->cmd_t < MARVIN_TAPEEND_SETTLE_S)
        return 0;
    if (!t->play_seen) {
        if (deck == MARVIN_DECK_PLAYING && forward_units && !not_forward) {
            if (t->play_since < 0)
                t->play_since = now;
            if (now - t->play_since >= MARVIN_TAPEEND_PLAY_S)
                t->play_seen = 1;
        } else {
            t->play_since = -1;
        }
        return 0;
    }
    /* pictures played forward arriving: whatever the last poll said, not the end */
    int going = forward_units && !not_forward;
    int left = !going && (deck == MARVIN_DECK_STOPPED || deck == MARVIN_DECK_REWINDING ||
                          deck == MARVIN_DECK_FAST_FORWARD || deck == MARVIN_DECK_NO_TAPE ||
                          (deck == MARVIN_DECK_PLAYING && not_forward));
    if (!left) {
        t->left_since = -1;
        return 0;
    }
    if (t->left_since < 0)
        t->left_since = now;
    if (now - t->left_since >= (deck == MARVIN_DECK_PLAYING ? MARVIN_TAPEEND_PLAYING_S : MARVIN_TAPEEND_SETTLE_S)) {
        t->ended = 1;
        t->ended_t = t->left_since;
    }
    return t->ended;
}
