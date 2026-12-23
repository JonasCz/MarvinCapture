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

/* pin_slowtry against the decks measured (docs/slow-play.md) and some made up. */

#include "pin_slowtry.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* copies per frame (0: refused, 1: plays at normal speed, 999: stands still) and % damage of slow 1 .. slowest */
typedef struct { int copies[PIN_SLOWTRY_MODES], bad[PIN_SLOWTRY_MODES]; } deck_t;

/* Plays until the trial ends; the operand that plays then (0x75: normal), *sends the PLAYs sent. */
static unsigned play(pin_slowtry_t *t, const deck_t *d, int *sends, double *secs)
{
    double now = 100;
    unsigned op = pin_slowtry_operand(t);
    *sends = 1;
    pin_slowtry_sent(t, now);
    if (t->chosen)
        return op;
    for (int guard = 0; guard < 200; guard++) {
        int i = 0x37 - (int)op;
        pin_slowtry_action_t a = PIN_SLOWTRY_NONE;
        if (d->copies[i] == 0)
            a = pin_slowtry_refused(t);
        for (int f = 0; a == PIN_SLOWTRY_NONE && f < 5000; f++) {
            now += 0.04;
            a = pin_slowtry_frame(t, now, d->copies[i] == 999 ? f == 0 : f % d->copies[i] == 0,
                                  (unsigned)d->bad[i] * 18, 1800);
        }
        *secs = now - 100;
        if (a == PIN_SLOWTRY_TAKEN)
            return op;
        if (a == PIN_SLOWTRY_NORMAL)
            return 0x75;
        CHECK(a == PIN_SLOWTRY_SEND, "it ends");
        if (a != PIN_SLOWTRY_SEND)
            return 0;
        op = pin_slowtry_operand(t);
        ++*sends;
        pin_slowtry_sent(t, now);
        if (t->chosen)
            return op;
    }
    return 0;
}

static void check(const char *name, deck_t d, unsigned want, int max_sends)
{
    pin_slowtry_t t;
    memset(&t, 0, sizeof(t));
    int sends = 0;
    double secs = 0;
    unsigned op = play(&t, &d, &sends, &secs);
    printf("%-28s PLAY %02x after %d command(s), %.1f s\n", name, op, sends, secs);
    CHECK(op == want && sends <= max_sends, name);
    if (want != 0x75) {
        CHECK(play(&t, &d, &sends, &secs) == want && sends == 1, "known the next time");
    }
}

int main(void)
{
    check("Sony", (deck_t){ { 2, 3, 5, 8, 10, 15, 20 }, { 0 } }, 0x37, 1);
    check("Canon ZR85", (deck_t){ { 3, 3, 3, 3, 3, 3, 3 }, { 0 } }, 0x37, 1);
    check("Panasonic NV-GS17", (deck_t){ { 5, 5, 5, 15, 15, 15, 15 }, { 0, 0, 0, 30, 30, 30, 30 } }, 0x37, 1);
    check("slow 1 refused", (deck_t){ { 0, 0, 4, 4, 4, 4, 4 }, { 0 } }, 0x35, 3);
    check("slow 1 plays normally", (deck_t){ { 1, 3, 3, 3, 3, 3, 3 }, { 0 } }, 0x36, 2);
    check("slow 1 stands still", (deck_t){ { 999, 3, 3, 3, 3, 3, 3 }, { 0 } }, 0x36, 2);
    check("slow 1 damaged, 3 clean", (deck_t){ { 2, 3, 5, 5, 5, 5, 5 }, { 20, 9, 1, 0, 0, 0, 0 } }, 0x35, 3);
    check("all damaged: the least", (deck_t){ { 2, 3, 5, 5, 5, 5, 5 }, { 20, 9, 12, 30, 30, 30, 30 } }, 0x36, 8);
    check("only slowest, damaged", (deck_t){ { 0, 0, 0, 0, 0, 0, 5 }, { 0, 0, 0, 0, 0, 0, 9 } }, 0x31, 7);
    check("none", (deck_t){ { 0, 0, 1, 1, 999, 0, 0 }, { 0 } }, 0x75, 7);
    CHECK(strcmp(pin_slowtry_name(0x37), "slow-fwd-1") == 0 && strcmp(pin_slowtry_name(0x31), "slowest-fwd") == 0, "names");
    printf(g_failures ? "%d FAILED\n" : "pin_slowtry: all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
