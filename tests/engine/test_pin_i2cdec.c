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

/* pin_i2cdec against a synthesised bus: START, address + register write, repeated START, a read with
 * a not-acknowledged last byte, STOP, sampled at 4 samples per quarter bit. */

#include "pin_i2cdec.h"

#include <stdio.h>
#include <string.h>

static uint8_t scl[4096], sda[4096];
static size_t n;

static void put(int c, int d)
{
    for (int k = 0; k < 4; k++) {
        scl[n] = (uint8_t)c;
        sda[n] = (uint8_t)d;
        n++;
    }
}

static void start(void) { put(1, 1); put(1, 0); put(0, 0); }
static void stop(void) { put(0, 0); put(1, 0); put(1, 1); }
static void bit(int b) { put(0, b); put(1, b); put(1, b); put(0, b); }
static void byte(unsigned v, int ack)
{
    for (int i = 7; i >= 0; i--)
        bit((int)(v >> i & 1));
    bit(!ack);
}

int main(void)
{
    put(1, 1);
    start();
    byte(0xa0, 1);
    byte(0x1f, 1);
    start();
    byte(0xa1, 1);
    byte(0x5a, 0);
    stop();
    put(1, 1);
    char out[256];
    pin_i2cdec_stats_t st;
    unsigned b = pin_i2cdec(scl, sda, n, out, sizeof(out), &st);
    const char *want = "S a0 A 1f A S a1 A 5a N P";
    int fail = 0;
    if (strcmp(out, want)) {
        printf("FAIL: '%s' != '%s'\n", out, want);
        fail = 1;
    }
    if (b != 4 || st.starts != 2 || st.stops != 1 || st.first_addr != 0xa0) {
        printf("FAIL: stats %u bytes, %u starts, %u stops, first %x\n", b, st.starts, st.stops, st.first_addr);
        fail = 1;
    }
    char small[8];
    pin_i2cdec(scl, sda, n, small, sizeof(small), NULL);
    if (strlen(small) >= sizeof(small)) {
        printf("FAIL: overflow\n");
        fail = 1;
    }
    if (!fail)
        printf("test_pin_i2cdec: all passed\n");
    return fail;
}
