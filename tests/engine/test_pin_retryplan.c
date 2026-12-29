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

/* pin_retryplan: the three measured decks of docs/handoff/retry-deck-model.md give its numbers, and the hold adapts
 * to how far apart the damage is. */
#include "pin_retryplan.h"

#include <math.h>
#include <stdio.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

static int near20(double got, double want) { return fabs(got - want) <= 0.2 * want; }

/* back, rew, fwd, ff: speed, dead, preroll (prerolls as in plan.py) */
static const struct {
    const char *name;
    pin_plan_deck_t d;
    double visit, even, even_wear, ff_from, rew_from;
} decks[] = {
    { "HDR-HC1E", { { 6.7, 2.5, 1.5 }, { 33, 10, 1.5 }, { 6.8, 1.7, 1.5 }, { 33, 8.6, 1.5 }, 1, 0, 1, 0 },
      7, 16, 49, 60, 60 },
    { "HV10", { { 7.8, 7.0, 4 }, { 29, 9.7, 4 }, { 8.1, 2.6, 2 }, { 29, 9, 2 }, 1, 0, 1, 0 },
      14, 55, 93, 72, 33 },
    { "MV890", { { 11.8, 6.5, 2 }, { 30, 8.8, 2 }, { 11.8, 0.7, 1.5 }, { 30, 8, 1.5 }, 1, 0, 1, 0 },
      11, 67, 118, 142, 49 },
    { "MV890 slow", { { 11.8, 6.5, 2 }, { 30, 8.8, 2 }, { 11.8, 0.7, 1.5 }, { 30, 8, 1.5 }, 1.0 / 3, 3.5, 2.5, 0 },
      18, 81, 132, 142, 49 },
};

/* what one more place costs a long sweep */
static double share(const pin_plan_deck_t *d, double g, double bad)
{
    static double gaps[200];
    for (int i = 0; i < 200; i++)
        gaps[i] = g;
    return pin_plan_sweep(d, gaps, 201, bad).total - pin_plan_sweep(d, gaps, 200, bad).total;
}

static double back_per_s(const pin_plan_deck_t *d)
{
    pin_plan_how_t how;
    return (pin_plan_back(d, 2e6, &how).total - pin_plan_back(d, 1e6, &how).total) / 1e6;
}

/* a sweep's share as plan.py has it: places g apart start to start, nothing read past one before searching on */
static double share_doc(const pin_plan_deck_t *d, double g, double bad)
{
    pin_plan_how_t how;
    double read = bad / d->speed + d->change;
    double wear = d->wear * (PIN_PLAN_WEAR_HEADS * read + (d->change > 0 ? 2 * PIN_PLAN_WEAR_OTHER : 0));
    return back_per_s(d) * g + pin_plan_pass(d, g - bad, &how).total + read + wear;
}

/* the mean cost of a place when waiting w, newer distances weighing more */
static double mean_cost(const pin_plan_deck_t *d, const double *gaps, int n, double bad, double w)
{
    pin_plan_how_t how;
    double rate = back_per_s(d);
    double vain = pin_plan_visit(d, bad).total + rate * w + pin_plan_pass(d, w, &how).total;
    double sum = 0, weights = 0, weight = 1;
    for (int i = n - 1; i >= 0; i--, weight *= 0.85) {
        sum += weight * (gaps[i] <= w ? share(d, gaps[i], bad) : vain);
        weights += weight;
    }
    return sum / weights;
}

static void test_decks(void)
{
    for (int i = 0; i < 4; i++) {
        pin_plan_deck_t d = decks[i].d;
        double visit = pin_plan_visit(&d, 1).total;
        double even[2] = { 0, 0 }, sweep[2] = { 0, 0 };
        for (int w = 0; w < 2; w++) {
            d.wear = w;
            double v = pin_plan_visit(&d, 1).total;
            for (int g = 5; g < 2000 && !even[w]; g++)
                if (share_doc(&d, g, 1) > v)
                    even[w] = g;
            for (int g = 1; g < 2000 && !sweep[w]; g++)
                if (share(&d, g, 1) > v)
                    sweep[w] = g;
        }
        d.wear = 0;
        pin_plan_how_t how;
        int ff = 0, rew = 0;
        for (int g = 5; g < 3000 && !ff; g++) {
            pin_plan_pass(&d, g, &how);
            if (how == PIN_PLAN_WIND)
                ff = g;
        }
        for (int g = 1; g < 3000 && !rew; g++) {
            pin_plan_back(&d, g, &how);
            if (how == PIN_PLAN_WIND)
                rew = g;
        }
        printf("%-11s visit %.1f s (%.0f), sweep better up to %.0f s (%.0f), with wear %.0f s (%.0f), "
               "FF from %d s (%.0f), REW from %d s (%.0f)\n", decks[i].name, visit, decks[i].visit, even[0],
               decks[i].even, even[1], decks[i].even_wear, ff, decks[i].ff_from, rew, decks[i].rew_from);
        printf("            by pin_plan_sweep, the anchor read before going on: %.0f s, with wear %.0f s\n",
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
    pin_plan_deck_t d = decks[3].d;
    d.wear = 3;
    pin_plan_how_t how;
    for (int g = 0; g <= 2000; g++) {
        pin_plan_pass(&d, g * 0.25, &how);
        double pre = how == PIN_PLAN_SEARCH ? d.fwd.preroll : how == PIN_PLAN_WIND ? d.ff.preroll : 0;
        CHECK(g * 0.25 >= pre, "pass does not overshoot");
    }
    pin_plan_deck_t quick = d;
    quick.fwd.dead = quick.ff.dead = 0;
    quick.wear = 0;
    pin_plan_pass(&quick, 1, &how);
    CHECK(how == PIN_PLAN_PLAY, "a gap shorter than the preroll is played");

    double gaps[] = { 1, 20, 500, 7 }, bad = 2;
    double span = d.after + bad, time = bad / d.speed + d.change + d.after, total = 0;
    for (int i = 0; i < 4; i++) {
        span += gaps[i] + bad;
        double played = gaps[i] < d.after ? gaps[i] : d.after;
        pin_plan_cost_t p = pin_plan_pass(&d, gaps[i] - played, &how);
        time += bad / d.speed + d.change + played + p.time;
    }
    pin_plan_cost_t s = pin_plan_sweep(&d, gaps, 5, bad);
    time += pin_plan_back(&d, span, &how).time;
    CHECK(fabs(s.time - time) < 1e-6, "a sweep is the sum of its pieces");
    total = s.time + s.wear;
    CHECK(fabs(s.total - total) < 1e-6, "total = time + wear");
    CHECK(fabs(pin_plan_sweep(&d, NULL, 1, bad).total - pin_plan_visit(&d, bad).total) < 1e-9,
          "a sweep over one place is a visit");
}

static void test_hold(void)
{
    double g[16];
    pin_plan_deck_t d = decks[2].d;
    for (int i = 0; i < 16; i++)
        g[i] = 2;
    double w = pin_plan_hold(&d, g, 16, 1, 1, 600);
    CHECK(w > 2 && w < 10, "spots every 2 s: wait past the next one");
    CHECK(pin_plan_hold(&d, g, 2, 1, 1, 600) == 1, "fewer than 3 known: lo");
    for (int i = 0; i < 4; i++) {
        pin_plan_deck_t dk = decks[i].d;
        for (dk.wear = 0; dk.wear <= 3; dk.wear += 1) {
            double h = pin_plan_hold(&dk, g, 16, 1, 1, 600);
            CHECK(h > 2, "every deck waits for spots 2 s apart");
        }
    }
    for (int i = 0; i < 16; i++)
        g[i] = 159;
    CHECK(pin_plan_hold(&d, g, 16, 1, 2, 600) == 2, "spots 159 s apart on the MV890: lo");

    for (int i = 0; i < 16; i++)
        g[i] = 30;
    CHECK(pin_plan_hold(&d, g, 16, 1, 2, 600) > 30, "spots 30 s apart: wait");
    int k = 0;
    while (k < 16 && pin_plan_hold(&d, g, 16, 1, 2, 600) != 2) {
        for (int i = 0; i < 15; i++)
            g[i] = g[i + 1];
        g[15] = 300;
        k++;
    }
    printf("dense then sparse: back to lo after %d gaps\n", k);
    CHECK(k <= 10, "dense, then sparse: back to lo within a few gaps");

    pin_plan_deck_t none = { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, 0, 0, 0, 0 };
    pin_plan_how_t how;
    pin_plan_cost_t c = pin_plan_back(&none, 10, &how);
    CHECK(isfinite(c.total) && c.total >= 1e8 && how == PIN_PLAN_PLAY, "no way back: finite and large");
    CHECK(isfinite(pin_plan_visit(&none, 1).total), "visit without a way back is finite");
    CHECK(isfinite(pin_plan_sweep(&none, g, 16, 1).total), "sweep without a way back is finite");
    CHECK(pin_plan_hold(&none, g, 16, 1, 2, 600) == 2, "hold without a way back: lo");
    double silly[] = { NAN, -5, INFINITY, 1e300, 0, 3 };
    w = pin_plan_hold(&d, silly, 6, NAN, 2, INFINITY);
    CHECK(isfinite(w) && w >= 2, "silly input");
    CHECK(isfinite(pin_plan_sweep(&d, silly, 7, INFINITY).total), "silly sweep is finite");
}

static unsigned rnd_state = 1;
static double rnd(double lo, double hi)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return lo + (hi - lo) * ((rnd_state >> 8) & 0xffffff) / 16777216.0;
}

static pin_plan_way_t rnd_way(void)
{
    pin_plan_way_t w = { rnd(0, 1) < 0.2 ? 0 : rnd(1.5, 40), rnd(0, 12), rnd(0, 5) };
    return w;
}

static void test_random(void)
{
    int bad_range = 0, worse = 0;
    for (int it = 0; it < 1000; it++) {
        pin_plan_deck_t d = { rnd_way(), rnd_way(), rnd_way(), rnd_way(), rnd(0, 1) < 0.3 ? 0.33 : 1,
                              0, rnd(0.5, 3), rnd(0, 1) < 0.3 ? 0 : rnd(0, 3) };
        d.change = d.speed < 1 ? rnd(0, 5) : 0;
        double g[16], bad = rnd(0, 5), lo = rnd(0, 5), hi = lo + rnd(0, 600);
        int n = (int)rnd(0, 17);
        double scale = rnd(1, 400);
        for (int i = 0; i < 16; i++)
            g[i] = rnd(0, scale);
        double w = pin_plan_hold(&d, g, n, bad, lo, hi);
        bad_range += !(isfinite(w) && w >= lo && w <= hi);
        if (n >= 3 && (d.back.v > 0 || d.rew.v > 0)) {
            double m = mean_cost(&d, g, n, bad, w);
            double a = mean_cost(&d, g, n, bad, lo), b = mean_cost(&d, g, n, bad, hi);
            worse += m > (a < b ? a : b) + 1e-4;
        }
    }
    CHECK(!bad_range, "random decks: finite and within lo..hi");
    CHECK(!worse, "random decks: never worse than lo or hi");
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
