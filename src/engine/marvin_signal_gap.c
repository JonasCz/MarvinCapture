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

#include "marvin_signal_gap.h"

#include <string.h>

void marvin_siggap_init(marvin_siggap_t *g)
{
    memset(g, 0, sizeof(*g));
    g->change_s = -1.0;
}

int marvin_siggap_status(marvin_siggap_t *g, double now, int locked, int interlaced)
{
    locked = locked != 0;
    interlaced = interlaced != 0;
    int changed = g->polled && (locked != g->locked || interlaced != g->interlaced);
    g->polled = 1;
    g->locked = locked;
    g->interlaced = interlaced;
    if (!changed)
        return 0;
    g->change_s = now;
    /* the waiting ones are all at most MARVIN_SIGGAP_BEFORE_S old (expire() runs before each poll,
     * but check anyway): all before this change, so all signal gaps */
    int n = 0, keep = 0;
    for (int i = 0; i < g->npend; i++) {
        if (now - g->pend_s[i] <= MARVIN_SIGGAP_BEFORE_S)
            n++;
        else
            g->pend_s[keep++] = g->pend_s[i];
    }
    g->npend = keep;
    return n;
}

int marvin_siggap_missing(marvin_siggap_t *g, double now)
{
    if (g->polled && (!g->locked || !g->interlaced))
        return 1;
    if (g->change_s >= 0 && now - g->change_s <= MARVIN_SIGGAP_AFTER_S)
        return 1;
    if (g->npend >= MARVIN_SIGGAP_PENDING)
        return -1;
    g->pend_s[g->npend++] = now;
    return 0;
}

int marvin_siggap_expire(marvin_siggap_t *g, double now)
{
    int n = 0, keep = 0;
    for (int i = 0; i < g->npend; i++) {
        if (now - g->pend_s[i] > MARVIN_SIGGAP_BEFORE_S)
            n++;
        else
            g->pend_s[keep++] = g->pend_s[i];
    }
    g->npend = keep;
    return n;
}

int marvin_siggap_flush(marvin_siggap_t *g)
{
    int n = g->npend;
    g->npend = 0;
    return n;
}
