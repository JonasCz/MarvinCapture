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

#include "marvin_rewlearn.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TRACKS_PER_S 300.0  /* SP */
#define V_MOST 400.0
#define SPAN_S 1.0          /* a speed is measured over at least so long: answers are late by a little more or less each time */
#define APART_S 3.0         /* answers further apart than this do not belong together */
#define GAP_S 10.0          /* so long without a speed: how far it wound meanwhile is not known */
#define END_S 5.0           /* ... and before the end */
#define SPEEDS_MIN 4

void marvin_rewlearn_begin(marvin_rewlearn_t *r, double now)
{
    memset(r, 0, sizeof(*r));
    r->active = 1;
    r->cmd_t = now;
}

static void add(marvin_rewlearn_list_t *l, double t, double x, int bf)
{
    if (l->n >= MARVIN_REWLEARN_MAX)
        return;
    l->t[l->n] = t;
    l->x[l->n] = x;
    l->bf[l->n++] = bf != 0;
}

void marvin_rewlearn_tc(marvin_rewlearn_t *r, double now, double tc_s)
{
    if (r->active)
        add(&r->tc, now, tc_s, 0);
}

void marvin_rewlearn_track(marvin_rewlearn_t *r, double now, int32_t atn, int bf)
{
    if (r->active)
        add(&r->atn, now, atn / TRACKS_PER_S, bf);
}

typedef struct {
    double t0, t1, v;
} span_t;

/* Whether `with` has an answer near time t. A deck that refuses TIME CODE is in blank tape, where its track numbers can be made up. */
static int backed(const marvin_rewlearn_list_t *with, double t)
{
    if (with->n < 5)
        return 1;
    for (int i = 0; i < with->n; i++)
        if (fabs(with->t[i] - t) < 1.5)
            return 1;
    return 0;
}

/* The speeds between answers. *start: when the tape began to move, < 0 when that was not seen. */
static int spans(const marvin_rewlearn_list_t *l, const marvin_rewlearn_list_t *with, double cmd_t, span_t *out, double *start)
{
    int n = 0, a = 0;       /* a: the answer a speed is measured from */
    *start = -1;
    for (int j = 1; j < l->n; j++) {
        const double dt = l->t[j] - l->t[j - 1], d = l->x[j - 1] - l->x[j];
        if (d == 0 && l->t[j] - l->t[a] < APART_S && n)
            continue;       /* the same answer once more: the next one tells */
        if (dt > APART_S || l->bf[j] != l->bf[j - 1] || d < 0.2 || d > V_MOST * dt + 5 || l->t[j] - l->t[a] > APART_S || (with && !backed(with, l->t[j]))) {
            a = j;          /* a gap, another recording, or it does not wind */
            continue;
        }
        if (l->t[j] - l->t[a] < SPAN_S)
            continue;
        const double v = (l->x[a] - l->x[j]) / (l->t[j] - l->t[a]);
        if (v > 1 && v < V_MOST) {
            if (!n && (l->t[a] - cmd_t < 1.0 || (a > 0 && l->t[a] - l->t[a - 1] < 1.5)))
                *start = l->t[a];
            out[n++] = (span_t){ l->t[a], l->t[j], v };
        }
        a = j;
    }
    /* one far off those beside it is a step to another recording that happened to look like winding */
    int kept = 0;
    span_t before = { 0, 0, 0 };
    for (int i = 0; i < n; i++) {
        const span_t s = out[i];
        const double p = i ? before.v : 0, q = i + 1 < n ? out[i + 1].v : 0;
        before = s;
        if (s.v > 2 * fmax(p, q) || (p > 0 && q > 0 && s.v < 0.25 * fmin(p, q)))
            continue;
        out[kept++] = s;
    }
    return kept;
}

static int by_size(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

marvin_rewlearn_result_t marvin_rewlearn_end(marvin_rewlearn_t *r, double now, marvin_dm_learned_t *l)
{
    marvin_rewlearn_result_t res = { 0, 0, 0, 0, -1 };
    if (!r->active)
        return res;
    r->active = 0;
    span_t *s = malloc(MARVIN_REWLEARN_MAX * sizeof(*s));
    double *v = malloc(MARVIN_REWLEARN_MAX * sizeof(*v));
    marvin_dm_wound_t *w = malloc(MARVIN_REWLEARN_MAX * sizeof(*w));
    double start = -1;
    int n = 0;
    if (s && v && w) {
        n = spans(&r->atn, &r->tc, r->cmd_t, s, &start);
        res.by_track = n >= SPEEDS_MIN;
        if (!res.by_track)
            n = spans(&r->tc, NULL, r->cmd_t, s, &start);
    }
    if (n >= SPEEDS_MIN) {
        res.speeds = n;
        for (int i = 0; i < n; i++)
            v[i] = s[i].v;
        qsort(v, (size_t)n, sizeof(*v), by_size);
        const double high = v[(n - 1) * 9 / 10];
        double sum = 0;
        for (int i = 0; i < n; i++)
            if (s[i].v > 0.85 * high && s[i].v < 1.15 * high) {
                sum += s[i].v * (s[i].t1 - s[i].t0);
                res.full_s += s[i].t1 - s[i].t0;
            }
        res.full = sum / res.full_s;
        /* how far from the tape's start: from there back */
        int known = now - s[n - 1].t1 < END_S;
        double left = s[n - 1].v * (now - s[n - 1].t1) / 2;
        for (int i = n - 1; i >= 0; i--) {
            const double d = s[i].v * (s[i].t1 - s[i].t0);
            w[i].v = s[i].v;
            w[i].left = known ? left + d / 2 : -1;
            w[i].since = start >= 0 ? (s[i].t0 + s[i].t1) / 2 - start : -1;
            left += d;
            if (i) {
                const double gap = s[i].t0 - s[i - 1].t1;
                known = known && gap < GAP_S;
                left += gap * (s[i].v + s[i - 1].v) / 2;
            }
        }
        if (start >= 0)
            res.start = start - r->cmd_t;
        marvin_dm_rewound(l, res.full, res.full_s, res.start, res.by_track, w, n);
    }
    free(s);
    free(v);
    free(w);
    return res;
}
