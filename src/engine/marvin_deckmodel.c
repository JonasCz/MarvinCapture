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
#include <string.h>

#define START_MAX_S 7.0     /* a deck may take this long until the tape moves (Canon ZR85: 3 s), until it was measured */
#define START_GUESS_S 0.5
#define MOVE_MIN_S 0.4      /* PLAY goes out only when the tape was seen moving for this long: how far the deck runs on is steady from then on
                               (Canon MV890: 5 to 7 s of tape, but 1 s from a search just begun) */
#define FRESH_S 1.0         /* a place older than this is no place to go by */
#define SETTLE_S 1.0        /* preroll: the deck's moment to settle after PLAY */
#define PREROLL_MAX_S 30.0
#define MOVED_S 0.5         /* tape seconds in the wind's direction that show it moves: a frame or two out of order do not */
#define V_MIN 1.5
#define V_MAX 400.0

const char *marvin_dm_source_name(marvin_dm_source_t s)
{
    return s == MARVIN_DM_BY_PICTURE ? "a search picture" : s == MARVIN_DM_BY_TIMECODE ? "TIME CODE" : "the wind time";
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
    m->way = -1;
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
    return way < MARVIN_DM_FWD || way == MARVIN_DM_REW ? -1 : 1;
}

static int is_search(int way)
{
    return way < MARVIN_DM_REW;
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
    if (!(*v >= least && *v <= guess * 4))
        *v = mt > 0.5 && md / mt >= guess / 3 ? fmin(guess * 4, md / mt) : guess;
    *dead = fmax(0, fmin(mt, mt - md / *v));
    return 1;
}

double marvin_dm_speed(const marvin_dm_t *m, int way, int *guess)
{
    const marvin_dm_way_t *w = &m->l.way[way];
    const double g = is_search(way) ? 10.0 : 20.0;
    double v, dead;
    if (guess)
        *guess = 0;
    if (w->v.n)
        return w->v.mean;
    if (blind_fit(w, g, &v, &dead))
        return v;
    if (guess)
        *guess = 1;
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
    const double start = w->start.n ? w->start.mean : is_search(way) ? 1.0 : 4.0;
    const double play = w->play.n ? w->play.mean : is_search(way) ? 1.0 : 4.0;
    /* back, what it runs on for has to be read again; forward it is tape passed */
    const double run = w->run_on.n && marvin_dm_dir(way) < 0 ? fmax(0, w->run_on.mean) : 0;
    return start + play + run / (v > 1 ? v : 1);
}

double marvin_dm_preroll(const marvin_dm_t *m, int way)
{
    const marvin_dm_est_t *e = &m->l.way[way].miss;
    if (!e->n)
        return is_search(way) ? 3.0 : 6.0;
    return fmin(PREROLL_MAX_S, SETTLE_S + 2 * e->spread);
}

void marvin_dm_wind(marvin_dm_t *m, double now, int way, double from)
{
    m->way = way;
    m->winding = 1;
    m->played = m->fixes = m->play_known = m->measured = m->discarded = 0;
    m->was_v = m->l.way[way].v.n ? m->l.way[way].v.mean : 0;
    memset(&m->seen_v, 0, sizeof(m->seen_v));
    m->cmd_t = now;
    m->began_t = 0;
    m->from = from;
    m->moving_t = m->play_t = 0;
    m->expect = from;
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
    const double guess = is_search(m->way) ? 10.0 : 20.0;
    const double v_max = fmin(V_MAX, 6 * (w->v.n ? fmax(w->v.mean, guess) : guess));
    if (gone > v_max * (t - m->cmd_t) + 5)
        return 0;
    /* a last place that nothing has confirmed for a while may have been the wrong one: begin again with this one */
    const int stale = m->fixes && now - m->fix_t > FRESH_S + m->l.tc_lag.mean;
    if (!m->fixes) {
        m->moving_t = now;
        m->fix0_t = t;
        m->fix0_pos = pos;
    } else if (src == m->fix_src) {
        const double step = dir * (pos - m->fix_pos);
        /* the same place again is no news (a frozen TIME CODE must go stale) */
        if (fabs(step) < 0.05 && t - m->fix_t > 0.3)
            return 0;
        if (step < -MOVED_S || step > v_max * fmax(0, t - m->fix_t) + 5) {
            if (!stale)
                return 0;       /* a stray */
            m->fix0_t = t;
            m->fix0_pos = pos;
        } else if (t - m->fix0_t >= 0.4) {
            const double v = dir * (pos - m->fix0_pos) / (t - m->fix0_t);
            if (v > V_MIN && v < v_max) {
                /* a slower speed is often the wind still getting up to it (REW, FF), so upwards it follows at once */
                marvin_dm_learn(&w->v, v);
                w->v.mean = fmax(w->v.mean, v);
                marvin_dm_learn(&m->seen_v, v);
                m->seen_v.mean = fmax(m->seen_v.mean, v);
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
    m->fixes++;
    return 1;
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
        return m->fix_pos + marvin_dm_dir(m->way) * w->v.mean * fmax(0, (m->played ? m->play_t : now) - m->fix_t);
    if (!blind_fit(w, guess, &v, &dead)) {
        v = marvin_dm_speed(m, m->way, NULL);
        dead = w->start.n ? w->start.mean : START_GUESS_S;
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
        const double v = m->l.way[m->way].v.n ? m->l.way[m->way].v.mean : 0;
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

/* How far the deck runs on after PLAY, in the direction of the wind: as measured, else as measured for the same search the other way round
 * (the same mechanism). */
static int run_on_of(const marvin_dm_t *m, int way, double *run)
{
    const marvin_dm_way_t *w = &m->l.way[way];
    if (!w->run_on.n && is_search(way))
        w = &m->l.way[way < MARVIN_DM_FWD ? way + MARVIN_DM_OPS : way - MARVIN_DM_OPS];
    if (!w->run_on.n)
        return 0;
    *run = w->run_on.mean;
    return 1;
}

int marvin_dm_play_due(const marvin_dm_t *m, double now, double aim)
{
    if (!m->winding || m->played)
        return 0;
    const int dir = marvin_dm_dir(m->way);
    const marvin_dm_way_t *w = &m->l.way[m->way];
    if (m->fixes && age_of(m, now) < FRESH_S + m->l.tc_lag.mean) {
        /* one place tells that it moves, not yet how far it has got */
        if (m->fixes < 2)
            return 0;
        if (is_search(m->way) && now - m->moving_t < MOVE_MIN_S)
            return 0;
        const double x = marvin_dm_where(m, now, NULL, NULL);
        const double v = w->v.n ? w->v.mean : 0;
        double run = 0.2 * v;
        run_on_of(m, m->way, &run);
        return dir * (x + dir * run - aim) >= 0;
    }
    /* no place: by time, but not before the tape can be moving. A deck plays on for a moment after the command, and a PLAY then leaves the tape
     * where it is. */
    if (!w->pairs && !m->fixes && (m->began_t > 0 ? now - m->began_t < START_GUESS_S : now - m->cmd_t < (is_search(m->way) ? START_MAX_S : 1.0)))
        return 0;
    /* a deck that begins to move at the same time every time: not before that (a PLAY before it leaves the tape where it is) */
    if (!m->fixes && w->start.n >= 2 && w->start.spread < 0.5 && now - m->cmd_t < w->start.mean + MOVE_MIN_S)
        return 0;
    return dir * (by_time(m, now) - aim) >= 0;
}

void marvin_dm_play(marvin_dm_t *m, double now)
{
    if (!m->winding || m->played)
        return;
    const marvin_dm_way_t *w = &m->l.way[m->way];
    const int dir = marvin_dm_dir(m->way);
    m->play_known = m->fixes > 0 && age_of(m, now) < FRESH_S + m->l.tc_lag.mean;
    if (m->play_known) {
        m->play_pos = marvin_dm_where(m, now, NULL, NULL);
        double run = 0;
        m->measured = w->run_on.n > 0;
        run_on_of(m, m->way, &run);
        m->expect = m->play_pos + dir * run;
    } else {
        m->expect = by_time(m, now);
        m->measured = w->pairs > 0;
    }
    m->play_t = now;
    m->played = 1;
}

/* Far more than winds of one deck differ: a long REW lands 6 s off, a search 1 s, and a deck gets up to speed in a few seconds. */
static int another_deck(const marvin_dm_t *m, double miss, double wound)
{
    const double spread = m->l.way[m->way].miss.spread;
    if (fabs(miss) > spread + (is_search(m->way) ? fmax(8, 0.3 * wound) : fmax(15, 0.35 * wound)))
        return 1;
    /* (REW and FF: their speed follows the tape on the reel and the length of the wind) */
    return is_search(m->way) && m->was_v > 0 && m->seen_v.n >= 3 && (m->seen_v.mean < 0.6 * m->was_v || m->seen_v.mean > m->was_v / 0.6);
}

/* All that is known is of another deck. What failed did so on this one. */
static void discard(marvin_dm_t *m)
{
    signed char failed[MARVIN_DM_WAYS];
    for (int i = 0; i < MARVIN_DM_WAYS; i++)
        failed[i] = m->l.way[i].ok < 0;
    memset(&m->l, 0, sizeof(m->l));
    for (int i = 0; i < MARVIN_DM_WAYS; i++)
        m->l.way[i].ok = failed[i] ? -1 : 0;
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
    if (m->unproven > 0 && m->measured && learn_run_on) {
        if (another_deck(m, miss, wound))
            discard(m);
        else
            m->unproven--;
    }
    if (m->moving_t > 0)
        marvin_dm_learn(&w->start, m->moving_t - cmd_t);
    if (t - m->play_t < 60)
        marvin_dm_learn(&w->play, fmax(0, t - m->play_t));
    if (wound > 1.0)
        w->ok = 1;
    if (!learn_run_on) {
        /* the tape's start ended it: at least so fast */
        if (!w->v.n && !w->pairs && wound > 5 && T > START_GUESS_S + 0.5)
            marvin_dm_learn(&w->v, fmin(V_MAX, wound / (T - START_GUESS_S)));
        return miss;
    }
    if (wound > 0) {
        const int i = w->pairs++ % MARVIN_DM_PAIRS;
        w->pair_t[i] = T;
        w->pair_d[i] = wound;
    }
    /* one place only in all of the wind, long before PLAY and nowhere near the landing: a source that stands still */
    if (!m->play_known && m->fixes == 1 && m->play_t - m->fix_t > 3.0 && fabs(pos - m->fix_pos) > 30)
        m->distrust[m->fix_src]++;
    if (m->play_known) {
        const double run = dir * (pos - m->play_pos);
        /* a place that the landing contradicts: the source is wrong, not the deck */
        if (fabs(run) > 60 || run < -15) {
            m->distrust[m->fix_src]++;
        } else {
            m->distrust[m->fix_src] = 0;
            marvin_dm_learn(&w->run_on, run);
        }
    }
    if (m->measured) {
        const double a = fmin(60.0, fabs(miss));
        w->miss.spread = !w->miss.n || a > w->miss.spread ? fmax(a, 0.05) : 0.7 * w->miss.spread + 0.3 * a;
        w->miss.mean += 0.4 * (miss - w->miss.mean);
        w->miss.n++;
    }
    return miss;
}
