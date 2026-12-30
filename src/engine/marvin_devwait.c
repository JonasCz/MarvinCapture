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

#include "marvin_devwait.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

unsigned marvin_devwait_slot(const char *want)
{
    if (!want || !want[0] || strcmp(want, "first") == 0)
        return 0;
    uint32_t h = 2166136261u;   /* FNV-1a */
    for (const unsigned char *p = (const unsigned char *)want; *p; p++) {
        h ^= (uint32_t)tolower(*p);
        h *= 16777619u;
    }
    return (unsigned)(h % MARVIN_DEVWAIT_SLOTS);
}

unsigned marvin_devwait_start_delay_ms(const char *want)
{
    return marvin_devwait_slot(want) * MARVIN_DEVWAIT_SLOT_MS;
}

int marvin_devwait_again(double elapsed_s, double limit_s, int busy)
{
    return busy && elapsed_s >= 0 && elapsed_s < limit_s;
}
