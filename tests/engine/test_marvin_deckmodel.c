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

/* marvin_deckmodel against a simulated deck, driven only through the model. */
#include "marvin_deckmodel.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

#define DT 0.04

static uint64_t g_seed = 1;
static double rnd(double lo, double hi)
{
    g_seed = g_seed * 6364136223846793005ULL + 1442695040888963407ULL;
    return lo + (hi - lo) * (double)(g_seed >> 11) / 9007199254740992.0;
}

typedef enum { BY_PICTURES, BY_TC, BY_NOTHING, REPORTS } report_t;

/* one way of winding, as the deck does it */
typedef struct {
    double v, start, ramp, run_on, play;
} quirk_t;

typedef struct {
    quirk_t q[MARVIN_DM_WAYS];
    report_t report;
    double lag;             /* TIME CODE answers */
    int plays_on;           /* plays on until it moves, else stands */
    int ignores;            /* the wind command does nothing */
    double pos, now;
} deck_t;

/* what a landing was like */
typedef struct {
    double pos, miss;
    int limit_broken, bad_number, timeout;
} land_t;

static void deck_random(deck_t *d, report_t r)
{
    memset(d, 0, sizeof(*d));
    d->report = r;
    d->lag = rnd(1.0, 3.0);
    d->plays_on = rnd(0, 1) < 0.5;
    d->pos = 3000;
    d->now = 10;
    for (int w = 0; w < MARVIN_DM_WAYS; w++) {
        const int search = w < MARVIN_DM_REW;
        quirk_t *q = &d->q[w];
        q->v = search ? rnd(6, 13) : rnd(20, 36);
        q->start = search ? rnd(0, 6) : rnd(2.5, 6);
        q->ramp = search ? 0 : rnd(0, 4);
        q->run_on = search ? rnd(0, 9) : rnd(0, 9);
        q->play = rnd(0.3, 5);
    }
}

/* tape wound t seconds after the deck began to move */
static double wound_at(const quirk_t *q, double t)
{
    if (t <= 0)
        return 0;
    if (t >= q->ramp)
        return q->v * (t - q->ramp / 2);
    return q->v * t * t / (2 * q->ramp);
}

static double deck_at(const deck_t *d, const quirk_t *q, int dir, double from, double e, double jstart)
{
    const double start = q->start + jstart;
    if (d->ignores)
        return from + e;
    if (e < start)
        return from + (d->plays_on ? e : 0);
    return from + (d->plays_on ? start : 0) + dir * wound_at(q, e - start);
}

static int finite_all(const marvin_dm_t *m, int way, double now)
{
    double err = 0;
    marvin_dm_source_t s;
    int g;
    const double a = marvin_dm_where(m, now, &err, &s), b = marvin_dm_limit(m, now);
    return isfinite(a) && isfinite(err) && isfinite(b) && isfinite(marvin_dm_speed(m, way, &g)) && isfinite(marvin_dm_preroll(m, way)) &&
        isfinite(marvin_dm_dead(m, way)) && isfinite(marvin_dm_start_max(m, way));
}

/* one wind to before target; garble: now and then a position far off */
static land_t wind_to(marvin_dm_t *m, deck_t *d, int way, double target, int garble)
{
    land_t l = {0};
    const int dir = marvin_dm_dir(way);
    const quirk_t q = d->q[way];
    const double jstart = rnd(-0.2, 0.2), jrun = rnd(0.9, 1.1);
    const double aim = target - marvin_dm_preroll(m, way);
    const double from = d->pos, t0 = d->now;
    marvin_dm_wind(m, t0, way, from);
    double e = 0, next = 0.3, x = from;
    for (;;) {
        e += DT;
        const double now = t0 + e;
        x = deck_at(d, &q, dir, from, e, jstart);
        if (d->report != BY_NOTHING && e >= next) {
            const int pics = d->report == BY_PICTURES && way < MARVIN_DM_REW;
            const double lag = pics ? 0.1 : d->lag;
            next += pics ? 0.2 : 0.5;
            if (e > lag) {
                double seen = deck_at(d, &q, dir, from, e - lag, jstart) + rnd(-0.1, 0.1);
                if (garble && rnd(0, 1) < 0.03)
                    seen += rnd(-3000, 3000);
                marvin_dm_seen(m, now, now - lag, seen, pics ? MARVIN_DM_BY_PICTURE : MARVIN_DM_BY_TIMECODE);
            }
        }
        if (!finite_all(m, way, now))
            l.bad_number = 1;
        if (dir < 0 && x > marvin_dm_limit(m, now) + 0.01)
            l.limit_broken = 1;
        if (marvin_dm_play_due(m, now, aim))
            break;
        if (e > 600) {
            l.timeout = 1;
            break;
        }
    }
    marvin_dm_play(m, t0 + e);
    /* what it runs on for, then PLAY's delay until the first picture, from which on the tape plays */
    const int moving = !d->ignores && e >= q.start + jstart;
    /* (REW and FF run on as far as they go fast) */
    const double at_speed = way < MARVIN_DM_REW || !(q.ramp > 0) ? 1 : fmin(1, fmax(0, (e - q.start - jstart) / q.ramp));
    const double land = x + (moving ? dir * q.run_on * at_speed * jrun : 0);
    const double tl = t0 + e + q.play;
    l.miss = marvin_dm_landed(m, tl, land, 1);
    l.pos = land;
    if (!finite_all(m, way, tl))
        l.bad_number = 1;
    d->pos = land;
    d->now = tl;
    return l;
}

#define DECKS 3000
#define WINDS 10

typedef struct {
    int n, late, limit, bad, timeout;
    double waste[WINDS];
    int wn[WINDS];
} stats_t;

static void random_decks(void)
{
    static const char *const names[REPORTS] = { "pictures", "TIME CODE", "blind" };
    stats_t st[REPORTS][2];
    memset(st, 0, sizeof(st));
    g_seed = 1;
    for (int r = 0; r < REPORTS; r++)
        for (int wk = 0; wk < 2; wk++)
            for (int k = 0; k < DECKS; k++) {
                deck_t d;
                marvin_dm_t m;
                deck_random(&d, (report_t)r);
                marvin_dm_init(&m);
                if (r != BY_NOTHING)
                    marvin_dm_learn(&m.l.tc_lag, d.lag);
                stats_t *s = &st[r][wk];
                for (int i = 0; i < WINDS; i++) {
                    const int back = rnd(0, 1) < 0.5;
                    const int way = wk ? (back ? MARVIN_DM_REW : MARVIN_DM_FF) : (back ? MARVIN_DM_BACK : MARVIN_DM_FWD);
                    const double D = wk ? rnd(40, 600) : rnd(10, 200);
                    const double target = d.pos + (back ? -D : D);
                    const land_t l = wind_to(&m, &d, way, target, 0);
                    s->limit += l.limit_broken;
                    s->bad += l.bad_number;
                    s->timeout += l.timeout;
                    const double waste = target - l.pos;
                    if (waste >= 0) {
                        s->waste[i] += waste;
                        s->wn[i]++;
                    }
                    if (i >= 3) {
                        s->n++;
                        s->late += waste < 0;
                    }
                    d.now += 5;
                    d.pos += 5;
                }
            }
    for (int r = 0; r < REPORTS; r++)
        for (int wk = 0; wk < 2; wk++) {
            const stats_t *s = &st[r][wk];
            printf("%-9s %-6s late %5.2f %%, waste by wind:", names[r], wk ? "REW/FF" : "search", 100.0 * s->late / s->n);
            double first = 0, last = 0;
            for (int i = 0; i < WINDS; i++) {
                const double w = s->wn[i] ? s->waste[i] / s->wn[i] : 0;
                printf(" %.1f", w);
                if (i < 2)
                    first += w / 2;
                if (i >= 7)
                    last += w / 3;
            }
            printf("  timeouts %d, limit broken %d\n", s->timeout, s->limit);
            CHECK(100.0 * s->late / s->n <= (r == BY_NOTHING ? 20.0 : 5.0), "late landings after the first 3 winds");
            CHECK(last < first || last < 8, "the waste falls");
            CHECK(last < (r == BY_NOTHING ? (wk ? 90.0 : 30.0) : (wk ? 40.0 : 15.0)), "the waste stays reasonable");
            CHECK(!s->limit, "the limit holds");
            CHECK(!s->bad, "no NaN or inf");
            CHECK(!s->timeout, "every wind ends");
        }
}

static void liars(void)
{
    for (int kind = 0; kind < 2; kind++) {
        marvin_dm_t m;
        deck_t d;
        g_seed = 7;
        deck_random(&d, BY_NOTHING);
        d.q[MARVIN_DM_BACK].v = 10;
        marvin_dm_init(&m);
        int used_after = 0;
        for (int i = 0; i < 6; i++) {
            const double from = d.pos, t0 = d.now, target = from - 100;
            const quirk_t q = d.q[MARVIN_DM_BACK];
            marvin_dm_wind(&m, t0, MARVIN_DM_BACK, from);
            const int distrusted = m.distrust[MARVIN_DM_BY_TIMECODE] >= 2;
            double e = 0, next = 1, x = from;
            while (e < 100) {
                e += DT;
                x = deck_at(&d, &q, -1, from, e, 0);
                if (e >= next) {
                    next += 0.5;
                    /* frozen: one old answer; a counter of its own: offset from the tape */
                    const double seen = kind == 0 ? from - 20 : x - 90;
                    const int used = marvin_dm_seen(&m, t0 + e, t0 + e - 0.5, seen, MARVIN_DM_BY_TIMECODE);
                    if (distrusted && used)
                        used_after = 1;
                }
                if (marvin_dm_play_due(&m, t0 + e, target - 3))
                    break;
            }
            CHECK(e < 100, "a wind with a lying source ends");
            marvin_dm_play(&m, t0 + e);
            const double land = x - q.run_on;
            marvin_dm_landed(&m, t0 + e + q.play, land, 1);
            d.pos = land;
            d.now = t0 + e + q.play + 5;
            if (i >= 4)
                CHECK(fabs(land - target) < 40, "distrusted: the wind lands by time");
        }
        CHECK(m.distrust[MARVIN_DM_BY_TIMECODE] >= 2, kind ? "an offset counter is distrusted" : "a frozen TIME CODE is distrusted");
        CHECK(!used_after, "a distrusted source is not used");
        CHECK(marvin_dm_seen(&m, d.now, d.now, 0, MARVIN_DM_BY_TIMECODE) == 0, "not used outside a wind");
    }
}

static void never_moved(void)
{
    for (int way = MARVIN_DM_BACK; way <= MARVIN_DM_FWD; way += MARVIN_DM_FWD) {
        marvin_dm_t m;
        marvin_dm_init(&m);
        marvin_dm_wind(&m, 100, way, 500);
        marvin_dm_play(&m, 110);
        marvin_dm_landed(&m, 111, 511, 1);
        int guess = 0;
        marvin_dm_speed(&m, way, &guess);
        CHECK(guess, "a wind that never moved teaches no speed");
        CHECK(m.l.way[way].ok == 0, "nor that the way works");
        CHECK(marvin_dm_preroll(&m, way) <= 6.0, "nor a preroll");
    }
    /* many of them in a random deck do not spoil the next */
    marvin_dm_t m;
    deck_t d;
    g_seed = 11;
    deck_random(&d, BY_NOTHING);
    marvin_dm_init(&m);
    d.ignores = 1;
    for (int i = 0; i < 3; i++)
        wind_to(&m, &d, MARVIN_DM_FWD, d.pos + 100, 0);
    int guess = 0;
    marvin_dm_speed(&m, MARVIN_DM_FWD, &guess);
    CHECK(guess, "ignored winds: still no speed");
}

static void carry(void)
{
    marvin_dm_learned_t l;
    memset(&l, 0, sizeof(l));
    l.way[MARVIN_DM_REW].ok = -1;
    l.way[MARVIN_DM_BACK].ok = 1;
    marvin_dm_learn(&l.way[MARVIN_DM_BACK].v, 10);
    marvin_dm_carry_over(&l);
    CHECK(l.way[MARVIN_DM_REW].ok == 0 && l.way[MARVIN_DM_REW].failed_before, "what failed is tried again");
    CHECK(l.way[MARVIN_DM_BACK].ok == 1 && !l.way[MARVIN_DM_BACK].failed_before && l.way[MARVIN_DM_BACK].v.n == 1, "what works is kept");
    CHECK(marvin_dm_dir(MARVIN_DM_BACK + 3) == -1 && marvin_dm_dir(MARVIN_DM_FWD) == 1 && marvin_dm_dir(MARVIN_DM_REW) == -1 && marvin_dm_dir(MARVIN_DM_FF) == 1, "dir");
    marvin_dm_est_t e = {0};
    marvin_dm_learn(&e, NAN);
    marvin_dm_learn(&e, INFINITY);
    CHECK(e.n == 0, "no NaN is learned");
}

static void prerolls(void)
{
    marvin_dm_t m;
    marvin_dm_init(&m);
    CHECK(marvin_dm_preroll(&m, MARVIN_DM_BACK) == 3.0 && marvin_dm_preroll(&m, MARVIN_DM_REW) == 6.0, "unmeasured prerolls");
    CHECK(marvin_dm_start_max(&m, MARVIN_DM_BACK) == 7.0, "unmeasured start");
    for (int i = 0; i < 5; i++) {
        marvin_dm_wind(&m, 0, MARVIN_DM_BACK, 1000);
        for (int k = 1; k < 20; k++)
            marvin_dm_seen(&m, k * 0.2, k * 0.2, 1000 - k * 2.0, MARVIN_DM_BY_PICTURE);
        marvin_dm_play(&m, 4);
        marvin_dm_landed(&m, 5, i % 2 ? 500 : 960, 1);
        const double p = marvin_dm_preroll(&m, MARVIN_DM_BACK);
        CHECK(p >= 1.0 && p <= 30.0, "preroll within limits");
    }
}

static void stray(void)
{
    int late = 0, broken = 0, n = 0;
    double waste = 0;
    g_seed = 21;
    for (int k = 0; k < 600; k++) {
        deck_t d;
        marvin_dm_t m;
        deck_random(&d, k % 2 ? BY_TC : BY_PICTURES);
        marvin_dm_init(&m);
        if (d.report != BY_NOTHING)
            marvin_dm_learn(&m.l.tc_lag, d.lag);
        for (int i = 0; i < WINDS; i++) {
            const int back = rnd(0, 1) < 0.5;
            const double target = d.pos + (back ? -1 : 1) * rnd(20, 200);
            const land_t l = wind_to(&m, &d, back ? MARVIN_DM_BACK : MARVIN_DM_FWD, target, 1);
            CHECK(!l.bad_number && !l.timeout, "garbled positions: numbers fine, winds end");
            broken += l.limit_broken;
            if (i >= 3) {
                n++;
                late += l.pos > target;
                waste += l.pos > target ? 0 : target - l.pos;
            }
            d.pos += 5;
            d.now += 5;
        }
    }
    printf("garbled 3 %%: late %.2f %%, mean waste %.1f, limit broken %d of %d\n", 100.0 * late / n, waste / n, broken, n);
    CHECK(100.0 * late / n < 8, "garbled positions do no harm: late");
    CHECK(waste / n < 25, "garbled positions do no harm: waste");
    CHECK(broken * 100 < n, "garbled positions: the limit");
}

/* blind winds of one length, then of several: the fit */
static void blind_fit_check(void)
{
    for (int several = 0; several < 2; several++) {
        marvin_dm_t m;
        marvin_dm_init(&m);
        for (int i = 0; i < 6; i++) {
            const double T = several ? 4 + 3 * i : 10;
            marvin_dm_wind(&m, 0, MARVIN_DM_BACK, 1000);
            marvin_dm_play(&m, T);
            marvin_dm_landed(&m, T + 1, 1000 - 8 * (T - 2), 1);
        }
        const double v = marvin_dm_speed(&m, MARVIN_DM_BACK, NULL);
        if (several)
            CHECK(fabs(v - 8) < 0.1, "several lengths: the speed is fitted");
        else
            CHECK(v > 6 && v < 9.5, "one length: a start assumed");
        marvin_dm_wind(&m, 0, MARVIN_DM_BACK, 1000);
        double t = 0;
        while (t < 100 && !marvin_dm_play_due(&m, t, 1000 - 8 * 8))
            t += DT;
        CHECK(fabs(t - 10) < (several ? 0.3 : 0.1), "the blind wind ends when it should");
    }
}

/* a deck that plays on after the command, a different time each: the time of a blind wind counts from when its pictures stop */
static void began(void)
{
    static const double wait[] = { 2, 5, 3, 6, 2.5 };
    marvin_dm_t m;
    marvin_dm_init(&m);
    for (int i = 0; i < 5; i++) {
        const double from = 1000, D = 40 + 15 * i, v = 12;
        double t = 0;
        marvin_dm_wind(&m, 0, MARVIN_DM_REW, from);
        for (t = wait[i] + 0.5; t < 60; t += 0.05) {
            marvin_dm_began(&m, wait[i]);
            if (marvin_dm_play_due(&m, t, from + wait[i] - D))
                break;
        }
        marvin_dm_play(&m, t);
        const double pos = from + wait[i] - v * (t - wait[i]);
        marvin_dm_landed(&m, t + 1, pos, 1);
        if (i >= 2)
            CHECK(fabs(pos - (from + wait[i] - D)) < 6, "began: lands where it should, however long it took to begin");
    }
}

/* after a landing the deck plays on from there; search pictures that stop coming leave TIME CODE */
static void places(void)
{
    marvin_dm_t m;
    double err;
    marvin_dm_source_t src;
    marvin_dm_init(&m);
    marvin_dm_wind(&m, 0, MARVIN_DM_BACK, 1000);
    CHECK(marvin_dm_seen(&m, 2, 2, 990, MARVIN_DM_BY_PICTURE) == 1 && marvin_dm_moving(&m), "moving");
    CHECK(!marvin_dm_play_due(&m, 2.1, 995), "one place alone does not say how far it got");
    CHECK(marvin_dm_seen(&m, 3, 3, 980, MARVIN_DM_BY_PICTURE) == 1, "on");
    CHECK(marvin_dm_seen(&m, 3.2, 3.2, 995, MARVIN_DM_BY_PICTURE) == 0, "a stray back");
    CHECK(marvin_dm_seen(&m, 3.4, 3.4, 100, MARVIN_DM_BY_PICTURE) == 0, "a stray far ahead");
    CHECK(marvin_dm_seen(&m, 6, 6, 950, MARVIN_DM_BY_TIMECODE) == 1, "TIME CODE when the pictures stop");
    marvin_dm_where(&m, 6, &err, &src);
    CHECK(src == MARVIN_DM_BY_TIMECODE, "and it tells the place");
    marvin_dm_play(&m, 6);
    marvin_dm_landed(&m, 7, 940, 1);
    CHECK(fabs(marvin_dm_where(&m, 17, &err, &src) - 950) < 0.01, "plays on from where it landed");
    CHECK(marvin_dm_limit(&m, 17) > 1e17, "no limit without a wind");
}

/* the measured decks of the document: search forward and back, FF, REW: speed, dead time */
static void measured_decks(void)
{
    static const struct { const char *name; double v[4], dead[4]; int tc; } decks[] = {
        { "HDR-HC1E", { 6.8, 6.7, 35, 33 }, { 1.7, 2.5, 8.6, 10 }, 1 },
        { "HV10", { 8.0, 7.5, 29, 29 }, { 2.6, 6.5, 9, 9.7 }, 1 },
        { "MV890", { 11.8, 11.8, 30, 30 }, { 0.7, 6.5, 8, 8.8 }, 1 },
    };
    static const int ways[4] = { MARVIN_DM_FWD, MARVIN_DM_BACK, MARVIN_DM_FF, MARVIN_DM_REW };
    g_seed = 31;
    for (int k = 0; k < 3; k++)
        for (int r = BY_PICTURES; r <= BY_NOTHING; r++) {
            deck_t d;
            memset(&d, 0, sizeof(d));
            d.report = (report_t)r;
            d.lag = 1.5;
            d.pos = 4000;
            d.now = 10;
            for (int i = 0; i < 4; i++) {
                quirk_t *q = &d.q[ways[i]];
                q->v = decks[k].v[i];
                q->play = i < 2 ? 0.5 : 2.0;
                q->start = fmax(0, decks[k].dead[i] - q->play);
                q->ramp = i < 2 ? 0 : 2;
                q->run_on = i < 2 ? 1.0 : 5.0;
            }
            marvin_dm_t m;
            marvin_dm_init(&m);
            if (r != BY_NOTHING)
                marvin_dm_learn(&m.l.tc_lag, d.lag);
            int late = 0, n = 0;
            double waste = 0;
            for (int j = 0; j < 40; j++) {
                const int i = j % 4;
                const double D = i < 2 ? rnd(15, 120) : rnd(100, 500);
                const double target = d.pos + marvin_dm_dir(ways[i]) * D;
                const land_t l = wind_to(&m, &d, ways[i], target, 0);
                CHECK(!l.bad_number && !l.limit_broken && !l.timeout, "measured deck: sound");
                if (j >= 12) {
                    n++;
                    late += l.pos > target + 0.25;
                    waste += l.pos > target ? 0 : target - l.pos;
                }
                d.pos += 5;
                d.now += 5;
            }
            printf("%-8s %d: late %d of %d, mean waste %.1f\n", decks[k].name, r, late, n, waste / n);
            CHECK(late <= (r == BY_NOTHING ? 6 : 2), "measured deck: not late");
        }
}

/* ---- REW and FF as three real decks do it (docs/tested-players.md), tape seconds in SP */

typedef struct {
    const char *name;
    double full, start, ramp;           /* x, s until it moves, s until full speed */
    double near_s[6], near_f[6];        /* the share of it with so much tape left to the end it winds to */
    double tau, k;                      /* runs on for v * tau + v^2 * k */
} real_t;

static const real_t REAL[] = {
    { "DSR-1500", 128, 0.9, 3, { 0, 80, 110, 150, 1e9 }, { 0.055, 0.055, 0.25, 1, 1 }, 0.18, 0.0023 },
    { "HDR-HC1E", 41.4, 5, 6, { 0, 90, 370, 850, 1250, 1e9 }, { 0.6, 0.64, 0.73, 0.88, 1, 1 }, 0.14, 0 },
    { "MV890", 29.8, 2, 6, { 0, 5, 20, 1e9 }, { 0.1, 0.5, 1, 1 }, 0.36, 0 },
};

static double real_v(const real_t *d, double moved, double left)
{
    int i = 0;
    while (left > d->near_s[i + 1])
        i++;
    const double f = d->near_f[i] + (d->near_f[i + 1] - d->near_f[i]) * (left - d->near_s[i]) / (d->near_s[i + 1] - d->near_s[i]);
    return d->full * fmin(1, 0.1 + 0.9 * moved / d->ramp) * f;
}

/* A REW from `from` to before target, the tape's start at 0; places by TIME CODE every 0.2 s, or none. Returns how far before the target it lands. */
static double real_rew(marvin_dm_t *m, const real_t *d, double from, double target, int places, double tape_x)
{
    static double now = 100;
    const double aim = target - marvin_dm_preroll(m, MARVIN_DM_REW), t0 = now += 100;
    double x = from * tape_x, v = 0, next = 0.2;
    marvin_dm_wind(m, now, MARVIN_DM_REW, from);
    while (now - t0 < 300 && x > 0) {
        now += 0.02;
        if (now - t0 > d->start) {
            v = real_v(d, now - t0 - d->start, x);
            x -= v * 0.02;
        }
        if (places && now - t0 > next) {
            next += 0.2;
            marvin_dm_seen(m, now, now - 0.05, (x + v * 0.05) / tape_x, MARVIN_DM_BY_TIMECODE);
        }
        if (marvin_dm_play_due(m, now, aim))
            break;
    }
    const int start = x <= 0;
    marvin_dm_play(m, now);
    x = fmax(0, x - v * d->tau - v * v * d->k);
    now += 2;
    marvin_dm_landed(m, now, x / tape_x, !start);
    if (start)
        marvin_dm_tape_end(m, 0, 0);
    return target - x / tape_x;
}

static void real_decks(void)
{
    static const double FROM[] = { 1500, 900, 1500, 400, 2000, 300, 1400, 700 }, TO[] = { 900, 600, 1000, 60, 300, 30, 20, 200 };
    for (int i = 0; i < 3; i++) {
        marvin_dm_t m;
        double worst = 0, sum = 0, late = 0;
        marvin_dm_init(&m);
        for (int k = 0; k < 24; k++) {
            const double b = real_rew(&m, &REAL[i], FROM[k % 8], TO[k % 8], 1, 1);
            if (k >= 8) {
                worst = fmax(worst, b);
                sum += b;
                late = fmax(late, -b);
            }
            CHECK(!m.discarded, "the same deck is not taken for another");
        }
        printf("%-9s by TIME CODE: %.1f s before the target on average, %.1f at most, late by up to %.1f\n", REAL[i].name, sum / 16, worst, late);
        CHECK(late < 2 && worst < 45, "lands well from any speed");
        /* saved, on a tape recorded in LP, near its start */
        const marvin_dm_learned_t saved = m.l;
        marvin_dm_init(&m);
        m.l = saved;
        m.unproven = MARVIN_DM_UNPROVEN;
        marvin_dm_tape(&m, 1 / 1.5);
        for (int k = 0; k < 8; k++) {
            const double b = real_rew(&m, &REAL[i], FROM[k], TO[k], 1, 1 / 1.5);
            CHECK(!m.discarded && b > -4 && b < 60, "the same deck, an LP tape");
        }
        /* the deck says nothing any more: by the profile, with the tape's start known */
        marvin_dm_init(&m);
        m.l = saved;
        marvin_dm_tape_end(&m, 0, 0);
        real_rew(&m, &REAL[i], 1400, 0, 1, 1);      /* (all the way to the start, seen: the profile) */
        double off = 0;
        for (int k = 0; k < 5; k++) {
            marvin_dm_wind(&m, 0, MARVIN_DM_REW, 1300);
            double x = 1300, t = 0;
            for (; t < 3 + 6 * k; t += 0.02)
                if (t > REAL[i].start)
                    x -= real_v(&REAL[i], t - REAL[i].start, x) * 0.02;
            if (x < 5)
                break;
            const double e = fabs(marvin_dm_where(&m, t, NULL, NULL) - x);
            off = fmax(off, e / fmax(120, 1300 - x));      /* (120 s: a second at full speed) */
        }
        printf("%-9s blind: off by %.0f %% of the wind at most\n", REAL[i].name, 100 * off);
        CHECK(off < 0.25, "the profile tells where a blind wind is");
    }
}

/* A deck that needs `need` s of tape before it reads well: re-reads until the lead-in stays. */
static void lead_in(void)
{
    static const double NEED[] = { 0.2, 0.7, 1.1, 2.0 };
    for (int i = 0; i < 4; i++) {
        marvin_dm_learned_t l;
        memset(&l, 0, sizeof(l));
        CHECK(marvin_dm_lead(&l) == MARVIN_DM_LEAD_S, "not known: a cautious one");
        int failed = 0, late = 0;
        for (int k = 0; k < 200; k++) {
            double had = marvin_dm_lead(&l) + rnd(0, 0.2), bad = 0;
            while (had < NEED[i]) {     /* once more, with more before it (marvin_retry) */
                bad = had;
                had = fmax(MARVIN_DM_LEAD_S, 2 * had) + rnd(0, 0.2);
                failed++;
                late += k >= 100;
            }
            marvin_dm_lead_mended(&l, had, bad);
            CHECK(l.lead == 0 || (l.lead >= MARVIN_DM_LEAD_MIN_S && l.lead <= 2 * MARVIN_DM_LEAD_S), "within its limits");
        }
        printf("needs %.1f s: lead-in %.2f s, %d of 200 re-reads too close (%d of the last 100)\n", NEED[i], l.lead, failed, late);
        CHECK(l.lead < fmax(MARVIN_DM_LEAD_MIN_S, NEED[i]) * 1.6 && late <= 8, "as short as this deck reads with, seldom shorter");
    }
    marvin_dm_learned_t l;
    memset(&l, 0, sizeof(l));
    for (int k = 0; k < 20; k++)
        marvin_dm_lead_mended(&l, 9, 0);
    CHECK(marvin_dm_lead(&l) == MARVIN_DM_LEAD_S, "landings far before the place say nothing about less");
}

int main(void)
{
    lead_in();
    real_decks();
    carry();
    prerolls();
    never_moved();
    liars();
    blind_fit_check();
    began();
    places();
    measured_decks();
    stray();
    random_decks();
    if (g_failures) {
        printf("%d failures\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
