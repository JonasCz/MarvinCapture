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

#include "pin_i2cdec.h"

#include <stdio.h>
#include <string.h>

static void put(char *out, size_t cap, size_t *len, const char *s)
{
    size_t n = strlen(s);
    if (!cap || *len + n + 1 > cap)
        return;
    memcpy(out + *len, s, n + 1);
    *len += n;
}

unsigned pin_i2cdec(const uint8_t *scl, const uint8_t *sda, size_t n, char *out, size_t cap,
                    pin_i2cdec_stats_t *st)
{
    pin_i2cdec_stats_t s = { 0, 0, 0, -1, 0 };
    size_t len = 0;
    if (cap)
        out[0] = 0;
    int in = 0, nb = 0, first = 0;
    unsigned v = 0;
    char t[16];
    for (size_t i = 1; i < n; i++) {
        int c0 = scl[i - 1] & 1, c1 = scl[i] & 1, d0 = sda[i - 1] & 1, d1 = sda[i] & 1;
        if (c0 && c1 && d0 && !d1) {                 /* START (or repeated START) */
            put(out, cap, &len, len ? " S" : "S");
            if (s.starts == 0)
                s.first_sample = (unsigned)i;
            s.starts++;
            in = 1;
            nb = 0;
            v = 0;
            first = 1;
        } else if (c0 && c1 && !d0 && d1) {          /* STOP */
            put(out, cap, &len, " P");
            s.stops++;
            in = 0;
        } else if (in && !c0 && c1) {                /* SCL rising: a data bit */
            if (nb < 8) {
                v = v << 1 | (unsigned)d1;
                nb++;
            } else {
                snprintf(t, sizeof(t), " %02x %c", v & 0xffu, d1 ? 'N' : 'A');
                put(out, cap, &len, t);
                if (first && s.first_addr < 0)
                    s.first_addr = (int)(v & 0xffu);
                first = 0;
                s.bytes++;
                nb = 0;
                v = 0;
            }
        }
    }
    if (in && nb) {
        snprintf(t, sizeof(t), " (%d bits)", nb);
        put(out, cap, &len, t);
    }
    if (st)
        *st = s;
    return s.bytes;
}
