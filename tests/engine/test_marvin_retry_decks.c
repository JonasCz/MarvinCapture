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

/* marvin_retry against decks made up by chance (retry_sim.h): DV and HDV, normal and slow re-reads, each deck a random mixture
 * of quirks. Every other seed has only quirks there is code for; the others have the ones of
 * docs/handoff/retry-deck-model.md besides (a deck that does something nobody asked for, the same timecode twice, ...).
 *
 * Whatever the deck: every unit of the tape from the capture's start comes out once, in order, no search picture, no frame the deck
 * made up, continuity counters and sound unbroken, nothing held once a section is done, and the run ends. A unit lost in transit that never came
 * again may be missing when the engine says so; so may what a deck that dies (hopeless) did not play. What is only counted: dirt not mended, winds and
 * time per section.
 *
 * One new behaviour or two at a time, on top of any mixture of the known ones. A quarter of those decks are hostile instead: all of the new ones by
 * chance and often, which no real deck does. They need only end, holding nothing; how many cost tape is told.
 *
 *   test_marvin_retry_decks                  the decks of all ctest shards
 *   test_marvin_retry_decks N [FIRST]        N decks from seed FIRST (MARVIN_TEST_LOG=1 with N = 1 shows one deck)
 *   test_marvin_retry_decks shard I OF N     the I-th of N shards (I from 0), DECKS_PER_SHARD decks and its share of AGAIN
 *   test_marvin_retry_decks place N [FIRST]  the same decks with a cassette: the capture somewhere on a tape, blank to its end after it, REW and FF
 *                                            slower near its ends and as they start, SP / LP / DVCAM, absolute track numbers, sound or not
 *   test_marvin_retry_decks series N [FIRST] each of those decks with three tapes in turn, what it taught carried on as cameras.ini does
 *   test_marvin_retry_decks real NAME N [FIRST]  N random tapes on one deck as measured: NAME dsr1500, mv890 or hc1e
 *   test_marvin_retry_decks physics          checks the cassette, the three decks' shapes, blank tape and the track numbers, and shows a speed profile
 *
 * MARVIN_TEST_CSV=path: a line for each deck (and tape) is added to that file. One file for each process.
 */

#include "retry_sim.h"
#include "marvin_camstore.h"

#include <stdarg.h>

#define DECKS_PER_SHARD 4
#define SHARDS 16

static unsigned g_rng;
static double rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return (g_rng >> 8) / 16777216.0;
}
static double between(double a, double b) { return a + (b - a) * rnd(); }
static int upto(int n) { return (int)(rnd() * n); }      /* 0 .. n - 1 */
static int maybe(double p) { return rnd() < p; }

enum { KIND_DV, KIND_SLOW, KIND_HDV, KINDS };
static int g_force_kind = -1;       /* a named deck: not the seed's kind */
static const char *const KIND_NAME[KINDS] = { "DV", "DV slow", "HDV" };

typedef struct {
    unsigned seed;
    int kind, with_new, hopeless;
    int hostile;            /* more misbehaviour at once than any real deck has: it has only to end, holding nothing */
    unsigned does;          /* else the one or two kinds of new_quirks() it has */
    tape_t *t;
    marvin_retry_cfg_t c;
    char text[2400];
    unsigned atn_faults;    /* 1 << ATN_* (place_deck()) */
} rdeck_t;

static void say(rdeck_t *d, const char *fmt, ...)
{
    size_t n = strlen(d->text);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d->text + n, sizeof(d->text) - n, fmt, ap);
    va_end(ap);
}

/* Whether [at, at + len) is at least `margin` frames from the capture's start, its end and every gap or new recording. */
static int away_from_edges(const tape_t *t, int at, int len, int margin)
{
    if (at < t->start + margin || at + len > t->n - margin)
        return 0;
    for (int k = at - margin; k < at + len + margin; k++) {
        if (t->blank[k])
            return 0;
        for (int i = 1; i < t->nrec; i++)
            if (t->rec_at[i] == k)
                return 0;
        if (k && (k == t->key_jump_at || k == t->clock_jump_at))
            return 0;
    }
    return 1;
}

/* A place for something of len frames, away from the edges; -1 none found. */
static int place(const tape_t *t, int len, int margin)
{
    for (int i = 0; i < 50; i++) {
        const int at = t->start + upto(t->n - t->start - len);
        if (away_from_edges(t, at, len, margin))
            return at;
    }
    return -1;
}

/* The ones of docs/handoff/retry-deck-model.md. */
static void new_quirks(rdeck_t *d, double len_s);
static void more_quirks(rdeck_t *d);

static void make_deck(rdeck_t *d, unsigned seed)
{
    memset(d, 0, sizeof(*d));
    d->seed = seed;
    d->with_new = seed & 1;
    d->kind = g_force_kind >= 0 ? g_force_kind : (int)((seed / 2) % KINDS);
    g_rng = (seed + 1) * 2654435761u ^ 0x5bd1e995u;
    for (int i = 0; i < 8; i++)
        rnd();
    const int hdv = d->kind == KIND_HDV, slow = d->kind == KIND_SLOW, nw = d->with_new;

    /* ---- the tape */
    double len_s = between(90, 180);
    if (nw && maybe(0.6))
        len_s = 180 + 1020 * pow(rnd(), 4);     /* 3 to 20 minutes, mostly short ones */
    const int start = nw && maybe(0.5) ? (int)(between(2, 90) * FPS) : 0;
    const int n = start + (int)(len_s * FPS);
    tape_t *t = d->t = tape_new(n, hdv);
    t->strict = 1;
    t->tc_session = 1;
    t->gop_tc = hdv && (d->seed * 2654435761u >> 28 & 1);      /* (a Sony; a Canon's says 0) */
    t->seed = seed;
    t->start = start;
    t->max_s = 4 * len_s + 1500;
    say(d, "%s %s, %.0f s", KIND_NAME[d->kind], nw ? "new" : "old", len_s);
    if (start)
        say(d, " from %.0f s", start / FPS);

    /* ---- the settings */
    marvin_retry_cfg_t *c = &d->c;
    cfg_def(c);
    c->slow = slow;
    if (maybe(0.2))
        c->attempts = 1 + upto(3);
    if (maybe(0.1))
        c->preroll_s = between(3, 12);
    if (maybe(0.08))
        c->wind = MARVIN_RETRY_WIND_REW;
    else if (maybe(0.1))
        c->wind = MARVIN_RETRY_WIND_SEARCH;
    if (maybe(0.08))
        c->mode = MARVIN_RETRY_MODE_WHOLE;
    else if (maybe(0.15))
        c->mode = MARVIN_RETRY_MODE_SECTIONS;
    if (maybe(0.3))
        c->ignore_s = 0;
    say(d, " [attempts %d mode %d wind %d ignore %.0f preroll %.0f]", c->attempts, c->mode, c->wind, c->ignore_s, c->preroll_s);

    /* ---- the deck's winding: what there is code for */
    t->rate = maybe(0.1) ? between(2, 8) : between(8, 40);
    say(d, " rew %.0fx", t->rate);
    t->search_rate = maybe(0.2) ? 0 : between(3, 16);
    if (t->search_rate > 0) {
        say(d, " search %.0fx", t->search_rate);
        if (maybe(0.2)) {
            t->search_from = 1 + upto(6);
            say(d, " from-op %d", t->search_from);
        }
        if (maybe(0.1)) {
            t->search_ignored = 1;
            say(d, " search-ignored");
        } else if (maybe(0.2)) {
            t->search_plays = 1 + upto(7);      /* of the first three operands */
            say(d, " ops-%x-play-at-1x", t->search_plays);
        }
        if (!hdv && maybe(0.6)) {
            t->search_pics = 1;
            say(d, " search-pics");
        }
    } else {
        say(d, " no-search");
    }
    if (hdv && maybe(0.7)) {
        t->trick = 1;
        t->trick_dts = upto(3);
        say(d, " hdv-pics dts%d", t->trick_dts);
    }
    if (maybe(0.3)) {
        t->search_delay_s = between(0.3, 6);
        t->plays_on = maybe(0.5);
        say(d, " starts-after %.1f %s", t->search_delay_s, t->plays_on ? "playing" : "silent");
    }
    if (maybe(0.25)) {
        t->early_state = 1;
        say(d, " early-state");
    }
    if (maybe(0.6)) {
        t->says_winding = 1;
        say(d, " says-winding");
    }
    if (maybe(0.15)) {
        t->coast_s = between(0.2, 1.0);
        say(d, " coasts %.1f", t->coast_s);
    } else if (maybe(0.35)) {
        t->run_on = between(1, 9);
        t->run_on_young = t->run_on / between(1, 5);
        say(d, " runs-on %.1f/%.1f", t->run_on, t->run_on_young);
    }
    if (t->search_rate > 0 && maybe(0.1)) {
        t->ignore_search_play = 1 + upto(2);
        say(d, " play-unanswered-in-search %d", t->ignore_search_play);
    }
    if (maybe(0.06)) {
        t->play_refused_wind = 1;
        say(d, " play-refused-in-wind");
    }
    if (maybe(0.04)) {
        t->ignore_rew = 1;
        say(d, " rew-refused");
    }
    if (maybe(0.08)) {
        t->stuck_play = 1;
        say(d, " play-does-nothing-60s");
    }
    if (maybe(0.4)) {
        t->play_delay_s = between(0.3, 5);
        say(d, " picture-after %.1f", t->play_delay_s);
    }
    if (maybe(0.1)) {
        t->no_tc = 1;
        say(d, " no-timecode");
    } else {
        if (maybe(0.25)) {
            t->tc_lag = between(1, 3);
            say(d, " tc-lag %.1f", t->tc_lag);
        }
    }
    t->tc_wind = !maybe(0.25);
    if (!t->tc_wind)
        say(d, " tc-silent-in-rew");
    if (maybe(0.25)) {
        t->stale = 1;
        say(d, " stale-frame");
    }
    if (maybe(0.25)) {
        t->deliver_s = between(0.3, 0.9);
        say(d, " frames-late %.1f", t->deliver_s);
    }

    /* ---- the pictures */
    if (!hdv && maybe(0.3)) {
        t->conceal = 1 + upto(6);
        t->conceal_play = maybe(0.6) ? 10 + upto(20) : t->conceal;
        say(d, " conceals %d/%d", t->conceal, t->conceal_play);
    }
    if (!hdv && maybe(0.06)) {
        t->reenc = 1;
        say(d, " re-encodes");
    }
    if (!t->conceal && maybe(0.08)) {
        c->trigger = MARVIN_RETRY_TRIGGER_UNCORRECTED;
        say(d, " trigger-uncorrected");
    }

    /* ---- recordings, gaps (before the damage, which keeps off their edges) */
    if (nw && maybe(0.25)) {
        t->nrec = 2 + upto(4);
        for (int i = 0; i < t->nrec; i++) {
            t->rec_at[i] = i ? t->rec_at[i - 1] + (n - t->rec_at[i - 1]) / (t->nrec - i + 1) : 0;
            t->rec_dts[i] = INT64_C(90000) * (500 + upto(8000));
            if (i && maybe(0.5)) {
                const int gap = (int)(between(1, 6) * FPS);
                memset(t->blank + t->rec_at[i] - gap, 1, (size_t)gap);
            }
        }
        say(d, " %d-recordings-all-from-0", t->nrec);
    } else if (maybe(0.25)) {
        const int at = start + (int)(between(0.2, 0.8) * (n - start));
        if (maybe(0.5)) {
            t->key_jump_at = at;
            t->key_jump = maybe(0.5) ? 5000 : 200000;
            say(d, " tc-jump %.0f", at / FPS);
        } else if (!hdv) {
            t->clock_jump_at = at;
            say(d, " clock-jump %.0f", at / FPS);
        }
    }

    /* ---- damage */
    const int margin = (int)((c->ignore_s + 3) * FPS);
    int spots = 1 + upto(4), creases = 0, losses = 0, dirt = 0, dense = 0;
    if (len_s > 300)
        spots += upto(4);
    if (maybe(0.08) && len_s < 400) {       /* a bad stretch */
        const int at = place(t, 25 * 40, 25);
        for (int k = at; at >= 0 && k < at + 25 * 40; k += 25 + upto(50))
            t->trans[k] = 1;
        dense = at >= 0;
    }
    for (int i = 0; i < spots; i++) {
        const double what = rnd();
        const int length = 1 + upto(maybe(0.15) ? 40 : 6);
        if (what < 0.12) {          /* lost in transit */
            const int at = place(t, length, margin);
            if (at >= 0) {
                memset(t->lost1 + at, 1, (size_t)length);
                losses++;
            }
            continue;
        }
        /* (some at the very start, at the end and by the gaps) */
        const int at = maybe(0.15) ? (maybe(0.5) ? start : n - length) : start + upto(n - start - length);
        if (what < 0.27) {
            memset(t->perm + at, 1, (size_t)length);
            creases++;
        } else {
            const int reads = 1 + (maybe(0.3) ? 1 : 0);
            for (int k = at; k < at + length; k++)
                t->trans[k] = reads;
            dirt++;
        }
        if (maybe(0.15)) {
            memset(t->notc + at, 1, (size_t)length);
            say(d, " no-tc-in-damage");
        }
        if (maybe(0.1)) {
            const int from = at > 40 ? at - 40 : 0;
            memset(t->notc2 + from, 1, (size_t)(at + length / 2 + 1 - from));
            say(d, " no-tc-on-reread");
        }
        if (nw && maybe(0.15) && !t->nrec) {    /* a blank gap just before it: between the deck and the section */
            const int gap = (int)(between(1, 6) * FPS), end = at - (int)(between(1, 8) * FPS);
            if (end - gap > start + margin) {
                memset(t->blank + end - gap, 1, (size_t)gap);
                say(d, " blank-before %.0f", at / FPS);
            }
        }
    }
    say(d, "; %d dirt %d creases %d lost%s", dirt, creases, losses, dense ? " +bad-stretch" : "");
    if (maybe(0.08)) {
        t->garble_at = place(t, 2, margin);
        if (t->garble_at < 0)
            t->garble_at = 0;
        else
            say(d, " garbled-tc");
    }
    if (!hdv && !slow && maybe(0.12)) {
        t->drop_len = 42;
        const int came[] = { 48, 42, 38, 63, 28 };
        t->drop_n = came[upto(5)];
        t->drop_kind = upto(4);
        t->drop_once = 1;
        t->drop_at[0] = place(t, 90, margin + 50);
        t->drop_at[1] = maybe(0.3) ? place(t, 90, margin + 50) : 0;
        if (t->drop_at[0] < 0)
            t->drop_at[0] = 0;
        if (t->drop_at[1] < 0 || abs(t->drop_at[1] - t->drop_at[0]) < 100)
            t->drop_at[1] = 0;
        say(d, " dropouts kind %d %d/42", t->drop_kind, t->drop_n);
    }
    if (maybe(0.1)) {
        t->grow = 1 + upto(4);
        for (int k = n - 1 - upto(12); k < n; k++)
            t->perm[k] = 1;
        say(d, " growing-end %d", t->grow);
    }

    /* ---- slow re-reads */
    if (slow) {
        static const double RATES[] = { 0.5, 0.33, 0.2, 0.1 };
        t->slow_rate = RATES[upto(4)];
        for (int i = 0, k = 1 + upto(3); i < k; i++) {
            const int length = 1 + upto(5), at = place(t, length, margin);
            if (at >= 0)
                memset(t->slow_only + at, 1, (size_t)length);
        }
        const int slow_tape = maybe(0.12);
        if (slow_tape || maybe(0.5)) {
            t->modes = 1;
            const int equal = maybe(0.3);
            for (int i = 0; i < MARVIN_RETRY_SLOW_MODES; i++)
                t->mode_rate[i] = i == 0 || equal ? t->slow_rate : maybe(0.3) ? -1 : RATES[upto(4)];
            t->mode_known = maybe(0.5);
            say(d, " modes %s", equal ? "equal" : "mixed");
            if (maybe(0.4)) {
                const int length = 3 + upto(4), at = place(t, length, margin), mode = 1 + upto(6);
                if (at >= 0 && t->mode_rate[mode] > 0) {
                    memset(t->needs + at, mode, (size_t)length);
                    say(d, " mode%d-reads-better", mode);
                }
            }
        }
        say(d, " slow %.2f", t->slow_rate);
        if (slow_tape) {
            t->slow_tape = t->mode_known = 1;
            t->max_s += 6 * len_s / t->slow_rate;   /* (every pass takes that much longer) */
            c->slow = 0;
            say(d, " whole-tape-slow");
        } else if (maybe(0.25)) {
            t->trial_s = between(8, 60);
            say(d, " mode-search %.0f", t->trial_s);
        }
        if (maybe(0.3)) {
            t->slow_skip = 1 + upto(3);
            say(d, " skips %d", t->slow_skip);
        }
        if (maybe(0.3)) {
            t->slow_delay_s = between(0.5, 3);
            say(d, " slow-after %.1f", t->slow_delay_s);
        }
        /* (a dropout or a growing end has no sound of its own to check) */
        if (!t->drop_len && !t->grow && maybe(0.4)) {
            t->sound = maybe(0.2) ? 2 : 1;
            t->late[0] = maybe(0.06) ? 30000 : 900 + upto(2500);
            t->late[1] = maybe(0.5) ? t->late[0] : 900 + upto(2500);
            say(d, " sound%s late %d/%d", t->sound == 2 ? " silent" : "", t->late[0], t->late[1]);
        }
    }

    if (t->slow_tape)
        t->sound = 0;       /* (late on the first read too, all of it: there is no right sound to compare with) */
    if (nw)
        new_quirks(d, len_s);
    more_quirks(d);
}

/* What there is code for too: with dice of their own, so that the rest of each seed's deck stays as it was. */
static void more_quirks(rdeck_t *d)
{
    tape_t *t = d->t;
    const int hdv = t->hdv, n = t->n, start = t->start;
    g_rng = (d->seed + 7) * 2246822519u ^ 0x27d4eb2fu;
    for (int i = 0; i < 8; i++)
        rnd();
    if (hdv && maybe(0.25)) {       /* the DTS wraps in the tape: half the time in a damaged place */
        int w = start + upto(n - start);
        if (maybe(0.5))
            for (int i = 0, k = w; i < n - start; i++, k = k + 1 < n ? k + 1 : start)
                if (t->trans[k] || t->perm[k]) {
                    w = k;
                    break;
                }
        t->dts_add = 0;
        t->dts_add = (DTS_MASK + 1 - hdv_dts(t, w)) & DTS_MASK;
        say(d, " dts-wraps %.0f", (w - start) / FPS);
    }
    if (maybe(0.2)) {
        t->move_loss_p = between(0.02, 0.4);
        say(d, " loses-while-moving %.2f", t->move_loss_p);
    }
    if (hdv && maybe(0.2)) {
        for (int i = 0, k = 1 + upto(3); i < k; i++) {
            const int length = (int)(between(1, 20) * FPS), at = start + upto(n - start - length);
            memset(t->still + at, 1, (size_t)length);
        }
        say(d, " stills");
    }
    if (maybe(0.15)) {
        t->end_rewind_s = between(0.2, 3);
        say(d, " rewinds-at-end %.1f", t->end_rewind_s);
        /* with something to retry there: just before what is kept as read at a recording's end */
        const int at = n - (int)((d->c.ignore_s + between(1, 6)) * FPS);
        if (at > start) {
            for (int k = at; k < at + 4; k++)
                t->trans[k] = 1;
            say(d, " dirt-at-end");
        }
    }
}
/* Whether the deck has the kind of misbehaviour i: a hostile one with probability p each, else as drawn. */
static int has(const rdeck_t *d, int i, double p)
{
    const int by_chance = maybe(p);
    return d->hostile ? by_chance : (int)(d->does >> i & 1);
}

static void new_quirks(rdeck_t *d, double len_s)
{
    (void)len_s;
    tape_t *t = d->t;
    const int hdv = t->hdv, n = t->n, start = t->start;
    d->hostile = (d->seed / 6) % 4 == 3;
    d->does = 1u << upto(13);
    d->does |= maybe(0.5) ? 1u << upto(13) : 0;
    say(d, d->hostile ? " | HOSTILE:" : " | NEW:");
    if (has(d, 0, 0.2)) {
        t->ignore_p = between(0.05, 0.25);
        say(d, " ignores %.2f", t->ignore_p);
    }
    if (has(d, 1, 0.2)) {
        t->late_p = between(0.1, 0.4);
        t->late_s = between(1, 8);
        say(d, " late %.2f by %.0f", t->late_p, t->late_s);
    }
    if (has(d, 2, 0.2)) {
        t->self_p = d->hostile ? between(0.005, 0.05) : between(0.002, 0.008);
        say(d, " on-its-own %.3f/s", t->self_p);
    }
    if (has(d, 3, 0.2)) {
        const double wait = between(3, 5) - WIND_DELAY_S;
        for (int i = 0; i < DECK_MODES; i++)
            t->tdelay[i][DECK_REW] = t->tdelay[i][DECK_FF] = wait;
        t->ramp_s = between(1, 4);
        say(d, " winds-start %.1f ramp %.1f", wait, t->ramp_s);
    }
    if (has(d, 4, 0.3)) {
        for (int i = 0; i < DECK_MODES; i++)
            for (int j = 0; j < DECK_MODES; j++)
                if (i != j && maybe(0.25))
                    t->tdelay[i][j] += between(0, 3);
        say(d, " slow-transitions");
    }
    t->fwd_rate = t->search_rate > 0 ? t->search_rate * between(0.7, 1.3) : 0;
    t->ff_rate = t->rate * between(0.7, 1.3);
    if (has(d, 5, 0.2)) {
        t->no_fwd = 1;
        say(d, " no-forward-search");
    }
    if (has(d, 6, 0.15)) {
        t->no_ff = 1;
        say(d, " no-ff");
    }
    if (has(d, 7, 0.15)) {
        t->reset_p = between(0.1, 0.5);
        say(d, " bus-reset %.2f", t->reset_p);
    }
    const int no_tc = has(d, 8, 0.24);
    if (!t->no_tc && no_tc && maybe(0.5)) {
        t->tc_freeze_s = between(5, 100);
        say(d, " tc-freezes %.0f", t->tc_freeze_s);
    } else if (!t->no_tc && no_tc) {
        t->tc_counter = 1;
        say(d, " tc-is-a-counter");
    }
    if (has(d, 9, 0.1)) {
        t->no_state = 1;
        t->says_winding = t->early_state = 0;
        say(d, " no-transport-state");
    }
    if (has(d, 10, 0.1)) {
        t->sticky_wind = 1 + maybe(0.3);
        if (t->sticky_wind == 2 && maybe(0.3) && d->hostile)
            t->no_pause = 1;
        say(d, " wind-ends-on-%s", t->sticky_wind == 1 ? "STOP" : t->no_pause ? "nothing" : "PAUSE");
    }
    if (has(d, 11, 0.2) && !hdv) {
        for (int i = 0, k = 1 + upto(3); i < k; i++) {
            const int length = (int)(between(1, 20) * FPS), at = start + upto(n - start - length);
            memset(t->still + at, 1, (size_t)length);
        }
        say(d, " stills");
    }
    if (has(d, 12, 0.08)) {
        t->dead_after_wind = 1 + upto(4);
        d->hopeless = 1;
        say(d, " DEAD-after-wind %d (hopeless)", t->dead_after_wind);
    }
}

/* ---- the cassette and the track numbers ("place"). Dice of their own again: seed S is the plain deck S and these. In two halves, the deck's
 * and the tape's, for a deck that gets several tapes. The shapes, speeds, run-on, what decks say while winding and on blank tape are after a
 * Sony DSR-1500, a Canon MV890 and a Sony HDR-HC1E (measured 2026-12-31, docs/tested-players.md); the shares, and how much tape a deck has to
 * play before its reading is good (lead_s), are guesses. */

enum { ATN_CONST, ATN_FROZEN, ATN_LATE, ATN_JUNK, ATN_RESTARTS, ATN_GUESSES, ATN_TWICE, ATN_LIES, ATN_FAULTS };
static const char *const ATN_FAULT[ATN_FAULTS] = { "constant", "frozen", "late", "junk", "restarts", "guesses", "twice", "lies" };

/* ---- the three decks. All that was measured of them is in these tables, to be corrected there. Speeds are of the tape, x SP play; "s of tape"
 * is seconds at SP speed; distances are to the end of the cassette that the tape nears. */

/* {distance, share of the full speed} */
static const double CURVE_DSR1500[][2] = { { 0, 7.0 / 128 }, { 80, 7.0 / 128 }, { 80.1, 30.0 / 128 }, { 100, 30.0 / 128 }, { 150, 1 } };
static const double CURVE_MV890[][2] = { { 0, 0.15 }, { 5, 0.3 }, { 6, 17 / 29.8 }, { 15, 17 / 29.8 }, { 16, 1 } };
static const double CURVE_HC1E[][2] = { { 0, 26.5 / 41.4 }, { 87, 26.7 / 41.4 }, { 218, 28.8 / 41.4 }, { 370, 30.3 / 41.4 }, { 519, 33.1 / 41.4 },
    { 682, 34.5 / 41.4 }, { 853, 36.4 / 41.4 }, { 1032, 38.9 / 41.4 }, { 1226, 40.9 / 41.4 }, { 1250, 1 } };

enum { NAMED_DSR1500, NAMED_MV890, NAMED_HC1E, NAMEDS };
/* The search, by the operand from the fastest (7) to the slowest (1); [back, forward] */
static const search_tab_t SEARCH_DSR1500 = {
    { { 48, 48, 15.1, 10.8, 7.5, 4.9, 3.3 }, { 45.5, 45.5, 15.1, 10.8, 7.5, 4.9, 3.3 } },
    { { 0.9, 0.9, 0.9, 0.9, 1.2, 1.2, 1.2 }, { 0.9, 0.9, 0.9, 0.9, 1.2, 1.2, 1.2 } },
    { { 0.9, 0.9, 0.9, 0.9, 1.8, 1.8, 1.8 }, { 0.9, 0.9, 0.9, 0.9, 1.8, 1.8, 1.8 } },
    { { 16.4, 16.4, 6.6, 3.7, 2.4, 1.0, 1.0 }, { 13, 13, 6.6, 3.7, 2.4, 1.0, 1.0 } },
    { { 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4 }, { 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4 } },
    { { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 }, { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 } },
};
static const search_tab_t SEARCH_MV890 = {     /* (for 1-3 the start and the picture as for 4-7) */
    { { 9, 9, 9, 9, 1.8, 1.8, 1.8 }, { 11.8, 11.8, 11.8, 11.8, 1.9, 1.9, 1.9 } },
    { { 3.9, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9 }, { 1, 1, 1, 1, 1, 1, 1 } },
    { { 3.9, 3.9, 3.9, 3.9, 3.9, 3.9, 3.9 }, { 1, 1, 1, 1, 1, 1, 1 } },
    { { 4.2, 4.2, 4.2, 4.2, 0, 0, 0 }, { 2.8, 2.8, 2.8, 2.8, 0, 0, 0 } },
    { { 4, 4, 4, 4, 4, 4, 4 }, { 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4 } },
    { { 4, 4, 4, 4, 4, 4, 4 }, { 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4 } },
};
static const search_tab_t SEARCH_HC1E = {      /* 1-3: forward it plays on, back at 1.1x */
    { { 8, 8, 8, 8, 1.1, 1.1, 1.1 }, { 8, 8, 8, 8, 0, 0, 0 } },
    { { 1.8, 1.8, 1.8, 1.8, 1.8, 1.8, 1.8 }, { 1.1, 1.1, 1.1, 1.1, 1.1, 1.1, 1.1 } },
    { { 1.8, 1.8, 1.8, 1.8, 1.8, 1.8, 1.8 }, { 1.1, 1.1, 1.1, 1.1, 1.1, 1.1, 1.1 } },
    { { 4.6, 4.6, 4.6, 4.6, 0, 0, 0 }, { 2.6, 2.6, 2.6, 2.6, 0, 0, 0 } },
    { { 1.4, 1.4, 1.4, 1.4, 1.4, 1.4, 1.4 }, { 0.6, 0.6, 0.6, 0.6, 0.6, 0.6, 0.6 } },
    { { 1.4, 1.4, 1.4, 1.4, 1.4, 1.4, 1.4 }, { 0.6, 0.6, 0.6, 0.6, 0.6, 0.6, 0.6 } },
};
/* the DSR-1500's slow motion, 1 to 6 and slowest, x play */
static const double SLOW_DSR1500[MARVIN_RETRY_SLOW_MODES] = { 0.51, 0.33, 0.24, 0.16, 0.12, 0.057, 0.024 };

typedef struct {
    const char *name;
    double rate;                        /* REW and FF */
    double move_s;                      /* from the command until the tape moves */
    double ramp_s;                      /* then so long up to full speed (0: none) ... */
    double up_s, up_x;                  /* ... or so long at this speed (0: none) */
    double run_tau[2], run_c[2], run_jit[2];    /* run-on after PLAY, REW / FF: v * tau + v^2 * c, more or less by the share jit */
    double run_young_s, run_zone_s;     /* ... from the slow start / the slow tape near an end (0: by the speed) */
    double pic_lo, pic_hi, pic_near;    /* PLAY after a wind to the picture, s; near: within 30 s of the start (0: as else) */
    const search_tab_t *search;
    int blank;                          /* what it says on blank tape */
    double end_back_s;                  /* winds back after FF got to the end */
    double lead_s;                      /* tape it has to have played before a re-read is good (a guess) */
    int cues;                           /* goes to a place by itself */
    const double (*curve)[2];
    int curve_n;
} named_t;

#define CURVE(c) c, (int)(sizeof(c) / sizeof(c[0]))
static const named_t NAMED[NAMEDS] = {
    { "dsr1500", 128, 0.9, 3.5, 0, 0, { 0.11, 0.11 }, { 0.0029, 0.0029 }, { 0.08, 0.08 }, 0, 0, 1.1, 0, 0,
      &SEARCH_DSR1500, BLANK_HELD, 1.0, 0.3, MARVIN_RETRY_CUE_TC | MARVIN_RETRY_CUE_TRACK, CURVE(CURVE_DSR1500) },
    { "mv890", 29.8, 2.0, 0, 3.5, 12, { 0.25, 0.35 }, { 0.0033, 0.0058 }, { 0.05, 0.07 }, 9.3, 1.7, 4.3, 5.4, 7.2,
      &SEARCH_MV890, BLANK_GUESS, 0, 0.6, 0, CURVE(CURVE_MV890) },
    { "hc1e", 41.4, 5.0, 6.0, 0, 0, { 0.145, 0.12 }, { 0, 0.001 }, { 0.07, 0.2 }, 0, 0, 2.0, 5.7, 0,
      &SEARCH_HC1E, BLANK_ZERO, 0, 0.5, 0, CURVE(CURVE_HC1E) },
};
static int g_named = -1;                /* place_tape() makes a tape for this one */

/* The winding of a named deck. */
static void named_winding(tape_t *t, const named_t *m)
{
    t->rate = t->ff_rate = m->rate;
    t->zone_ends = 3;
    t->zone_nearing = 1;
    t->zone_steps = 0;
    t->curve = m->curve;
    t->curve_n = m->curve_n;
    t->zone_s = m->curve[m->curve_n - 1][0];
    for (int i = 0; i < DECK_MODES; i++) {
        t->tdelay[i][DECK_REW] = t->tdelay[i][DECK_FF] = m->move_s - WIND_DELAY_S;
        t->tdelay[i][DECK_SEARCH] = t->tdelay[i][DECK_FWD] = 0;
    }
    t->ramp_s = m->ramp_s;
    t->up_n = m->up_s > 0;
    t->up_s[0] = m->up_s;
    t->up_f[0] = m->up_x / m->rate;
    for (int i = 0; i < 2; i++) {
        t->run_tau[i] = m->run_tau[i];
        t->run_c[i] = m->run_c[i];
        t->run_jit[i] = m->run_jit[i];
    }
    t->run_young_s = m->run_young_s;
    t->run_zone_s = m->run_zone_s;
    t->play_delay_s = m->pic_lo;
    t->play_delay_hi = m->pic_hi;
    t->play_delay_near = m->pic_near;
    t->blank_says = m->blank;
    t->end_back_s = m->end_back_s;
    t->ops = m->search;
    t->search_rate = m->search->rate[0][0];
    t->fwd_rate = m->search->rate[1][0];
    t->lead_s = m->lead_s;
    t->cue_kinds = m->cues;
}

static void dice(unsigned seed)
{
    g_rng = seed ? seed : 1;
    for (int i = 0; i < 8; i++)
        rnd();
}

static int atn_fault(void)
{
    static const int WEIGHT[ATN_FAULTS] = { 8, 5, 5, 8, 30, 25, 15, 4 };    /* (of 100) */
    int at = upto(100), i = 0;
    while (i < ATN_FAULTS - 1 && at >= WEIGHT[i])
        at -= WEIGHT[i++];
    return i;
}

static void place_deck(rdeck_t *d)
{
    tape_t *t = d->t;
    dice((d->seed + 13) * 3266489917u ^ 0x165667b1u);
    say(d, " | PLACE:");
    /* near the ends: slower mostly only on the way to one */
    const double shape = rnd();
    t->zone_ends = maybe(0.9) ? 3 : 1 + upto(2);
    t->zone_nearing = maybe(0.85);
    if (shape < 0.2) {              /* a crawl over the last minute or so */
        t->zone_s = between(120, 180);
        t->crawl_s = between(60, 90);
        t->zone_min = between(0.2, 0.3);
        t->crawl_min = between(0.045, 0.1);
        say(d, " slows to %.2f from %.0f s, crawls at %.2f in the last %.0f s", t->zone_min, t->zone_s, t->crawl_min, t->crawl_s);
    } else {
        if (shape < 0.45) {         /* a long, gentle fall */
            t->zone_s = between(900, 1500);
            t->zone_min = between(0.6, 0.7);
        } else if (shape < 0.75) {  /* nearly none: the last seconds */
            t->zone_s = between(10, 25);
            t->zone_min = between(0.3, 0.6);
        } else {
            const double steps = rnd();
            t->zone_steps = steps < 0.4 ? 0 : 1 + upto(3);
            t->zone_min = between(0.25, 0.7);
            t->zone_s = 30 * pow(20, rnd());
        }
        say(d, " slows to %.2f over %.0f s (%d steps)", t->zone_min, t->zone_s, t->zone_steps);
    }
    say(d, " at %s%s", t->zone_ends == 3 ? "both ends" : t->zone_ends == 1 ? "the start" : "the end", t->zone_nearing ? " when nearing it" : "");
    /* fast decks: the professional ones, which crawl at the ends */
    if (maybe(t->crawl_s > 0 ? 0.6 : 0.04)) {
        t->rate = between(60, 130);
        t->ff_rate = t->rate * between(0.9, 1.1);
        say(d, " fast rew %.0fx ff %.0fx", t->rate, t->ff_rate);
    }
    if (maybe(0.25)) {
        t->slope[1] = between(-0.2, 0.2);
        t->slope[0] = maybe(0.6) ? -t->slope[1] : t->slope[1];      /* (a reel that turns at one speed: the fuller it is, the faster) */
        say(d, " slope rew %+.2f ff %+.2f", t->slope[1], t->slope[0]);
    }
    /* as a wind starts */
    const double move = between(0.6, 5);
    for (int i = 0; i < DECK_MODES; i++) {
        t->tdelay[i][DECK_REW] = fmax(t->tdelay[i][DECK_REW], move - WIND_DELAY_S);
        t->tdelay[i][DECK_FF] = fmax(t->tdelay[i][DECK_FF], move - WIND_DELAY_S);
    }
    say(d, " moves-after %.1f", move);
    if (t->ramp_s <= 0 && maybe(0.55)) {
        const int two = t->up_n = 1 + maybe(0.3);
        t->up_s[0] = two == 2 ? between(1, 2) : between(2, 5);
        t->up_f[0] = two == 2 ? between(0.2, 0.4) : between(0.3, 0.6);
        t->up_s[1] = between(3, 6);
        t->up_f[1] = between(0.5, 0.8);
        say(d, two == 2 ? " starts at %.2f for %.1f s, %.2f to %.1f s" : " starts at %.2f for %.1f s", t->up_f[0], t->up_s[0], t->up_f[1], t->up_s[1]);
    } else if (t->ramp_s <= 0 && maybe(0.3)) {
        t->ramp_s = between(1, 4);
        say(d, " ramp %.1f", t->ramp_s);
    }
    /* after PLAY: REW and FF run on by the speed they have; the picture */
    const double tau = 0.08 * pow(5, rnd()), c = 0.0007 * pow(6.4, rnd());
    for (int i = 0; i < 2; i++) {
        t->run_tau[i] = tau * (i ? between(0.8, 1.5) : 1);
        t->run_c[i] = c * (i ? between(0.8, 1.5) : 1);
        t->run_jit[i] = 0.1;
    }
    t->play_delay_s = between(1, 4.5);
    t->play_delay_hi = t->play_delay_s + between(0, 1.5);
    say(d, " runs-on %.2f/%.4f picture-after %.1f..%.1f", tau, c, t->play_delay_s, t->play_delay_hi);
    /* what it says while it winds: most say where they are, by TIME CODE and by track number */
    if (maybe(0.2)) {
        t->tc_wind = 0;
        t->atn_play_only = 1;
        say(d, " tells-nothing-in-rew");
    } else {
        t->tc_wind = 1;
        t->atn_play_only = maybe(0.06);
        say(d, t->atn_play_only ? " tells-timecode-in-rew" : " tells-both-in-rew");
    }
    /* what it says on blank tape */
    const double blank = rnd();
    t->blank_says = blank < 0.3 ? BLANK_HELD : blank < 0.7 ? BLANK_ZERO : BLANK_GUESS;
    t->blank_over = between(0, 0.6);
    say(d, t->blank_says == BLANK_HELD ? " blank:held" : t->blank_says == BLANK_ZERO ? " blank:zero" : " blank:guess+%.0f%%", 100 * t->blank_over);
    if (maybe(0.15)) {
        t->end_back_s = between(0.7, 1.3);
        say(d, " back-after-ff");
    }
    /* no timecode to go by more often: that is where the rest matters (the odder kinds only where there may be new quirks) */
    if (!t->no_tc && t->tc_freeze_s <= 0 && !t->tc_counter) {
        const double tc = rnd();
        if (tc < 0.12) {
            t->no_tc = 1;
            say(d, " no-timecode");
        } else if (tc < 0.20 && d->with_new) {
            t->tc_freeze_s = between(5, 100);
            say(d, " tc-freezes %.0f", t->tc_freeze_s);
        } else if (tc < 0.28 && d->with_new) {
            t->tc_counter = 1;
            say(d, " tc-is-a-counter");
        }
    }
    /* the track number: who tells it (an HDV stream has none) */
    const double who = rnd();
    t->atn_step = 12;
    t->atn_frames = !t->hdv && ((who > 0.15 && who < 0.27) || who > 0.40);
    t->atn_deck = who > 0.25;
    say(d, " atn:%s%s%s", t->atn_frames ? " in-frames" : "", t->atn_deck ? t->atn_play_only ? " deck-in-play" : " deck" : "",
        t->atn_frames || t->atn_deck ? "" : " none");
    if (maybe(0.32)) {
        d->atn_faults = 1u << atn_fault();
        if (maybe(0.35))
            d->atn_faults |= 1u << atn_fault();
        if (d->atn_faults == 1u << ATN_LIES)    /* (about what?) */
            d->atn_faults |= 1u << (ATN_RESTARTS + upto(3));
        for (int i = 0; i < ATN_FAULTS; i++)
            if (d->atn_faults >> i & 1)
                say(d, " %s", ATN_FAULT[i]);
    } else {
        say(d, " sound");
    }
    if (d->atn_faults >> ATN_LATE & 1)
        t->atn_lag = between(1, 3);
    if (d->atn_faults >> ATN_FROZEN & 1)
        t->atn_freeze_s = between(5, 100);
    if (d->atn_faults >> ATN_JUNK & 1)
        t->atn_junk_p = between(0.01, 0.1);
    /* (drawn last, so that the rest of a seed's deck stays) */
    const double lead = rnd();
    t->lead_s = lead < 0.45 ? between(0.1, 0.3) : lead < 0.8 ? between(0.3, 0.8) : lead < 0.95 ? between(0.8, 1.5) : between(1.5, 2.5);
    say(d, " lead %.2f", t->lead_s);
    if (maybe(t->hdv ? 0.05 : 0.12)) {
        t->cue_kinds = maybe(0.5) ? MARVIN_RETRY_CUE_TC | MARVIN_RETRY_CUE_TRACK : MARVIN_RETRY_CUE_TC;
        if (t->no_tc)
            t->cue_kinds &= ~MARVIN_RETRY_CUE_TC;
        const double f = rnd();
        t->cue_fault = f < 0.6 ? CUE_EXACT : f < 0.75 ? CUE_OFF : f < 0.85 ? CUE_OTHER : f < 0.95 ? CUE_REFUSE : CUE_STOPS;
        t->cue_off_s = between(-1, 1);
        t->cue_other_first = maybe(0.5);
        t->cue_silent = maybe(0.5);
        if (t->cue_kinds) {
            say(d, " cue-%s%s%s", t->cue_kinds & MARVIN_RETRY_CUE_TC ? "tc" : "", t->cue_kinds == 3 ? "," : "",
                t->cue_kinds & MARVIN_RETRY_CUE_TRACK ? "track" : "");
            if (t->cue_fault == CUE_OFF)
                say(d, " cue-off%+.1f", t->cue_off_s);
            else if (t->cue_fault != CUE_EXACT)
                say(d, t->cue_fault == CUE_OTHER ? t->cue_other_first ? " cue-other-first" : " cue-other-nearest"
                       : t->cue_fault == CUE_REFUSE ? t->cue_silent ? " cue-does-nothing" : " cue-refused" : " cue-stops-on-the-way");
        }
    }
}

/* Whether a new recording can begin at `at`, after `gap` frames of blank tape: not near what has to keep off the edges (away_from_edges()). */
static int edge_fits(const rdeck_t *d, int at, int gap)
{
    const tape_t *t = d->t;
    const int margin = (int)((d->c.ignore_s + 3) * FPS), a = at - gap - margin, b = at + margin;
    if (a < 0 || b > t->n || (t->garble_at && t->garble_at >= a && t->garble_at < b))
        return 0;
    for (int i = 0; i < 4 && t->drop_len; i++)
        if (t->drop_at[i] && t->drop_at[i] + t->drop_len + 50 > a && t->drop_at[i] - 50 < b)
            return 0;
    for (int k = a; k < b; k++)
        if (t->lost1[k] || t->slow_only[k] || t->needs[k])
            return 0;
    return 1;
}

static void place_tape(rdeck_t *d, unsigned seed)
{
    tape_t *t = d->t;
    const int n = t->n;
    dice((seed + 29) * 668265263u ^ 0x374761b3u);
    t->mix_at = t->atn_off = t->atn_no_bf = 0;
    double mode = t->hdv ? 1 : rnd();
    if (g_named == NAMED_DSR1500)       /* DVCAM mostly, and DV SP; no LP */
        mode = mode < 0.7 ? 0.25 : 1;
    else if (g_named == NAMED_MV890 && mode >= 0.2 && mode < 0.32)      /* no DVCAM */
        mode = 1;
    t->per_s = mode < 0.2 ? 1 / 1.5 : mode < 0.32 ? 1.5 : 1;
    t->atn_step = !t->atn_step ? 0 : mode < 0.2 ? 8 : mode < 0.32 ? 18 : 12;
    /* recordings that all begin at 00:00:00:00 */
    const unsigned jumps = 1u << ATN_RESTARTS | 1u << ATN_GUESSES | 1u << ATN_TWICE;
    if (!t->nrec && maybe(d->atn_faults & jumps ? 0.6 : 0.3)) {
        const int want = 2 + upto(4);
        t->nrec = 1;
        t->rec_at[0] = 0;
        t->rec_dts[0] = DTS_BASE;
        for (int i = 1; i < want; i++) {
            const int from = t->rec_at[t->nrec - 1], at = from + (int)((n - from) * between(0.7, 1.3) / (want - i + 1));
            const int gap = maybe(0.5) ? (int)(between(1, 6) * FPS) : 0;
            if (at - gap - from < 15 * FPS || n - at < 15 * FPS || !edge_fits(d, at, gap))
                continue;
            t->rec_at[t->nrec] = at;
            t->rec_dts[t->nrec++] = INT64_C(90000) * (500 + upto(8000));
            memset(t->blank + at - gap, 1, (size_t)gap);
        }
        if (t->nrec > 1)
            say(d, " %d-recordings-all-from-0", t->nrec);
        else
            t->nrec = 0;
    }
    /* SP to LP or back inside the tape: a new recording, or in the midst of what the capture reads */
    if (!t->hdv && t->per_s <= 1 && maybe(0.08)) {
        t->mix_at = t->nrec > 1 ? t->rec_at[1 + upto(t->nrec - 1)] : t->start + (int)((n - t->start) * between(0.2, 0.8));
        t->per2 = t->per_s < 1 ? 1 : 1 / 1.5;
        t->atn_step2 = !t->atn_step ? 0 : t->per_s < 1 ? 12 : 8;
        say(d, " | %s from %.0f s on", t->per2 < 1 ? "LP" : "SP", (t->mix_at - t->start) / tfps(t));
    }
    /* where on which cassette */
    const double length = n / tfps(t) * t->per_s + (t->mix_at ? (n - t->mix_at) / tfps(t) * (t->per2 - t->per_s) : 0);
    const double zone = t->zone_ends ? fmax(t->zone_s, 120) : 120;
    const double spare = (BLANK_MIN_S + (t->grow ? TAPE_SLACK / tfps(t) : 0)) * (t->mix_at ? t->per2 : t->per_s);
    t->cass_s = (maybe(0.7) ? 3600 : 4800) + between(0, 90);
    const double room = t->cass_s - length - spare, where = rnd();
    t->place_s = where < 0.27 ? 0 : where < 0.47 ? between(3, fmax(10, 0.8 * zone)) : where < 0.86 ? room - between(0, 0.6 * zone) : between(0, room);
    t->place_s = fmin(room, fmax(0, t->place_s));
    /* (a deck that wound to an end has to play all the way back: at 1/10, for a tape that plays slowly as a whole, that takes a day) */
    t->max_s += 1.5 * t->cass_s / (t->mix_at ? fmin(t->per_s, t->per2) : t->per_s) / (t->slow_tape ? t->slow_rate : 1);
    say(d, " | %s on %.0f min, %.0f to %.0f s of tape", t->per_s < 1 ? "LP" : t->per_s > 1 ? "DVCAM" : "SP", t->cass_s / 60, t->place_s,
        t->place_s + length);

    /* what is before it: mostly the same recording or an earlier one, up to the tape's start; else blank, a moment of it or all */
    const double before = rnd(), gap_s = between(1, 20);
    int lead = (int)(t->place_s / t->per_s * tfps(t));
    if (lead > 0 && before < 0.9) {
        tape_front(t, lead);
        if (before > 0.75)
            memset(t->blank - (lead < gap_s * FPS ? lead : (int)(gap_s * FPS)), 1, (size_t)(lead < gap_s * FPS ? lead : (int)(gap_s * FPS)));
    }
    if (lead > 0)
        say(d, before < 0.75 ? ", recorded before" : before < 0.9 ? ", %.0f s blank before" : ", all blank before", gap_s);

    /* the track numbers as they were recorded */
    const unsigned f = d->atn_faults;
    int bf = 1;
    for (int i = 0; i < (t->nrec ? t->nrec : 1); i++) {
        const int at = t->nrec ? t->rec_at[i] : 0, gap = i ? t->blank[at - 1] : lead > 0 && (!t->front || t->blank[-1]);
        const int fresh = i || gap || (lead > 0 && t->nrec);      /* a recording begins here */
        const int64_t right = tape_tracks_at(t, at);
        int64_t base = i ? t->atn_base[i - 1] + tape_tracks(t, at) - tape_tracks(t, t->rec_at[i - 1]) : right;      /* on from the one before */
        if ((f >> ATN_TWICE & 1) && right > 0 && fresh) {      /* goes on from somewhere before: those numbers are there twice */
            const double back = i ? (double)(tape_tracks(t, at) - tape_tracks(t, t->rec_at[i - 1])) : (double)right;
            base = right - (int64_t)(between(0.2, 1) * back);
            bf = 0;
        } else if ((f >> ATN_RESTARTS & 1) && fresh) {
            base = 0;
            bf = 0;
        } else if ((f >> ATN_GUESSES & 1) && fresh) {
            base = right + (int64_t)(right * between(0.02, 0.1) * (maybe(0.5) ? 1 : -1));
            bf = 0;
        } else if (gap) {           /* over blank tape a sound one guesses too, but well */
            base = right + (int64_t)(right * between(-0.005, 0.005));
            bf = 0;
        }
        t->atn_base[i] = base < 0 ? 0 : base;
        t->atn_bf[i] = bf || (f >> ATN_LIES & 1);
    }
    t->atn_const = f >> ATN_CONST & 1;
    /* sound numbers need not start at 0 or say so: a DVCAM deck's flag is 0 all through, some tapes begin with a leader, some wrap just
     * before 0 */
    if (g_named == NAMED_DSR1500) {
        t->atn_no_bf = 1;
        t->atn_off = 2850;
    } else if (g_named == NAMED_MV890) {
        t->atn_off = -72;
    } else if (g_named < 0 && !f && t->atn_step) {
        const int dvcam = t->per_s > 1;
        t->atn_no_bf = maybe(dvcam ? 0.7 : 0.1);
        const double first = rnd();
        t->atn_off = first < (dvcam ? 0.4 : 0.1) ? 600 + upto(3400) : first > 0.9 && !dvcam ? -72 : 0;
        if (t->atn_no_bf || t->atn_off)
            say(d, " | numbers%s from %+d", t->atn_no_bf ? " flag 0," : "", t->atn_off);
    }
}

/* The capture has tape on which REW or FF is slower. */
static int in_zone(const tape_t *t)
{
    const double a = tape_x(t, t->start), b = tape_x(t, t->n);
    return ((t->zone_ends & 1) && a < t->zone_s) || ((t->zone_ends & 2) && b > t->cass_s - t->zone_s);
}

/* What of a tape_t belongs to the tape and the camera that recorded it, not to the deck that plays it. */
static void of_tape(tape_t *t, const tape_t *from)
{
#define OF_TAPE(x) memcpy(&t->x, &from->x, sizeof(t->x))
    OF_TAPE(n); OF_TAPE(perm); OF_TAPE(trans); OF_TAPE(lost1); OF_TAPE(notc); OF_TAPE(notc2); OF_TAPE(reads); OF_TAPE(got);
    OF_TAPE(slow_only); OF_TAPE(needs); OF_TAPE(blank); OF_TAPE(still);
    OF_TAPE(start); OF_TAPE(key_jump_at); OF_TAPE(key_jump); OF_TAPE(clock_jump_at); OF_TAPE(garble_at); OF_TAPE(grow); OF_TAPE(extra);
    OF_TAPE(drop_at); OF_TAPE(drop_len); OF_TAPE(drop_n); OF_TAPE(drop_kind); OF_TAPE(drop_once);
    OF_TAPE(nrec); OF_TAPE(rec_at); OF_TAPE(rec_dts); OF_TAPE(dts_add); OF_TAPE(seed);
#undef OF_TAPE
}

/* Deck `seed` of the place variant with its tape number `no` (from 0). A later one is that of another plain deck of the same class and kind. */
static void make_placed(rdeck_t *d, unsigned seed, int no)
{
    static rdeck_t other;
    make_deck(d, seed);
    place_deck(d);
    if (!no) {
        place_tape(d, seed);
        return;
    }
    const unsigned with = seed + (unsigned)no * 24u * 1000003u;
    make_deck(&other, with);
    tape_t *t = d->t, *o = other.t, deck = *t;
    /* the tape's, and the recording camera's */
    tape_free(t);
    d->t = t = o;
    const tape_t tape = *o;
    *t = deck;
    of_tape(t, &tape);
    if (t->grow)
        t->sound = 0;           /* (as in make_deck()) */
    for (int k = 0; k < t->n; k++)
        if (t->needs[k] && (!t->modes || t->mode_rate[t->needs[k]] <= 0))
            t->needs[k] = 0;
    t->trial_s = 0;             /* found with the first tape */
    d->c.ignore_s = other.c.ignore_s;       /* (the damage keeps off the edges by it) */
    const double len_s = (t->n - t->start) / FPS;
    t->max_s = 4 * len_s + 1500 + (t->slow_tape ? 6 * len_s / t->slow_rate : 0);
    say(d, " | TAPE %d (of deck %u): %.0f s from %.0f s", no + 1, with, len_s, t->start / FPS);
    place_tape(d, with);
}

/* Tape `seed` (that of the plain deck of the same seed: damage, recordings; a place, LP / SP / DVCAM) in a named deck, which has what was
 * measured of it and nothing else. */
static void make_named(rdeck_t *d, unsigned seed, int which)
{
    const named_t *m = &NAMED[which];
    g_force_kind = which == NAMED_HC1E ? KIND_HDV : seed & 1 ? KIND_SLOW : KIND_DV;
    make_deck(d, seed);
    g_force_kind = -1;
    tape_t *t = d->t, *clean = tape_new(1, t->hdv);
    const tape_t tape = *t;
    *t = *clean;
    tape_free(clean);
    of_tape(t, &tape);
    d->with_new = d->hopeless = d->hostile = 0;
    t->grow = t->garble_at = t->drop_len = t->drop_n = 0;
    memset(t->drop_at, 0, sizeof(t->drop_at));
    memset(t->needs, 0, (size_t)(t->n + TAPE_SLACK));
    t->strict = t->tc_session = 1;
    t->gop_tc = which == NAMED_HC1E;

    dice((seed + 41) * 2654435761u ^ 0x9e3779b9u);
    named_winding(t, m);
    t->blank_over = between(0, 0.6);
    t->search_pics = !t->hdv;
    t->says_winding = 1;
    t->tc_lag = t->atn_lag = 0.1;
    t->atn_step = 12;
    t->atn_deck = 1;
    t->atn_frames = !t->hdv;
    if (which == NAMED_DSR1500) {
        t->search_sta14 = 1;    /* the search pictures it encodes itself, many without their track number */
        t->search_atn_lost = 0.4;
        t->freeze = t->freeze_paused = 1;       /* stopped or paused: the last picture, on and on */
    } else if (which == NAMED_MV890) {
        t->conceal = 4;
        t->conceal_play = 25;
        t->conceal_search = t->lead_after_conceal = 1;
    } else {
        t->trick = 1;           /* pictures of its own, their clock runs on */
        t->ntsc = maybe(0.5);   /* it plays both */
    }
    if (d->kind == KIND_SLOW) {
        t->modes = 1;
        for (int i = 0; i < MARVIN_RETRY_SLOW_MODES; i++)
            t->mode_rate[i] = which == NAMED_DSR1500 ? SLOW_DSR1500[i] : 1.0 / 3;
        t->slow_rate = t->mode_rate[0];
    }

    const double len_s = (t->n - t->start) / tfps(t);
    t->max_s = 4 * len_s + 1500;
    d->atn_faults = 0;
    d->text[0] = 0;
    int dirt = 0, creases = 0, lost = 0;
    for (int k = t->start; k < t->n; k++) {
        dirt += t->trans[k] != 0;
        creases += t->perm[k] != 0;
        lost += t->lost1[k] != 0;
    }
    say(d, "%s %s%s, %.0f s; frames of dirt %d, crease %d, lost %d [attempts %d mode %d wind %d ignore %.0f preroll %.0f]", m->name,
        KIND_NAME[d->kind], which == NAMED_HC1E ? t->ntsc ? " 1080i/30" : " 1080i/25" : "", len_s, dirt, creases, lost, d->c.attempts, d->c.mode, d->c.wind, d->c.ignore_s, d->c.preroll_s);
    say(d, " lead %.2f%s", t->lead_s, t->cue_kinds ? " cue-tc,track" : "");
    g_named = which;
    place_tape(d, seed);
    g_named = -1;
}

/* ---- the checks */

enum { F_MISSING, F_DOUBLED, F_BEFORE, F_SEARCHPIC, F_STA14, F_CC, F_SOUND, F_HELD, F_ENDLESS, F_SIM, FAILS };
static const char *const FAIL_NAME[FAILS] = { "missing", "doubled/out of order", "before the start", "search picture", "STA 14 frame",
                                              "CC break", "wrong sound", "held", "no end", "check" };

typedef struct {
    int decks, failed, by[FAILS], seeds[FAILS][3];
    int dirt_decks, dirt_frames;
    unsigned long long sections, winds;
    double extra_s;
    double lead_sum;
    int leads;
    int giveups, giveup_decks, dropped, zone_decks;
    landings_t land;
} class_t;

/* Decks that lost tape once, run besides: at least one for each cause. */
static const unsigned AGAIN[] = {
    384,            /* its last frame, that had no timecode, shown again after a wind that did nothing */
    541, 2263,      /* played, wound forward into the next recording, all from timecode 0: places in it taken for places in the held one */
    2861, 3025,     /* ... by TIME CODE alone (HDV); by REW, with nothing to show where it is */
    611, 736,       /* HDV search pictures whose clock runs past the end of what is held; of a deck that says it stands */
    1169,           /* stopped by itself as a section was done */
    1320,           /* frames lost in transit while it did not wind: missed at the wrong place */
    1331,           /* played from before the capture's start, over a recording not read */
    1997,           /* the last pictures still on their way as the deck says that it stopped */
    2505,           /* a wind that PLAY does not end, on a deck that does not say what it does: only its pictures show it */
    2603,           /* a wind that only PAUSE ends; a next recording that begins with still pictures */
    3366,           /* played on, and what was dropped of that taken for a new recording */
    3825,           /* blank tape after the end of what is held, then a timecode that is further on */
    20289,          /* at the tape's start, with a timecode that is on the tape four times */
    20401,          /* the first frame of the next recording concealed */
    40065,          /* REW got to before the capture's start unseen: taken for a recording after the held tape */
    42361,          /* wound back a moment and played on by itself: the same frames twice in what was kept aside */
    1709065,        /* a source that re-encodes, wound to before the capture's start: another recording with the same timecodes */
};
#define AGAIN_N ((int)(sizeof(AGAIN) / sizeof(AGAIN[0])))

#define TAPES 3
static class_t g_class[TAPES][3][KINDS];    /* quirks there is code for; with new ones; hostile */
enum { PLAIN, PLACE, SERIES, REAL };      /* REAL + the named deck */
static const char *const VARIANT[] = { "plain", "place", "series", "real-dsr1500", "real-mv890", "real-hc1e" };
static int g_hostile_lost;
static out_t g_deck_out;

static int by_size(const void *a, const void *b)
{
    const double x = fabs(*(const double *)a), y = fabs(*(const double *)b);
    return (x > y) - (x < y);
}

/* How far off the share q of the landings is at most, s; sorts them. */
static double off_by(landings_t *l, double q)
{
    if (!l->n)
        return 0;
    qsort(l->err, (size_t)l->n, sizeof(double), by_size);
    return fabs(l->err[(int)(q * (l->n - 1) + 0.5)]);
}

static void csv_line(const rdeck_t *d, int variant, int no, unsigned bits, unsigned strictly, int dirt, const marvin_retry_stats_t *st, double extra_s)
{
    static const char *const CLASS[] = { "old", "new", "hostile" }, *const KIND[KINDS] = { "DV", "DVslow", "HDV" };
    const char *path = getenv("MARVIN_TEST_CSV");
    FILE *f = path && path[0] ? fopen(path, "ab") : NULL;
    if (!f)
        return;
    char off[64] = ",";
    if (g_landings.n)
        snprintf(off, sizeof(off), "%.2f,%.2f", off_by(&g_landings, 0.5), off_by(&g_landings, 0.9));
    fseek(f, 0, SEEK_END);
    fprintf(f, "%s%s,%u,%d,%s,%s,%d,%u,%d,%d,%llu,%llu,%d,%d,%d,%s,%d,%.1f,\"%s\",%.2f,%d\n",
            ftell(f) ? "" : "variant,seed,tape,class,kind,failed,fail_bits,hostile,giveups,sections,winds,dirt,landings,late,err_med,err_p90,"
                            "dropped,extra_s,text,lead_sum,leads\n",
            VARIANT[variant], d->seed, no, CLASS[d->hostile ? 2 : d->with_new], KIND[d->kind], bits != 0, strictly, d->hostile, g_giveups,
            (unsigned long long)st->sections, (unsigned long long)st->rewinds, dirt, g_landings.n, g_landings.late, off, g_dropped, extra_s, d->text, g_lead_sum, g_leads);
    fclose(f);
}

static void add_deck(class_t *s, const rdeck_t *d, unsigned bits, int dirt, const marvin_retry_stats_t *st, double extra_s)
{
    s->decks++;
    s->failed += bits != 0;
    for (int i = 0; i < FAILS; i++)
        if (bits >> i & 1) {
            if (s->by[i] < 3)
                s->seeds[i][s->by[i]] = (int)d->seed;
            s->by[i]++;
        }
    s->dirt_decks += dirt != 0;
    s->dirt_frames += dirt;
    s->sections += st->sections;
    s->winds += st->rewinds;
    s->extra_s += extra_s;
    s->lead_sum += g_lead_sum;
    s->leads += g_leads;
    s->giveups += g_giveups;
    s->giveup_decks += g_giveups != 0;
    s->dropped += g_dropped;
    s->zone_decks += d->t->cass_s > 0 && in_zone(d->t);
    for (int i = 0; i < g_landings.n; i++)
        landings_add(&s->land, g_landings.err[i]);
    s->land.late += g_landings.late;
}

/* no: which tape of a series; learned: what the ones before it taught (NULL: nothing). */
static void run_deck(unsigned seed, int verbose, int variant, int no, const marvin_retry_learned_t *learned)
{
    static rdeck_t d;
    if (variant == PLAIN)
        make_deck(&d, seed);
    else if (variant >= REAL)
        make_named(&d, seed, variant - REAL);
    else
        make_placed(&d, seed, no);
    tape_t *t = d.t;
    marvin_retry_stats_t st;
    if (verbose)
        printf("deck %u: %s\n", seed, d.text);
    fflush(stdout);
    g_checks = 0;
    g_check_msg = NULL;
    g_quiet = !verbose;
    g_learned_in = learned;
    run(t, &d.c, &g_deck_out, &st);
    g_quiet = 0;
    const out_t *o = &g_deck_out;

    /* every unit of the tape once, in order */
    static unsigned char *seen;
    static int seen_n;
    if (seen_n < t->n + TAPE_SLACK) {
        seen_n = t->n + TAPE_SLACK;
        seen = realloc(seen, (size_t)seen_n);
    }
    memset(seen, 0, (size_t)seen_n);
    int doubled = 0, before = 0, pics = 0, last = -1, dirt = 0;
    int at_doubled = -1, was_before_it = -1;
    for (int i = 0; i < o->n; i++) {
        const int k = o->idx[i];
        if (k < -t->front || k >= seen_n) {
            pics++;
            continue;
        }
        if (t->hdv && k >= 0 && k < t->start && k / GOP == t->start / GOP)
            continue;       /* of the GOP that the capture began in the middle of: a re-read has all of it */
        if (k < t->start) {
            before++;
            continue;
        }
        if (seen[k] || k < last) {
            if (!doubled++) {
                at_doubled = k;
                was_before_it = last;
            }
        }
        seen[k] = 1;
        last = k > last ? k : last;
        if (o->bad[i] && k < t->n && t->trans[k] && !t->perm[k])
            dirt++;
    }
    /* a hopeless deck: what it never played is not the engine's to count */
    const int end = d.hopeless ? g_furthest : t->n;
    int missing = 0, first_missing = -1, never_came = 0;
    for (int k = t->start; k < end; k++)
        if (!seen[k] && !t->blank[k]) {
            if (first_missing < 0)
                first_missing = k;
            missing++;
            never_came += t->reads[k] > 0 && !t->got[k];
        }

    /* units lost in transit that no re-read brought are damage that stays, as long as the engine says so */
    unsigned bits = 0;
    if (missing && (d.hopeless ? !st.missing && !st.unread : never_came < missing || (uint64_t)missing > st.missing + st.unread))
        bits |= 1u << F_MISSING;
    if (doubled)
        bits |= 1u << F_DOUBLED;
    if (before)
        bits |= 1u << F_BEFORE;
    if (pics || g_foreign)
        bits |= 1u << F_SEARCHPIC;
    if (g_sta14 && !t->reenc && !t->hdv && !d.hopeless)
        bits |= 1u << F_STA14;
    /* continuity, also where units are missing: but not where the simulator lost them in transit and they never came again */
    int cc = 0;
    for (int i = 0; t->hdv && i < o->cc_breaks; i++) {
        int lost = 0;
        for (int k = i < 256 ? o->brk[i][0] + 1 : 0; i < 256 && k < o->brk[i][1] && k < t->n; k++)
            lost |= t->reads[k] > 0 && !t->got[k];
        cc += !lost;
    }
    if (cc)
        bits |= 1u << F_CC;
    if (t->sound && g_sound_wrong)
        bits |= 1u << F_SOUND;
    if (g_idle_held >= 3)
        bits |= 1u << F_HELD;
    if (g_unfinished)
        bits |= 1u << F_ENDLESS;
    if (g_checks)
        bits |= 1u << F_SIM;

    if (verbose && missing) {    /* the first gaps, in frames of the tape */
        for (int k = t->start, ranges = 0; k < end && ranges < 5; k++)
            if (!seen[k] && !t->blank[k]) {
                const int from = k;
                while (k + 1 < end && !seen[k + 1] && !t->blank[k + 1])
                    k++;
                printf("missing: frames %d..%d (%.1f s)\n", from, k, (from - t->start) / tfps(t));
                ranges++;
            }
    }
    const unsigned strictly = bits;
    if (d.hostile)
        bits &= 1u << F_ENDLESS | 1u << F_HELD;
    if (bits || verbose) {
        printf("%s deck %u:", bits ? "FAIL" : "ok", seed);
        if (missing)
            printf(" %d missing from %.1f s (engine says %llu);", missing, first_missing / tfps(t), (unsigned long long)(st.missing + st.unread));
        if (doubled)
            printf(" %d doubled/out of order, first %d after %d;", doubled, at_doubled, was_before_it);
        if (before)
            printf(" %d from before the start;", before);
        if (pics || g_foreign)
            printf(" %d search pictures, %d mixed frames;", pics, g_foreign);
        if (bits >> F_STA14 & 1)
            printf(" %d STA 14 frames;", g_sta14);
        if (bits >> F_CC & 1)
            printf(" %d CC breaks;", cc);
        if (bits >> F_SOUND & 1)
            printf(" %d frames with wrong sound;", g_sound_wrong);
        if (bits >> F_HELD & 1)
            printf(" %.1f s held while idle;", g_idle_held);
        if (g_unfinished)
            printf(" did not end;");
        if (g_checks)
            printf(" check '%s' (%dx);", g_check_msg, g_checks);
        printf(" %llu sections %llu winds, %d dirt left, ended %.0f s -- %s\n", (unsigned long long)st.sections,
               (unsigned long long)st.rewinds, dirt, g_end_s, d.text);
        g_failures += bits != 0;
    }
    if (verbose)
        printf("%d given up, saved values dropped %dx; %d landings, %d late, off the aim by %.1f s (median), %.1f s (90 %%)\n", g_giveups, g_dropped,
               g_landings.n, g_landings.late, off_by(&g_landings, 0.5), off_by(&g_landings, 0.9));
    /* what the retries cost: the run beyond playing the tape once */
    const double extra = g_total_s > 0 ? g_total_s - (t->n - t->start) / tfps(t) : 0;
    g_hostile_lost += d.hostile && strictly;
    add_deck(&g_class[no][d.hostile ? 2 : d.with_new][d.kind], &d, bits, dirt, &st, extra > 0 ? extra : 0);
    csv_line(&d, variant, no, bits, strictly, dirt, &st, extra > 0 ? extra : 0);
    tape_free(t);
}

/* One deck, three tapes, each a capture of a program just started: what is known of the deck comes from cameras.ini (cam_load(), retry_end() of
 * marvin_session.c; the file's rounding is left out). */
static void run_series(unsigned seed, int verbose)
{
    marvin_retry_learned_t saved;
    int have = 0;
    for (int no = 0; no < TAPES; no++) {
        run_deck(seed, verbose, SERIES, no, have ? &saved : NULL);
        if (!marvin_camstore_any(&g_learned.deck))
            continue;
        memset(&saved, 0, sizeof(saved));
        saved.deck = g_learned.deck;
        marvin_dm_carry_over(&saved.deck);
        saved.unproven = MARVIN_DM_UNPROVEN;
        have = 1;
    }
}

static void report(int variant)
{
    int decks = 0, failed = 0;
    for (int at = 0; at < 3 * TAPES; at++) {
        const int nw = at % 3, no = at / 3;
        class_t all;
        memset(&all, 0, sizeof(all));
        for (int k = 0; k <= KINDS; k++) {
            class_t *s = k < KINDS ? &g_class[no][nw][k] : &all;
            if (k < KINDS) {
                all.decks += s->decks;
                all.failed += s->failed;
                all.dirt_decks += s->dirt_decks;
                all.dirt_frames += s->dirt_frames;
                all.sections += s->sections;
                all.winds += s->winds;
                all.extra_s += s->extra_s;
                all.lead_sum += s->lead_sum;
                all.leads += s->leads;
                all.giveups += s->giveups;
                all.giveup_decks += s->giveup_decks;
                all.dropped += s->dropped;
                all.zone_decks += s->zone_decks;
                all.land.late += s->land.late;
                for (int i = 0; i < s->land.n; i++)
                    landings_add(&all.land, s->land.err[i]);
                for (int i = 0; i < FAILS; i++) {
                    for (int j = 0; j < 3 && j < s->by[i] && all.by[i] + j < 3; j++)
                        all.seeds[i][all.by[i] + j] = s->seeds[i][j];
                    all.by[i] += s->by[i];
                }
            }
            if (!s->decks)
                continue;
            if (variant == SERIES)
                printf("tape %d, ", no + 1);
            printf("%s, %s: %d decks, %d failed (%.1f %%); dirt left on %d (%d frames); %.2f winds, %.1f s per section\n",
                   nw == 2 ? "hostile" : nw ? "with new quirks" : "existing quirks only", k < KINDS ? KIND_NAME[k] : "all", s->decks, s->failed,
                   100.0 * s->failed / s->decks, s->dirt_decks, s->dirt_frames,
                   s->sections ? (double)s->winds / s->sections : 0, s->sections ? s->extra_s / s->sections : 0);
            for (int i = 0; i < FAILS; i++)
                if (s->by[i]) {
                    printf("    %-22s %4d (%.1f %%), e.g. seed", FAIL_NAME[i], s->by[i], 100.0 * s->by[i] / s->decks);
                    for (int j = 0; j < 3 && j < s->by[i]; j++)
                        printf(" %d", s->seeds[i][j]);
                    printf("\n");
                }
            printf("    %d section(s) given up, on %d deck(s); %d landings, %.1f %% late, off the aim by %.1f s (median), %.1f s (90 %%); saved values "
                   "dropped %dx", s->giveups, s->giveup_decks, s->land.n, s->land.n ? 100.0 * s->land.late / s->land.n : 0, off_by(&s->land, 0.5),
                   off_by(&s->land, 0.9), s->dropped);
            if (variant != PLAIN)
                printf("; %.0f %% on slower tape; lead %.2f s (%d re-reads)", 100.0 * s->zone_decks / s->decks,
                       s->leads ? s->lead_sum / s->leads : 0, s->leads);
            printf("\n");
        }
        free(all.land.err);
        decks += all.decks;
        failed += all.failed;
    }
    printf("%d random deck(s), %d failed; %d hostile ones cost tape\n", decks, failed, g_hostile_lost);
}

/* ---- the simulator itself */

#define IN(v, a, b) ((v) >= (a) && (v) <= (b))

/* A deck told to cue to `to` 20 s into a capture of a clean tape, the engine's own commands left out: a DSR-1500 with much tape before the
 * capture. play_after: told to play so long after the cue (0: not). */
static void cue_run(int fault, int kind, int64_t to, double play_after)
{
    tape_t *t = tape_new(3000, 0);
    t->strict = t->tc_session = 1;
    t->cass_s = 3700;
    t->per_s = 1.5;
    t->place_s = 3400;
    tape_front(t, (int)(t->place_s / t->per_s * FPS));
    named_winding(t, &NAMED[NAMED_DSR1500]);
    t->cue_fault = fault;
    t->cue_off_s = 0.6;
    t->search_sta14 = 1;
    t->search_atn_lost = 0.4;
    t->atn_step = 18;
    t->atn_frames = t->atn_deck = t->atn_bf[0] = 1;
    t->atn_base[0] = tape_tracks_at(t, 0);
    t->max_s = 400;
    memset(&g_cue, 0, sizeof(g_cue));
    g_cue.on = 1;
    g_cue.at = 20;
    g_cue.kind = kind;
    g_cue.to = to;
    g_cue.play_at = play_after > 0 ? 20 + play_after : 0;
    marvin_retry_cfg_t c;
    cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_deck_out, &st);
    tape_free(t);
}

static void cue_physics(void)
{
    const int64_t at_20 = KEY_BASE + 500;       /* about the frame at 20 s of the capture */
    cue_run(CUE_EXACT, MARVIN_RETRY_CUE_TC, at_20 - 14 * 25, 10);
    printf("cue 14 s of timecode back: clean pictures after %.1f s, there after %.1f s, plays %.1f s after PLAY; %d search pictures (%d STA 14, %d without a "
           "track number)\n", g_cue.first_clean, g_cue.there, g_cue.play_out, g_cue.pics, g_cue.pics_sta14, g_cue.pics_no_atn);
    CHECK(IN(g_cue.first_clean, 2.8, 4) && IN(g_cue.there, 4.3, 5.7) && !g_cue.unanswered, "a short cue: its times");
    CHECK(g_cue.frame == 500 - 14 * 25 && g_cue.state_end == DECK_PAUSE && g_cue.first_played == g_cue.frame && IN(g_cue.play_out, 0.29, 0.6),
          "on the frame, paused; plays from it");
    CHECK(g_cue.pics > 0 && g_cue.pics_sta14 == g_cue.pics, "search pictures on the way, re-encoded");
    cue_run(CUE_EXACT, MARVIN_RETRY_CUE_TC, at_20 - 115 * 25, 0);
    CHECK(IN(g_cue.first_clean, 4.7, 6) && IN(g_cue.there, 6.2, 7.6) && g_cue.frame == 500 - 115 * 25, "115 s back");
    CHECK(IN((double)g_cue.pics_no_atn / g_cue.pics, 0.25, 0.55), "track numbers missing from search pictures");
    cue_run(CUE_EXACT, MARVIN_RETRY_CUE_TC, at_20 - 2100 * 25, 0);
    printf("cue 2100 s of timecode back: unanswered told at %.1f s, there after %.1f s\n", g_cue.unanswered, g_cue.there);
    CHECK(IN(g_cue.unanswered, 9.9, 10.1) && IN(g_cue.there, 27, 33) && g_cue.frame == 500 - 2100 * 25, "a long one: unanswered, and arrives");
    cue_run(CUE_EXACT, MARVIN_RETRY_CUE_TRACK, (int64_t)(3400 / 1.5 * 25 * 18) + 200 * 18 + 5, 0);
    CHECK(g_cue.frame == 200 && g_cue.state_end == DECK_PAUSE, "by track number");
    cue_run(CUE_OFF, MARVIN_RETRY_CUE_TC, at_20 - 14 * 25, 0);
    CHECK(g_cue.frame == 500 - 14 * 25 + 15, "off by 0.6 s");
    cue_run(CUE_EXACT, MARVIN_RETRY_CUE_TC, 7, 0);
    CHECK(g_cue.there > 0 && g_cue.state_end == DECK_STOP, "a place the tape does not have: stops");
    cue_run(CUE_REFUSE, MARVIN_RETRY_CUE_TC, at_20, 0);
    CHECK(!g_cue.there && !g_cue.first_clean, "refused: stays");
    memset(&g_cue, 0, sizeof(g_cue));
}

/* A dirty frame is mended by a re-read only after enough tape was played. */
static void lead_physics(void)
{
    int bad[2], leads[2];
    double lead[2];
    for (int much = 0; much < 2; much++) {
        tape_t *t = tape_new(3000, 0);
        t->strict = t->tc_session = 1;
        t->cass_s = 3600;
        t->per_s = 1;
        t->lead_s = much ? 1000 : 0.1;
        t->max_s = 1500;
        for (int k = 1500; k < 1504; k++)
            t->trans[k] = 1;
        marvin_retry_cfg_t c;
        cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_deck_out, &st);
        bad[much] = 0;
        for (int i = 0; i < g_deck_out.n; i++)
            bad[much] += g_deck_out.bad[i];
        leads[much] = g_leads;
        lead[much] = g_leads ? g_lead_sum / g_leads : 0;
        tape_free(t);
    }
    printf("lead-in: enough played %.1f s before the dirt, %d bad frames left; never enough, %d left\n", lead[0], bad[0], bad[1]);
    CHECK(!bad[0] && bad[1] == 4 && leads[0] > 0 && leads[1] > 0 && lead[0] > 0.1, "a dirty frame needs its lead-in");
}

static void physics(void)
{
    /* the slow zones, a slope, the start of a wind */
    tape_t *t = tape_new(3000, 0);
    t->strict = t->tc_session = 1;
    t->rate = 30;
    t->cass_s = 3600;
    t->per_s = 1;
    t->zone_ends = 3;
    t->zone_s = 300;
    t->zone_min = 0.4;
    t->up_n = 1;
    t->up_s[0] = 3;
    t->up_f[0] = 0.4;
    static const char *const SHAPE[] = { "ramp", "1 step", "2 steps", "3 steps" };
    static const double AT[] = { 0, 50, 150, 250, 299, 301, 1800, 3299, 3301, 3450, 3550, 3600 };
    printf("speed at s of tape, x:");
    for (int i = 0; i < 12; i++)
        printf(" %6.0f", AT[i]);
    for (int k = 0; k < 8; k++) {
        t->zone_steps = k % 4;
        t->zone_nearing = k >= 4;
        for (int back = 0; back < 2; back++) {
            printf("\n%-8s%s %-5s         ", SHAPE[k % 4], k >= 4 ? " nearing" : "        ", back ? "REW" : "FF");
            for (int i = 0; i < 12; i++)
                printf(" %6.1f", t->rate * wind_factor(t, AT[i] * FPS, back, 10));
        }
    }
    printf("\n");
    t->zone_steps = t->zone_nearing = 0;
#define NEAR(a, b) (fabs((a) - (b)) < 1e-6)
    CHECK(NEAR(wind_factor(t, 1800 * FPS, 1, 10), 1) && NEAR(wind_factor(t, 0, 1, 10), 0.4) && NEAR(wind_factor(t, 150 * FPS, 0, 10), 0.7), "a ramp");
    CHECK(NEAR(wind_factor(t, 1800 * FPS, 1, 2.9), 0.4) && NEAR(wind_factor(t, 1800 * FPS, 1, 3.1), 1), "the start of a wind");
    t->zone_nearing = 1;
    CHECK(NEAR(wind_factor(t, 0, 1, 10), 0.4) && NEAR(wind_factor(t, 0, 0, 10), 1) && NEAR(wind_factor(t, 3600 * FPS, 0, 10), 0.4) &&
          NEAR(wind_factor(t, 3600 * FPS, 1, 10), 1), "slower only on the way to an end");
    t->zone_nearing = 0;
    t->slope[1] = 0.2;
    CHECK(NEAR(wind_factor(t, 900 * FPS, 1, 10), 0.95) && NEAR(wind_factor(t, 2700 * FPS, 1, 10), 1.05), "a slope");
    t->slope[1] = 0;
    t->per_s = 1.5;
    CHECK(NEAR(wind_factor(t, 1200 * FPS, 1, 10), 1 / 1.5), "DVCAM: less playing time in the same tape");

    /* the three measured decks: speeds, run-on */
    {
        tape_t *m = tape_new(3000, 0);
        m->cass_s = 3600;
        m->per_s = 1;
#define AT_X(deck, x, back) (NAMED[deck].rate * wind_factor(m, (x) * FPS, back, 100))
        named_winding(m, &NAMED[NAMED_DSR1500]);
        CHECK(IN(AT_X(NAMED_DSR1500, 200, 1), 127, 129) && IN(AT_X(NAMED_DSR1500, 90, 1), 29, 31) && IN(AT_X(NAMED_DSR1500, 40, 1), 6.9, 7.1) &&
              IN(AT_X(NAMED_DSR1500, 40, 0), 127, 129) && IN(AT_X(NAMED_DSR1500, 3560, 0), 6.9, 7.1), "DSR-1500: a crawl near the end it nears");
        CHECK(IN(run_on_s(m, 128, 0), 57, 67) && IN(run_on_s(m, 33, 0), 4.3, 8.5) && IN(run_on_s(m, 12, 0), 1.3, 2.4), "DSR-1500: runs on");
        named_winding(m, &NAMED[NAMED_MV890]);
        CHECK(IN(AT_X(NAMED_MV890, 1800, 1), 29.7, 29.9) && IN(AT_X(NAMED_MV890, 10, 1), 16.9, 17.1) && IN(AT_X(NAMED_MV890, 100, 1), 29.7, 29.9) &&
              IN(NAMED[NAMED_MV890].rate * wind_factor(m, 1800 * FPS, 1, 1), 11.9, 12.1), "MV890: one speed, after a slow start");
        CHECK(IN(run_on_s(m, 29.8, 0), 10, 11) && IN(run_on_s(m, 29.8, 1), 14.6, 16.9), "MV890: runs on");
        named_winding(m, &NAMED[NAMED_HC1E]);
        CHECK(IN(AT_X(NAMED_HC1E, 1800, 1), 41.3, 41.5) && IN(AT_X(NAMED_HC1E, 682, 1), 34.4, 34.6) && IN(AT_X(NAMED_HC1E, 87, 1), 26.6, 26.8) &&
              IN(AT_X(NAMED_HC1E, 3600 - 682, 0), 34.4, 34.6) && IN(AT_X(NAMED_HC1E, 682, 0), 41.3, 41.5), "HC1E: a long fall, both ways alike");
        CHECK(IN(run_on_s(m, 33, 0), 4.5, 5.2) && IN(run_on_s(m, 40, 1), 5, 8), "HC1E: runs on");
        /* the search by operand: of the tape, so DVCAM frames go by 1.5 times slower; 29.97 */
        deck_t dk;
        memset(&dk, 0, sizeof(dk));
        dk.state = DECK_SEARCH;
        m->per_s = 1.5;
        named_winding(m, &NAMED[NAMED_DSR1500]);
        CHECK(IN(wind_speed(m, &dk, 100), 31.9, 32.1), "DSR-1500: the fastest search back");
        dk.state = DECK_FWD;
        dk.op_i = 6;
        CHECK(IN(wind_speed(m, &dk, 100), 2.19, 2.21), "DSR-1500: the slowest forward");
        named_winding(m, &NAMED[NAMED_HC1E]);
        CHECK(SEARCH_HC1E.rate[1][4] == 0 && SEARCH_HC1E.rate[0][4] == 1.1 && SEARCH_HC1E.rate[1][0] == 8, "HC1E: 1-3 play on, or 1.1x back");
        m->ntsc = 1;
        m->per_s = 1;
        CHECK(hdv_dts(m, 1) - hdv_dts(m, 0) == 3003 && fabs(tape_x(m, 30000) - tape_x(m, 0) - 1001) < 1e-6, "29.97 frames a second");
        tape_free(m);
    }
    cue_physics();
    lead_physics();

    /* SP, then LP: the same tape speed, 1.5 times the frames in it, 8 tracks a frame */
    {
        tape_t *m = tape_new(3000, 0);
        m->cass_s = 3600;
        m->per_s = 1;
        m->place_s = 100;
        m->mix_at = 1000;
        m->per2 = 1 / 1.5;
        m->atn_step = 12;
        m->atn_step2 = 8;
        m->atn_base[0] = tape_tracks_at(m, 0);
        int bf;
        CHECK(NEAR(tape_x(m, 1000), 140) && NEAR(tape_x(m, 2500), 180) && NEAR(wind_factor(m, 2500 * FPS / FPS, 1, 10), 1.5), "SP then LP");
        CHECK(tape_atn(m, 1000, &bf) - tape_atn(m, 999, &bf) == 12 && tape_atn(m, 1001, &bf) - tape_atn(m, 1000, &bf) == 8 &&
              llabs(tape_atn(m, 2500, &bf) - (int64_t)(300 * tape_x(m, 2500))) < 3, "SP then LP: 300 tracks for each s of tape");
        CHECK(NEAR(tape_x(m, tape_last(m)), 3600), "SP then LP: the tape's end");
        tape_free(m);
    }

    /* blank tape, and a wrap before 0 */
    {
        tape_t *m = tape_new(3000, 0);
        m->cass_s = 3600;
        m->per_s = 1;
        m->place_s = 1000;
        m->atn_step = 12;
        m->atn_base[0] = tape_tracks_at(m, 0);
        m->blank_over = 0.6;
        memset(m->blank + 2000, 1, 1000);
        CHECK(on_blank(m, 2000) && on_blank(m, 5000) && on_blank(m, -1) && !on_blank(m, 1999), "what is blank");
        const int64_t edge = tape_tracks_at(m, 1999);
        CHECK(llabs(blank_guess(m, 1999, 1999) - (int64_t)(edge * 1.6)) < 2 && llabs(blank_guess(m, 1999, 2999) - blank_guess(m, 1999, 1999) - 18000) < 2,
              "MV890 on blank tape: too high, and 1.5 times as fast");
        m->place_s = 0;
        m->atn_off = -72;
        m->atn_base[0] = 0;
        int bf;
        CHECK(tape_atn(m, 0, &bf) == 8388536 && tape_atn(m, 5, &bf) == 8388596 && tape_atn(m, 6, &bf) == 0 && bf == 0,
              "the first numbers wrap below 0");
        tape_free(m);
    }

    /* the track number, there and back */
    uint8_t *f = malloc(FRAME_LEN);
    static const int STEP[] = { 12, 8, 18 };
    int bad = 0;
    for (int m = 0; m < 3; m++)
        for (int i = 0; i < 2000; i++) {
            const int64_t n = i < 1000 ? i * STEP[m] : (int64_t)(i * 4271 % ATN_MASK);
            make_dv(f, i, 0);
            put_atn(f, n, i & 1, STEP[m], 0);
            for (int si = 0; si < NSEQ; si++) {
                int bf = -1;
                bad += get_atn(f, si, &bf) != ((n + si * STEP[m] / NSEQ) & ATN_MASK) || bf != (i & 1);
            }
        }
    int bf;
    CHECK(!bad, "every track number reads back");
    make_dv(f, 1, 0);
    CHECK(get_atn(f, 0, &bf) == ATN_NONE, "none reads back as none");
    put_atn(f, 1000, 1, 12, 1u << 3);
    CHECK(get_atn(f, 3, &bf) == ATN_NONE && get_atn(f, 4, &bf) == 1004, "one lost");
    free(f);

    /* ... and through a capture, with a retry at the tape's end */
    for (int m = 0; m < 3; m++) {
        t->per_s = m == 0 ? 1 : m == 1 ? 1 / 1.5 : 1.5;
        t->place_s = 3600 - 3100 / FPS * t->per_s;
        t->atn_step = STEP[m];
        t->atn_frames = t->atn_deck = t->atn_bf[0] = 1;
        t->atn_base[0] = (int64_t)(t->place_s / t->per_s * FPS * STEP[m]);
        CHECK(fabs(t->atn_base[0] - 300 * t->place_s) < 2, "300 tracks for each s of tape at SP speed, whatever the mode");
        memset(t->reads, 0, 3000 * sizeof(int));
        memset(t->got, 0, 3000);
        for (int k = 1500; k < 1504; k++)
            t->trans[k] = 1;
        marvin_retry_cfg_t c;
        cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_deck_out, &st);
        printf("%s: %d numbers right, %d none, %d wrong in %d frames; told by the deck in %d ticks; %llu wind(s), %d landing(s), off by %.1f s\n",
               m == 0 ? "SP" : m == 1 ? "LP" : "DVCAM", g_atn_right, g_atn_none, g_atn_wrong, g_deck_out.n, g_atn_told, (unsigned long long)st.rewinds,
               g_landings.n, off_by(&g_landings, 0.5));
        CHECK(g_deck_out.n == 3000 && g_atn_right > 3000 * NSEQ * 99 / 100 && !g_atn_wrong && g_atn_told > 1000 && g_landings.n > 0,
              "the frames that come out have the tape's numbers");
    }
    tape_free(t);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "physics")) {
        physics();
        printf("%s\n", g_failures ? "FAILED" : "ok");
        return g_failures != 0;
    }
    if (argc > 2 && (!strcmp(argv[1], "place") || !strcmp(argv[1], "series"))) {
        const int variant = argv[1][0] == 'p' ? PLACE : SERIES, n = atoi(argv[2]), first = argc > 3 ? atoi(argv[3]) : 0;
        for (int i = first; i < first + n; i++)
            if (variant == PLACE)
                run_deck((unsigned)i, n == 1, PLACE, 0, NULL);
            else
                run_series((unsigned)i, n == 1);
        report(variant);
        return g_failures != 0;
    }
    if (argc > 3 && !strcmp(argv[1], "real")) {
        int which = 0;
        while (which < NAMEDS && strcmp(argv[2], NAMED[which].name))
            which++;
        if (which == NAMEDS)
            return 2;
        const int n = atoi(argv[3]), first = argc > 4 ? atoi(argv[4]) : 0;
        for (int i = first; i < first + n; i++)
            run_deck((unsigned)i, n == 1, REAL + which, 0, NULL);
        report(REAL + which);
        return g_failures != 0;
    }
    int n = SHARDS * DECKS_PER_SHARD, first = 0, again = 0, step = 1;      /* AGAIN[again], then every step-th */
    if (argc > 3 && !strcmp(argv[1], "shard")) {
        const int i = atoi(argv[2]), of = atoi(argv[3]);
        if (i < 0 || i >= of)
            return 2;
        n = DECKS_PER_SHARD;
        first = i * DECKS_PER_SHARD;
        again = i;
        step = of;
    } else if (argc > 1) {
        again = AGAIN_N;
        n = atoi(argv[1]);
        first = argc > 2 ? atoi(argv[2]) : 0;
    }
    const int verbose = n == 1;
    for (int i = first; i < first + n; i++)
        run_deck((unsigned)i, verbose, PLAIN, 0, NULL);
    for (int i = again; i < AGAIN_N; i += step)
        run_deck(AGAIN[i], 0, PLAIN, 0, NULL);
    report(PLAIN);
    free(g_deck_out.idx);
    free(g_deck_out.bad);
    return g_failures != 0;
}
