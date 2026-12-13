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

/* Start delay and retry rule of a device lookup that may meet other processes (pin_devwait.h). */

#include "pin_devwait.h"
#include <stdio.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void test_slot(void)
{
    CHECK(pin_devwait_start_delay_ms(NULL) == 0, "no device asked for: no delay");
    CHECK(pin_devwait_start_delay_ms("") == 0, "empty: no delay");
    CHECK(pin_devwait_start_delay_ms("first") == 0, "first device: no delay");

    const char *a = "0800460302A1B2C3";
    CHECK(pin_devwait_slot(a) == pin_devwait_slot(a), "deterministic");
    CHECK(pin_devwait_slot(a) == pin_devwait_slot("0800460302a1b2c3"), "letter case ignored");
    CHECK(pin_devwait_start_delay_ms(a) == pin_devwait_slot(a) * PIN_DEVWAIT_SLOT_MS,
          "delay is slot times slot length");

    /* every delay stays short, and different serials spread over the slots */
    int used[PIN_DEVWAIT_SLOTS] = { 0 };
    char s[17];
    for (unsigned i = 0; i < 200; i++) {
        snprintf(s, sizeof(s), "08004603%08X", 0x01000000u + i * 7919u);
        unsigned slot = pin_devwait_slot(s);
        CHECK(slot < PIN_DEVWAIT_SLOTS, "slot in range");
        CHECK(pin_devwait_start_delay_ms(s) < 1500, "worst case well under 1.5 s");
        if (slot < PIN_DEVWAIT_SLOTS)
            used[slot]++;
    }
    for (int k = 0; k < PIN_DEVWAIT_SLOTS; k++)
        CHECK(used[k] > 0, "every slot used by some serial");
}

static void test_again(void)
{
    CHECK(!pin_devwait_again(0.0, PIN_DEVWAIT_LOOKUP_S, 0), "nothing busy: final at once");
    CHECK(pin_devwait_again(0.0, PIN_DEVWAIT_LOOKUP_S, 1), "busy: try again");
    CHECK(pin_devwait_again(PIN_DEVWAIT_LOOKUP_S - 0.1, PIN_DEVWAIT_LOOKUP_S, 1), "busy, time left");
    CHECK(!pin_devwait_again(PIN_DEVWAIT_LOOKUP_S, PIN_DEVWAIT_LOOKUP_S, 1),
          "busy at the limit: give up (no endless wait)");
    CHECK(!pin_devwait_again(1e9, PIN_DEVWAIT_LOOKUP_S, 1), "long past the limit: give up");
    CHECK(!pin_devwait_again(-1.0, PIN_DEVWAIT_LOCK_S, 1), "a clock going back: give up");
    CHECK(PIN_DEVWAIT_LOCK_S < PIN_DEVWAIT_LOOKUP_S, "pin_open's lock wait is the shorter one");
}

int main(void)
{
    test_slot();
    test_again();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
