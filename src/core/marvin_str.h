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

/* Bounded string copy. */

#ifndef MARVIN_STR_H
#define MARVIN_STR_H

#include <stddef.h>
#include <string.h>

/* Copies src into dst (cap bytes), always terminating it (nothing written if cap is 0). Unlike
 * strncpy it does not pad, and unlike snprintf("%s") GCC cannot warn that it may truncate: the
 * caller decides what a cut means. Returns 1 if all of src fitted, 0 if it was cut. */
static inline int marvin_str_copy(char *dst, size_t cap, const char *src)
{
    if (cap == 0)
        return 0;
    size_t n = strlen(src);
    int fits = n < cap;
    if (!fits)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return fits;
}

#endif
