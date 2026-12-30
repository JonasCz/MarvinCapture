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

/* The costs of marvin_retryplan.h. A gap is the good tape between the end of one place's damage and the start of the next; the
 * `after` read past a place is its first part. */
#include "marvin_retryplan.h"

#include <math.h>
#include <stddef.h>

#define BIG 1e9             /* no way back */
#define MOST 1e7            /* inputs are cut here, so nothing overflows */
#define AGE 0.85            /* weight of a distance, per step of age */
#define BLUR 0.8            /* how far the next distance is from a known one, on a log scale: times or divided by 2.2 */
#define UNKNOWN 1.0         /* weight of what is not known of the tape, in distances */

static double num(double x) { return x > 0 ? (x < MOST ? x : MOST) : 0; }     /* NaN and negative: 0 */

static double speed_of(const marvin_plan_deck_t *d) { return num(d->speed) > 0.01 ? num(d->speed) : 1; }

static int usable(const marvin_plan_way_t *w) { return num(w->v) > 0.01; }

/* heads: seconds they touch tape; other: wear besides that */
static marvin_plan_cost_t cost(const marvin_plan_deck_t *d, double time, double heads, double other)
{
    marvin_plan_cost_t c;
    c.time = time;
    c.wear = num(d->wear) * (MARVIN_PLAN_WEAR_HEADS * heads + other);
    c.total = c.time + c.wear;
    return c;
}

static marvin_plan_cost_t add(marvin_plan_cost_t a, marvin_plan_cost_t b)
{
    a.time += b.time;
    a.wear += b.wear;
    a.total += b.total;
    return a;
}

marvin_plan_cost_t marvin_plan_back(const marvin_plan_deck_t *d, double dist, marvin_plan_how_t *how)
{
    marvin_plan_cost_t best = { BIG, 0, BIG };
    marvin_plan_how_t h = MARVIN_PLAN_PLAY;     /* stays: there is no way back */
    dist = num(dist);
    /* two turns: into the wind and forward again */
    if (usable(&d->back)) {
        double pre = num(d->back.preroll);
        double t = num(d->back.dead) + (dist + pre) / num(d->back.v) + pre;
        best = cost(d, t, t, 2 * MARVIN_PLAN_WEAR_TURN);
        h = MARVIN_PLAN_SEARCH;
    }
    if (usable(&d->rew)) {
        double pre = num(d->rew.preroll);
        double t = num(d->rew.dead) + (dist + pre) / num(d->rew.v) + pre;
        marvin_plan_cost_t c = cost(d, t, pre, 2 * MARVIN_PLAN_WEAR_TURN + MARVIN_PLAN_WEAR_THREAD);
        if (h == MARVIN_PLAN_PLAY || c.total < best.total) {
            best = c;
            h = MARVIN_PLAN_WIND;
        }
    }
    if (how)
        *how = h;
    return best;
}

marvin_plan_cost_t marvin_plan_pass(const marvin_plan_deck_t *d, double gap, marvin_plan_how_t *how)
{
    gap = num(gap);
    marvin_plan_cost_t best = cost(d, gap, gap, 0);
    marvin_plan_how_t h = MARVIN_PLAN_PLAY;
    if (usable(&d->fwd) && gap > num(d->fwd.preroll)) {
        double pre = num(d->fwd.preroll);
        double t = num(d->fwd.dead) + (gap - pre) / num(d->fwd.v) + pre;
        marvin_plan_cost_t c = cost(d, t, t, 2 * MARVIN_PLAN_WEAR_OTHER);
        if (c.total < best.total) {
            best = c;
            h = MARVIN_PLAN_SEARCH;
        }
    }
    if (usable(&d->ff) && gap > num(d->ff.preroll)) {
        double pre = num(d->ff.preroll);
        double t = num(d->ff.dead) + (gap - pre) / num(d->ff.v) + pre;
        marvin_plan_cost_t c = cost(d, t, pre, MARVIN_PLAN_WEAR_THREAD);
        if (c.total < best.total) {
            best = c;
            h = MARVIN_PLAN_WIND;
        }
    }
    if (how)
        *how = h;
    return best;
}

/* the damage of one place, at the re-read speed */
static marvin_plan_cost_t damage(const marvin_plan_deck_t *d, double bad)
{
    double change = num(d->change);
    double t = num(bad) / speed_of(d) + change;
    return cost(d, t, t, change > 0 ? 2 * MARVIN_PLAN_WEAR_OTHER : 0);
}

static marvin_plan_cost_t play(const marvin_plan_deck_t *d, double s) { return cost(d, s, s, 0); }

/* from the end of a place's damage to the start of the next */
static marvin_plan_cost_t onward(const marvin_plan_deck_t *d, double gap)
{
    double after = num(d->after);
    gap = num(gap);
    if (gap <= after)
        return play(d, gap);
    return add(play(d, after), marvin_plan_pass(d, gap - after, NULL));
}

marvin_plan_cost_t marvin_plan_visit(const marvin_plan_deck_t *d, double bad)
{
    double after = num(d->after);
    marvin_plan_cost_t c = marvin_plan_back(d, after + num(bad), NULL);
    return add(add(c, damage(d, bad)), play(d, after));
}

marvin_plan_cost_t marvin_plan_sweep(const marvin_plan_deck_t *d, const double *gaps, int n, double bad)
{
    marvin_plan_cost_t c = { 0, 0, 0 };
    if (n < 1)
        return c;
    double after = num(d->after), span = after + num(bad);
    c = add(damage(d, bad), play(d, after));
    for (int i = 0; i < n - 1; i++) {
        double g = gaps ? num(gaps[i]) : 0;
        span += g + num(bad);
        c = add(c, add(damage(d, bad), onward(d, g)));
    }
    return add(c, marvin_plan_back(d, span, NULL));
}

/* The distance from one bad place to the next, as shares of FAR scales from FAR_MIN_S to FAR_MAX_S, evenly spaced on a log scale. */
#define FAR 60
#define FAR_MIN_S 0.5
#define FAR_MAX_S 3600.0

static double far_log(double i) { return log(FAR_MIN_S) + i * log(FAR_MAX_S / FAR_MIN_S) / (FAR - 1); }

/* p[]: how likely the next place is at each scale. Each known distance is spread over those around it, for the next one is never quite the same; newer
 * ones weigh more. The weight of one distance goes evenly to all scales: what is assumed of a tape not known yet, and what keeps a wait from ever
 * being certain. */
static void next_place(const double *gaps, int n, double p[FAR])
{
    double all = UNKNOWN, weight = 1;
    for (int i = 0; i < FAR; i++)
        p[i] = UNKNOWN / FAR;
    for (int k = gaps ? n - 1 : -1; k >= 0; k--) {
        if (!(gaps[k] >= 0 && isfinite(gaps[k])))
            continue;
        const double at = log(fmin(FAR_MAX_S, fmax(FAR_MIN_S, gaps[k])));
        double q[FAR], sum = 0;
        for (int i = 0; i < FAR; i++) {
            const double z = (far_log(i) - at) / BLUR;
            sum += q[i] = exp(-0.5 * z * z);
        }
        for (int i = 0; i < FAR; i++)
            p[i] += weight * q[i] / sum;
        all += weight;
        weight *= AGE;
    }
    for (int i = 0; i < FAR; i++)
        p[i] /= all;
}

double marvin_plan_hold_why(const marvin_plan_deck_t *d, const double *gaps, int n, double bad, double lo, double hi, marvin_plan_wait_t *why)
{
    why->cost = why->at_once = 0;
    lo = num(lo);
    hi = num(hi);
    if (hi <= lo || (!usable(&d->back) && !usable(&d->rew)))
        return lo;
    double p[FAR];
    next_place(gaps, n, p);
    const double read = damage(d, bad).total, held = num(d->after) + num(bad), back = marvin_plan_back(d, held, NULL).total;
    /* the next place comes while it waits: read in the same sweep, which goes back that much further. Else the way back is made for the places held
     * alone, over the tape waited for as well, and the next one has its own. */
    double best_w = lo, best = -1, joined = 0, comes = 0;
    int k = 0;
    for (int i = -1; i < FAR; i++) {        /* the waits: lo, and to halfway between two scales, so that a place at the first comes in time */
        const double w = i < 0 ? lo : fmin(hi, exp(far_log(i + 0.5)));
        if (w < lo || (i >= 0 && exp(far_log(i)) > hi))
            continue;
        for (double g; k < FAR && (g = exp(far_log(k))) <= w; k++) {
            joined += p[k] * (marvin_plan_back(d, held + g + num(bad), NULL).total - back + onward(d, g).total + read);
            comes += p[k];
        }
        const double c = joined + (1 - comes) * (marvin_plan_back(d, w + num(bad), NULL).total + onward(d, w).total + read);
        if (i < 0)
            why->at_once = c;
        if (best < 0 || c < best - 1e-9) {
            best = c;
            best_w = w;
        }
    }
    why->cost = best;
    return best_w;
}

double marvin_plan_hold(const marvin_plan_deck_t *d, const double *gaps, int n, double bad, double lo, double hi)
{
    marvin_plan_wait_t why;
    return marvin_plan_hold_why(d, gaps, n, bad, lo, hi, &why);
}
