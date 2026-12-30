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

/* marvin_slowtry against the decks measured (docs/slow-play.md) and some made up. */

#include "marvin_slowtry.h"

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

/* A deck's slow 1 .. slowest: copies per frame (0: refused, 1: plays at normal speed, 999: stands still), damaged
 * blocks of every tape frame's picture (of 1692) and sound (of 108). */
typedef struct {
    int copies[MARVIN_SLOWTRY_MODES], video[MARVIN_SLOWTRY_MODES], audio[MARVIN_SLOWTRY_MODES];
    int dropout[MARVIN_SLOWTRY_MODES];  /* so many whole tape frames of the sample are lost besides */
    int reenc[MARVIN_SLOWTRY_MODES];    /* the deck re-encodes every frame in it */
    int wobble;                         /* % by which the damage goes up and down from frame to frame */
} deck_t;
#define ALL(n) { n, n, n, n, n, n, n }

/* Plays until the trial ends; the operand that plays then (0x75: normal), *sends the PLAYs sent. */
static unsigned play(marvin_slowtry_t *t, const deck_t *d, int *sends, double *secs)
{
    double now = 100;
    unsigned op = marvin_slowtry_operand(t);
    *sends = 1;
    marvin_slowtry_sent(t, now);
    if (t->chosen)
        return op;
    for (int guard = 0; guard < 200; guard++) {
        int i = 0x37 - (int)op, tape = 0;
        marvin_slowtry_action_t a = MARVIN_SLOWTRY_NONE;
        if (d->copies[i] == 0)
            a = marvin_slowtry_refused(t);
        for (int f = 0; a == MARVIN_SLOWTRY_NONE && f < 5000; f++) {
            now += 0.04;
            int fresh = d->copies[i] == 999 ? f == 0 : f % d->copies[i] == 0;
            marvin_slowtry_tape_t done = { { 0, 0 }, { 1692, 108 }, d->reenc[i] };
            if (fresh) {
                /* the frame before is complete; the first second is the deck changing speed: all lost */
                int lost = now < t->sent_t + 1 || (t->judged >= 5 && t->judged < 5 + d->dropout[i]);
                int per = 100 + (tape++ & 1 ? d->wobble : -d->wobble);
                done.bad[MARVIN_SLOWTRY_VIDEO] = lost ? 1692 : (unsigned)(d->video[i] * per / 100);
                done.bad[MARVIN_SLOWTRY_AUDIO] = lost ? 108 : (unsigned)(d->audio[i] * per / 100);
            }
            a = marvin_slowtry_frame(t, now, fresh, fresh ? &done : NULL);
        }
        *secs = now - 100;
        if (a == MARVIN_SLOWTRY_TAKEN)
            return op;
        if (a == MARVIN_SLOWTRY_NORMAL)
            return 0x75;
        CHECK(a == MARVIN_SLOWTRY_SEND, "it ends");
        if (a != MARVIN_SLOWTRY_SEND)
            return 0;
        op = marvin_slowtry_operand(t);
        ++*sends;
        marvin_slowtry_sent(t, now);
        if (t->chosen)
            return op;
    }
    return 0;
}

static void check(const char *name, deck_t d, unsigned want, int want_sends)
{
    marvin_slowtry_t t;
    memset(&t, 0, sizeof(t));
    int sends = 0;
    double secs = 0;
    unsigned op = play(&t, &d, &sends, &secs);
    printf("%-44s PLAY %02x after %d command(s), %.1f s\n", name, op, sends, secs);
    CHECK(op == want && sends == want_sends, name);
    CHECK(secs < 95, "not longer than the longest documented");
    if (want != 0x75) {
        CHECK(play(&t, &d, &sends, &secs) == want && sends == 1, "known the next time");
    }
}

/* What the decks measured do, then the rule. */
static void check_choice(void)
{
    /* clean from the first mode on: taken at once */
    check("Sony (700-USB)", (deck_t){ .copies = { 2, 3, 5, 8, 10, 15, 20 } }, 0x37, 1);
    check("Canon, Samsung", (deck_t){ .copies = ALL(3) }, 0x37, 1);
    /* slow 1 to 3 lose the first audio block of every sequence, 0.5 % of all blocks; slow 4 is clean and ends the trial */
    check("Sony camcorder", (deck_t){ .copies = { 3, 3, 3, 10, 10, 10, 10 }, .audio = { 9, 9, 9 } }, 0x34, 4);
    check("Panasonic", (deck_t){ .copies = { 5, 5, 5, 15, 15, 15, 15 }, .audio = { 0, 0, 0, 18, 18, 18, 18 } }, 0x37, 1);
    /* on a tape where slow 1 has a few bad sound blocks too, all are tried */
    check("Panasonic, slow 1 not clean", (deck_t){ .copies = { 5, 5, 5, 15, 15, 15, 15 }, .audio = { 1, 1, 1, 18, 18, 18, 18 },
          .wobble = 100 }, 0x37, 8);

    /* similar: the faster one */
    check("a dropout in slow 1, slow 2 clean", (deck_t){ .copies = { 3, 10, 10, 10, 10, 10, 10 }, .dropout = { 1 } }, 0x37, 3);
    check("systematic damage in slow 1, slow 2 clean", (deck_t){ .copies = { 3, 10, 10, 10, 10, 10, 10 }, .audio = { 1 } }, 0x36, 2);
    check("the same damage at 1/3 and 1/10", (deck_t){ .copies = { 3, 3, 3, 10, 10, 10, 10 }, .audio = { 9, 7, 9, 7, 6, 7, 8 } }, 0x37, 8);
    check("the same speed throughout: the first", (deck_t){ .copies = ALL(3), .audio = { 9, 8, 9, 8, 9, 8, 7 } }, 0x37, 8);
    check("a bad tape, half the damage at 1/5", (deck_t){ .copies = { 3, 5, 5, 10, 10, 10, 10 }, .video = { 400, 180, 200, 190, 170, 200, 210 },
          .audio = { 30, 14, 15, 15, 13, 14, 15 } }, 0x36, 8);

    /* neither kind excuses the other */
    check("good picture, bad sound", (deck_t){ .copies = { 3, 5, 5, 5, 5, 5, 5 }, .video = { 0, 34, 34, 34, 34, 34, 34 },
          .audio = { 9 } }, 0x36, 8);
    check("good sound, bad picture", (deck_t){ .copies = { 3, 5, 5, 5, 5, 5, 5 }, .video = { 140 },
          .audio = { 0, 2, 2, 2, 2, 2, 2 } }, 0x36, 8);

    /* re-encoded: the frames are clean or not, nobody can tell */
    check("slow 1 to 3 re-encode", (deck_t){ .copies = { 3, 3, 3, 10, 10, 10, 10 }, .reenc = { 1, 1, 1 } }, 0x34, 4);
    check("all re-encode", (deck_t){ .copies = ALL(3), .reenc = ALL(1) }, 0x75, 7);

    /* not usable */
    check("slow 1 and 2 refused", (deck_t){ .copies = { 0, 0, 4, 4, 4, 4, 4 } }, 0x35, 3);
    check("slow 1 plays normally", (deck_t){ .copies = { 1, 3, 3, 3, 3, 3, 3 } }, 0x36, 2);
    check("slow 1 stands still", (deck_t){ .copies = { 999, 3, 3, 3, 3, 3, 3 } }, 0x36, 2);
    check("only slowest, damaged", (deck_t){ .copies = { 0, 0, 0, 0, 0, 0, 5 }, .audio = ALL(9) }, 0x31, 7);
    check("damaged, the rest refused: back to it", (deck_t){ .copies = { 0, 5 }, .audio = ALL(9) }, 0x36, 8);
    check("none", (deck_t){ .copies = { 0, 0, 1, 1, 999, 0, 0 } }, 0x75, 7);
    check("the longest: 1/15, all damaged", (deck_t){ .copies = ALL(15), .audio = ALL(18) }, 0x37, 8);
}

/* A stopped deck for 30 s after slow play is asked for. works: it starts slowly from stop. takes: how long it refuses
 * the command. blank (>= 0): at the tape's start, blank for so long (at the speed it plays; it sends nothing
 * then). Pictures come 4 s after a command it took. *first: when they came; the last operand sent. */
static unsigned from_stop(marvin_slowstart_t *t, int works, double takes, double blank, double *first, int *sends)
{
    double now = 100, taken = now + takes, frame = 99.8;   /* a frame of before is just in */
    unsigned op = marvin_slowstart_play(t, 0x37, MARVIN_SLOWSTART_FROM_STOP, blank >= 0, now);
    *first = 0;
    *sends = 1;
    for (; now < 160; now += 0.1) {
        if (now < 100.5 || (now > taken + 4 + (blank > 0 && !*first ? blank : 0) && (works || op == MARVIN_SLOWSTART_PLAY || *first > 0)))
            frame = now;
        if (now > 101 && frame > 101 && !*first)
            *first = now - 100;
        unsigned n = marvin_slowstart_tick(t, now, now < taken, frame);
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
    marvin_slowstart_t t = { 0 };
    double first;
    int sends;
    CHECK(from_stop(&t, 1, 0.3, -1, &first, &sends) == 0x37 && sends == 1 && !t.no_stop, "starts slowly from stop: one command");
    CHECK(from_stop(&t, 1, 5.0, -1, &first, &sends) == 0x37 && sends == 1 && !t.no_stop, "refused for 5 s first: no wrong verdict");
    CHECK(from_stop(&t, 0, 0.3, -1, &first, &sends) == 0x37 && sends == 3 && t.no_stop, "Samsung: slow, PLAY, slow");
    CHECK(first > 11 && first < 13, "pictures after the wait");
    CHECK(from_stop(&t, 0, 0.3, -1, &first, &sends) == 0x37 && sends == 2 && first < 5, "known the next time: PLAY, slow");
    CHECK(marvin_slowstart_play(&t, 0x32, MARVIN_SLOWSTART_FROM_PLAY, 0, 0) == 0x32 && !marvin_slowstart_tick(&t, 20, 0, 0), "from PLAY: at once, no timer");
    for (int known = 0; known < 2; known++) {
        t.no_stop = known;
        CHECK(marvin_slowstart_play(&t, 0x32, MARVIN_SLOWSTART_FROM_SEARCH, 0, 0) == MARVIN_SLOWSTART_PLAY &&
              !marvin_slowstart_tick(&t, 2, 0, 0.5) && marvin_slowstart_tick(&t, 5, 0, 4) == 0x32,
              "from a search: never at once, PLAY first, on every deck");
    }
    marvin_slowstart_play(&t, 0x32, MARVIN_SLOWSTART_FROM_STOP, 0, 0);
    marvin_slowstart_stop(&t);
    CHECK(!marvin_slowstart_tick(&t, 20, 0, 19), "STOP meanwhile: nothing more is sent");
    memset(&t, 0, sizeof(t));
    CHECK(from_stop(&t, 1, 0.3, 24, &first, &sends) == 0x37 && sends == 1 && !t.no_stop,
          "tape start, 24 s without pictures: still the slow play");
    CHECK(from_stop(&t, 0, 0.3, 0, &first, &sends) == 0x37 && sends == 3 && t.no_stop && first > 34 && first < 36,
          "tape start, does not start slowly: PLAY after 30 s");
}

/* Another mode for one re-read: measured on the way, the one chosen stays until another is taken. */
static void check_probe(void)
{
    marvin_slowtry_t t = { 0 };
    int sends;
    double secs;
    const deck_t d = { .copies = ALL(3) };
    CHECK(play(&t, &d, &sends, &secs) == 0x37 && marvin_slowtry_speed(&t, 0) > 0.3 && marvin_slowtry_speed(&t, 3) == 0, "slow 1 chosen");
    static const int copies[] = { 10, 999, 1, 0 };
    for (int k = 0; k < 4; k++) {
        double now = 100;
        marvin_slowtry_probe(&t, 3 + k);
        CHECK(marvin_slowtry_operand(&t) == 0x34u - (unsigned)k, "the probe's operand");
        marvin_slowtry_sent(&t, now);
        CHECK(t.measuring, "not known yet: measured");
        marvin_slowtry_action_t a = copies[k] ? MARVIN_SLOWTRY_NONE : marvin_slowtry_refused(&t);
        for (int f = 0; f < 600 && a == MARVIN_SLOWTRY_NONE && t.measuring; f++) {
            now += 0.04;
            int fresh = copies[k] == 999 ? f == 0 : f % copies[k] == 0;
            marvin_slowtry_tape_t done = { { 50, 50 }, { 1692, 108 }, 0 };
            a = marvin_slowtry_frame(&t, now, fresh, fresh ? &done : NULL);
        }
        double v = marvin_slowtry_speed(&t, 3 + k);
        CHECK(!t.measuring && a == (k == 1 || k == 3 ? MARVIN_SLOWTRY_OUT : MARVIN_SLOWTRY_NONE), "only a deck that does not play it wants another");
        CHECK(k == 0 ? v > 0.08 && v < 0.12 : v < 0, "its speed, or not usable");
        marvin_slowtry_probe(&t, -1);
        CHECK(marvin_slowtry_operand(&t) == 0x37, "the one chosen again");
    }
    marvin_slowtry_probe(&t, 3);
    marvin_slowtry_sent(&t, 0);
    CHECK(!t.measuring, "known: not measured again");
    marvin_slowtry_take(&t, 3);
    CHECK(marvin_slowtry_operand(&t) == 0x34 && play(&t, &d, &sends, &secs) == 0x34, "taken");
}

/* The mode that read best before is tried first, and no more than that. */
static void check_start(void)
{
    static const struct { const char *name; deck_t d; int first; unsigned want; int sends; } C[] = {
        { "slow 4 clean again, slow 1 to 3 still not", { .copies = { 3, 3, 3, 10, 10, 10, 10 }, .audio = { 9, 9, 9 } }, 3, 0x34, 5 },
        { "another tape: slow 1 is clean, too", { .copies = { 3, 3, 3, 10, 10, 10, 10 } }, 3, 0x37, 2 },
        { "slow 1 first, clean", { .copies = ALL(3) }, 0, 0x37, 1 },
        { "slow 2 reads badly now, slow 1 is clean", { .copies = { 3, 5, 5, 5, 5, 5, 5 }, .video = { 0, 90 } }, 1, 0x37, 2 },
        { "slow 3 is refused: another deck", { .copies = { 3, 3, 0, 3, 3, 3, 3 } }, 2, 0x37, 2 },
    };
    for (size_t k = 0; k < sizeof(C) / sizeof(C[0]); k++) {
        marvin_slowtry_t t;
        int sends = 0, seen = 0;
        double secs = 0;
        marvin_slowtry_start(&t, C[k].first);
        CHECK(marvin_slowtry_operand(&t) == 0x37u - (unsigned)C[k].first, "begins with it");
        for (int i = 0; i < MARVIN_SLOWTRY_MODES; i++)
            seen |= 1 << marvin_slowtry_mode(&t, i);
        CHECK(seen == 0x7f, "every mode once");
        const unsigned op = play(&t, &C[k].d, &sends, &secs);
        printf("%-44s PLAY %02x after %d command(s), %.1f s\n", C[k].name, op, sends, secs);
        CHECK(op == C[k].want && sends == C[k].sends, C[k].name);
    }
}

int main(void)
{
    check_start();
    check_probe();
    check_from_stop();
    check_choice();
    CHECK(strcmp(marvin_slowtry_name(0x37), "slow-fwd-1") == 0 && strcmp(marvin_slowtry_name(0x31), "slowest-fwd") == 0, "names");
    printf(g_failures ? "%d FAILED\n" : "marvin_slowtry: all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
