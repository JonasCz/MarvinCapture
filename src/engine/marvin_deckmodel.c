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

/* What is known about a deck, and where its tape is: see marvin_deckmodel.h. */

#include "marvin_deckmodel.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define START_MAX_S 7.0     /* a deck may take this long until the tape moves (Canon ZR85: 3 s), until it was measured */
#define START_GUESS_S 0.5
#define MOVE_MIN_S 0.4      /* PLAY goes out only when the tape was seen moving for this long: how far the deck runs on is steady from then on
                               (Canon MV890: 5 to 7 s of tape, but 1 s from a search just begun) */
#define FRESH_S 1.0         /* a place older than this is no place to go by */
#define PREROLL_MAX_S 30.0
#define MOVED_S 0.5         /* tape seconds in the wind's direction that show it moves: a frame or two out of order do not */
#define V_MIN 1.5
#define V_MAX 400.0

const char *marvin_dm_source_name(marvin_dm_source_t s)
{
    return s == MARVIN_DM_BY_PICTURE ? "a search picture" : s == MARVIN_DM_BY_TIMECODE ? "TIME CODE"
         : s == MARVIN_DM_BY_TRACK ? "the track number" : "the wind time";
}

void marvin_dm_learn(marvin_dm_est_t *e, double x)
{
    if (!isfinite(x))
        return;
    if (e->n == 0) {
        e->mean = x;
        e->spread = 0;
    } else {
        const double miss = fabs(x - e->mean);
        e->spread = miss > e->spread ? miss : 0.7 * e->spread + 0.3 * miss;
        e->mean += 0.4 * (x - e->mean);
    }
    e->n++;
}

void marvin_dm_init(marvin_dm_t *m)
{
    memset(m, 0, sizeof(*m));
    m->way = m->trail_way = -1;
    m->tape_x = 1;
}

void marvin_dm_tape(marvin_dm_t *m, double tape_x)
{
    if (tape_x > 0.4 && tape_x < 2.5) {
        m->tape_x = tape_x;
        m->tape_known = 1;
    }
}

void marvin_dm_carry_over(marvin_dm_learned_t *l)
{
    for (int i = 0; i < MARVIN_DM_WAYS; i++)
        if (l->way[i].ok < 0) {
            l->way[i].ok = 0;
            l->way[i].failed_before = 1;
        }
}

int marvin_dm_dir(int way)
{
    return way < MARVIN_DM_FWD || way == MARVIN_DM_REW || way == MARVIN_DM_CUE_BACK ? -1 : 1;
}

int marvin_dm_is_cue(int way)
{
    return way >= MARVIN_DM_CUE_BACK;
}

static int is_search(int way)
{
    return way < MARVIN_DM_REW;
}

/* REW, FF: the profile and what goes with it. */
static int is_reel(int way)
{
    return way == MARVIN_DM_REW || way == MARVIN_DM_FF;
}

/* ---- the profile of REW and FF -------------------------------------------- */

static const double UP_S[MARVIN_DM_UPS] = { 1.5, 3, 5, 8, 12 };

static double near_s(int i) { return 10 * pow(2, i); }

/* The share of the full speed `since` seconds after the tape moved; 1 where not measured. */
static double up_share(const marvin_dm_profile_t *p, double since)
{
    for (int i = 0; i < MARVIN_DM_UPS; i++)
        if (since < UP_S[i])
            return p->up[i].n ? p->up[i].mean : 1;
    return 1;
}

/* ... and with `left` s of tape to the end it winds to: between the middles of the steps by the log of the distance. */
static double near_share(const marvin_dm_learned_t *l, int ff, double left)
{
    double x[MARVIN_DM_NEARS + 1], f[MARVIN_DM_NEARS + 1];
    int n = 0;
    for (int i = 0; i < MARVIN_DM_NEARS; i++) {
        const marvin_dm_est_t *e = l->profile[ff].ahead[i].n ? &l->profile[ff].ahead[i] : &l->profile[!ff].ahead[i];
        if (!e->n)
            continue;
        x[n] = log(i ? near_s(i) * 0.7 : 5);
        f[n++] = e->mean;
    }
    if (!n)
        return 1;
    /* full speed from one step further on than anything measured */
    x[n] = x[n - 1] + log(4);
    f[n] = 1;
    const double at = log(fmax(left, 1));
    if (at <= x[0])
        return f[0];
    for (int i = 0; i < n; i++)
        if (at < x[i + 1])
            return f[i] + (f[i + 1] - f[i]) * (at - x[i]) / (x[i + 1] - x[i]);
    return 1;
}

static int profiled(const marvin_dm_learned_t *l, int ff)
{
    for (int i = 0; i < MARVIN_DM_UPS; i++)
        if (l->profile[ff].up[i].n)
            return 1;
    for (int i = 0; i < MARVIN_DM_NEARS; i++)
        if (l->profile[0].ahead[i].n || l->profile[1].ahead[i].n)
            return 1;
    return 0;
}

static void near_learn(marvin_dm_learned_t *l, int ff, double left, double share)
{
    if (left < 0)
        return;
    for (int i = 0; i < MARVIN_DM_NEARS; i++)
        if (left < near_s(i)) {
            marvin_dm_learn(&l->profile[ff].ahead[i], fmin(1.2, share));
            return;
        }
}

/* A speed (of the tape) seen in a REW or FF, `since` seconds after it moved, with the deck at pos. */
static void profile_seen(marvin_dm_t *m, double since, double pos, double v)
{
    const int ff = m->way == MARVIN_DM_FF, end = ff;
    const double full = m->l.way[m->way].v.mean;
    if (m->l.way[m->way].v.n < 2 || !(full > 0))
        return;
    const double left = m->end_known[end] ? fabs(pos - m->end_pos[end]) * m->tape_x : -1;
    const double nears = left >= 0 ? near_share(&m->l, ff, left) : 1;
    for (int i = 0; i < MARVIN_DM_UPS; i++)
        if (since < UP_S[i]) {
            /* (near an end its slowness would be taken for that of the start) */
            if (left < 0 || left > near_s(MARVIN_DM_NEARS - 3))
                marvin_dm_learn(&m->l.profile[ff].up[i], fmin(1, v / full / fmax(0.05, nears)));
            return;
        }
    if (left >= 0) {
        near_learn(&m->l, ff, left, v / full);
        return;
    }
    if (m->trail_way != m->way)
        m->trail_n = 0;
    m->trail_way = m->way;
    const int i = m->trail_n++ % MARVIN_DM_TRAIL;
    m->trail_x[i] = pos;
    m->trail_v[i] = v;
}

#define FULL_S 5.0      /* it kept its speed up for so long: it was the full one */

void marvin_dm_rewound(marvin_dm_learned_t *l, double full, double full_s, double start, int sure, const marvin_dm_wound_t *w, int n)
{
    marvin_dm_way_t *d = &l->way[MARVIN_DM_REW];
    if (!(full > V_MIN && full < V_MAX))
        return;
    const int known = d->v.n >= 2;
    d->ok = 1;
    if (full_s >= FULL_S) {
        if (known && sure && fabs(full / d->v.mean - 1) > 0.25)
            d->v.n = 0;         /* (another deck, or it has changed) */
        marvin_dm_learn(&d->v, full);
        if (d->v.n < 2)
            d->v.n = 2;         /* (many answers said so) */
    } else if (!d->v.n) {
        marvin_dm_learn(&d->v, full);   /* never at full speed, in a tape that was not far in: better than a guess */
    } else {
        d->v.mean = fmax(d->v.mean, full);
    }
    if (start >= 0 && start < 15 && !d->start.n)
        marvin_dm_learn(&d->start, start);
    if (!known && full_s < FULL_S)
        return;                 /* (shares of a speed that is not the full one) */
    for (int i = 0; i < n; i++)
        near_learn(l, 0, w[i].left, w[i].v / d->v.mean);
    for (int i = 0; i < n; i++)
        for (int k = 0; k < MARVIN_DM_UPS && w[i].since >= 0 && (w[i].left < 0 || w[i].left > near_s(MARVIN_DM_NEARS - 3)); k++)
            if (w[i].since < UP_S[k]) {
                marvin_dm_learn(&l->profile[0].up[k], fmin(1, w[i].v / d->v.mean / (w[i].left < 0 ? 1 : fmax(0.05, near_share(l, 0, w[i].left)))));
                break;
            }
}

void marvin_dm_tape_end(marvin_dm_t *m, int end, double pos)
{
    m->end_known[end] = 1;
    m->end_pos[end] = pos;
    if (m->trail_way == (end ? MARVIN_DM_FF : MARVIN_DM_REW) && m->l.way[m->trail_way].v.mean > 0)
        for (int i = 0; i < m->trail_n && i < MARVIN_DM_TRAIL; i++)
            near_learn(&m->l, end, (end ? 1 : -1) * (pos - m->trail_x[i]) * m->tape_x, m->trail_v[i] / m->l.way[m->trail_way].v.mean);
    m->trail_n = 0;
}

/* How far the deck runs on from speed v (both of the tape): the time it takes to stop, as from the speeds nearest to this one, times v. 0: not measured. */
static int run_from(const marvin_dm_way_t *w, double v, double *run)
{
    const int n = w->runs < MARVIN_DM_PAIRS ? w->runs : MARVIN_DM_PAIRS;
    double sum = 0, all = 0;
    for (int k = 0; k < n; k++) {
        const int i = (w->runs - 1 - k) % MARVIN_DM_PAIRS;
        const double off = log(fmax(v, 1) / fmax(w->run_v[i], 1)) / 0.35;
        const double weight = (exp(-0.5 * off * off) + 1e-4 / (1 + off * off)) * pow(0.7, k);
        sum += weight * w->run_d[i] / fmax(w->run_v[i], 1);
        all += weight;
    }
    if (!n)
        return 0;
    *run = sum / all * v;
    return 1;
}

/* d = v * (T - dead) through the blind winds. 0: none yet. */
static int blind_fit(const marvin_dm_way_t *w, double guess, double *v, double *dead)
{
    const int n = w->pairs < MARVIN_DM_PAIRS ? w->pairs : MARVIN_DM_PAIRS;
    if (!n)
        return 0;
    double st = 0, sd = 0, tt = 0, td = 0, lo = w->pair_t[0], hi = lo;
    for (int i = 0; i < n; i++) {
        st += w->pair_t[i];
        sd += w->pair_d[i];
        lo = fmin(lo, w->pair_t[i]);
        hi = fmax(hi, w->pair_t[i]);
    }
    const double mt = st / n, md = sd / n;
    for (int i = 0; i < n; i++) {
        tt += (w->pair_t[i] - mt) * (w->pair_t[i] - mt);
        td += (w->pair_t[i] - mt) * (w->pair_d[i] - md);
    }
    /* winds of one length tell the speed only with a start assumed */
    *v = hi - lo > 1.5 ? td / tt : w->v.n ? w->v.mean : mt > START_GUESS_S + 0.5 ? md / (mt - START_GUESS_S) : guess;
    /* a few noisy winds of nearly one length can tell any speed: not further from the guess than decks are */
    const double least = hi - lo > 1.5 ? guess / 12 : guess / 3;     /* (winds of different lengths show a really slow deck) */
    const double most = guess * (guess > 15 ? 7 : 4);   /* (REW and FF: a DSR-1500 does 128x) */
    if (!(*v >= least && *v <= most))
        *v = mt > 0.5 && md / mt >= guess / 3 ? fmin(most, md / mt) : guess;
    *dead = fmax(0, fmin(mt, mt - md / *v));
    return 1;
}

/* The same mechanism the other way round. */
static int other_way(int way)
{
    return way == MARVIN_DM_REW ? MARVIN_DM_FF : way == MARVIN_DM_FF ? MARVIN_DM_REW : way == MARVIN_DM_CUE_BACK ? MARVIN_DM_CUE_FWD
         : way == MARVIN_DM_CUE_FWD ? MARVIN_DM_CUE_BACK : way < MARVIN_DM_FWD ? way + MARVIN_DM_OPS : way - MARVIN_DM_OPS;
}

double marvin_dm_speed(const marvin_dm_t *m, int way, int *guess)
{
    const marvin_dm_way_t *w = &m->l.way[way];
    const double g = is_search(way) ? 10.0 : 20.0;
    double v, dead;
    if (guess)
        *guess = 0;
    if (w->v.n)
        return w->v.mean / m->tape_x;
    if (blind_fit(w, g, &v, &dead))
        return v / m->tape_x;
    if (guess)
        *guess = 1;
    if (m->l.way[other_way(way)].v.n)
        return m->l.way[other_way(way)].v.mean / m->tape_x;
    /* a forward wind too long has to be wound back again: rather too fast a guess, so that it ends early */
    return marvin_dm_dir(way) > 0 ? g * 1.5 : g;
}

double marvin_dm_start_max(const marvin_dm_t *m, int way)
{
    const marvin_dm_est_t *s = &m->l.way[way].start;
    if (s->n < 2)
        return fmax(START_MAX_S, s->n ? s->mean * 1.5 : 0);
    return fmin(15.0, fmax(2.0, s->mean + 2 * s->spread + 1.0));
}

double marvin_dm_dead(const marvin_dm_t *m, int way)
{
    const marvin_dm_way_t *w = &m->l.way[way];
    const double v = marvin_dm_speed(m, way, NULL);
    const double start = w->start.n ? w->start.mean : is_reel(way) ? 4.0 : 1.0;
    const double play = w->play.n ? w->play.mean : is_reel(way) ? 4.0 : 1.0;
    /* back, what it runs on for has to be read again; forward it is tape passed */
    if (marvin_dm_is_cue(way)) {
        /* it slows down for the last of its way: all the time it took but for the tape at full speed */
        const int n = w->pairs < MARVIN_DM_PAIRS ? w->pairs : MARVIN_DM_PAIRS;
        double sum = 0;
        for (int i = 0; i < n; i++)
            sum += fmax(0, w->pair_t[i] - w->pair_d[i] / fmax(1, w->v.mean));
        return n && w->v.n ? sum / n + play : start + play + 2.0;
    }
    const double run = w->run_on.n && marvin_dm_dir(way) < 0 ? fmax(0, w->run_on.mean) / m->tape_x : 0;
    return start + play + run / (v > 1 ? v : 1);
}

double marvin_dm_lead(const marvin_dm_learned_t *l)
{
    return l->lead > 0 ? l->lead : MARVIN_DM_LEAD_S;
}

const char *marvin_dm_profile_text(const marvin_dm_learned_t *l, int way, char *out, size_t cap)
{
    size_t o = 0;
    int any = 0;
    out[0] = 0;
    if (!is_reel(way))
        return out;
    const marvin_dm_profile_t *p = &l->profile[way == MARVIN_DM_FF];
    for (int i = 0; i < MARVIN_DM_UPS && o < cap; i++)
        if (p->up[i].n)
            o += (size_t)snprintf(out + o, cap - o, "%s%g s %.0f %%", any++ ? ", " : "after it moved: ", UP_S[i], 100 * p->up[i].mean);
    any = 0;
    for (int i = 0; i < MARVIN_DM_NEARS && o < cap; i++)
        if (p->ahead[i].n)
            o += (size_t)snprintf(out + o, cap - o, "%s%g s %.0f %%", any++ ? ", " : o ? "; tape to the end ahead: " : "tape to the end ahead: ", near_s(i),
                                  100 * p->ahead[i].mean);
    return out;
}

const char *marvin_dm_run_text(const marvin_dm_learned_t *l, int way, char *out, size_t cap)
{
    const marvin_dm_way_t *w = &l->way[way];
    size_t o = 0;
    out[0] = 0;
    for (int k = w->runs < MARVIN_DM_PAIRS ? w->runs : MARVIN_DM_PAIRS; k > 0 && o < cap; k--) {
        const int i = (w->runs - k) % MARVIN_DM_PAIRS;
        o += (size_t)snprintf(out + o, cap - o, "%s%.1f s from %.1fx", o ? ", " : "", w->run_d[i], w->run_v[i]);
    }
    return out;
}

void marvin_dm_lead_mended(marvin_dm_learned_t *l, double had, double too_short)
{
    const double lead = marvin_dm_lead(l);
    if (too_short > 0) {
        l->lead_short = fmax(l->lead_short, too_short);
        l->lead = fmin(2 * MARVIN_DM_LEAD_S, fmax(lead, fmin(had, 1.3 * too_short + 0.1)));
        l->lead_n = 0;
        return;
    }
    if (had > lead + 0.4)
        return;                 /* it landed early: that says nothing about less */
    /* (what was too short once is not tried again before long) */
    if (++l->lead_n < (l->lead_short > 0 ? 8 : 3))
        return;
    l->lead_n = 0;
    l->lead = fmax(fmax(MARVIN_DM_LEAD_MIN_S, 1.15 * l->lead_short), 0.75 * fmin(lead, had + 0.2));
    l->lead_short *= 0.97;      /* (it can have been the tape) */
}

double marvin_dm_preroll(const marvin_dm_t *m, int way)
{
    const marvin_dm_est_t *e = &m->l.way[way].miss;
    if (!e->n)
        return is_search(way) ? 3.0 : is_reel(way) ? 6.0 : MARVIN_DM_LEAD_S;
    return fmin(PREROLL_MAX_S, marvin_dm_lead(&m->l) + 2 * e->spread);
}

void marvin_dm_wind(marvin_dm_t *m, double now, int way, double from)
{
    m->way = way;
    m->winding = 1;
    m->played = m->fixes = m->play_known = m->measured = m->discarded = 0;
    m->was_v = m->l.way[way].v.n ? m->l.way[way].v.mean : 0;
    m->now_v = m->now_v_t = m->play_v = m->top_v = 0;
    m->steady = 0;
    m->log_n = m->strays = 0;
    m->log_step = 0.2;
    memset(&m->seen_v, 0, sizeof(m->seen_v));
    m->cmd_t = now;
    m->began_t = 0;
    m->from = from;
    m->moving_t = m->play_t = 0;
    m->expect = from;
}

void marvin_dm_cue(marvin_dm_t *m, double to)
{
    m->cue_to = to;
}

void marvin_dm_began(marvin_dm_t *m, double t)
{
    if (!m->winding || m->played || m->began_t > 0)
        return;
    m->began_t = t;
    if (!m->fixes)
        m->from += t - m->cmd_t;    /* it played on until then */
}

int marvin_dm_moving(const marvin_dm_t *m)
{
    return m->winding && m->moving_t > 0;
}

/* The lag belongs to TIME CODE alone; the caller gives the time of the answer. */
static double age_of(const marvin_dm_t *m, double now)
{
    return now - m->fix_t;
}

static int stray(marvin_dm_t *m, double pos, marvin_dm_source_t src)
{
    m->strays++;
    m->stray_x = pos;
    m->stray_src = src;
    return 0;
}

static void log_place(marvin_dm_t *m, double t, double pos, marvin_dm_source_t src)
{
    const double at = t - m->cmd_t;
    if (m->log_n && at - m->log_t[m->log_n - 1] < m->log_step)
        return;
    if (m->log_n == MARVIN_DM_LOGGED) {
        for (int i = 1; 2 * i < MARVIN_DM_LOGGED; i++) {
            m->log_t[i] = m->log_t[2 * i];
            m->log_x[i] = m->log_x[2 * i];
            m->log_src[i] = m->log_src[2 * i];
        }
        m->log_n = MARVIN_DM_LOGGED / 2;
        m->log_step *= 2;
    }
    m->log_t[m->log_n] = at;
    m->log_x[m->log_n] = pos;
    m->log_src[m->log_n++] = src;
}

int marvin_dm_seen(marvin_dm_t *m, double now, double t, double pos, marvin_dm_source_t src)
{
    if (!m->winding || m->played || t < m->cmd_t || m->distrust[src] >= 2)
        return 0;
    const int dir = marvin_dm_dir(m->way);
    marvin_dm_way_t *w = &m->l.way[m->way];
    const double gone = dir * (pos - m->from);
    if (gone < MOVED_S)
        return 0;               /* what was still on its way, or playing on */
    /* further than this way winds */
    const double guess = is_search(m->way) ? 10.0 : 25.0;     /* (a DSR-1500 does 128x) */
    const double v_max = fmin(V_MAX, 6 * (w->v.n ? fmax(w->v.mean, guess) : guess) / m->tape_x);
    if (gone > v_max * (t - m->cmd_t) + 5)
        return stray(m, pos, src);
    /* a last place that nothing has confirmed for a while may have been the wrong one: begin again with this one */
    const int stale = m->fixes && now - m->fix_t > FRESH_S + m->l.tc_lag.mean;
    if (!m->fixes) {
        m->moving_t = now;
        m->moving_gone = gone;
        m->fix0_t = t;
        m->fix0_pos = pos;
    } else if (src == m->fix_src) {
        const double step = dir * (pos - m->fix_pos);
        /* the same place again is no news (a frozen TIME CODE must go stale) */
        if (fabs(step) < 0.05 && t - m->fix_t > 0.3)
            return 0;
        if (step < -MOVED_S || step > v_max * fmax(0, t - m->fix_t) + 5) {
            if (!stale)
                return stray(m, pos, src);
            m->fix0_t = t;
            m->fix0_pos = pos;
        } else if (t - m->fix0_t >= 0.4) {
            const double v = dir * (pos - m->fix0_pos) / (t - m->fix0_t);
            if (v > V_MIN && v < v_max) {
                const double vt = v * m->tape_x;
                m->steady = m->now_v > 0 && v > 0.75 * m->now_v && v < 1.33 * m->now_v;
                /* (places are not exact: as fast as known, but for a few percent, is as fast as known) */
                m->now_v = w->v.n > 2 && fabs(vt - w->v.mean) < 0.1 * w->v.mean ? w->v.mean / m->tape_x : v;
                m->now_v_t = t;
                m->top_v = fmax(m->top_v, vt);
                /* A slower speed is often the wind still getting up to it, or near an end of the tape (REW, FF): upwards it follows at once,
                 * down only by what a whole wind showed (marvin_dm_landed()) */
                if (is_search(m->way) || vt > w->v.mean || w->v.n < 2) {
                    const double was = w->v.mean;
                    marvin_dm_learn(&w->v, vt);
                    w->v.mean = fmax(was, vt);
                    if (is_search(m->way) && vt < was)
                        w->v.mean = was + 0.4 * (vt - was);
                }
                marvin_dm_learn(&m->seen_v, vt);
                m->seen_v.mean = fmax(m->seen_v.mean, vt);
                if (is_reel(m->way))
                    profile_seen(m, (t + m->fix0_t) / 2 - m->moving_t, (pos + m->fix0_pos) / 2, vt);
            }
            m->fix0_t = t;
            m->fix0_pos = pos;
        }
    } else if (src == MARVIN_DM_BY_TIMECODE && !stale) {
        return 1;               /* pictures are the better source */
    } else {
        m->fix0_t = t;
        m->fix0_pos = pos;
    }
    m->fix_t = t;
    m->fix_pos = pos;
    m->fix_src = src;
    log_place(m, t, pos, src);
    m->fixes++;
    return 1;
}

/* The speed now: as just seen, else as known. Where it is about to slow down near an end, so much less. */
static double speed_now(const marvin_dm_t *m, double now)
{
    const marvin_dm_est_t *e = &m->l.way[m->way].v;
    const double v = m->now_v > 0 ? m->now_v : e->n ? e->mean / m->tape_x : 0;
    const int ff = m->way == MARVIN_DM_FF;
    if (!is_reel(m->way) || !m->end_known[ff] || !m->fixes || !(v > 0))
        return v;
    const double left = fabs(m->end_pos[ff] - m->fix_pos), then = near_share(&m->l, ff, (left + 0.2 * v) * m->tape_x);
    const double here = near_share(&m->l, ff, fmax(0, left - v * fmax(0, now - m->fix_t)) * m->tape_x);
    return then > 0.02 ? v * fmin(1, here / then) : v;
}

/* s of tape wound in a REW or FF `since` s after it moved, by its profile. */
static double profile_way(const marvin_dm_t *m, double since)
{
    const int ff = m->way == MARVIN_DM_FF;
    const double full = m->l.way[m->way].v.mean / m->tape_x, room = m->end_known[ff] ? fabs(m->from - m->end_pos[ff]) : -1;
    double d = 0;
    for (double t = 0; t < since; ) {
        const double step = fmin(since - t, 0.25);
        double f = up_share(&m->l.profile[ff], t + step / 2);
        if (room >= 0)
            f *= near_share(&m->l, ff, (room - d) * m->tape_x);
        d += full * f * step;
        t += step;
        if (room >= 0 && d >= room)
            return room;
    }
    return d;
}

/* Where a blind wind is, by time alone. */
static double origin(const marvin_dm_t *m)
{
    return m->began_t > 0 ? m->began_t : m->cmd_t;
}

static double by_time(const marvin_dm_t *m, double now)
{
    const marvin_dm_way_t *w = &m->l.way[m->way];
    const double guess = is_search(m->way) ? 10.0 : 20.0;
    const double T = (m->played ? m->play_t : now) - origin(m);
    double v, dead;
    /* places were seen and then no more: on from the last one */
    if (m->fixes > 1 && w->v.n)
        return m->fix_pos + marvin_dm_dir(m->way) * speed_now(m, now) * fmax(0, (m->played ? m->play_t : now) - m->fix_t);
    if (is_reel(m->way) && w->v.n && w->start.n && profiled(&m->l, m->way == MARVIN_DM_FF))
        return m->from + marvin_dm_dir(m->way) * profile_way(m, fmax(0, T - w->start.mean));
    if (!blind_fit(w, guess, &v, &dead)) {
        v = marvin_dm_speed(m, m->way, NULL);
        dead = w->start.n ? w->start.mean : START_GUESS_S;
    } else {
        v /= m->tape_x;
    }
    return m->from + marvin_dm_dir(m->way) * v * fmax(0, T - dead);
}

double marvin_dm_where(const marvin_dm_t *m, double now, double *err, marvin_dm_source_t *src)
{
    double x, e;
    marvin_dm_source_t s = MARVIN_DM_BY_TIME;
    if (!m->winding) {
        x = m->from + (now - m->cmd_t);
        e = 1.0;
    } else if (m->played) {
        x = m->expect + fmax(0, now - m->play_t - (m->l.way[m->way].play.n ? m->l.way[m->way].play.mean : 1.0));
        e = 2.0 + 2 * m->l.way[m->way].miss.spread + (m->measured ? 0 : 10.0);
    } else if (m->fixes) {
        const double v = speed_now(m, now);
        x = m->fix_pos + marvin_dm_dir(m->way) * v * age_of(m, now);
        e = 0.5 + (v > 0 ? 0.3 * v : 10.0) * age_of(m, now);
        s = m->fix_src;
    } else {
        x = by_time(m, now);
        e = 5.0 + 0.5 * fabs(x - m->from);
    }
    if (err)
        *err = e;
    if (src)
        *src = s;
    return x;
}

double marvin_dm_limit(const marvin_dm_t *m, double now)
{
    if (m->way < 0 || !m->winding)
        return 1e18;
    if (marvin_dm_dir(m->way) > 0)
        return m->from;
    /* seen further back: from there on it can only have played */
    if (m->fixes)
        return m->fix_pos + (now - m->fix_t) + 1.0;
    return m->from + (now - m->cmd_t) + 1.0;
}

/* How far the deck runs on after PLAY at the speed it has now, in the direction of the wind: as measured, else as measured for the same mechanism the
 * other way round. */
static int run_on_of(const marvin_dm_t *m, double now, int way, double *run)
{
    const marvin_dm_way_t *w = &m->l.way[way];
    const int other = other_way(way);
    const double v = speed_now(m, now) * m->tape_x;
    if (!w->run_on.n)
        w = &m->l.way[other];
    if (!w->run_on.n)
        return 0;
    if (!run_from(w, v, run))
        *run = w->run_on.mean;
    *run /= m->tape_x;
    return 1;
}

double marvin_dm_least(const marvin_dm_t *m, int way)
{
    if (marvin_dm_is_cue(way))
        return 0;
    const double v = marvin_dm_speed(m, way, NULL);
    const marvin_dm_way_t *w = m->l.way[way].run_on.n ? &m->l.way[way] : &m->l.way[other_way(way)];
    /* (REW and FF are slow at first) */
    return (is_reel(way) ? 0.3 : 1.0) * (MOVE_MIN_S * v + (w->run_on.n ? fmax(0, w->run_on.mean) / m->tape_x : 0));
}

int marvin_dm_play_due(const marvin_dm_t *m, double now, double aim)
{
    if (!m->winding || m->played || marvin_dm_is_cue(m->way))
        return 0;               /* (a cue ends by itself) */
    const int dir = marvin_dm_dir(m->way);
    const marvin_dm_way_t *w = &m->l.way[m->way];
    if (m->fixes && age_of(m, now) < FRESH_S + m->l.tc_lag.mean) {
        /* one place tells that it moves, not yet how far it has got */
        if (m->fixes < 2)
            return 0;
        if (is_search(m->way) && now - m->moving_t < MOVE_MIN_S)
            return 0;
        const double x = marvin_dm_where(m, now, NULL, NULL);
        double run = (is_search(m->way) ? 0.2 : 0.3) * speed_now(m, now);
        run_on_of(m, now, m->way, &run);
        return dir * (x + dir * run - aim) >= 0;
    }
    /* no place: by time, but not before the tape can be moving. A deck plays on for a moment after the command, and a PLAY then leaves the tape
     * where it is. */
    if (!w->pairs && !m->fixes && (m->began_t > 0 ? now - m->began_t < START_GUESS_S : now - m->cmd_t < (is_search(m->way) ? START_MAX_S : 1.0)))
        return 0;
    /* a deck that begins to move at the same time every time: not before that (a PLAY before it leaves the tape where it is) */
    if (!m->fixes && w->start.n >= 2 && w->start.spread < 0.5 && now - m->cmd_t < w->start.mean + MOVE_MIN_S)
        return 0;
    /* (the winds before it say where one ends, by its time. Without any, what it runs on for as known the other way round) */
    double run = 0;
    if (!w->pairs)
        run_on_of(m, now, m->way, &run);
    return dir * (by_time(m, now) + dir * fmax(0, run) - aim) >= 0;
}

void marvin_dm_play(marvin_dm_t *m, double now)
{
    if (!m->winding || m->played)
        return;
    const marvin_dm_way_t *w = &m->l.way[m->way];
    const int dir = marvin_dm_dir(m->way);
    if (marvin_dm_is_cue(m->way)) {
        m->expect = m->cue_to;
        m->measured = 1;
        m->play_t = now;
        m->played = 1;
        return;
    }
    m->play_known = m->fixes > 0 && age_of(m, now) < FRESH_S + m->l.tc_lag.mean;
    if (m->play_known) {
        m->play_pos = marvin_dm_where(m, now, NULL, NULL);
        m->play_v = speed_now(m, now) * m->tape_x;
        double run = 0;
        m->measured = w->run_on.n > 0;
        run_on_of(m, now, m->way, &run);
        m->expect = m->play_pos + dir * run;
    } else {
        m->expect = by_time(m, now);
        m->measured = w->pairs > 0;
    }
    m->play_t = now;
    m->played = 1;
}

/* Far more than winds of one deck differ: a search lands 1 s off, and a deck gets up to speed in a few seconds. A tape recorded at another speed passes up
 * to 2.3 times as fast or slow: where its speed is not known, that is no sign. */
static int another_deck(const marvin_dm_t *m, double miss, double wound)
{
    const double spread = m->l.way[m->way].miss.spread;
    const double tape = m->tape_known ? 1 : 2.4;
    if (is_search(m->way)) {
        if (m->play_known && fabs(miss) > spread + fmax(8, 0.3 * wound))
            return 1;
        if (!m->play_known && fabs(miss) > spread + fmax(8, (m->tape_known ? 0.3 : 0.6) * wound))
            return 1;
        return m->was_v > 0 && m->seen_v.n >= 3 && (m->seen_v.mean < 0.6 / (m->tape_known ? 1 : 1.4) * m->was_v || m->seen_v.mean > m->was_v / 0.6 * (m->tape_known ? 1 : 1.4));
    }
    /* REW and FF: only faster is a sign, or far slower. Slower they are near the tape's ends, wherever those are, and in short winds. */
    if (m->play_known)
        return m->was_v > 0 && m->seen_v.n >= 3 && m->seen_v.mean > 1.6 * tape * m->was_v;
    const double expected = fabs(m->expect - m->from);
    return expected > 60 && (wound > 1.6 * tape * expected + 15 || wound < expected / (4 * tape) - 15);
}

/* What is known of winding is of another deck. What failed did so on this one; what is not about winding stays. */
static void discard(marvin_dm_t *m)
{
    const int from = is_search(m->way) ? 0 : MARVIN_DM_REW, to = is_search(m->way) ? MARVIN_DM_REW : MARVIN_DM_CUE_BACK;
    for (int i = from; i < to; i++) {
        const int failed = m->l.way[i].ok < 0;
        memset(&m->l.way[i], 0, sizeof(m->l.way[i]));
        m->l.way[i].ok = failed ? -1 : 0;
    }
    if (!is_search(m->way))
        memset(m->l.profile, 0, sizeof(m->l.profile));
    m->l.way[m->way].v = m->seen_v;
    m->unproven = 0;
    m->measured = 0;            /* the miss tells nothing about how precisely this deck lands */
    m->discarded = 1;
}

double marvin_dm_landed(marvin_dm_t *m, double t, double pos, int learn_run_on)
{
    if (!m->winding || !m->played)
        return 0;
    marvin_dm_way_t *w = &m->l.way[m->way];
    const int dir = marvin_dm_dir(m->way);
    const double wound = dir * (pos - m->from), miss = pos - m->expect, T = m->play_t - origin(m);
    m->winding = 0;
    const double cmd_t = m->cmd_t;
    /* It never moved: never seen moving, and not further than it would have played (back: not back at all). The wind did not happen; nothing
     * about winding is to be learned from it. */
    const int never = !m->moving_t && wound <= (dir > 0 ? t - cmd_t : 0) + 1.0;
    /* where it is from now on */
    m->from = pos;
    m->cmd_t = t;
    if (never)
        return miss;
    if (m->unproven > 0 && m->measured && learn_run_on && !marvin_dm_is_cue(m->way)) {
        if (another_deck(m, miss, wound))
            discard(m);
        else
            m->unproven--;
    }
    if (m->moving_t > 0 && !(m->moving_gone > 60 && m->moving_t - cmd_t > START_MAX_S))
        marvin_dm_learn(&w->start, m->moving_t - cmd_t);
    if (t - m->play_t < 60)
        marvin_dm_learn(&w->play, fmax(0, t - m->play_t));
    if (wound > 1.0)
        w->ok = 1;
    if (!learn_run_on) {
        /* the tape's start ended it: at least so fast */
        if (!w->v.n && !w->pairs && wound > 5 && T > START_GUESS_S + 0.5)
            marvin_dm_learn(&w->v, fmin(V_MAX, wound * m->tape_x / (T - START_GUESS_S)));
        return miss;
    }
    if (wound > 0) {
        const int i = w->pairs++ % MARVIN_DM_PAIRS;
        w->pair_t[i] = T;
        w->pair_d[i] = wound * m->tape_x;
    }
    /* REW, FF: slower than known all the way, in a wind long enough to have got up to speed */
    if (is_reel(m->way) && m->seen_v.n >= 3 && w->v.n >= 2 && m->top_v < 0.9 * w->v.mean && m->moving_t > 0 && m->play_t - m->moving_t > UP_S[MARVIN_DM_UPS - 1] &&
        !(m->end_known[m->way == MARVIN_DM_FF] && near_share(&m->l, m->way == MARVIN_DM_FF, fabs(m->from - m->end_pos[m->way == MARVIN_DM_FF]) * m->tape_x) < 0.95))
        marvin_dm_learn(&w->v, m->top_v);
    /* one place only in all of the wind, long before PLAY and nowhere near the landing: a source that stands still */
    if (!m->play_known && m->fixes == 1 && m->play_t - m->fix_t > 3.0 && fabs(pos - m->fix_pos) > 30)
        m->distrust[m->fix_src]++;
    if (m->play_known) {
        const double run = dir * (pos - m->play_pos);
        /* a place that the landing contradicts: the source is wrong, not the deck */
        if (fabs(run) > fmax(60, 1.0 * m->play_v / m->tape_x) || run < -15) {
            m->distrust[m->fix_src]++;
        } else {
            m->distrust[m->fix_src] = 0;
            marvin_dm_learn(&w->run_on, run * m->tape_x);
            if (m->play_v > 0 && (m->steady || !w->runs)) {
                const int i = w->runs++ % MARVIN_DM_PAIRS;
                w->run_v[i] = m->play_v;
                w->run_d[i] = run * m->tape_x;
            }
        }
    }
    /* (REW, FF: where the speed was changing as PLAY went out, it is far off for a reason that the next wind need not have) */
    if (m->measured && (m->steady || !m->play_known || !is_reel(m->way))) {
        const double a = fmin(60.0, fabs(miss));
        w->miss.spread = !w->miss.n || a > w->miss.spread ? fmax(a, 0.05) : 0.7 * w->miss.spread + 0.3 * a;
        w->miss.mean += 0.4 * (miss - w->miss.mean);
        w->miss.n++;
    }
    return miss;
}
