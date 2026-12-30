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
 * Wait-condition evaluation for the script sequencer (docs/cli.md "Wait
 * conditions"), kept free of the session so it can be unit-tested with made-up
 * observations and a made-up clock.
 *
 * The sequencer feeds it one observation (a few fields of the status
 * snapshot plus "now") per poll, and the tracker remembers what happened
 * between polls: when the last transport command went out, whether the deck
 * moved since, since when it has been standing still, since when there has
 * been no signal.
 */

#ifndef MARVIN_SCRIPT_EVAL_H
#define MARVIN_SCRIPT_EVAL_H

#include "marvin_script.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The deck must stand still this long to count as idle. */
#define MARVIN_SCRIPT_IDLE_STABLE_S 3.0
/* A status poll right after a transport command can still say "stopped": with
 * no motion seen, a deck that stays stopped counts as idle this long after the
 * command (the command was a no-op, e.g. REW at the start of the tape). */
#define MARVIN_SCRIPT_IDLE_NO_MOTION_S 5.0

typedef struct {
    double now;                 /* seconds, any monotonic clock */
    marvin_deck_state_t deck;
    int camera_present;         /* marvin_status_snapshot_t.camera_present: 1, 0, -1 unknown */
    int signal;
    char timecode[16];          /* deck timecode or "" */
    double fps;                 /* frame rate for durations with frames, <= 0 means 25 */
    int capture_active;         /* an open capture has begun writing (its first frame arrived) */
    uint64_t capture_frames;    /* ... and has written this many frames so far (marvin_status_snapshot_t.frames) */
    int tape_end;               /* the deck left PLAY by itself (marvin_status_snapshot_t.deck_left_play) */
} marvin_script_obs_t;

typedef struct {
    /* since the last transport command (cleared when an idle wait completes) */
    int transport_valid;
    marvin_deck_cmd_t transport_cmd;
    double transport_t;
    int motion_seen;
    double still_since;         /* deck stopped/paused continuously since, -1 = not */
    int dir_down;               /* the tape runs backwards (last wind/play command was REW) */
    /* per wait */
    double wait_start;
    double nosig_since;         /* no signal continuously since, -1 = there is signal */
    double sig_since;           /* signal continuously since, -1 = there is none */
    unsigned latched;           /* bit per condition of the wait: met once, stays met */
} marvin_script_track_t;

typedef enum {
    MARVIN_EVAL_PENDING = 0,
    MARVIN_EVAL_MET,
    MARVIN_EVAL_ERROR,          /* deck error: *why says what (exit code 3) */
} marvin_eval_result_t;

void marvin_script_track_init(marvin_script_track_t *t);
/* A transport command was sent at `now`. */
void marvin_script_track_transport(marvin_script_track_t *t, marvin_deck_cmd_t cmd, double now);
/* Feeds an observation (the evaluator does this itself; call it too while
 * waiting for something else, so motion is not missed). */
void marvin_script_track_observe(marvin_script_track_t *t, const marvin_script_obs_t *o);
/* A wait starts: durations and the signal states count from here; latches clear. */
void marvin_script_track_wait_begin(marvin_script_track_t *t, const marvin_script_obs_t *o);

/* Evaluates the conditions of one wait: wait_all = all must be met, else any.
 * Conditions are classed met / pending / failed at this check (wallclock,
 * timecode and captured latch once met; idle, signal and nosignal are states
 * that must hold now). ANY: met beats failed whatever the order, so it fails
 * only when every condition has failed (no camera / no tape fails at once).
 * ALL: one failure fails the wait. *met_mask has a bit per condition: the ones
 * that are met on MET, the failed ones on ERROR. A met idle consumes the
 * transport command (see marvin_script_track_t). */
marvin_eval_result_t marvin_script_eval(const marvin_script_cond_t *conds, int n, int wait_all,
                                        const marvin_script_obs_t *o, marvin_script_track_t *t, unsigned *met_mask,
                                        char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SCRIPT_EVAL_H */
