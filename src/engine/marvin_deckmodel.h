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
 * What is known about a deck, and where its tape is. Hardware-free; marvin_retry tells it every command and everything seen.
 *
 *   Every command makes a prediction: when the tape begins to move, how fast it goes, how far it runs on after PLAY, when pictures come. Each
 *   number is an estimate with a spread and a count, kept for each way of winding, and starts wide. What comes is compared with it; the
 *   difference (the miss) widens the spread at once, and landings that come close narrow it slowly. So a quirk nobody has seen yet needs no code
 *   of its own: the next plan is made with what the last one taught.
 *
 *   Without any position while it winds, one wind still gives a pair (time from the command to PLAY, tape wound): d = v * (T - dead).
 *
 *   REW and FF have no one speed. Measured on three decks (2026-12-31, docs/tested-players.md): they get up to speed within 3 to 10 s, and slow down
 *   towards the end of the tape they are winding to, not away from one: a DSR-1500 from 128x to 7x over the last minute and a half, an HDR-HC1E
 *   from 41x to 27x over the last 20 min. And how far the deck runs on after PLAY goes with the speed it had then: 60 s of tape from 128x, 8 s from 33x, 2 s
 *   from 10x. So: where places are seen, the speed is that of the last second; the run-on is that of winds that ended at such a speed; and what was
 *   seen is kept as a profile (marvin_dm_profile_t), for winds without places. One profile for both: ahead[] is by the distance to the end ahead.
 *
 *   Speeds and distances that are kept are of the tape (s of tape recorded in SP), for a tape in LP passes 1.5 times as fast by its timecode, one in
 *   DVCAM only 0.67 times (marvin_dm_t.tape_x). Positions and what the functions return are tape seconds as recorded.
 *
 *   Positions are tape seconds since the capture's start (marvin_tapemap.h). Between two known places the tape is where the speed says. One
 *   limit holds whatever the deck reports: told to wind back, it is not further on than if it had played on (marvin_dm_limit()).
 */

#ifndef MARVIN_DECKMODEL_H
#define MARVIN_DECKMODEL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The ways of winding: reverse search and forward search with one of 7 operands (0 the fastest), REW, FF, and the deck's own search to a place
 * (a cue: it winds there by itself and pauses on it; back or forward). */
#define MARVIN_DM_OPS 7
#define MARVIN_DM_BACK 0
#define MARVIN_DM_FWD MARVIN_DM_OPS
#define MARVIN_DM_REW (2 * MARVIN_DM_OPS)
#define MARVIN_DM_FF (2 * MARVIN_DM_OPS + 1)
#define MARVIN_DM_CUE_BACK (2 * MARVIN_DM_OPS + 2)
#define MARVIN_DM_CUE_FWD (2 * MARVIN_DM_OPS + 3)
#define MARVIN_DM_WAYS (2 * MARVIN_DM_OPS + 4)

typedef struct {
    double mean, spread;    /* spread: how far off it was, at most lately */
    int n;                  /* how often measured, 0 never */
} marvin_dm_est_t;

/* One more measurement. The mean follows by 0.4; the spread widens to a miss at once, and narrows by 30 %. */
void marvin_dm_learn(marvin_dm_est_t *e, double x);

#define MARVIN_DM_PAIRS 8
#define MARVIN_DM_SLOW 7

/* How the speed of REW and FF changes, as shares of the full one. */
#define MARVIN_DM_UPS 5
#define MARVIN_DM_NEARS 8
typedef struct {
    marvin_dm_est_t up[MARVIN_DM_UPS];      /* since the tape moved: up to 1.5, 3, 5, 8, 12 s */
    marvin_dm_est_t ahead[MARVIN_DM_NEARS];  /* to the end ahead: up to 10, 20, 40 ... 1280 s of tape */
} marvin_dm_profile_t;

typedef struct {
    int ok;                 /* 1 works, 0 not tried, -1 failed: not used in this capture any more */
    int failed_before;      /* in an earlier capture (told in the log) */
    marvin_dm_est_t v;      /* x real time */
    marvin_dm_est_t start;  /* s from the command until the tape was seen moving */
    marvin_dm_est_t run_on; /* s of tape from PLAY until it plays, in the direction of the wind; may be negative */
    marvin_dm_est_t play;   /* s from PLAY to the first picture of the tape */
    marvin_dm_est_t miss;   /* where it landed against where it was expected, s of tape (its spread makes the preroll) */
    double pair_t[MARVIN_DM_PAIRS], pair_d[MARVIN_DM_PAIRS];  /* blind winds: s until PLAY, s of tape */
    int pairs;              /* ever; the last MARVIN_DM_PAIRS are kept */
    double run_v[MARVIN_DM_PAIRS], run_d[MARVIN_DM_PAIRS];    /* winds with places: the speed at PLAY, and how far it ran on */
    int runs;
} marvin_dm_way_t;

/* The sources of a position. */
typedef enum { MARVIN_DM_BY_TIME = 0, MARVIN_DM_BY_PICTURE, MARVIN_DM_BY_TIMECODE, MARVIN_DM_BY_TRACK, MARVIN_DM_SOURCES } marvin_dm_source_t;
const char *marvin_dm_source_name(marvin_dm_source_t s);

/* What else is known of a deck: not for the model, but kept and dropped with the rest. 0: not known. */
typedef struct {
    double slow_speed[MARVIN_DM_SLOW];  /* slow forward 1 .. 6 and slowest, x real time */
    int slow_best;              /* the one that read best last (which one does depends on the tape: only the first to try), 1 .. MARVIN_DM_SLOW */
    int slow_from_play;         /* it starts slow play only from PLAY, not from stop */
    int stop_first;             /* PLAY alone does not end a wind: STOP (1) or PAUSE (2) has to go before */
    int probed;                 /* what it said it can do: */
    int eject, slow_play;       /* 1 yes, 0 no */
    unsigned speed_missing;     /* marvin_status_snapshot_t.deck_speed_missing */
} marvin_dm_other_t;

/* What is kept from one capture to the next for the same camera, also in a file (marvin_camstore.h). */
typedef struct {
    marvin_dm_way_t way[MARVIN_DM_WAYS];
    marvin_dm_profile_t profile[2];     /* REW, FF. ahead[] of one stands in for the other's until that is measured */
    marvin_dm_est_t tc_lag;     /* how old a TIME CODE answer is, s */
    marvin_dm_est_t slow_move;  /* s of tape from the command for slow play until it plays slowly */
    marvin_dm_est_t back_move;  /* ... from PLAY then until it is at normal speed */
    /* How much tape it has to play before a damaged place for the read to mend it (the lead-in, s), 0: not known yet. Brought down while re-reads
     * mend, up again where one did not and one with a longer lead-in did */
    double lead, lead_short;    /* aimed at; the longest that was too short lately (0: none) */
    int lead_n;                 /* mended with about that much, in a row */
    marvin_dm_other_t other;
} marvin_dm_learned_t;

typedef struct {
    marvin_dm_learned_t l;
    int unproven;               /* l is from a file: so many landings have to agree with it yet. One far off instead: another deck, or one
                                 * that has changed, and all of l is measured afresh (discarded) */
    int discarded;              /* the last landing did that */
    int distrust[MARVIN_DM_SOURCES];  /* contradicted by so many landings: from 2 on not used for positions */
    /* the wind running, or the last one */
    int way;                    /* -1 none yet */
    int winding, played;        /* the wind command / the PLAY after it went out */
    double cmd_t, from;         /* when, and where the deck was */
    double moving_t;            /* the tape was seen moving then, 0 not yet */
    double moving_gone;         /* ... so much tape from where it began: much, where it came out of tape that tells no place */
    double began_t;             /* the pictures of the play before stopped then (they had gone on after the command), 0 not */
    double play_t;
    int fixes;                  /* places seen in this wind */
    double fix_t, fix_pos;      /* the last */
    double fix0_t, fix0_pos;    /* the one the speed is measured from */
    marvin_dm_source_t fix_src;
    double play_pos;            /* where the deck was at PLAY, if places were seen (play_known) */
    int play_known;
    double expect;              /* where it is expected to land */
    double was_v;               /* the speed known before this wind, 0 none */
    marvin_dm_est_t seen_v;     /* the speed as seen in this wind */
    double cue_to;              /* a cue: where it was told to go */
    int measured;               /* ... on measured numbers: the landing says how far off they are */
    double now_v, now_v_t;      /* the speed over the last half second or so of places, 0 none */
    int steady;                 /* it was about the same before that: what a landing teaches from it holds for other winds */
    double play_v;              /* ... at PLAY */
    double top_v;               /* the fastest in this wind */
    double tape_x;              /* s of SP tape in a second of this recording: LP 0.67, DVCAM 1.5; 1 when not known (tape_known) */
    int tape_known;
    int end_known[2];           /* where the tape starts / ends: */
    double end_pos[2];
#define MARVIN_DM_TRAIL 64
    double trail_x[MARVIN_DM_TRAIL], trail_v[MARVIN_DM_TRAIL];  /* speeds seen since then on the way to an end not known yet (marvin_dm_tape_end()) */
    int trail_n, trail_way;
    /* for the log only: the places seen in this wind (thinned out where there are many), and those that were not believed */
#define MARVIN_DM_LOGGED 20
    double log_t[MARVIN_DM_LOGGED], log_x[MARVIN_DM_LOGGED], log_step;  /* s after the command, s of tape; at least log_step s apart */
    marvin_dm_source_t log_src[MARVIN_DM_LOGGED];
    int log_n;
    int strays;
    double stray_x;             /* the last of them */
    marvin_dm_source_t stray_src;
} marvin_dm_t;

void marvin_dm_init(marvin_dm_t *m);
/* For the next capture: what failed is tried once more. */
void marvin_dm_carry_over(marvin_dm_learned_t *l);
/* Landings that have to agree with what a file says before it is taken for this deck's. */
#define MARVIN_DM_UNPROVEN 2

/* -1 for ways back, 1 forward */
int marvin_dm_dir(int way);
int marvin_dm_is_cue(int way);
/* The recording's tape speed (tape_x), from its track numbers. */
void marvin_dm_tape(marvin_dm_t *m, double tape_x);
/* The tape's start (end 0) or its end (1) is at pos: reached, or the capture began there. What the winds until now showed is put into the profile. */
void marvin_dm_tape_end(marvin_dm_t *m, int end, double pos);
/* The speed: measured, or a cautious guess (*guess set). Too low a guess winds too far for a blind wind back, too high too short. */
double marvin_dm_speed(const marvin_dm_t *m, int way, int *guess);
/* The longest it may take from the command until the tape is seen moving (7 s until measured). */
double marvin_dm_start_max(const marvin_dm_t *m, int way);
/* What a wind costs besides the tape it passes: start, PLAY to picture, and the tape it runs on for. */
double marvin_dm_dead(const marvin_dm_t *m, int way);
#define MARVIN_DM_LEAD_MIN_S 0.5
#define MARVIN_DM_LEAD_S 1.5        /* until it is known */
double marvin_dm_lead(const marvin_dm_learned_t *l);
/* A whole REW to the tape's start was watched (marvin_rewlearn.h), before any wind of a retry: speeds of the tape, in the order they were seen. */
typedef struct {
    double v;
    double since;               /* s since the tape moved, < 0 not known */
    double left;                /* s of SP tape to its start, < 0 not known */
} marvin_dm_wound_t;
/* full: the fastest it kept up, for full_s. start: s from the command until it moved, < 0 not seen. sure: the speeds are of the tape, whatever speed
 * it was recorded at. */
void marvin_dm_rewound(marvin_dm_learned_t *l, double full, double full_s, double start, int sure, const marvin_dm_wound_t *w, int n);
/* For the log: how the speed of REW or FF changes, and how far this way runs on from which speed; "" when nothing was measured. */
const char *marvin_dm_profile_text(const marvin_dm_learned_t *l, int way, char *out, size_t cap);
const char *marvin_dm_run_text(const marvin_dm_learned_t *l, int way, char *out, size_t cap);
/* A re-read that had `had` s of tape before the place mended it. too_short > 0: one with only that much did not, shortly before. */
void marvin_dm_lead_mended(marvin_dm_learned_t *l, double had, double too_short);
/* The least tape that this way winds: PLAY is not sent before the tape was seen moving, and then the deck runs on. */
double marvin_dm_least(const marvin_dm_t *m, int way);
/* How far before the aim to land (s of tape): the lead-in and twice how far landings are off; 3 s (search) and 6 s (REW, FF) until measured. */
double marvin_dm_preroll(const marvin_dm_t *m, int way);

/* The command to wind went out, with the deck at `from`. */
void marvin_dm_wind(marvin_dm_t *m, double now, int way, double from);
/* A cue goes to this place. */
void marvin_dm_cue(marvin_dm_t *m, double to);
/* The deck was at pos at time t (<= now), says src. The first place clearly in the direction of the wind shows that the tape moves. Returns 1 when
 * it was used, 0 when it cannot be (a place the deck cannot have reached, a source not trusted). */
int marvin_dm_seen(marvin_dm_t *m, double now, double t, double pos, marvin_dm_source_t src);
/* The deck had played on after the command, and its pictures stopped at time t: it begins to wind now. Nothing tells the place, but the time of a blind
 * wind counts from here. */
void marvin_dm_began(marvin_dm_t *m, double t);
/* Whether the tape was seen moving in this wind. */
int marvin_dm_moving(const marvin_dm_t *m);
/* Where the deck is now, give or take *err; the source that told last. */
double marvin_dm_where(const marvin_dm_t *m, double now, double *err, marvin_dm_source_t *src);
/* Not further on than this (after a wind back); after a wind forward: not further back. */
double marvin_dm_limit(const marvin_dm_t *m, double now);
/* Whether PLAY has to go out now to land at `aim`. */
int marvin_dm_play_due(const marvin_dm_t *m, double now, double aim);
/* PLAY went out. */
void marvin_dm_play(marvin_dm_t *m, double now);
/* The tape plays since time t, from pos on. Learns all it can; returns the miss (landing - expected, s of tape). way_ok: 0 when the deck was not where the
 * wind should have taken it because the wind did not happen at all. learn_run_on 0: PLAY was not what ended the wind (the tape's start). */
double marvin_dm_landed(marvin_dm_t *m, double t, double pos, int learn_run_on);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DECKMODEL_H */
