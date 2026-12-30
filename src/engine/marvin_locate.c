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

#include "marvin_locate.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    L_START = 0,    /* waiting for a timecode to start from */
    L_PROBE,        /* PLAY sent to read the timecode from the pictures */
    L_WIND,         /* FF / REW toward the aim */
    L_SETTLE,       /* STOP sent (or the deck stopped by itself): where did it land? */
    L_PLAYTO,       /* playing up to the timecode */
    L_PAUSING,      /* PAUSE sent */
};

#define START_WAIT_S 4.0     /* no TIME CODE answer this long: read the pictures instead */
#define PROBE_WAIT_S 10.0    /* PLAY and no picture with a timecode this long: give up */
#define SETTLE_WAIT_S 8.0    /* after STOP: a fresh answer this long, else read the pictures */
#define SETTLE_FRESH_S 0.8   /* an answer this long after STOP is where it stopped (the deck winds on) */
#define WIND_START_S 1.0     /* a deck that answers nothing while winding: it starts after this */
#define WIND_MAX_S 900.0
#define PAUSE_LEAD_S 0.4     /* first guess: PAUSE this long before the frame wanted (better early than late) */
#define LEAD_MAX_S 5.0

static int nominal(double fps)
{
    return fps > 27 ? 30 : 25;
}

int64_t marvin_locate_ticks(int hour, int minute, int second, int frame, double fps)
{
    return (((int64_t)hour * 60 + minute) * 60 + second) * MARVIN_LOCATE_TICKS +
           (int64_t)frame * (MARVIN_LOCATE_TICKS / nominal(fps));
}

void marvin_locate_text(int64_t ticks, double fps, char *out, size_t cap)
{
    if (ticks < 0)
        ticks = 0;
    long long s = (long long)(ticks / MARVIN_LOCATE_TICKS);
    snprintf(out, cap, "%02lld:%02lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60,
             (long long)(ticks % MARVIN_LOCATE_TICKS) / (MARVIN_LOCATE_TICKS / nominal(fps)));
}

static double secs(int64_t ticks)
{
    return (double)ticks / MARVIN_LOCATE_TICKS;
}

static void tc_text(const marvin_locate_t *l, int64_t t, char *out, size_t cap)
{
    marvin_locate_text(t, l->fps, out, cap);
}

static void fail(marvin_locate_t *l, const char *fmt, const char *a, const char *b)
{
    l->status = MARVIN_LOCATE_FAILED;
    snprintf(l->why, sizeof(l->why), fmt, a ? a : "", b ? b : "");
}

static void learn(double *v, double x)
{
    if (!(x > 0) || !isfinite(x))
        return;
    *v = *v > 0 ? 0.5 * *v + 0.5 * x : x;
}

static void set_rate(marvin_locate_t *l, double fps)
{
    l->fps = fps > 0 ? fps : 25.0;
    l->target = marvin_locate_ticks(l->hour, l->minute, l->second, l->frame, l->fps);
}

void marvin_locate_init(marvin_locate_t *l, int hour, int minute, int second, int frame)
{
    memset(l, 0, sizeof(*l));
    l->hour = hour;
    l->minute = minute;
    l->second = second;
    l->frame = frame;
    set_rate(l, 0);
    l->pause_lead_s = PAUSE_LEAD_S;
    l->t0 = -1;
}

static double wind_v(const marvin_locate_t *l)
{
    return l->rate[l->dir] > 0 ? l->rate[l->dir] : MARVIN_LOCATE_WIND_GUESS;
}

/* From where the tape is (tc, frames; playing or not): play there, or wind. */
static marvin_locate_action_t decide(marvin_locate_t *l, const marvin_locate_obs_t *o, int64_t tc)
{
    double d = secs(l->target - tc);   /* seconds of tape still to go forward */
    char a[32], b[32];
    if (d >= 0 && d <= MARVIN_LOCATE_APPROACH_S) {
        l->phase = L_PLAYTO;
        l->phase_t = o->now;
        if (l->playing)
            return MARVIN_LOCATE_ACT_NONE;
        l->cmd_t = o->now;
        return MARVIN_LOCATE_ACT_PLAY;
    }
    if (l->winds >= MARVIN_LOCATE_MAX_WINDS) {
        tc_text(l, tc, a, sizeof(a));
        tc_text(l, l->target, b, sizeof(b));
        fail(l, "the deck did not get close to %s (still at %s after winding several times)", b, a);
        return MARVIN_LOCATE_ACT_STOP;
    }
    l->winds++;
    l->aim = l->target - (int64_t)(MARVIN_LOCATE_PREROLL_S * MARVIN_LOCATE_TICKS);
    l->dir = l->aim > tc ? 1 : 0;
    l->wind_from = tc;
    l->moving = 0;
    l->hit_end = 0;
    l->prev_valid = 0;
    l->playing = 0;
    l->phase = L_WIND;
    l->phase_t = o->now;
    l->cmd_t = o->now;
    return l->dir ? MARVIN_LOCATE_ACT_FF : MARVIN_LOCATE_ACT_REW;
}

marvin_locate_action_t marvin_locate_tick(marvin_locate_t *l, const marvin_locate_obs_t *o)
{
    if (!l || !o || l->status != MARVIN_LOCATE_RUNNING)
        return MARVIN_LOCATE_ACT_NONE;
    set_rate(l, o->fps);
    if (l->t0 < 0) {
        l->t0 = o->now;
        l->phase_t = o->now;
    }
    if (o->deck == MARVIN_DECK_NO_TAPE) {
        fail(l, "no tape in the deck%s%s", NULL, NULL);
        return MARVIN_LOCATE_ACT_NONE;
    }
    if (o->tc_valid && o->tc_stream) {
        l->last_stream_tc = o->tc;
        l->last_stream_t = o->tc_t;
    }
    /* a phase starts when the deck has taken its command: one that changes mode may refuse it for
     * seconds first (it is sent again meanwhile, marvin_deck.h MARVIN_DECK_REJECT_RETRIES) */
    if (o->cmd_busy)
        l->phase_t = l->cmd_t = o->now;
    /* a timecode got after the command of this phase went out */
    int fresh = o->tc_valid && o->tc_t > l->cmd_t;
    char a[32], b[32];

    switch (l->phase) {
    case L_START:
        if (o->cmd_busy)
            return MARVIN_LOCATE_ACT_NONE;
        if (o->tc_valid && o->now - o->tc_t < 1.5) {
            l->playing = o->tc_stream && o->deck == MARVIN_DECK_PLAYING;
            return decide(l, o, o->tc);
        }
        if (o->now - l->t0 > START_WAIT_S) {
            l->phase = L_PROBE;
            l->phase_t = l->cmd_t = o->now;
            return MARVIN_LOCATE_ACT_PLAY;
        }
        return MARVIN_LOCATE_ACT_NONE;

    case L_PROBE:
        if (o->cmd_failed && !o->cmd_busy) {
            fail(l, "the deck %s %s", o->cmd_fail ? o->cmd_fail : "refused", "PLAY");
            return MARVIN_LOCATE_ACT_NONE;
        }
        if (fresh && o->tc_stream) {
            l->playing = 1;
            return decide(l, o, o->tc);
        }
        if (o->now - l->phase_t > PROBE_WAIT_S) {
            fail(l, "the deck shows no timecode: no TIME CODE answer and no picture after PLAY "
                    "(blank tape?)%s%s", NULL, NULL);
            return MARVIN_LOCATE_ACT_STOP;
        }
        return MARVIN_LOCATE_ACT_NONE;

    case L_WIND: {
        if (o->cmd_failed && !o->cmd_busy) {
            fail(l, "the deck %s %s", o->cmd_fail ? o->cmd_fail : "refused", l->dir ? "FF" : "REW");
            return MARVIN_LOCATE_ACT_NONE;
        }
        double now = o->now;
        int sgn = l->dir ? 1 : -1;
        if (fresh && !o->tc_stream) {
            if (sgn * (o->tc - l->wind_from) > 0)
                l->moving = 1;
            /* the speed, from two answers that went the right way */
            if (l->prev_valid && o->tc_t > l->prev_tc_t + 0.15 && sgn * (o->tc - l->prev_tc) > 0) {
                double v = secs(sgn * (o->tc - l->prev_tc)) / (o->tc_t - l->prev_tc_t);
                if (v > 1.5 && v < 400)
                    learn(&l->rate[l->dir], v);
            }
            if (!l->prev_valid || o->tc != l->prev_tc) {
                l->prev_tc = o->tc;
                l->prev_tc_t = o->tc_t;
                l->prev_valid = 1;
            }
        }
        double v = wind_v(l);
        double lead = l->lead_s[l->dir] * v;    /* seconds of tape it winds on after STOP */
        int go = 0;
        if (l->moving && l->prev_valid) {
            /* where it is now: the last answer, moved on at the speed */
            double rem = sgn * secs(l->aim - l->prev_tc) - v * (now - l->prev_tc_t);
            if (rem - lead - 0.2 * v <= 0)
                go = 1;
        } else if (!l->prev_valid && now - l->phase_t > WIND_START_S) {
            /* no answers while winding: by the time and the speed */
            double done = (now - l->phase_t - WIND_START_S) * v;
            if (done + lead >= fabs(secs(l->aim - l->wind_from)))
                go = 1;
        }
        if (now - l->phase_t > 3.0 && o->deck == MARVIN_DECK_STOPPED && !o->cmd_busy) {
            /* stopped by itself: the start or the end of the tape */
            l->hit_end = 1;
            l->learn_ok = 0;
            l->phase = L_SETTLE;
            l->phase_t = l->cmd_t = now;
            return MARVIN_LOCATE_ACT_NONE;
        }
        /* (not while the tape is seen to move on: a long tape on a slow deck) */
        if (now - (l->moving && l->prev_valid ? fmax(l->phase_t, l->prev_tc_t) : l->phase_t) > WIND_MAX_S) {
            fail(l, "winding took too long%s%s", NULL, NULL);
            return MARVIN_LOCATE_ACT_STOP;
        }
        if (go) {
            l->learn_ok = l->moving && l->rate[l->dir] > 0;
            l->stop_v = v;
            l->phase = L_SETTLE;
            l->phase_t = l->cmd_t = now;
            return MARVIN_LOCATE_ACT_STOP;
        }
        return MARVIN_LOCATE_ACT_NONE;
    }

    case L_SETTLE: {
        if (o->cmd_busy)
            return MARVIN_LOCATE_ACT_NONE;
        int still = o->deck == MARVIN_DECK_STOPPED || o->deck == MARVIN_DECK_PAUSED;
        if (still && o->tc_valid && o->tc_t > l->phase_t + SETTLE_FRESH_S) {
            int64_t landed = o->tc;
            if (l->learn_ok) {
                /* wound on past the aim (positive) or stopped short of it: the stop lead */
                double over = (l->dir ? 1 : -1) * secs(landed - l->aim);
                double ld = l->lead_s[l->dir] + 0.8 * over / (l->stop_v > 0 ? l->stop_v : wind_v(l));
                l->lead_s[l->dir] = ld < 0 ? 0 : ld > LEAD_MAX_S ? LEAD_MAX_S : ld;
            }
            if (l->hit_end && (l->dir ? landed < l->aim : landed > l->aim)) {
                double d = secs(l->target - landed);
                if (l->dir ? d > 0 : d < -MARVIN_LOCATE_APPROACH_S) {
                    tc_text(l, landed, a, sizeof(a));
                    tc_text(l, l->target, b, sizeof(b));
                    fail(l, l->dir ? "the tape ends at %s, before %s" : "the tape starts at %s, after %s", a, b);
                    return MARVIN_LOCATE_ACT_NONE;
                }
            }
            l->playing = 0;
            return decide(l, o, landed);
        }
        if (o->now - l->phase_t > SETTLE_WAIT_S) {
            /* no TIME CODE when stopped: the pictures will say */
            l->phase = L_PROBE;
            l->phase_t = l->cmd_t = o->now;
            return MARVIN_LOCATE_ACT_PLAY;
        }
        return MARVIN_LOCATE_ACT_NONE;
    }

    case L_PLAYTO: {
        if (o->cmd_failed && !o->cmd_busy) {
            fail(l, "the deck %s %s", o->cmd_fail ? o->cmd_fail : "refused", "PLAY");
            return MARVIN_LOCATE_ACT_NONE;
        }
        if (fresh && o->tc_stream) {
            double d = secs(l->target - o->tc);
            if (d < -2.0 / nominal(l->fps) || d > MARVIN_LOCATE_APPROACH_S + 30) {
                /* already past it (or far off): wind again */
                l->learn_ok = 0;
                l->hit_end = 0;
                l->playing = 0;
                l->phase = L_SETTLE;
                l->phase_t = l->cmd_t = o->now;
                return MARVIN_LOCATE_ACT_STOP;
            }
            /* where the tape is now: the frame's timecode is a moment old */
            double ahead = d - (o->now - o->tc_t);
            if (ahead <= l->pause_lead_s) {
                l->phase = L_PAUSING;
                l->phase_t = l->cmd_t = o->now;
                return MARVIN_LOCATE_ACT_PAUSE;
            }
            return MARVIN_LOCATE_ACT_NONE;
        }
        if (o->now - l->phase_t > 3.0 && o->deck == MARVIN_DECK_STOPPED && !o->cmd_busy &&
            l->last_stream_t > l->phase_t) {
            tc_text(l, l->last_stream_tc, a, sizeof(a));
            tc_text(l, l->target, b, sizeof(b));
            fail(l, "the deck stopped at %s before reaching %s (the end of the tape or of the recording?)", a, b);
            return MARVIN_LOCATE_ACT_NONE;
        }
        if (o->now - (l->last_stream_t > l->phase_t ? l->last_stream_t : l->phase_t) > PROBE_WAIT_S) {
            tc_text(l, l->target, b, sizeof(b));
            fail(l, "no pictures while playing toward %s (blank tape?)%s", b, "");
            return MARVIN_LOCATE_ACT_STOP;
        }
        return MARVIN_LOCATE_ACT_NONE;
    }

    case L_PAUSING:
        if (o->cmd_failed && !o->cmd_busy) {
            fail(l, "the deck %s %s", o->cmd_fail ? o->cmd_fail : "refused", "PAUSE");
            return MARVIN_LOCATE_ACT_NONE;
        }
        if (o->cmd_busy)
            return MARVIN_LOCATE_ACT_NONE;
        if ((o->deck == MARVIN_DECK_PAUSED && o->now - l->phase_t > 0.5) || o->now - l->phase_t > 3.0) {
            l->landed = l->last_stream_tc;
            double err = secs(l->landed - l->target);
            double pl = l->pause_lead_s + 0.8 * err;
            l->pause_lead_s = pl < 0 ? 0 : pl > 1.5 ? 1.5 : pl;
            if (fabs(err) > MARVIN_LOCATE_LAND_MAX_S) {
                tc_text(l, l->landed, a, sizeof(a));
                tc_text(l, l->target, b, sizeof(b));
                fail(l, "the deck paused at %s, not at %s", a, b);
                return MARVIN_LOCATE_ACT_NONE;
            }
            l->status = MARVIN_LOCATE_DONE;
            l->why[0] = 0;
        }
        return MARVIN_LOCATE_ACT_NONE;
    }
    return MARVIN_LOCATE_ACT_NONE;
}
