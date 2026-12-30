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

/*
 * What re-reading damaged places costs, in time and in wear, and so when to go back and how to get from one place to
 * the next. Pure arithmetic on what the deck model (marvin_deckmodel.h) knows. All in seconds; tape in seconds of tape.
 *
 *   A visit: back to one place, re-read it, on from there. Two changes of direction each.
 *   A sweep: hold until several places have come together, back once, then forward over all of them; the good tape between them is
 *   played, searched over or wound over, whichever is cheapest. Two changes of direction in all.
 *
 *   Tape that plays while places are held costs nothing: it has to play anyway.
 *
 *   cost = time + wear, wear = 0.2 x seconds the heads touch tape in retries + 10 x changes of direction + 2 x other changes +
 *   30 x unthreading (STOP, REW, FF). The numbers are guesses: they only decide between plans that take about the same time.
 */

#ifndef MARVIN_RETRYPLAN_H
#define MARVIN_RETRYPLAN_H

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_PLAN_WEAR_HEADS 0.2
#define MARVIN_PLAN_WEAR_TURN 10.0
#define MARVIN_PLAN_WEAR_OTHER 2.0
#define MARVIN_PLAN_WEAR_THREAD 30.0

/* One way of winding: v x real time (0: the deck has none, or it is not to be used); dead: what it costs besides the tape it passes, from
 * the command to the tape moving and from PLAY to the first good picture; preroll: tape read before the place after it. */
typedef struct {
    double v, dead, preroll;
} marvin_plan_way_t;

typedef struct {
    marvin_plan_way_t back, rew, fwd, ff;   /* reverse search, REW, forward search, FF */
    double speed;           /* re-reads play at this (1, slow play 0.33 ...) */
    double change;          /* what going into slow play and back costs, 0 at normal speed */
    double after;           /* good tape read past a place before going on (the anchor; more for slow re-reads) */
    double wear;            /* 1, "gentle on the deck" 3, 0 time only */
} marvin_plan_deck_t;

typedef enum { MARVIN_PLAN_PLAY = 0, MARVIN_PLAN_SEARCH, MARVIN_PLAN_WIND } marvin_plan_how_t;

/* A cost, split. total = time + wear (already multiplied). */
typedef struct {
    double time, wear, total;
} marvin_plan_cost_t;

/* Winding back over dist: by search or by REW (*how), whichever is cheaper. */
marvin_plan_cost_t marvin_plan_back(const marvin_plan_deck_t *d, double dist, marvin_plan_how_t *how);
/* Forward over `gap` seconds of good tape to the next place: PLAY, search or FF (*how). A way that cannot be stopped before the place
 * (gap shorter than its preroll) is no choice. */
marvin_plan_cost_t marvin_plan_pass(const marvin_plan_deck_t *d, double gap, marvin_plan_how_t *how);
/* A visit to one place with `bad` seconds of damage. */
marvin_plan_cost_t marvin_plan_visit(const marvin_plan_deck_t *d, double bad);
/* A sweep over n places with n - 1 gaps between them, `bad` seconds of damage each. */
marvin_plan_cost_t marvin_plan_sweep(const marvin_plan_deck_t *d, const double *gaps, int n, double bad);

/* How much clean tape after the last damaged place to wait for the next one, before going back: the wait (between lo and hi) with the least expected
 * cost. How far off the next place is, is taken to be like the last n distances (gaps[]; the newest last), but not quite; the fewer are known, the
 * more it can be anything from half a second to an hour. A place that comes while it waits is read in the same sweep; tape waited for in vain has
 * to be passed twice more. lo where there is no way back. */
double marvin_plan_hold(const marvin_plan_deck_t *d, const double *gaps, int n, double bad, double lo, double hi);

/* The same, and what it was chosen for: the expected cost of the wait, and of going back after lo. Both 0 where there was nothing to choose. */
typedef struct {
    double cost, at_once;
} marvin_plan_wait_t;
double marvin_plan_hold_why(const marvin_plan_deck_t *d, const double *gaps, int n, double bad, double lo, double hi, marvin_plan_wait_t *why);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_RETRYPLAN_H */
