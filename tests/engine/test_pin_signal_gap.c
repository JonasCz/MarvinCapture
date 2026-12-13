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

/* pin_signal_gap: a frame the decoder never made is a signal gap at a sync change (the player
 * transitions of 2026-12-12: 2-4 such frames each, the poll seeing the change up to 250 ms
 * after the gap), and lost from the source elsewhere. Both are dropped; this picks the cause. */

#include "pin_signal_gap.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

int main(void)
{
    pin_siggap_t g;

    /* steady lock, no change: a missing frame waits, then is dropped */
    pin_siggap_init(&g);
    CHECK(pin_siggap_status(&g, 0.0, 1, 1) == 0, "first poll is no change");
    CHECK(pin_siggap_status(&g, 0.25, 1, 1) == 0, "same bits");
    CHECK(pin_siggap_missing(&g, 10.0) == 0, "steady: waits");
    CHECK(pin_siggap_expire(&g, 10.3) == 0, "not yet");
    CHECK(pin_siggap_status(&g, 10.3, 1, 1) == 0, "no change");
    CHECK(pin_siggap_expire(&g, 10.7) == 1, "dropped after the window");
    CHECK(pin_siggap_expire(&g, 11.0) == 0, "only once");

    /* the gap arrives, the next poll sees the lock go: both waiting frames are signal gaps */
    pin_siggap_init(&g);
    pin_siggap_status(&g, 0.0, 1, 1);
    CHECK(pin_siggap_missing(&g, 5.00) == 0, "before the change: waits");
    CHECK(pin_siggap_missing(&g, 5.04) == 0, "second waits");
    CHECK(pin_siggap_expire(&g, 5.2) == 0, "within the window");
    CHECK(pin_siggap_status(&g, 5.2, 0, 1) == 2, "lock lost: both are signal gaps");
    CHECK(pin_siggap_expire(&g, 6.0) == 0, "nothing left to drop");
    CHECK(pin_siggap_flush(&g) == 0, "nothing waiting");

    /* while unlocked or not interlaced: a signal gap at once */
    CHECK(pin_siggap_missing(&g, 8.0) == 1, "unlocked");
    pin_siggap_status(&g, 8.25, 1, 0);
    CHECK(pin_siggap_missing(&g, 9.5) == 1, "locked, not interlaced");

    /* back to locked + interlaced: within PIN_SIGGAP_AFTER_S a gap, later it waits */
    pin_siggap_status(&g, 10.0, 1, 1);
    CHECK(pin_siggap_missing(&g, 10.0 + PIN_SIGGAP_AFTER_S - 0.1) == 1, "just after the change");
    CHECK(pin_siggap_missing(&g, 10.0 + PIN_SIGGAP_AFTER_S + 0.1) == 0, "well after: waits");
    CHECK(pin_siggap_flush(&g) == 1, "flush returns it as dropped");

    /* an old waiting frame is not claimed by a later change */
    pin_siggap_init(&g);
    pin_siggap_status(&g, 0.0, 1, 1);
    pin_siggap_missing(&g, 1.0);
    CHECK(pin_siggap_status(&g, 2.0, 0, 0) == 0, "too old for this change");
    CHECK(pin_siggap_expire(&g, 2.0) == 1, "still dropped");

    /* before the first poll nothing is known: frames wait */
    pin_siggap_init(&g);
    CHECK(pin_siggap_missing(&g, 0.1) == 0, "no poll yet: waits");
    CHECK(pin_siggap_status(&g, 0.2, 0, 0) == 0, "the first poll is no change");
    CHECK(pin_siggap_expire(&g, 1.0) == 1, "dropped");

    /* a full waiting list decides at once */
    pin_siggap_init(&g);
    pin_siggap_status(&g, 0.0, 1, 1);
    for (int i = 0; i < PIN_SIGGAP_PENDING; i++)
        pin_siggap_missing(&g, 1.0);
    CHECK(pin_siggap_missing(&g, 1.0) == -1, "full: dropped now");
    CHECK(pin_siggap_flush(&g) == PIN_SIGGAP_PENDING, "flush all");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_signal_gap: OK\n");
    return 0;
}
