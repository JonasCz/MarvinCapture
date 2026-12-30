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
 */

#include "retry_sim.h"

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
static const char *const KIND_NAME[KINDS] = { "DV", "DV slow", "HDV" };

typedef struct {
    unsigned seed;
    int kind, with_new, hopeless;
    int hostile;            /* more misbehaviour at once than any real deck has: it has only to end, holding nothing */
    unsigned does;          /* else the one or two kinds of new_quirks() it has */
    tape_t *t;
    marvin_retry_cfg_t c;
    char text[1200];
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
    d->kind = (seed / 2) % KINDS;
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

/* ---- the checks */

enum { F_MISSING, F_DOUBLED, F_BEFORE, F_SEARCHPIC, F_STA14, F_CC, F_SOUND, F_HELD, F_ENDLESS, F_SIM, FAILS };
static const char *const FAIL_NAME[FAILS] = { "missing", "doubled/out of order", "before the start", "search picture", "STA 14 frame",
                                              "CC break", "wrong sound", "held", "no end", "check" };

typedef struct {
    int decks, failed, by[FAILS], seeds[FAILS][3];
    int dirt_decks, dirt_frames;
    unsigned long long sections, winds;
    double extra_s;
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

static class_t g_class[3][KINDS];   /* quirks there is code for; with new ones; hostile */
static int g_hostile_lost;
static out_t g_deck_out;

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
}

static void run_deck(unsigned seed, int verbose)
{
    static rdeck_t d;
    make_deck(&d, seed);
    tape_t *t = d.t;
    marvin_retry_stats_t st;
    if (verbose)
        printf("deck %u: %s\n", seed, d.text);
    fflush(stdout);
    g_checks = 0;
    g_check_msg = NULL;
    g_quiet = !verbose;
    g_learned_in = NULL;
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
        if (k < 0 || k >= seen_n) {
            pics++;
            continue;
        }
        if (t->hdv && k < t->start && k / GOP == t->start / GOP)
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
    if (missing && (d.hopeless ? !st.missing : never_came < missing || (uint64_t)missing > st.missing))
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
                printf("missing: frames %d..%d (%.1f s)\n", from, k, (from - t->start) / FPS);
                ranges++;
            }
    }
    const unsigned strictly = bits;
    if (d.hostile)
        bits &= 1u << F_ENDLESS | 1u << F_HELD;
    if (bits || verbose) {
        printf("%s deck %u:", bits ? "FAIL" : "ok", seed);
        if (missing)
            printf(" %d missing from %.1f s (engine says %llu);", missing, first_missing / FPS, (unsigned long long)st.missing);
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
    /* what the retries cost: the run beyond playing the tape once */
    const double extra = g_total_s > 0 ? g_total_s - (t->n - t->start) / FPS : 0;
    g_hostile_lost += d.hostile && strictly;
    add_deck(&g_class[d.hostile ? 2 : d.with_new][d.kind], &d, bits, dirt, &st, extra > 0 ? extra : 0);
    tape_free(t);
}

static void report(void)
{
    int decks = 0, failed = 0;
    for (int nw = 0; nw < 3; nw++) {
        class_t all;
        memset(&all, 0, sizeof(all));
        for (int k = 0; k <= KINDS; k++) {
            const class_t *s = k < KINDS ? &g_class[nw][k] : &all;
            if (k < KINDS) {
                all.decks += s->decks;
                all.failed += s->failed;
                all.dirt_decks += s->dirt_decks;
                all.dirt_frames += s->dirt_frames;
                all.sections += s->sections;
                all.winds += s->winds;
                all.extra_s += s->extra_s;
                for (int i = 0; i < FAILS; i++) {
                    for (int j = 0; j < 3 && j < s->by[i] && all.by[i] + j < 3; j++)
                        all.seeds[i][all.by[i] + j] = s->seeds[i][j];
                    all.by[i] += s->by[i];
                }
            }
            if (!s->decks)
                continue;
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
        }
        decks += all.decks;
        failed += all.failed;
    }
    printf("%d random deck(s), %d failed; %d hostile ones cost tape\n", decks, failed, g_hostile_lost);
}

int main(int argc, char **argv)
{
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
        run_deck((unsigned)i, verbose);
    for (int i = again; i < AGAIN_N; i += step)
        run_deck(AGAIN[i], 0);
    report();
    free(g_deck_out.idx);
    free(g_deck_out.bad);
    return g_failures != 0;
}
