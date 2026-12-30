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

#include "marvin_tapesys.h"
#include <string.h>

void marvin_tapesys_reset(marvin_tapesys_t *t)
{
    memset(t, 0, sizeof(*t));
}

int marvin_tapesys_feed(marvin_tapesys_t *t, const dv_frame_info_t *info)
{
    if (!info->dsf_valid || !info->tape_sys_valid)
        return 0;
    int differs = info->tape_is_pal != info->is_pal;
    if (differs != t->differs) {
        t->differs = differs;
        t->run = 0;
    }
    if (t->run < MARVIN_TAPESYS_FRAMES)
        t->run++;
    if (t->run < MARVIN_TAPESYS_FRAMES)
        return 0;
    if (!differs) {
        t->warned = 0;
        return 0;
    }
    if (t->warned)
        return 0;
    t->warned = 1;
    return 1;
}

const char *marvin_tapesys_text(int camera_pal)
{
    return camera_pal
        ? "This is an NTSC tape in a PAL camera. The picture and sound will be scrambled and about one "
          "frame in six is lost. Play it in an NTSC camera instead. You can still capture it."
        : "This is a PAL tape in an NTSC camera. The picture and sound will be scrambled and most "
          "frames lose part of the picture. Play it in a PAL camera instead. You can still capture it.";
}
