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

/* marvin_retryplan: the three measured decks of docs/handoff/retry-deck-model.md give its numbers, and the hold adapts
 * to how far apart the damage is. */
#include "marvin_retryplan.h"

#include <math.h>
#include <stdio.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

static int near20(double got, double want) { return fabs(got - want) <= 0.2 * want; }

/* back, rew, fwd, ff: speed, dead, preroll (prerolls as in plan.py). even_wear: plan.py's, which has 5 for a change of direction, and what the 10 more
 * for the two of a visit add: 10 s divided by what a second more between two places costs a sweep (back by REW, over it by search). */
static const struct {
    const char *name;
    marvin_plan_deck_t d;
    double visit, even, even_wear, ff_from, rew_from;
} decks[] = {
    { "HDR-HC1E", { { 6.7, 2.5, 1.5 }, { 33, 10, 1.5 }, { 6.8, 1.7, 1.5 }, { 33, 8.6, 1.5 }, 1, 0, 1, 0 },
      7, 16, 97, 60, 60 },
    { "HV10", { { 7.8, 7.0, 4 }, { 29, 9.7, 4 }, { 8.1, 2.6, 2 }, { 29, 9, 2 }, 1, 0, 1, 0 },
      14, 55, 148, 72, 33 },
    { "MV890", { { 11.8, 6.5, 2 }, { 30, 8.8, 2 }, { 11.8, 0.7, 1.5 }, { 30, 8, 1.5 }, 1, 0, 1, 0 },
      11, 67, 192, 142, 49 },
    { "MV890 slow", { { 11.8, 6.5, 2 }, { 30, 8.8, 2 }, { 11.8, 0.7, 1.5 }, { 30, 8, 1.5 }, 1.0 / 3, 3.5, 2.5, 0 },
      18, 81, 206, 142, 49 },
};

/* what one more place costs a long sweep */
static double share(const marvin_plan_deck_t *d, double g, double bad)
{
    static double gaps[200];
    for (int i = 0; i < 200; i++)
        gaps[i] = g;
    return marvin_plan_sweep(d, gaps, 201, bad).total - marvin_plan_sweep(d, gaps, 200, bad).total;
}

static double back_per_s(const marvin_plan_deck_t *d)
{
    marvin_plan_how_t how;
    return (marvin_plan_back(d, 2e6, &how).total - marvin_plan_back(d, 1e6, &how).total) / 1e6;
}

/* a sweep's share as plan.py has it: places g apart start to start, nothing read past one before searching on */
static double share_doc(const marvin_plan_deck_t *d, double g, double bad)
{
    marvin_plan_how_t how;
    double read = bad / d->speed + d->change;
    double wear = d->wear * (MARVIN_PLAN_WEAR_HEADS * read + (d->change > 0 ? 2 * MARVIN_PLAN_WEAR_OTHER : 0));
    return back_per_s(d) * g + marvin_plan_pass(d, g - bad, &how).total + read + wear;
}

/* The expected cost of the next place when waiting w for it, worked out as marvin_retryplan.h says it, on a finer scale and with nothing taken from the
 * code: the distances known (gaps[]) blurred by a factor of e^0.8, a newer one weighing 1 / 0.85 of the one before, and one more spread evenly from 0.5 s
 * to an hour. */
static double expected_cost(const marvin_plan_deck_t *d, const double *gaps, int n, double bad, double w)
{
    enum { N = 400 };
    static double p[N], x[N];
    double all = 1, weight = 1;
    for (int i = 0; i < N; i++) {
        x[i] = 0.5 * pow(7200, (i + 0.5) / N);
        p[i] = 1.0 / N;
    }
    for (int k = n - 1; k >= 0; k--, weight *= 0.85) {
        double q[N], sum = 0;
        for (int i = 0; i < N; i++)
            sum += q[i] = exp(-0.5 * pow(log(x[i] / fmax(0.5, gaps[k])) / 0.8, 2));
        for (int i = 0; i < N; i++)
            p[i] += weight * q[i] / sum;
        all += weight;
    }
    /* a place that comes in time adds itself to the sweep; else: back over all the tape waited for, the damage, and over that tape again */
    const double alone = marvin_plan_sweep(d, NULL, 1, bad).total, held = d->after + bad, back = marvin_plan_back(d, held, NULL).total;
    const double read = alone - back - d->after * (1 + d->wear * MARVIN_PLAN_WEAR_HEADS);
    const double over = marvin_plan_sweep(d, &w, 2, bad).total - alone - (marvin_plan_back(d, held + w + bad, NULL).total - back) - read;
    double cost = 0;
    for (int i = 0; i < N; i++)
        cost += p[i] / all * (x[i] <= w ? marvin_plan_sweep(d, &x[i], 2, bad).total - alone : marvin_plan_back(d, w + bad, NULL).total + over + read);
    return cost;
}

static void test_decks(void)
{
    for (int i = 0; i < 4; i++) {
        marvin_plan_deck_t d = decks[i].d;
        double visit = marvin_plan_visit(&d, 1).total;
        double even[2] = { 0, 0 }, sweep[2] = { 0, 0 };
        for (int w = 0; w < 2; w++) {
            d.wear = w;
            double v = marvin_plan_visit(&d, 1).total;
            for (int g = 5; g < 2000 && !even[w]; g++)
                if (share_doc(&d, g, 1) > v)
                    even[w] = g;
            for (int g = 1; g < 2000 && !sweep[w]; g++)
                if (share(&d, g, 1) > v)
                    sweep[w] = g;
        }
        d.wear = 0;
        marvin_plan_how_t how;
        int ff = 0, rew = 0;
        for (int g = 5; g < 3000 && !ff; g++) {
            marvin_plan_pass(&d, g, &how);
            if (how == MARVIN_PLAN_WIND)
                ff = g;
        }
        for (int g = 1; g < 3000 && !rew; g++) {
            marvin_plan_back(&d, g, &how);
            if (how == MARVIN_PLAN_WIND)
                rew = g;
        }
        printf("%-11s visit %.1f s (%.0f), sweep better up to %.0f s (%.0f), with wear %.0f s (%.0f), "
               "FF from %d s (%.0f), REW from %d s (%.0f)\n", decks[i].name, visit, decks[i].visit, even[0],
               decks[i].even, even[1], decks[i].even_wear, ff, decks[i].ff_from, rew, decks[i].rew_from);
        printf("            by marvin_plan_sweep, the anchor read before going on: %.0f s, with wear %.0f s\n",
               sweep[0], sweep[1]);
        /* lower than the document's: reading past a place before searching on is not in plan.py */
        CHECK(sweep[0] > 0.5 * decks[i].even && sweep[0] <= 1.2 * decks[i].even, "break-even of a sweep");
        CHECK(sweep[1] > 0.7 * decks[i].even_wear && sweep[1] <= 1.2 * decks[i].even_wear, "the same with wear");
        CHECK(near20(visit, decks[i].visit), "visit time");
        CHECK(near20(even[0], decks[i].even), "break-even distance");
        CHECK(near20(even[1], decks[i].even_wear), "break-even distance with wear");
        CHECK(near20(ff, decks[i].ff_from), "FF beats forward search from");
        /* the document counts the tape wound, the preroll before the place included */
        CHECK(near20(rew + d.rew.preroll, decks[i].rew_from), "REW beats reverse search from");
    }
}

static void test_pieces(void)
{
    marvin_plan_deck_t d = decks[3].d;
    d.wear = 3;
    marvin_plan_how_t how;
    for (int g = 0; g <= 2000; g++) {
        marvin_plan_pass(&d, g * 0.25, &how);
        double pre = how == MARVIN_PLAN_SEARCH ? d.fwd.preroll : how == MARVIN_PLAN_WIND ? d.ff.preroll : 0;
        CHECK(g * 0.25 >= pre, "pass does not overshoot");
    }
    marvin_plan_deck_t quick = d;
    quick.fwd.dead = quick.ff.dead = 0;
    quick.wear = 0;
    marvin_plan_pass(&quick, 1, &how);
    CHECK(how == MARVIN_PLAN_PLAY, "a gap shorter than the preroll is played");

    double gaps[] = { 1, 20, 500, 7 }, bad = 2;
    double span = d.after + bad, time = bad / d.speed + d.change + d.after, total = 0;
    for (int i = 0; i < 4; i++) {
        span += gaps[i] + bad;
        double played = gaps[i] < d.after ? gaps[i] : d.after;
        marvin_plan_cost_t p = marvin_plan_pass(&d, gaps[i] - played, &how);
        time += bad / d.speed + d.change + played + p.time;
    }
    marvin_plan_cost_t s = marvin_plan_sweep(&d, gaps, 5, bad);
    time += marvin_plan_back(&d, span, &how).time;
    CHECK(fabs(s.time - time) < 1e-6, "a sweep is the sum of its pieces");
    total = s.time + s.wear;
    CHECK(fabs(s.total - total) < 1e-6, "total = time + wear");
    CHECK(fabs(marvin_plan_sweep(&d, NULL, 1, bad).total - marvin_plan_visit(&d, bad).total) < 1e-9,
          "a sweep over one place is a visit");
}

/* Nothing, or little, known of the tape, with a change of direction as dear as the engine takes it (wear 1). */
static void test_hold_unknown(void)
{
    for (int i = 0; i < 4; i++) {
        marvin_plan_deck_t d = decks[i].d;
        d.wear = 1;
        const double visit = marvin_plan_visit(&d, 0.5).total, lo = d.after, none = marvin_plan_hold(&d, NULL, 0, 0.5, lo, 600);
        CHECK(none >= lo && none < visit, "nothing known: a short wait");

        /* the next distance can be longer than all before: 15, 16, 15 s is no reason to give up at 16.5 */
        const double even[] = { 15, 16, 15 };
        const double w = marvin_plan_hold(&d, even, 3, 0.5, lo, 600);
        CHECK(w > 1.5 * 16, "three distances alike: room for a longer one");
        CHECK(marvin_plan_hold(&d, even, 3, 0.5, lo, 20) <= 20, "never longer than hi");

        /* the newest counts most: the same distances the other way round */
        const double closer[] = { 600, 300, 5, 4 }, farther[] = { 4, 5, 300, 600 };
        CHECK(marvin_plan_hold(&d, closer, 4, 0.5, lo, 600) >= marvin_plan_hold(&d, farther, 4, 0.5, lo, 600), "newer distances weigh more");

        /* dearer to go back: no shorter a wait */
        marvin_plan_deck_t dear = d;
        dear.back.dead += 10;
        dear.rew.dead += 10;
        CHECK(marvin_plan_hold(&dear, even, 3, 0.5, lo, 600) >= w, "a slower way back: waits at least as long");

        /* no way forward: tape waited for is played again */
        marvin_plan_deck_t plays = d;
        plays.fwd.v = plays.ff.v = 0;
        CHECK(marvin_plan_hold(&plays, even, 3, 0.5, lo, 600) <= w, "no way forward but to play: waits no longer");
    }
}

static void test_hold(void)
{
    double g[16];
    marvin_plan_deck_t d = decks[2].d;
    for (int i = 0; i < 16; i++)
        g[i] = 2;
    double w = marvin_plan_hold(&d, g, 16, 1, 1, 600);
    CHECK(w > 2 * 2 && w < 60, "spots every 2 s: wait well past the next one");
    CHECK(marvin_plan_hold(&d, g, 1, 1, 1, 600) > 2, "one distance known, 2 s: wait for the next one");
    g[0] = 1500;
    CHECK(marvin_plan_hold(&d, g, 1, 1, 1, 600) < 3, "one distance known, 1500 s: no wait to speak of");
    g[0] = 2;
    for (int i = 0; i < 4; i++) {
        marvin_plan_deck_t dk = decks[i].d;
        for (dk.wear = 0; dk.wear <= 3; dk.wear += 1) {
            double h = marvin_plan_hold(&dk, g, 16, 1, 1, 600);
            CHECK(h > 2, "every deck waits for spots 2 s apart");
        }
    }
    for (int i = 0; i < 16; i++)
        g[i] = 159;
    CHECK(marvin_plan_hold(&d, g, 16, 1, 2, 600) < 3, "spots 159 s apart on the MV890: no wait to speak of");

    for (int i = 0; i < 16; i++)
        g[i] = 30;
    CHECK(marvin_plan_hold(&d, g, 16, 1, 2, 600) > 30, "spots 30 s apart: wait");
    int k = 0;
    while (k < 16 && marvin_plan_hold(&d, g, 16, 1, 2, 600) != 2) {
        for (int i = 0; i < 15; i++)
            g[i] = g[i + 1];
        g[15] = 300;
        k++;
    }
    printf("dense then sparse: back to lo after %d gaps\n", k);
    test_hold_unknown();
    CHECK(k <= 10, "dense, then sparse: back to lo within a few gaps");

    marvin_plan_deck_t none = { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, 0, 0, 0, 0 };
    marvin_plan_how_t how;
    marvin_plan_cost_t c = marvin_plan_back(&none, 10, &how);
    CHECK(isfinite(c.total) && c.total >= 1e8 && how == MARVIN_PLAN_PLAY, "no way back: finite and large");
    CHECK(isfinite(marvin_plan_visit(&none, 1).total), "visit without a way back is finite");
    CHECK(isfinite(marvin_plan_sweep(&none, g, 16, 1).total), "sweep without a way back is finite");
    CHECK(marvin_plan_hold(&none, g, 16, 1, 2, 600) == 2, "hold without a way back: lo");
    double silly[] = { NAN, -5, INFINITY, 1e300, 0, 3 };
    w = marvin_plan_hold(&d, silly, 6, NAN, 2, INFINITY);
    CHECK(isfinite(w) && w >= 2, "silly input");
    CHECK(isfinite(marvin_plan_sweep(&d, silly, 7, INFINITY).total), "silly sweep is finite");
}

static unsigned rnd_state = 1;
static double rnd(double lo, double hi)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return lo + (hi - lo) * ((rnd_state >> 8) & 0xffffff) / 16777216.0;
}

static marvin_plan_way_t rnd_way(void)
{
    marvin_plan_way_t w = { rnd(0, 1) < 0.2 ? 0 : rnd(1.5, 40), rnd(0, 12), rnd(0, 5) };
    return w;
}

static void test_random(void)
{
    int bad_range = 0, bad_why = 0, worse = 0;
    for (int it = 0; it < 1000; it++) {
        marvin_plan_deck_t d = { rnd_way(), rnd_way(), rnd_way(), rnd_way(), rnd(0, 1) < 0.3 ? 0.33 : 1,
                              0, rnd(0.5, 3), rnd(0, 1) < 0.3 ? 0 : rnd(0, 3) };
        d.change = d.speed < 1 ? rnd(0, 5) : 0;
        double g[16], bad = rnd(0, 5), lo = rnd(0, 5), hi = lo + rnd(0, 600);
        int n = (int)rnd(0, 17);
        double scale = rnd(1, 400);
        for (int i = 0; i < 16; i++)
            g[i] = rnd(0, scale);
        double w = marvin_plan_hold(&d, g, n, bad, lo, hi);
        bad_range += !(isfinite(w) && w >= lo && w <= hi);
        marvin_plan_wait_t why;
        bad_why += marvin_plan_hold_why(&d, g, n, bad, lo, hi, &why) != w || !(isfinite(why.cost) && why.cost <= why.at_once);
        if (it % 4 == 0 && (d.back.v > 0 || d.rew.v > 0)) {
            double m = expected_cost(&d, g, n, bad, w), best = m;
            for (int i = 0; i <= 20; i++)
                best = fmin(best, expected_cost(&d, g, n, bad, lo + (hi - lo) * pow(i / 20.0, 3)));
            worse += m > 1.02 * best + 0.1;     /* (the waits it looks at are 16 % apart) */
        }
    }
    CHECK(!bad_range, "random decks: finite and within lo..hi");
    CHECK(!bad_why, "random decks: the wait costs no more than going back at once");
    CHECK(!worse, "random decks: no other wait has a lower expected cost");
}

int main(void)
{
    test_decks();
    test_pieces();
    test_hold();
    test_random();
    printf("%s\n", g_failures ? "FAILED" : "OK");
    return g_failures != 0;
}
