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

/* The costs of pin_retryplan.h. A gap is the good tape between the end of one place's damage and the start of the next; the
 * `after` read past a place is its first part. */
#include "pin_retryplan.h"

#include <math.h>
#include <stddef.h>

#define BIG 1e9             /* no way back */
#define MOST 1e7            /* inputs are cut here, so nothing overflows */
#define AGE 0.85            /* weight of a distance, per step of age */
#define MARGIN 0.5          /* wait this much longer than a known distance */

static double num(double x) { return x > 0 ? (x < MOST ? x : MOST) : 0; }     /* NaN and negative: 0 */

static double speed_of(const pin_plan_deck_t *d) { return num(d->speed) > 0.01 ? num(d->speed) : 1; }

static int usable(const pin_plan_way_t *w) { return num(w->v) > 0.01; }

/* heads: seconds they touch tape; other: wear besides that */
static pin_plan_cost_t cost(const pin_plan_deck_t *d, double time, double heads, double other)
{
    pin_plan_cost_t c;
    c.time = time;
    c.wear = num(d->wear) * (PIN_PLAN_WEAR_HEADS * heads + other);
    c.total = c.time + c.wear;
    return c;
}

static pin_plan_cost_t add(pin_plan_cost_t a, pin_plan_cost_t b)
{
    a.time += b.time;
    a.wear += b.wear;
    a.total += b.total;
    return a;
}

pin_plan_cost_t pin_plan_back(const pin_plan_deck_t *d, double dist, pin_plan_how_t *how)
{
    pin_plan_cost_t best = { BIG, 0, BIG };
    pin_plan_how_t h = PIN_PLAN_PLAY;           /* stays: there is no way back */
    dist = num(dist);
    /* two turns: into the wind and forward again */
    if (usable(&d->back)) {
        double pre = num(d->back.preroll);
        double t = num(d->back.dead) + (dist + pre) / num(d->back.v) + pre;
        best = cost(d, t, t, 2 * PIN_PLAN_WEAR_TURN);
        h = PIN_PLAN_SEARCH;
    }
    if (usable(&d->rew)) {
        double pre = num(d->rew.preroll);
        double t = num(d->rew.dead) + (dist + pre) / num(d->rew.v) + pre;
        pin_plan_cost_t c = cost(d, t, pre, 2 * PIN_PLAN_WEAR_TURN + PIN_PLAN_WEAR_THREAD);
        if (h == PIN_PLAN_PLAY || c.total < best.total) {
            best = c;
            h = PIN_PLAN_WIND;
        }
    }
    if (how)
        *how = h;
    return best;
}

pin_plan_cost_t pin_plan_pass(const pin_plan_deck_t *d, double gap, pin_plan_how_t *how)
{
    gap = num(gap);
    pin_plan_cost_t best = cost(d, gap, gap, 0);
    pin_plan_how_t h = PIN_PLAN_PLAY;
    if (usable(&d->fwd) && gap > num(d->fwd.preroll)) {
        double pre = num(d->fwd.preroll);
        double t = num(d->fwd.dead) + (gap - pre) / num(d->fwd.v) + pre;
        pin_plan_cost_t c = cost(d, t, t, 2 * PIN_PLAN_WEAR_OTHER);
        if (c.total < best.total) {
            best = c;
            h = PIN_PLAN_SEARCH;
        }
    }
    if (usable(&d->ff) && gap > num(d->ff.preroll)) {
        double pre = num(d->ff.preroll);
        double t = num(d->ff.dead) + (gap - pre) / num(d->ff.v) + pre;
        pin_plan_cost_t c = cost(d, t, pre, PIN_PLAN_WEAR_THREAD);
        if (c.total < best.total) {
            best = c;
            h = PIN_PLAN_WIND;
        }
    }
    if (how)
        *how = h;
    return best;
}

/* the damage of one place, at the re-read speed */
static pin_plan_cost_t damage(const pin_plan_deck_t *d, double bad)
{
    double change = num(d->change);
    double t = num(bad) / speed_of(d) + change;
    return cost(d, t, t, change > 0 ? 2 * PIN_PLAN_WEAR_OTHER : 0);
}

static pin_plan_cost_t play(const pin_plan_deck_t *d, double s) { return cost(d, s, s, 0); }

/* from the end of a place's damage to the start of the next */
static pin_plan_cost_t onward(const pin_plan_deck_t *d, double gap)
{
    double after = num(d->after);
    gap = num(gap);
    if (gap <= after)
        return play(d, gap);
    return add(play(d, after), pin_plan_pass(d, gap - after, NULL));
}

pin_plan_cost_t pin_plan_visit(const pin_plan_deck_t *d, double bad)
{
    double after = num(d->after);
    pin_plan_cost_t c = pin_plan_back(d, after + num(bad), NULL);
    return add(add(c, damage(d, bad)), play(d, after));
}

pin_plan_cost_t pin_plan_sweep(const pin_plan_deck_t *d, const double *gaps, int n, double bad)
{
    pin_plan_cost_t c = { 0, 0, 0 };
    if (n < 1)
        return c;
    double after = num(d->after), span = after + num(bad);
    c = add(damage(d, bad), play(d, after));
    for (int i = 0; i < n - 1; i++) {
        double g = gaps ? num(gaps[i]) : 0;
        span += g + num(bad);
        c = add(c, add(damage(d, bad), onward(d, g)));
    }
    return add(c, pin_plan_back(d, span, NULL));
}

/* what one more second of tape in a long wind back costs; < 0: there is no way back */
static double back_rate(const pin_plan_deck_t *d)
{
    double r = -1;
    if (usable(&d->back))
        r = (1 + num(d->wear) * PIN_PLAN_WEAR_HEADS) / num(d->back.v);
    if (usable(&d->rew) && (r < 0 || 1 / num(d->rew.v) < r))
        r = 1 / num(d->rew.v);
    return r;
}

double pin_plan_hold(const pin_plan_deck_t *d, const double *gaps, int n, double bad, double lo, double hi)
{
    lo = num(lo);
    hi = num(hi);
    double rate = back_rate(d);
    int known = 0;
    for (int i = 0; gaps && i < n; i++)
        known += gaps[i] >= 0 && isfinite(gaps[i]);
    if (hi <= lo || rate < 0 || known < 3)
        return lo;

    double visit = pin_plan_visit(d, bad).total, read = damage(d, bad).total;
    double best_w = lo, best = -1;
    /* candidates: lo (i = -2), hi (-1), just past each known distance */
    for (int i = -2; i < n; i++) {
        double w = i == -2 ? lo : i == -1 ? hi : num(gaps[i]) + MARGIN;
        if (!(w >= lo && w <= hi))
            continue;
        double vain = visit + rate * w + pin_plan_pass(d, w, NULL).total;
        double sum = 0, weights = 0, weight = 1;
        for (int k = n - 1; k >= 0; k--) {
            if (!(gaps[k] >= 0 && isfinite(gaps[k])))
                continue;
            double g = num(gaps[k]);
            double c = g <= w ? rate * (g + num(bad)) + onward(d, g).total + read : vain;
            sum += weight * c;
            weights += weight;
            weight *= AGE;
        }
        double mean = sum / weights;
        if (best < 0 || mean < best - 1e-9 || (mean <= best + 1e-9 && w < best_w)) {
            best = mean;
            best_w = w;
        }
    }
    return best_w;
}
