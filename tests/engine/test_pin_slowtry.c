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

/* A stopped deck for 30 s after slow play is asked for. works: it starts slowly from stop. takes: how long it refuses
 * the command. blank (>= 0): at the tape's start, blank for so long (at the speed it plays; it sends nothing
 * then). Pictures come 4 s after a command it took. *first: when they came; the last operand sent. */
static unsigned from_stop(pin_slowstart_t *t, int works, double takes, double blank, double *first, int *sends)
{
    double now = 100, taken = now + takes, frame = 99.8;   /* a frame of before is just in */
    unsigned op = pin_slowstart_play(t, 0x37, PIN_SLOWSTART_FROM_STOP, blank >= 0, now);
    *first = 0;
    *sends = 1;
    for (; now < 160; now += 0.1) {
        if (now < 100.5 || (now > taken + 4 + (blank > 0 && !*first ? blank : 0) && (works || op == PIN_SLOWSTART_PLAY || *first > 0)))
            frame = now;
        if (now > 101 && frame > 101 && !*first)
            *first = now - 100;
        unsigned n = pin_slowstart_tick(t, now, now < taken, frame);
        if (n) {
            op = n;
            ++*sends;
            taken = now + takes;
        }
    }
    return op;
}

static void check_from_stop(void)
{
    pin_slowstart_t t = { 0 };
    double first;
    int sends;
    CHECK(from_stop(&t, 1, 0.3, -1, &first, &sends) == 0x37 && sends == 1 && !t.no_stop, "starts slowly from stop: one command");
    CHECK(from_stop(&t, 1, 5.0, -1, &first, &sends) == 0x37 && sends == 1 && !t.no_stop, "refused for 5 s first: no wrong verdict");
    CHECK(from_stop(&t, 0, 0.3, -1, &first, &sends) == 0x37 && sends == 3 && t.no_stop, "Samsung: slow, PLAY, slow");
    CHECK(first > 11 && first < 13, "pictures after the wait");
    CHECK(from_stop(&t, 0, 0.3, -1, &first, &sends) == 0x37 && sends == 2 && first < 5, "known the next time: PLAY, slow");
    CHECK(pin_slowstart_play(&t, 0x32, PIN_SLOWSTART_FROM_PLAY, 0, 0) == 0x32 && !pin_slowstart_tick(&t, 20, 0, 0), "from PLAY: at once, no timer");
    for (int known = 0; known < 2; known++) {
        t.no_stop = known;
        CHECK(pin_slowstart_play(&t, 0x32, PIN_SLOWSTART_FROM_SEARCH, 0, 0) == PIN_SLOWSTART_PLAY &&
              !pin_slowstart_tick(&t, 2, 0, 0.5) && pin_slowstart_tick(&t, 5, 0, 4) == 0x32,
              "from a search: never at once, PLAY first, on every deck");
    }
    pin_slowstart_play(&t, 0x32, PIN_SLOWSTART_FROM_STOP, 0, 0);
    pin_slowstart_stop(&t);
    CHECK(!pin_slowstart_tick(&t, 20, 0, 19), "STOP meanwhile: nothing more is sent");
    memset(&t, 0, sizeof(t));
    CHECK(from_stop(&t, 1, 0.3, 24, &first, &sends) == 0x37 && sends == 1 && !t.no_stop,
          "tape start, 24 s without pictures: still the slow play");
    CHECK(from_stop(&t, 0, 0.3, 0, &first, &sends) == 0x37 && sends == 3 && t.no_stop && first > 34 && first < 36,
          "tape start, does not start slowly: PLAY after 30 s");
}

int main(void)
{
    check_from_stop();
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
