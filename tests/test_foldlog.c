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

/* pin_foldlog: many log lines as one. */

#include "pin_foldlog.h"

#include <stdio.h>
#include <string.h>

static int g_failures;
#define CHECK(c)                                                 \
    do {                                                         \
        if (!(c)) {                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);  \
            g_failures++;                                        \
        }                                                        \
    } while (0)

int main(void)
{
    static pin_fold_times_t t;
    char s[PIN_FOLD_LINE];
    const uint8_t play[4] = { 0x0c, 0x20, 0xc3, 0x75 }, rew[4] = { 0x0c, 0x20, 0xc4, 0x65 };

    CHECK(!pin_fold_due(&t, 1000000) && !pin_fold_take(&t, s, sizeof(s)) && !s[0]);
    pin_fold_time(&t, 5000, play, 4, 47);
    pin_fold_time(&t, 6000, rew, 4, 60);
    pin_fold_time(&t, 7000, play, 4, 94);
    pin_fold_time(&t, 8000, play, 4, 31);
    CHECK(!pin_fold_due(&t, 5000 + PIN_FOLD_EVERY_MS - 1) && pin_fold_due(&t, 5000 + PIN_FOLD_EVERY_MS));
    CHECK(pin_fold_take(&t, s, sizeof(s)) == 1);
    CHECK(strcmp(s, "0c 20 c3 75 x3 31/57/94 ms, 0c 20 c4 65 x1 60/60/60 ms") == 0);
    CHECK(!pin_fold_take(&t, s, sizeof(s)));    /* afresh */

    pin_fold_time(&t, 1, NULL, 0, 16);
    pin_fold_time(&t, 2, NULL, 0, 0);
    CHECK(pin_fold_take(&t, s, sizeof(s)) == 1 && strcmp(s, "x2 0/8/16 ms") == 0);

    /* more kinds than there is room for: none lost, and the line fits */
    for (unsigned i = 0; i < PIN_FOLD_KINDS + 5; i++) {
        const uint8_t k[4] = { 0x0c, 0x20, 0xc3, (uint8_t)i };
        pin_fold_time(&t, 1, k, 4, 4000000000u);
    }
    CHECK(pin_fold_take(&t, s, sizeof(s)) == 1 && strstr(s, ", other x5 4000000000/4000000000/4000000000 ms"));
    pin_fold_time(&t, 1, play, 4, 1);
    pin_fold_time(&t, 1, rew, 4, 1);
    char small[20];
    CHECK(pin_fold_take(&t, small, sizeof(small)) == 1 && strlen(small) < sizeof(small));

    static pin_fold_msgs_t m;
    static const char ids[PIN_FOLD_MSGS + 1];
    unsigned more = 9;
    CHECK(pin_fold_msg(&m, 1000, &ids[0], &more) && more == 0);
    for (int i = 0; i < 500; i++)
        CHECK(!pin_fold_msg(&m, 1000 + (unsigned)i, &ids[0], &more));
    CHECK(pin_fold_msg(&m, 1500, &ids[1], &more) && more == 0);
    CHECK(pin_fold_msg(&m, 1000 + PIN_FOLD_EVERY_MS, &ids[0], &more) && more == 500);
    CHECK(!pin_fold_msg(&m, 1001 + PIN_FOLD_EVERY_MS, &ids[0], &more));
    /* a full table: the one logged longest ago makes room */
    for (int i = 2; i <= PIN_FOLD_MSGS; i++)
        CHECK(pin_fold_msg(&m, 100000 + (unsigned)i, &ids[i], &more) && more == 0);
    CHECK(!pin_fold_msg(&m, 100100, &ids[0], &more) && !pin_fold_msg(&m, 100100, &ids[2], &more));
    CHECK(pin_fold_msg(&m, 100100, &ids[1], &more));

    if (g_failures)
        return 1;
    printf("all foldlog tests passed\n");
    return 0;
}
