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

/* marvin_signal_gap: a frame the decoder never made is a signal gap at a sync change (the player
 * transitions of 2026-12-12: 2-4 such frames each, the poll seeing the change up to 250 ms
 * after the gap), and lost from the source elsewhere. Both are dropped; this picks the cause. */

#include "marvin_signal_gap.h"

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
    marvin_siggap_t g;

    /* steady lock, no change: a missing frame waits, then is dropped */
    marvin_siggap_init(&g);
    CHECK(marvin_siggap_status(&g, 0.0, 1, 1) == 0, "first poll is no change");
    CHECK(marvin_siggap_status(&g, 0.25, 1, 1) == 0, "same bits");
    CHECK(marvin_siggap_missing(&g, 10.0) == 0, "steady: waits");
    CHECK(marvin_siggap_expire(&g, 10.3) == 0, "not yet");
    CHECK(marvin_siggap_status(&g, 10.3, 1, 1) == 0, "no change");
    CHECK(marvin_siggap_expire(&g, 10.7) == 1, "dropped after the window");
    CHECK(marvin_siggap_expire(&g, 11.0) == 0, "only once");

    /* the gap arrives, the next poll sees the lock go: both waiting frames are signal gaps */
    marvin_siggap_init(&g);
    marvin_siggap_status(&g, 0.0, 1, 1);
    CHECK(marvin_siggap_missing(&g, 5.00) == 0, "before the change: waits");
    CHECK(marvin_siggap_missing(&g, 5.04) == 0, "second waits");
    CHECK(marvin_siggap_expire(&g, 5.2) == 0, "within the window");
    CHECK(marvin_siggap_status(&g, 5.2, 0, 1) == 2, "lock lost: both are signal gaps");
    CHECK(marvin_siggap_expire(&g, 6.0) == 0, "nothing left to drop");
    CHECK(marvin_siggap_flush(&g) == 0, "nothing waiting");

    /* while unlocked or not interlaced: a signal gap at once */
    CHECK(marvin_siggap_missing(&g, 8.0) == 1, "unlocked");
    marvin_siggap_status(&g, 8.25, 1, 0);
    CHECK(marvin_siggap_missing(&g, 9.5) == 1, "locked, not interlaced");

    /* back to locked + interlaced: within MARVIN_SIGGAP_AFTER_S a gap, later it waits */
    marvin_siggap_status(&g, 10.0, 1, 1);
    CHECK(marvin_siggap_missing(&g, 10.0 + MARVIN_SIGGAP_AFTER_S - 0.1) == 1, "just after the change");
    CHECK(marvin_siggap_missing(&g, 10.0 + MARVIN_SIGGAP_AFTER_S + 0.1) == 0, "well after: waits");
    CHECK(marvin_siggap_flush(&g) == 1, "flush returns it as dropped");

    /* an old waiting frame is not claimed by a later change */
    marvin_siggap_init(&g);
    marvin_siggap_status(&g, 0.0, 1, 1);
    marvin_siggap_missing(&g, 1.0);
    CHECK(marvin_siggap_status(&g, 2.0, 0, 0) == 0, "too old for this change");
    CHECK(marvin_siggap_expire(&g, 2.0) == 1, "still dropped");

    /* before the first poll nothing is known: frames wait */
    marvin_siggap_init(&g);
    CHECK(marvin_siggap_missing(&g, 0.1) == 0, "no poll yet: waits");
    CHECK(marvin_siggap_status(&g, 0.2, 0, 0) == 0, "the first poll is no change");
    CHECK(marvin_siggap_expire(&g, 1.0) == 1, "dropped");

    /* a full waiting list decides at once */
    marvin_siggap_init(&g);
    marvin_siggap_status(&g, 0.0, 1, 1);
    for (int i = 0; i < MARVIN_SIGGAP_PENDING; i++)
        marvin_siggap_missing(&g, 1.0);
    CHECK(marvin_siggap_missing(&g, 1.0) == -1, "full: dropped now");
    CHECK(marvin_siggap_flush(&g) == MARVIN_SIGGAP_PENDING, "flush all");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_signal_gap: OK\n");
    return 0;
}
