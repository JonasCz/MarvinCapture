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

#include "marvin_tapespeed.h"

#include <math.h>
#include <string.h>

#define GAP_MAX 4       /* frames without a number in between */

void marvin_tapespeed_reset(marvin_tapespeed_t *t)
{
    memset(t, 0, sizeof(*t));
}

static int kind_of(double per_frame, int pal)
{
    static const struct { int kind; double tracks; } K[] = { { MARVIN_TAPESPEED_SP, 12 }, { MARVIN_TAPESPEED_LP, 8 }, { MARVIN_TAPESPEED_DVCAM, 18 } };
    for (int i = 0; i < 3; i++) {
        const double tracks = K[i].tracks * (pal ? 1.0 : 10.0 / 12.0);
        if (fabs(per_frame - tracks) < 0.19 * tracks)
            return K[i].kind;
    }
    return MARVIN_TAPESPEED_UNKNOWN;
}

int marvin_tapespeed_feed(marvin_tapespeed_t *t, int atn_valid, int32_t atn, int pal)
{
    t->gap++;
    if (!atn_valid) {
        if (t->gap > GAP_MAX)
            t->have = t->run = 0;
        return t->kind;
    }
    const int kind = t->have ? kind_of(((double)atn - t->atn) / t->gap, pal) : MARVIN_TAPESPEED_UNKNOWN;
    if (kind == MARVIN_TAPESPEED_UNKNOWN)
        t->run = 0;
    else
        t->run = kind == t->run_kind ? t->run + t->gap : t->gap;
    t->run_kind = kind;
    if (t->run >= MARVIN_TAPESPEED_FRAMES)
        t->kind = kind;
    t->have = 1;
    t->atn = atn;
    t->gap = 0;
    return t->kind;
}

const char *marvin_tapespeed_name(int kind)
{
    return kind == MARVIN_TAPESPEED_SP ? "SP" : kind == MARVIN_TAPESPEED_LP ? "LP" : kind == MARVIN_TAPESPEED_DVCAM ? "DVCAM" : "";
}
