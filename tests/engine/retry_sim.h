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

/* The simulated tape and deck of the retry tests (test_marvin_retry.c, test_marvin_retry_decks.c): a tape of numbered DV frames /
 * HDV pictures with damage that goes away on a re-read (dirt) or stays (a crease), frames lost in transit, and a deck that
 * is a state machine (stop, play, slow, reverse search, REW, forward search, FF, pause) with delays and quirks. */

#ifndef RETRY_SIM_H
#define RETRY_SIM_H

#include "marvin_playdir.h"
#include "marvin_retry.h"
#include "marvin_retry_priv.h"  /* (read only: where the engine aims) */
#include "dv_error.h"
#include "dv_audio.h"
#include "dv_subcode.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
static int g_quiet;                 /* CHECK does not print: the first one is kept in g_check_msg */
static int g_checks;
static const char *g_check_msg;
static void check_failed(const char *file, int line, const char *msg)
{
    if (!g_checks++)
        g_check_msg = msg;
    if (!g_quiet)
        printf("FAIL %s:%d: %s\n", file, line, msg);
    g_failures++;
}
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond))                                                         \
            check_failed(__FILE__, __LINE__, msg);                           \
    } while (0)

#define FPS 25.0
#define NSEQ 12
#define FRAME_LEN (NSEQ * DV_SEQ_SIZE)
#define KEY_BASE 90000   /* timecode 01:00:00:00 at 25 fps */
#define GOP 12
#define VPID 0x810

#define REC_MAX 8
enum { DECK_STOP, DECK_PLAY, DECK_REW, DECK_SEARCH, DECK_FWD, DECK_FF, DECK_PAUSE, DECK_MODES };

/* A measured deck's search: [0] back, [1] forward; by the operand, 0 the fastest (marvin_retry_search_op()) to 6 */
typedef struct {
    double rate[2][7];                  /* of the tape, x SP play; 0: the operand is taken and it plays on */
    double move_lo[2][7], move_hi[2][7];        /* from the command until the tape moves, s */
    double run_s[2][7];                 /* runs on after PLAY, s of tape */
    double pic_lo[2][7], pic_hi[2][7];  /* from that PLAY to the picture */
} search_tab_t;

enum { CUE_EXACT, CUE_OFF, CUE_OTHER, CUE_REFUSE, CUE_STOPS };

typedef struct {
    int n;
    int hdv;
    unsigned char *perm;    /* damaged on every read */
    int *trans;             /* damaged on the first trans[k] reads */
    unsigned char *lost1;   /* lost in transit on the first read; 2: on every read */
    unsigned char *notc;    /* timecode unreadable when damaged */
    unsigned char *notc2;   /* timecode unreadable on every read after the first */
    int *reads;
    unsigned char *got;         /* it reached the engine at least once */
    double rate;            /* wind speed, x real time */
    int tc_wind;            /* TIME CODE answers while winding */
    int ignore_rew;         /* the deck refuses REW */
    int stale;              /* after PLAY the deck first sends the last frame it showed again */
    /* reverse search (PLAY with a FAST REVERSE operand): search_rate 0 = refused (NOT
     * IMPLEMENTED); else the operands from marvin_retry_search_op(search_from) on are taken */
    double search_rate;
    int search_from;
    int search_pics;        /* sends pictures (with their timecode) while it searches */
    int search_ignored;     /* accepts the search but plays on forward */
    double coast_s;         /* after PLAY from winding / searching it winds on this long */
    double search_delay_s;  /* from PLAY to searching back it stands this long, sending nothing
                               (the Canon ZR85: about 3 s IN_TRANSITION) */
    int ignore_search_play;     /* this many PLAYs sent while it searches go unanswered, and it
                                   searches on (the NV-GS17 of 2026-12-18) */
    /* edges of recordings */
    int key_jump_at, key_jump;  /* from this frame on the timecode jumps by key_jump frames */
    enum { CLOCK_RUNS, CLOCK_NOW, CLOCK_STUCK, CLOCK_RESETS, CLOCK_NONE } clock;    /* the DV recording clock: the camera's; the time of day, not the
                                   tape's; always the same; the same again at the start of every recording (its battery is empty); none */
    int clock_reset_at;         /* ... it starts again at this frame, while the timecode goes on */
    int clock_jump_at;          /* from this frame on the DV recording clock is an hour later */
    int garble_at;              /* this frame's timecode is garbage on its first read */
    int grow;                   /* the end of the recording: partial frames after the last one,
                                   damaged, grow more each time the end is read */
    int extra;
    /* slow re-reads (marvin_retry_cfg_t.slow) */
    unsigned char *slow_only;   /* damaged on every read at normal speed, clean in slow play */
    double slow_rate;           /* the slow speed, x real time */
    int slow_skip;              /* frames the deck skips as it changes its speed, either way */
    double trial_s;             /* the slow mode is looked for this long (0: known), its first half in a mode
                                   that damages every frame */
    int sound;                  /* 48 kHz sound, each frame's own; 1 noise, 2 silence. In slow play it comes late
                                   (late[]), slow_only damages it too */
    int late[2];
    int mute_at, mute_n;        /* so many frames from there on are silent, */
    int mute_reads;             /* ... on the first so many reads */
    /* the deck's slow modes (marvin_retry_set_slow_modes()): 0 in modes: none told */
    int modes;
    double mode_rate[MARVIN_RETRY_SLOW_MODES];  /* < 0: refused */
    int mode_known;             /* the speeds are known from the start, else once a mode played */
    int reenc;                  /* the camera re-encodes: every video block of every frame STA 14 */
    int conceal;                /* frames of STA 14 only the deck sends as it leaves PLAY for a wind, and as it changes speed */
    int conceal_play;           /* ... and as it starts to play after a wind (Canon MV890: about a second) */
    double run_on, run_on_young;    /* s of tape it winds on after PLAY; the same from a wind begun less than 0.3 s ago */
    double slow_delay_s;        /* from the command until the speed changes */
    /* dropouts at normal speed: drop_len frames of the tape from each of drop_at on come as drop_n, all damaged, that show old
     * timecodes and pictures. drop_kind 0: the one before, now and then a right one, and the second one of the dropout at
     * its end; 1: none; 2: of anywhere; 3: the tape slips, one is repeated or skipped now and then (NV-GS17) */
    int drop_at[4], drop_len, drop_n, drop_kind;
    int drop_once;              /* only on the first read */
    int slow_tape;              /* the tape as a whole plays in the mode found (cfg.slow 0) */
    unsigned char *needs;       /* damaged unless read in this mode or a later one */
    double tc_lag;              /* its TIME CODE answers are of this long ago (Canon HV10: 1 to 3 s) */
    int early_state;            /* its TRANSPORT STATE says that it searches back before the tape moves (search_delay_s) */
    int plays_on;               /* it plays on during search_delay_s (else it stands, sending nothing) */
    double play_delay_s;        /* from PLAY to the first picture; 0: PLAY_DELAY_S */
    int trick_dts;              /* the DTS of search pictures: 0 runs on, 1 starts at 0, 2 starts at 0 with PLAY (HV10) */
    int trick;                  /* HDV: while it winds back, and until it plays again, the deck sends search pictures whose
                                   DTS runs on from the last one played (Sony HDR-HC1E) */
    int fresh;                  /* HDV: the data of a picture are others on every read */
    int misread_at;             /* HDV: the first read has other data in the GOP from this picture on, and no sign of damage (0: none) */
    int no_tc;                  /* never answers TIME CODE */
    int play_unanswered;        /* PLAY after a wind works, but its answer never comes: told 3 s later */
    int tc_session;             /* TIME CODE as the session asks for it: every 0.4 s while a retry winds, else only for HDV without gop_tc */
    int gop_tc;                 /* HDV: the stream has the tape's timecode */
    int says_winding;           /* its TRANSPORT STATE says that it winds back, a second late */
    int says_stopped;           /* its TRANSPORT STATE says that it is stopped while it plays (NV-GS17) */
    int stuck_play;             /* so many PLAYs are taken but the deck shows search pictures for 60 s more */

    int quit_at;                /* it stops by itself, once, as it reads this frame for the second time */
    double slow_pause_s;        /* it pauses by itself, once, after so long in slow play (0: never) */

    /* ---- the knobs of the random decks (test_marvin_retry_decks.c); all 0: off, and the deck behaves as above ---- */
    int strict;                 /* stricter physics and checks: DV search pictures are put together from several frames, the
                                   capture ends when the deck stays silent, a stale frame comes only if the deck plays again */
    int start;                  /* the capture begins at this frame, not at the tape's start */
    unsigned char *blank;       /* blank tape: nothing comes, no TIME CODE */
    unsigned char *still;       /* DV: a still (black) picture: all of them alike but for one block */
    int nrec;                   /* recordings: TIME CODE (and the DV key) starts at 00:00:00:00 in each */
    int rec_at[REC_MAX];        /* where they begin (the first at 0) */
    int64_t rec_dts[REC_MAX];   /* HDV: the camera's clock at its beginning */
    int tc_counter;             /* TIME CODE is a plain tape counter */
    double tc_freeze_s;         /* TIME CODE stays at what it said then (0: never) */
    double deliver_s;           /* frames reach the engine this long after the deck sent them (0: DELIVERY_S) */
    double tdelay[DECK_MODES][DECK_MODES];  /* more seconds from one mode to another */
    double ramp_s;              /* winds and searches reach their speed after this */
    double fwd_rate, ff_rate;   /* forward search / FF speed (0: search_rate / rate) */
    int no_fwd, no_ff, no_pause;    /* refused */
    int no_state;               /* does not answer TRANSPORT STATE */
    double ignore_p;            /* a command is accepted and ignored */
    double late_p, late_s;      /* ... taken late, by up to late_s */
    double self_p;              /* per second while the engine is busy with it: stops, pauses, leaves search or slow by itself */
    double reset_p;             /* per wind: a bus reset in it, the command lost or not */
    int dead_after_wind;        /* takes nothing at all any more after this many wind commands */
    int sticky_wind;            /* 1: PLAY does not end a wind, STOP does; 2: only PAUSE does */
    int search_plays;           /* bit i: the i-th search operand is accepted but plays on */
    int play_refused_wind;      /* PLAY straight from winding is refused */
    double max_s;               /* the run is given up after this (0: 2000) */
    unsigned seed;              /* for the chances above */
    int64_t dts_add;            /* HDV: added to the tape's DTS (33 bits: it wraps somewhere in the tape) */
    double move_loss_p;         /* within a second or two of a command or a change of mode, this many of the units that came
                                   before are lost in transit (marvin_retry_lost()) */
    int mess_at, mess_n;        /* DV: tape the deck cannot read (HDV on a DV deck): every frame damaged on every read, its timecode missing or one of a
                                   few frames ago, differently on every read */
    int freeze;                 /* where it has nothing to read (stopped, blank tape in PLAY, after the last recording) the deck goes on sending one
                                   picture with the timecode of the last frame read (Sony DSR deck: when stopped): 1 that frame, 2 colour bars, 3 colour
                                   bars without a timecode. Taken from the engine as the session does it (marvin_playdir) */
    double end_rewind_s;        /* the camera rewinds by itself, this long after the tape's end, and stops at the start; the
                                   session keeps its pictures out, so nothing comes (0: it plays on) */

    /* ---- the cassette ("place" decks). cass_s 0: none, the tape ends where its frames do and winds at one speed. Tape is measured in
     * seconds at SP speed (s of tape); wind speeds are of the tape, so x real time they differ by recording mode ---- */
    double cass_s;              /* its length */
    double place_s;             /* frame 0 is so far from its start; after the last frame it is blank */
    int front;                  /* so many frames before frame 0 are recorded too, numbered -1, -2, ... (tape_front()): of the same recording, or,
                                   with nrec, of an earlier one from 00:00:00:00 on. What is before them is blank */
    double per_s;               /* s of tape for a second of the recording: SP 1, LP 1/1.5, DVCAM 1.5 */
    int zone_ends;              /* REW and FF are slower near the start (1), the end (2) of the tape */
    int zone_steps;             /* 0: a ramp, else so many steps */
    int zone_nearing;           /* only on the way to that end, not away from it */
    double zone_s, zone_min;    /* within so much tape; down to this share of the speed */
    double slope[2];            /* FF, REW: the speed changes by this share from the tape's start to its end, the middle as set */
    int up_n;                   /* a wind starts in steps: */
    double up_s[2], up_f[2];    /* until so long after the tape moved, at this share of the speed (Canon MV890, HV10: 3 s at 12x, then 30x) */
    /* other shapes of the slowing near the ends, by the distance to the end the tape nears, in s of tape */
    double crawl_s, crawl_min;  /* (> 0) a crawl at this share within so much tape; above it down from the full speed at zone_s to zone_min, held
                                   for the last 20 s before the crawl (Sony DSR-1500) */
    const double (*curve)[2];   /* (NULL: none) a measured shape: {distance, share}, the distance rising, linear between them, 1 past the last one */
    int curve_n;
    /* the recording mode changes inside the tape (SP / LP): from frame mix_at on per_s is per2 and the tracks a frame atn_step2 (0: no change) */
    int mix_at;
    double per2;
    int atn_step2;
    /* REW and FF run on after PLAY by the speed v they then have: v * tau + v^2 * c, s of tape at v times SP speed ([0] REW, [1] FF; tau 0: run_on
     * as for a search) */
    double run_tau[2], run_c[2], run_jit[2];    /* ... each time by up to this share more or less */
    double run_young_s;         /* (> 0) from the slow start of a wind (up_s[0]) so much instead (Canon MV890) */
    double run_zone_s;          /* (> 0) from the slow tape near an end */
    double run_search_jit;      /* run_on after a search: by up to this share more or less */
    double play_delay_hi;       /* (> 0) after a wind the picture comes after play_delay_s to this */
    double play_delay_near;     /* (> 0) ... within 30 s of the tape's start after this */
    int conceal_search;         /* conceal_play only after a search, not after REW / FF */
    double end_back_s;          /* FF that gets to the tape's end winds back for this long, then stops (Sony DSR-1500) */
    /* what it says on blank tape. BLANK_NOTHING: no TIME CODE, no track number. BLANK_HELD: both stay at what they were as the tape left the
     * recording; stopped there it may say a place of long ago, until the tape moves (Sony DSR-1500). BLANK_ZERO: number 0 with flag 0, no TIME
     * CODE (Sony HDR-HC1E). BLANK_GUESS: no TIME CODE, a number with flag 0 from blank_over too high that counts at 1.5 times the tape's rate
     * (Canon MV890) */
    enum { BLANK_NOTHING, BLANK_HELD, BLANK_ZERO, BLANK_GUESS } blank_says;
    double blank_over;

    /* ---- the absolute track number. On the tape, so it belongs to the frame ---- */
    int atn_step;               /* tracks a frame: SP 12 (300/s), LP 8, DVCAM 18; 0: the tape has none */
    int atn_frames, atn_deck;   /* it is in the DV frames; the deck answers ABSOLUTE TRACK NUMBER */
    int64_t atn_base[REC_MAX];  /* the number at the beginning of each recording ... */
    int atn_bf[REC_MAX];        /* ... and its flag: 1 = no discontinuity since the tape's start, or so it says */
    int atn_const;              /* all are atn_base[0] */
    double atn_junk_p;          /* now and then one is garbage */
    double atn_lag;             /* the deck's answer is of this long ago */
    int atn_off;                /* added to every number on the tape (a leader; negative: the first ones wrap) */
    int atn_no_bf;              /* the flag is 0 all through, though the numbers are right (a DVCAM tape of the Sony DSR-1500) */
    double atn_freeze_s;        /* ... and stays at what it said then (0: never) */
    int atn_play_only;          /* ... and there is none while it winds or searches */

    int ntsc;                   /* 30000/1001 frames a second (HDV: DTS steps of 3003; TIME CODE counted at 30), else 25 */
    const search_tab_t *ops;    /* (NULL: search_rate, fwd_rate and the rest as above) */
    int search_sta14;           /* DV search pictures: every video block STA 14, the deck encoded them (Sony DSR-1500) ... */
    double search_atn_lost;     /* ... and so many of them have no track number */
    int freeze_paused;          /* freeze: only when stopped or paused, not on blank tape in PLAY */

    /* ---- it goes to a place by itself (MARVIN_RETRY_ACT_CUE): a search at 128x, slower near the tape's start, with search pictures; the last
     * 1.6 s at play speed, clean; then paused on the frame, which it repeats until PLAY. The command is answered on arrival; after CUE_WAIT_S it
     * counts as unanswered, and the deck goes on. No polls are answered until then ---- */
    int cue_kinds;              /* MARVIN_RETRY_CUE_TC | MARVIN_RETRY_CUE_TRACK; 0: it cannot */
    int cue_fault;              /* CUE_* */
    double cue_off_s;           /* CUE_OFF: lands so far off, always */
    int cue_other_first;        /* CUE_OTHER, with a value that is on the tape more than once: another of its places; the nearest (0) or the first
                                   the way it searches (1) */
    int cue_silent;             /* CUE_REFUSE: it takes the command and does nothing, else it refuses it */

    /* ---- how much tape it has to have played since it began to (after a wind, a cue, a pause, a stop) before a re-read mends a dirty frame.
     * Read earlier it stays damaged, and the read does not count (0: none) */
    double lead_s;
    int lead_after_conceal;     /* counted from the last frame concealed as it began to play (Canon MV890) */
} tape_t;

#define TAPE_SLACK 512          /* frames after the tape's end (grow) */

static double tfps(const tape_t *t) { return t->ntsc ? 30000.0 / 1001 : FPS; }
static int dts_step(const tape_t *t) { return t->ntsc ? 3003 : 3600; }

static int tape_rec(const tape_t *t, int k)
{
    int i = 0;
    while (i + 1 < t->nrec && k >= t->rec_at[i + 1])
        i++;
    return i;
}

#define DAY (INT64_C(24) * 3600 * 25)
static int64_t tape_key(const tape_t *t, int k)
{
    if (k < 0)
        return t->nrec ? k + t->front : (KEY_BASE + k + DAY) % DAY;
    if (t->nrec)
        return k - t->rec_at[tape_rec(t, k)];
    return KEY_BASE + k + (t->key_jump_at && k >= t->key_jump_at ? t->key_jump : 0);
}

static int64_t tape_clock(const tape_t *t, int k, double now)
{
    const int rec = k < 0 && t->nrec ? -1 : tape_rec(t, k), reset = t->clock_reset_at && k >= t->clock_reset_at;
    if (t->clock == CLOCK_STUCK)
        return 1000000;
    if (t->clock == CLOCK_RESETS || reset)
        return 1000000 + (k - (reset ? t->clock_reset_at : rec < 0 ? -t->front : t->nrec ? t->rec_at[rec] : 0)) / 25;
    return 1000000 + (t->clock == CLOCK_NOW ? (int)now : k / 25) + (t->clock_jump_at && k >= t->clock_jump_at ? 3600 : 0) + (int64_t)rec * 86400;
}

#define DTS_BASE (INT64_C(90000) * 5000)   /* the camera's clock at the tape's start */
#define JUNK 100000            /* the number of a search picture (tape_t.trick): never to come out */

#define DTS_MASK ((INT64_C(1) << 33) - 1)
static int64_t hdv_dts(const tape_t *t, int k)
{
    int64_t v = DTS_BASE + (int64_t)k * dts_step(t);
    if (t->nrec && k >= 0) {
        const int i = tape_rec(t, k);
        v = t->rec_dts[i] + (int64_t)(k - t->rec_at[i]) * dts_step(t);
    }
    return (v + t->dts_add) & DTS_MASK;
}

/* ---- the cassette */

static double tape_per(const tape_t *t, double p) { return t->mix_at && p >= t->mix_at ? t->per2 : t->per_s; }

/* Where on the cassette frame p is, s of tape from its start. */
static double tape_x(const tape_t *t, double p)
{
    double x = t->place_s + p / tfps(t) * t->per_s;
    if (t->mix_at && p > t->mix_at)
        x += (p - t->mix_at) / tfps(t) * (t->per2 - t->per_s);
    return x;
}

static double tape_first(const tape_t *t) { return t->cass_s > 0 ? -t->place_s / t->per_s * tfps(t) : 0; }
/* (what a re-read finds after the end grows: there is always some blank after it) */
#define BLANK_MIN_S 3.5
static double tape_last(const tape_t *t)
{
    const double end = t->n + t->extra;
    double last = (t->cass_s - t->place_s) / t->per_s * tfps(t);
    if (t->mix_at)
        last = t->mix_at + (t->cass_s - tape_x(t, t->mix_at)) / t->per2 * tfps(t);
    return t->cass_s > 0 ? fmax(end + BLANK_MIN_S * tfps(t), last) : end;
}

/* The speed of REW / FF at frame p, `since` seconds after the tape moved, against the middle speed at SP. */
static double wind_factor(const tape_t *t, double p, int back, double since)
{
    const double x = tape_x(t, p);
    double f = 1;
    for (int end = 0; end < 2; end++) {
        const double dist = fmax(0, end ? t->cass_s - x : x);
        const double off = dist / (t->zone_s > 0 ? t->zone_s : 1);     /* 0 at the end, 1 where the zone begins */
        if (!(t->zone_ends >> end & 1) || off >= 1 || (t->zone_nearing && back == end))
            continue;
        if (t->curve_n) {
            const double (*c)[2] = t->curve;
            int i = 0;
            while (i < t->curve_n && dist >= c[i][0])
                i++;
            const double share = i == 0 ? c[0][1] : i == t->curve_n ? 1 : c[i - 1][1] + (c[i][1] - c[i - 1][1]) * (dist - c[i - 1][0]) / (c[i][0] - c[i - 1][0]);
            f = fmin(f, share);
        } else if (t->crawl_s > 0) {
            const double hold = t->crawl_s + 20, up = fmin(1, fmax(0, (dist - hold) / fmax(1, t->zone_s - hold)));
            f = fmin(f, dist < t->crawl_s ? t->crawl_min : t->zone_min + (1 - t->zone_min) * up);
        } else {
            const double deep = t->zone_steps ? ceil((1 - off) * t->zone_steps) / t->zone_steps : 1 - off;
            f = fmin(f, 1 - (1 - t->zone_min) * deep);
        }
    }
    for (int i = t->up_n - 1; i >= 0; i--)
        if (since < t->up_s[i])
            f = fmin(f, t->up_f[i]);
    return f * (1 + t->slope[back] * (x / t->cass_s - 0.5)) / tape_per(t, p);
}

/* ---- the absolute track number */

#define ATN_NONE (-1)       /* no information: all ones on the tape */
#define ATN_MASK 0x7fffff

static int tape_step(const tape_t *t, int k) { return t->mix_at && k >= t->mix_at ? t->atn_step2 : t->atn_step; }
/* The tracks from frame 0 to frame k. */
static int64_t tape_tracks(const tape_t *t, int k)
{
    return (int64_t)k * t->atn_step + (t->mix_at && k > t->mix_at ? (int64_t)(k - t->mix_at) * (t->atn_step2 - t->atn_step) : 0);
}
/* The number that tape recorded in one go from the tape's start has at frame k. */
static int64_t tape_tracks_at(const tape_t *t, int k) { return (int64_t)(t->place_s / t->per_s * tfps(t) * t->atn_step) + tape_tracks(t, k); }

/* The number of frame k's first track. */
static int64_t tape_atn(const tape_t *t, int k, int *bf)
{
    *bf = 1;
    if (!t->atn_step || k < -t->front || k >= t->n + t->extra || t->blank[k])
        return ATN_NONE;
    if (k < 0 && !t->atn_const) {   /* recorded from the tape's start on */
        *bf = !t->atn_no_bf;
        return (tape_tracks_at(t, k) + t->atn_off) & ATN_MASK;
    }
    const int i = tape_rec(t, k);
    *bf = t->atn_bf[i] && !t->atn_no_bf;
    return t->atn_const ? t->atn_base[0] : (t->atn_base[i] + tape_tracks(t, k) - tape_tracks(t, t->rec_at[i]) + t->atn_off) & ATN_MASK;
}

/* Into the subcode sync blocks' ID bytes (IEC 61834-2, figures 42 and 43): one number for each DIF sequence, four times. Bit i of lost: sequence
 * i has none. */
static void put_atn(uint8_t *f, int64_t atn, int bf, int step, unsigned lost)
{
    for (int si = 0; si < NSEQ; si++) {
        const uint32_t v = atn < 0 || (lost >> si & 1) ? 0xffffff : (uint32_t)((atn + si * step / NSEQ) & ATN_MASK) << 1 | (uint32_t)(bf != 0);
        for (int sync = 0; sync < 12; sync++) {
            uint8_t *p = f + si * DV_SEQ_SIZE + (1 + sync / 6) * 80 + 3 + sync % 6 * 8;
            const unsigned b = v >> (8 * (sync % 3)) & 0xff;
            /* FR, then no index, skip, photo marks; or the application ID, 0 */
            const unsigned id = (si < NSEQ / 2 ? 8u : 0u) | (sync == 0 || sync == 6 || sync == 11 ? 0u : 7u);
            p[0] = (uint8_t)(id << 4 | b >> 4);
            p[1] = (uint8_t)((b & 15) << 4 | (unsigned)sync);
            p[2] = 0xff;
        }
    }
}

/* The number of a frame's sequence, read as a parser does; ATN_NONE: no information, or the four copies differ. */
static int64_t get_atn(const uint8_t *f, int si, int *bf)
{
    uint32_t v[4] = { 0, 0, 0, 0 };
    for (int sync = 0; sync < 12; sync++) {
        const uint8_t *p = f + si * DV_SEQ_SIZE + (1 + sync / 6) * 80 + 3 + sync % 6 * 8;
        if ((p[1] & 15) != sync)
            return ATN_NONE;
        v[sync / 3] |= (uint32_t)((p[0] & 15) << 4 | p[1] >> 4) << (8 * (sync % 3));
    }
    *bf = (int)(v[0] & 1);
    return v[0] == 0xffffff || v[1] != v[0] || v[2] != v[0] || v[3] != v[0] ? ATN_NONE : (int64_t)(v[0] >> 1);
}

typedef struct {
    int *idx;               /* grow with the output */
    int *bad;
    int cap;
    int n;
    int cc_breaks;
    int brk[256][2];        /* the numbers before and after the first breaks */
    int last_k;
    marvin_retry_cc_fix_t cc;
    int last_cc;
} out_t;

static void out_room(out_t *o)
{
    if (o->n < o->cap)
        return;
    o->cap = o->cap ? o->cap * 2 : 4096;
    o->idx = realloc(o->idx, (size_t)o->cap * sizeof(int));
    o->bad = realloc(o->bad, (size_t)o->cap * sizeof(int));
}

static tape_t *tape_new(int n, int hdv)
{
    tape_t *t = calloc(1, sizeof(*t));
    t->n = n;
    t->hdv = hdv;
    t->perm = calloc(n + TAPE_SLACK, 1);
    t->trans = calloc(n + TAPE_SLACK, sizeof(int));
    t->lost1 = calloc(n + TAPE_SLACK, 1);
    t->notc = calloc(n + TAPE_SLACK, 1);
    t->notc2 = calloc(n + TAPE_SLACK, 1);
    t->slow_only = calloc(n + TAPE_SLACK, 1);
    t->needs = calloc(n + TAPE_SLACK, 1);
    t->reads = calloc(n + TAPE_SLACK, sizeof(int));
    t->got = calloc(n + TAPE_SLACK, 1);
    t->blank = calloc(n + TAPE_SLACK, 1);
    t->still = calloc(n + TAPE_SLACK, 1);
    t->rate = 10;
    t->tc_wind = 1;
    return t;
}

/* The arrays with an element for each frame: from -front on. */
static void tape_arrays(tape_t *t, void **a[11], size_t size[11])
{
    void **const all[11] = { (void **)&t->perm, (void **)&t->lost1, (void **)&t->notc, (void **)&t->notc2, (void **)&t->slow_only, (void **)&t->needs,
                             (void **)&t->got, (void **)&t->blank, (void **)&t->still, (void **)&t->trans, (void **)&t->reads };
    for (int i = 0; i < 11; i++) {
        a[i] = all[i];
        size[i] = i < 9 ? 1 : sizeof(int);
    }
}

/* Records `front` frames before frame 0. */
__attribute__((unused)) static void tape_front(tape_t *t, int front)
{
    void **a[11];
    size_t size[11];
    tape_arrays(t, a, size);
    for (int i = 0; i < 11; i++) {
        char *with = calloc((size_t)(front + t->n + TAPE_SLACK), size[i]);
        memcpy(with + (size_t)front * size[i], *a[i], (size_t)(t->n + TAPE_SLACK) * size[i]);
        free(*a[i]);
        *a[i] = with + (size_t)front * size[i];
    }
    t->front = front;
}

static void tape_free(tape_t *t)
{
    void **a[11];
    size_t size[11];
    tape_arrays(t, a, size);
    for (int i = 0; i < 11; i++)
        free((char *)*a[i] - (size_t)t->front * size[i]);
    free(t);
}

/* A clean DV frame numbered k (in every video block's payload). */
static void make_dv(uint8_t *f, int k, int damaged)
{
    memset(f, 0, FRAME_LEN);
    for (unsigned si = 0; si < NSEQ; si++) {
        unsigned vdbn = 0, adbn = 0;
        for (unsigned b = 0; b < 150; b++) {
            uint8_t *p = f + si * DV_SEQ_SIZE + b * 80;
            unsigned sct, dbn;
            if (b == 0) { sct = 0; dbn = 0; }
            else if (b < 3) { sct = 1; dbn = b - 1; }
            else if (b < 6) { sct = 2; dbn = b - 3; }
            else if ((b - 6) % 16 == 0) { sct = 3; dbn = adbn++; }
            else { sct = 4; dbn = vdbn++; }
            p[0] = (uint8_t)((sct << 5) | 0x1F);
            p[1] = (uint8_t)((si << 4) | 7);
            p[2] = (uint8_t)dbn;
            if (sct == 3)
                for (int i = 0; i < 72; i++)
                    p[8 + i] = (uint8_t)((unsigned)k * 7 + si * 13 + dbn * 5 + i);
            if (sct == 4) {
                p[4] = (uint8_t)(k >> 24); p[5] = (uint8_t)(k >> 16);
                p[6] = (uint8_t)(k >> 8); p[7] = (uint8_t)k;
                p[8] = (uint8_t)(si * 31 + dbn);
                if (damaged && (dbn % 9 == si % 9))
                    p[3] = 0x70;    /* STA 7: an error nobody concealed */
            }
        }
    }
    put_atn(f, ATN_NONE, 1, 0, 0);
}

#define SEARCH_MARK 0x5A

/* video block b (0..149) of a sequence */
static int is_video(unsigned b) { return b >= 6 && (b - 6) % 16; }

static void put_number(uint8_t *p, int k)
{
    p[4] = (uint8_t)(k >> 24); p[5] = (uint8_t)(k >> 16);
    p[6] = (uint8_t)(k >> 8); p[7] = (uint8_t)k;
}

/* A still picture: every block the same from frame to frame, but the one that carries the number (block 7). */
static void make_still(uint8_t *f)
{
    for (unsigned i = 0; i < NSEQ * 150; i++)
        if (is_video(i % 150) && i != 7)
            memset(f + i * 80 + 4, 0x55, 4);
}

/* A DV search picture as decks make it (Canon MV890): whole blocks of the tape, from about 1.4 s of it. */
static void make_mosaic(uint8_t *f, int k, int first)
{
    for (unsigned i = 0; i < NSEQ * 150; i++)
        if (is_video(i % 150) && i != 7) {
            const int from = k - (int)((i / 3) % 5) * 7;
            put_number(f + i * 80, from < first ? first : from);
        }
}

/* The video blocks of a frame are of one frame of the tape (stills: all alike). */
static int dv_one_picture(const uint8_t *f)
{
    const uint8_t *first = NULL;
    for (unsigned i = 0; i < NSEQ * 150; i++) {
        const uint8_t *p = f + i * 80 + 4;
        if (!is_video(i % 150) || i == 7 || p[0] == 0x55)
            continue;
        if (!first)
            first = p;
        else if (memcmp(first, p, 4))
            return 0;
    }
    return 1;
}

/* An HDV unit's picture data: its number (bytes 5..8), and bytes that differ from picture to picture. */
#define STILL_NUMBER 0x7fffffff    /* HDV: a still picture does not carry its number: it is equal to others */
static void make_hdv(uint8_t *f, int k, uint32_t content)
{
    f[5] = (uint8_t)(k >> 24); f[6] = (uint8_t)(k >> 16);
    f[7] = (uint8_t)(k >> 8); f[8] = (uint8_t)k;
    uint32_t x = content * 2654435761u + 1;
    for (int i = 10; i < 188; i++) {
        x = x * 1103515245u + 12345u;
        f[i] = (uint8_t)(x >> 16);
    }
    /* the number, and the mark of damage ([9]), are in an adaptation field; the picture's PES begins after it */
    f[1] |= 0x40;
    f[3] |= 0x30;
    f[4] = 5;
    f[10] = f[11] = 0;
    f[12] = 1;
    f[13] = 0xe0;
}

static void all_sta14(uint8_t *f)
{
    for (unsigned i = 0; i < NSEQ * 150; i++)
        if (i % 150 >= 6 && (i % 150 - 6) % 16)
            f[i * 80 + 3] = f[i * 80 + 3] ? f[i * 80 + 3] : 0xE0;
}

#define SPF 1920

static int16_t tape_sound(long i, int ch)
{
    uint32_t x = (uint32_t)i * 2654435761u + (uint32_t)ch * 40503u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return (int16_t)((int)(x % 20001) - 10000);
}

/* Puts frame k's sound in, as it comes late[] samples late; bad: some blocks of both channels carry the error code. */
static void put_sound(uint8_t *f, int k, int kind, const int late[2], int bad)
{
    static dv_audio_pcm_t p;
    for (int s = 0; s < NSEQ; s++)
        for (int j = 0; j < 9; j++) {
            uint8_t *b = f + s * DV_SEQ_SIZE + (6 + j * 16) * 80;
            b[3] = DV_PACK_AAUX_SOURCE;
            b[4] = 0xc0;
            b[5] = (uint8_t)(s >= NSEQ / 2);
            b[6] = 0xe0;
            b[7] = 0xc0;
        }
    memset(&p, 0, sizeof(p));
    p.valid = 1;
    p.sample_rate = 48000;
    p.pair1_samples = SPF;
    for (int i = 0; kind == 1 && i < SPF; i++)
        for (int c = 0; c < 2; c++)
            p.pair1[2 * i + c] = tape_sound((long)k * SPF + i - late[c], c);
    CHECK(dv_audio_insert(f, FRAME_LEN, &p) == 0, "the frame's sound");
    for (int s = 0; bad && s < NSEQ; s += 2)
        for (int i = 0; i < 72; i++)
            f[s * DV_SEQ_SIZE + 6 * 80 + 8 + i] = (i & 1) ? 0x00 : 0x80;
}

static int g_mute_out;      /* HDV: muted pictures that came out */
static int g_sound;         /* the tape's sound (tape_t.sound) ... */
static int g_sound_wrong;   /* ... and the frames that came out with another one, damaged ones apart */

static void check_sound(const uint8_t *f, int k)
{
    static dv_audio_pcm_t p;
    if (dv_audio_extract(f, FRAME_LEN, &p) != 0 || !p.valid || p.pair1_samples != SPF) {
        g_sound_wrong++;
        return;
    }
    for (int i = 0; i < SPF; i++)
        for (int c = 0; c < 2; c++)
            if (p.pair1[2 * i + c] != (g_sound == 1 ? tape_sound((long)k * SPF + i, c) : 0)) {
                g_sound_wrong++;
                return;
            }
}

static int dv_index(const uint8_t *f)
{
    const uint8_t *p = f + 7 * 80;  /* block 7: the first video block */
    return (p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7];
}

static int g_strict;        /* tape_t.strict */
static int g_sta14;         /* frames of STA 14 only that came out ... */
static int g_reenc;         /* ... of a tape of nothing else (tape_t.reenc) */
static int dv_damaged(const uint8_t *f, size_t len)
{
    dv_frame_errors_t e;
    dv_error_analyze(f, len, &e);
    g_sta14 += e.reencoded;
    return g_reenc ? e.video_err > 0 || (g_strict && e.audio_error) : e.frame_error;
}

static const tape_t *g_atn_tape;    /* the track numbers of the frames that came out: as on the tape, none, others */
static int g_atn_right, g_atn_none, g_atn_wrong;
static void check_atn(const uint8_t *f, int k)
{
    for (int si = 0; si < NSEQ; si++) {
        int bf, is_bf;
        const int64_t is = tape_atn(g_atn_tape, k, &is_bf), n = get_atn(f, si, &bf);
        if (n == ATN_NONE)
            g_atn_none++;
        else if (is != ATN_NONE && n == ((is + si * tape_step(g_atn_tape, k) / NSEQ) & ATN_MASK) && bf == is_bf)
            g_atn_right++;
        else
            g_atn_wrong++;
    }
}

static int g_dropouts;
static int g_foreign;       /* (strict) frames of blocks of different frames that came out: a search picture, or a bad mend */
static void on_release(void *user, uint8_t *data, size_t len, const void *meta, unsigned read, int mended)
{
    out_t *o = user;
    (void)mended;
    int k = *(const int *)meta;
    if (len == FRAME_LEN && g_dropouts)
        k = dv_index(data);     /* a frame of a dropout is in the place of another */
    out_room(o);
    if (len == FRAME_LEN) {
        CHECK(dv_index(data) == k, "the released frame is the one its descriptor names");
        if (g_strict && !dv_one_picture(data))
            g_foreign++;
        o->idx[o->n] = k;
        o->bad[o->n] = dv_damaged(data, len);
        if (g_sound && !o->bad[o->n])
            check_sound(data, k);
        if (g_atn_tape && g_atn_tape->atn_frames)
            check_atn(data, k);
    } else {
        const int number = (data[5] << 24) | (data[6] << 16) | (data[7] << 8) | data[8];
        CHECK(number == k || number == STILL_NUMBER,
              "the released picture is the one its descriptor names");
        marvin_retry_cc_fix_apply(&o->cc, data, len / 188, read);
        int cc = data[3] & 15;
        if (o->last_cc >= 0 && cc != ((o->last_cc + 1) & 15)) {
            if (o->cc_breaks < 256) {
                o->brk[o->cc_breaks][0] = o->last_k;
                o->brk[o->cc_breaks][1] = k;
            }
            o->cc_breaks++;
        }
        o->last_k = k;
        o->last_cc = cc;
        o->idx[o->n] = k;
        o->bad[o->n] = data[9] == 0xEE;
        g_mute_out += data[9] == 0xDD;
    }
    o->n++;
}

/* A frame on its way from the deck to the engine (the bus, USB and the reassembler take time). */
typedef struct {
    double at;
    int k, dam, cc, lost, slow, sta14;
    int drop;           /* of a dropout: 1 with the timecode of tape frame old, 2 without; it shows that frame */
    int old;
    int64_t dts;        /* of a search picture (tape_t.trick) */
    int opens;
    int pic;            /* 1: a search picture */
    int frozen;         /* tape_t.freeze: the deck has nothing to read */
} inflight_t;

#define DELIVERY_S 0.3      /* frames reach the engine this long after the deck sent them */
#define WIND_DELAY_S 0.5    /* after REW the deck plays on this long before it winds (the virtual deck, pout_deck) */
#define PLAY_DELAY_S 1.0    /* after PLAY from winding, the first frame comes this much later */

typedef struct {
    int state;          /* DECK_* */
    int want;           /* the commanded state (takes effect at switch_at) */
    int last_k;         /* the last frame sent */
    double switch_at;
    double p;           /* position, frames */
    double rew_t;
    int next;           /* next frame to emit while playing */
    double last_emit;
    double search_emit; /* the last search picture sent */
    double brake_at;    /* PLAY from winding: it stops winding then (coast_s) */
    int cc;             /* continuity counter of the running play */
    int at_start;
    int slow;           /* plays slowly */
    double slow_at;     /* slow play begins then, 0 not */
    int slow_wait;      /* ... or once the engine wants it (marvin_retry_lead_in()) */
    double moving_t;    /* it began to wind back then */
    double slow_t;      /* it plays slowly since then */
    double played_t;    /* since then it plays */
    double mode_t;      /* played in this mode for so long: its speed is measured after 3 s */
    int conceal;        /* so many frames more of STA 14 only */
    double normal_at;   /* back to normal speed then, 0 not */
    double fast_since;  /* when it last went back to normal speed */
    double trial_left;  /* of trial_s */
    int mode, next_mode;    /* the slow mode it plays in, and will once slow_at is there */
    int64_t dts;        /* the last DTS sent */
    int wound;          /* it wound back and has not played since */
    int stuck, ignore_search_play;
    int trick_n;
    int zeroed;         /* (trick_dts 2) in this wind */
    double sent_t;      /* freeze: the last picture of nothing sent */
    double hist[1024];  /* p, step by step (tc_lag) */
    int hn;
    double trick_t;
    double poll_t, state_t;     /* TRANSPORT STATE: next asked, last answered */
    int state_said;             /* a marvin_retry_deck_state_t */
    int failed;                 /* a marvin_retry_cmd_result_t for the next tick */
    int winds;                  /* wind commands taken */
    int dead;
    int stale_due;
    double reset_at;            /* a bus reset then, 0 none */
    unsigned rng;
    int tc_frozen;
    int64_t tc_last;
    double stop_t;              /* of the last STOP, -1 none */
    int furthest;               /* the last frame of the tape ever sent in play, + 1 */
    double move_until;          /* the mechanism moves until then (tape_t.move_loss_p) */
    int gap;                    /* HDV: a unit was lost that way: the next one says so */
    int rewinding;              /* the camera rewinds by itself (tape_t.end_rewind_s) */
    int engine_wind;            /* the engine's last command was one that winds back */
    unsigned arng;              /* the chances of the track numbers: of their own */
    double atn_next, atn_until; /* ABSOLUTE TRACK NUMBER: next asked, its answer good until */
    int64_t atn_said, atn_last;
    int atn_said_bf, atn_frozen;
    int rec_seen;               /* blank_says: the last recorded frame the tape was at ... */
    int long_ago;               /* ... the one a wind last began at */
    int stale_blank;            /* stopped on blank tape it says that one */
    int was_stopped;
    int searched;               /* the last wind was a search */
    int op_i;                   /* ... with this operand (tape_t.ops) */
    int cue_on;                 /* it goes to cue_p by itself; cue_end: stops there, not on the frame asked for */
    int cue_end;
    double cue_p;
    int cue_hold;               /* paused there, repeating the frame */
    double cue_wait;            /* the command is not answered, sent then (0: it is) */
    int last_dam, last_sta14, last_pic;     /* of the last picture sent (tape_t.freeze_paused) */
    double lead_p;              /* it began to play here ... */
    int lead_done;              /* ... and has read a dirty frame again since */
} deck_t;

typedef struct {
    marvin_retry_action_t a;    /* MARVIN_RETRY_ACT_NONE: none */
    unsigned op;
    int cue_kind;               /* MARVIN_RETRY_ACT_CUE: to what, */
    int64_t cue_to;             /* ... marvin_retry_cue() */
    int slow, mode, lead;       /* PLAY: in slow motion, in this mode, after a lead-in at normal speed */
    double at;
    int interim;                /* not answered until then */
} cmd_t;

/* What the engine learned (after run()), and what it starts with (NULL: nothing). */
static marvin_retry_learned_t g_learned;
static int g_stops;                 /* STOPs the engine sent in the last run() */
static int g_found;                 /* the slow mode found, at the end of the last run() */
static double g_total_s;            /* how long the last run() took, s */
static unsigned g_phases;            /* the phases the last run() reported, 1 << marvin_retry_phase_t */
static double g_idle_held;          /* the most tape held in the last run() with no section open */
static double g_stop_play_gap;      /* the shortest time from such a STOP to the PLAY after it */
static int g_unfinished;            /* the last run() did not come to an end (tape_t.max_s) */
static int g_furthest;              /* the last frame of the tape the deck ever played, + 1 */
static double g_end_s;              /* when it ended */
static const marvin_retry_learned_t *g_learned_in;

/* The wind landings of the last run(), by the simulator's position, not by what the engine takes it for. */
typedef struct {
    double *err;                /* s after the aim (before it: negative) */
    int n, cap;
    int late;                   /* so many after the place the read had to begin before */
} landings_t;
static landings_t g_landings;
static int g_giveups;               /* sections given up in the last run() ... */
/* The last run(): from where it began to play to the first dirty frame it read again, s of tape, summed over g_leads such starts. */
static double g_lead_sum;
static int g_leads;

/* For the tests of the cue itself: the engine's commands are left out, the deck is told to cue (at `at` s) and to play (at play_at s); what came
 * of it. on 0: off. */
static struct {
    int on, kind, sent, played;
    int64_t to;
    double at, play_at;
    double first_clean, there, unanswered, play_out;    /* s after the command (0: not) ... play_out: after that PLAY */
    int frame, first_played, state_end;                 /* paused on / stopped at, the first frame after the PLAY, DECK_* as it got there */
    int pics, pics_sta14, pics_no_atn;
} g_cue;
static int g_dropped;               /* ... and how often the saved values were dropped */
static int g_atn_told;              /* ticks with an ABSOLUTE TRACK NUMBER answer in it */

static void landings_add(landings_t *l, double err)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        l->err = realloc(l->err, (size_t)l->cap * sizeof(double));
    }
    l->err[l->n++] = err;
}

/* The frame at the engine's tape position x, by the held unit nearest to it. */
static int true_frame(const marvin_retry_t *r, double x, double *k)
{
    double best = 1e18;
    for (int i = 0; i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (!s->n || !s->u[0].meta || *(const int *)s->u[0].meta == JUNK || fabs(s->pos - x) >= best)
            continue;
        best = fabs(s->pos - x);
        *k = *(const int *)s->u[0].meta + (x - s->pos) * (g_atn_tape ? tfps(g_atn_tape) : FPS);
    }
    return best < 1e18;
}

/* The log of the last run() (and all of it on stdout with MARVIN_TEST_LOG set). */
static char g_log[2000000];
static size_t g_log_n;
static void on_log(void *user, const char *line)
{
    (void)user;
    size_t n = strlen(line);
    CHECK(n && n <= 400 && line[n - 1] == '\n' && !strstr(line, "nan") && !strstr(line, "inf"), "log: a whole line");
    g_giveups += !strncmp(line, "retry: section ", 15) && strstr(line, ": given up (") != NULL;
    g_dropped += strstr(line, "they are dropped, all is measured afresh") != NULL;
    if (getenv("MARVIN_TEST_LOG"))
        fputs(line, stdout);
    if (g_log_n + n < sizeof(g_log)) {
        memcpy(g_log + g_log_n, line, n + 1);
        g_log_n += n;
    }
}
__attribute__((unused)) static int logged(const char *what) { return strstr(g_log, what) != NULL; }

static int search_index(unsigned op)
{
    for (int i = 0; i < MARVIN_RETRY_SEARCH_OPS; i++)
        if (marvin_retry_search_op(i) == op)
            return i;
    return -1;
}

static double chance(deck_t *d)
{
    d->rng = d->rng * 1103515245u + 12345u;
    return (d->rng >> 8 & 0xffff) / 65536.0;
}

static double atn_chance(deck_t *d)
{
    d->arng = d->arng * 1103515245u + 12345u;
    return (d->arng >> 8 & 0xffff) / 65536.0;
}

static int is_back(int state) { return state == DECK_REW || state == DECK_SEARCH; }
static int is_fwd(int state) { return state == DECK_FWD || state == DECK_FF; }
static int is_wind(int state) { return is_back(state) || is_fwd(state); }

static int on_blank(const tape_t *t, int k) { return k < -t->front || k >= t->n + t->extra || t->blank[k]; }

/* BLANK_GUESS: the number said at frame at, which is blank, from the recording last left at frame edge. */
static int64_t blank_guess(const tape_t *t, int edge, int at)
{
    const double from = (double)tape_tracks_at(t, edge);
    const double v = from * (1 + t->blank_over) + 1.5 * ((double)tape_tracks_at(t, at) - from);
    return v > 0 ? (int64_t)v & ATN_MASK : 0;
}

/* What REW (ff 0) or FF runs on after PLAY at v times SP speed, s of tape. */
static double run_on_s(const tape_t *t, double v, int ff) { return v * t->run_tau[ff] + v * v * t->run_c[ff]; }

static int search_fwd_index(unsigned op)
{
    for (int i = 0; i < MARVIN_RETRY_SEARCH_OPS; i++)
        if (marvin_retry_search_fwd_op(i) == op)
            return i;
    return -1;
}

#define CUE_RATE 128.0      /* of the tape, x SP play */
#define CUE_MOVE_S 2.5      /* from the command until it moves */
#define CUE_RAMP_S 3.0      /* ... and from there to full speed */
#define CUE_CRAWL_S 1.6     /* the last of the way, at play speed */
#define CUE_WAIT_S 10.0     /* the session waits so long for the answer */

/* Whether frame k is where the value `to` is, on the tape. */
static int cue_is_at(const tape_t *t, int k, int kind, int64_t to)
{
    if (on_blank(t, k))
        return 0;
    if (kind == MARVIN_RETRY_CUE_TC)
        return tape_key(t, k) == to;
    int bf;
    const int64_t n = tape_atn(t, k, &bf);
    return n != ATN_NONE && ((to - n) & ATN_MASK) < tape_step(t, k);
}

/* The frame the deck goes to for `to`, from position p; returns 0: it has none. Where the value is there more than once, the one in what the
 * capture reads that is nearest, or for CUE_OTHER another one. */
static int cue_find(const tape_t *t, double p, int kind, int64_t to, int *found)
{
    int best = 0, have = 0;
    double best_d = 0;
    for (int k = -t->front; k < t->n; k++)
        if (cue_is_at(t, k, kind, to)) {
            const double dist = fabs(k - p) + (k >= t->start ? 0 : 1e12);
            if (!have || dist < best_d)
                best = k, best_d = dist, have = 1;
        }
    *found = best;
    if (!have || t->cue_fault != CUE_OTHER)
        return have;
    /* the way it searches: back if the value is below what is here (nearest recorded frame) */
    int here = (int)floor(p);
    here = here < -t->front ? -t->front : here >= t->n ? t->n - 1 : here;
    int bf;
    const int64_t now_at = kind == MARVIN_RETRY_CUE_TC ? tape_key(t, here) : tape_atn(t, here, &bf);
    const int back = to < now_at;
    int other = 0;
    double other_d = -1;
    for (int k = -t->front; k < t->n; k++) {
        if (abs(k - best) <= 2 || !cue_is_at(t, k, kind, to) || (t->cue_other_first && (back ? k > p : k < p)))
            continue;
        if (other_d < 0 || fabs(k - p) < other_d)
            other = k, other_d = fabs(k - p);
    }
    if (other_d >= 0)
        *found = other;
    return have;
}

/* How fast it winds, x real time. */
static double wind_speed(const tape_t *t, const deck_t *d, double now)
{
    if (d->cue_on) {
        const double up = fmin(1, (now - d->moving_t) / CUE_RAMP_S);
        return CUE_RATE * (0.1 + 0.9 * up) * (t->cass_s > 0 ? wind_factor(t, d->p, d->state == DECK_SEARCH, 1e9) : 1);
    }
    if (t->ops && (d->state == DECK_SEARCH || d->state == DECK_FWD))
        return t->ops->rate[d->state == DECK_FWD][d->op_i] / tape_per(t, d->p);
    double v = d->state == DECK_SEARCH ? t->search_rate : d->state == DECK_REW ? t->rate
             : d->state == DECK_FWD ? (t->fwd_rate > 0 ? t->fwd_rate : t->search_rate)
             : t->ff_rate > 0 ? t->ff_rate : t->rate;
    if (t->ramp_s > 0 && now - d->moving_t < t->ramp_s)
        v *= 0.1 + 0.9 * (now - d->moving_t) / t->ramp_s;
    if (t->cass_s > 0 && (d->state == DECK_REW || d->state == DECK_FF))
        v *= wind_factor(t, d->p, d->state == DECK_REW, now - d->moving_t);
    return v;
}

/* The deck takes a command. */
static void deck_cmd(const tape_t *t, deck_t *d, const cmd_t *c, double now, inflight_t *q, int *qt)
{
    const marvin_retry_action_t a = c->a;
    const int was = d->state;
    const int cueing = d->cue_on, held = d->cue_hold;
    if (a != MARVIN_RETRY_ACT_PLAY_ON && a != MARVIN_RETRY_ACT_PLAY)
        d->cue_on = d->cue_hold = 0, d->cue_wait = 0;
    d->rewinding = 0;
    d->engine_wind = a == MARVIN_RETRY_ACT_REW || a == MARVIN_RETRY_ACT_SEARCH;
    d->move_until = now + 1.0 + (t->move_loss_p > 0 ? chance(d) : 0);
    if (a == MARVIN_RETRY_ACT_REW || a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD || a == MARVIN_RETRY_ACT_FF) {
        d->slow = d->slow_wait = 0;
        d->slow_at = d->normal_at = 0;
        d->conceal = t->conceal;
    }
    if (a == MARVIN_RETRY_ACT_PLAY && c->slow) {
        /* PLAY first, slow play once pictures come; from slow play another one at once */
        d->next_mode = c->mode;
        if (d->state == DECK_PLAY && !c->lead) {
            d->slow_at = now + 0.1;
        } else {
            if (d->state == DECK_PLAY && d->slow)
                d->normal_at = now + 0.1;
            d->slow_wait = 1;
            d->played_t = now;
        }
    }
    /* (measured decks: PLAY ends slow play. The others stay in it, as their seeds are known to do) */
    if (a == MARVIN_RETRY_ACT_PLAY && !c->slow && t->cass_s > 0 && d->state == DECK_PLAY && d->slow && !t->slow_tape)
        d->normal_at = now + 0.3;
    if (a == MARVIN_RETRY_ACT_CUE) {
        if (!(t->cue_kinds & c->cue_kind) || (t->cue_fault == CUE_REFUSE && !t->cue_silent)) {
            d->failed = MARVIN_RETRY_CMD_REFUSED;
        } else if (t->cue_fault != CUE_REFUSE) {
            int k;
            const double first = tape_first(t), end = tape_last(t);
            d->cue_end = 0;
            if (cue_find(t, d->p, c->cue_kind, c->cue_to, &k)) {
                d->cue_p = fmax(first, fmin(end, k + (t->cue_fault == CUE_OFF ? round(t->cue_off_s * tfps(t)) : 0)));
                if (t->cue_fault == CUE_STOPS && chance(d) < 0.3) {
                    d->cue_p = d->p + (d->cue_p - d->p) * chance(d);
                    d->cue_end = 1;
                }
            } else {            /* winds to an end, or gives up where it is */
                const double what = chance(d);
                d->cue_p = what < 0.25 ? first : what < 0.5 ? end : d->p;
                d->cue_end = 1;
            }
            d->cue_on = 1;
            d->cue_wait = now;
            d->op_i = 0;
            d->want = d->cue_p < d->p ? DECK_SEARCH : DECK_FWD;
            d->state = DECK_STOP;
            d->switch_at = now + CUE_MOVE_S;
            d->rew_t = now;
            d->at_start = 0;
        }
    } else if (a == MARVIN_RETRY_ACT_PLAY_ON) {
        if (!t->self_p && !t->ignore_p && !t->late_p && !t->reset_p && !(t->slow_pause_s < 0))
            CHECK(d->slow || d->slow_at > 0 || d->slow_wait, "back to normal speed only from slow play");
        if (t->slow_tape) {
            d->slow_at = now + 0.3;
            d->next_mode = g_found;
            d->fast_since = now;
        } else {
            d->slow_wait = 0;
            d->slow_at = 0;
            d->normal_at = now + 0.3;
        }
    } else if (a == MARVIN_RETRY_ACT_REW && t->ignore_rew) {
        d->failed = MARVIN_RETRY_CMD_REFUSED;
    } else if (a == MARVIN_RETRY_ACT_FF && t->no_ff) {
        d->failed = MARVIN_RETRY_CMD_REFUSED;
    } else if (a == MARVIN_RETRY_ACT_REW || a == MARVIN_RETRY_ACT_FF) {
        /* plays on for a moment, then winds */
        d->want = a == MARVIN_RETRY_ACT_REW ? DECK_REW : DECK_FF;
        d->switch_at = now + WIND_DELAY_S + t->tdelay[was][d->want];
        d->rew_t = now;
        d->at_start = 0;
    } else if (a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD) {
        const int fwd = a == MARVIN_RETRY_ACT_SEARCH_FWD;
        const int i = fwd ? search_fwd_index(c->op) : search_index(c->op);
        CHECK(i >= 0, "a search operand of the table");
        if (t->ops) {
            if (t->ops->rate[fwd][i] > 0) {
                d->op_i = i;
                d->want = fwd ? DECK_FWD : DECK_SEARCH;
                d->switch_at = now + t->ops->move_lo[fwd][i] + chance(d) * (t->ops->move_hi[fwd][i] - t->ops->move_lo[fwd][i]);
                d->rew_t = now;
                d->at_start = 0;
            }
        } else if (t->search_rate <= 0 || i < t->search_from || (fwd && t->no_fwd)) {
            d->failed = MARVIN_RETRY_CMD_REFUSED;  /* NOT IMPLEMENTED */
        } else if (!t->search_ignored && !(t->search_plays >> i & 1)) {
            d->want = fwd ? DECK_FWD : DECK_SEARCH;
            d->switch_at = now + WIND_DELAY_S + t->search_delay_s + t->tdelay[was][d->want];
            if (t->search_delay_s > 0 && !t->plays_on)
                d->state = DECK_STOP;    /* in transition: nothing comes */
            d->rew_t = now;
            d->at_start = 0;
        }
    } else if (a == MARVIN_RETRY_ACT_PAUSE) {
        if (t->no_pause) {
            d->failed = MARVIN_RETRY_CMD_REFUSED;
        } else {
            d->state = d->want = DECK_PAUSE;
            d->brake_at = 0;
        }
    } else if (a == MARVIN_RETRY_ACT_PLAY && d->state == DECK_SEARCH && d->ignore_search_play > 0) {
        d->ignore_search_play--;
        d->failed = MARVIN_RETRY_CMD_NO_ANSWER;  /* searches on */
    } else if (a == MARVIN_RETRY_ACT_PLAY && is_wind(d->state) && t->play_refused_wind) {
        d->failed = MARVIN_RETRY_CMD_REFUSED;
    } else if (a == MARVIN_RETRY_ACT_PLAY && is_wind(d->state) && t->sticky_wind) {
        /* accepted: winds on */
    } else if (a == MARVIN_RETRY_ACT_PLAY) {
        const int starting = d->want == DECK_PLAY && d->state != DECK_PLAY;
        if (d->stop_t >= 0) {
            if (now - d->stop_t < g_stop_play_gap)
                g_stop_play_gap = now - d->stop_t;
            d->stop_t = -1;
        }
        /* brakes at once (or after coast_s), the picture comes later */
        double coast = 0;
        const int wind = is_wind(d->state);
        const int ff = cueing ? d->state == DECK_FWD : d->state == DECK_FF;
        const int by_speed = (d->state == DECK_REW || d->state == DECK_FF || (cueing && wind)) && t->run_tau[ff] > 0;
        const int by_op = t->ops && !cueing && (d->state == DECK_SEARCH || d->state == DECK_FWD), fwd = d->state == DECK_FWD;
        if (wind && t->coast_s > 0 && !by_speed) {
            coast = t->coast_s;
            d->brake_at = now + coast;
        } else if (wind && (t->run_on > 0 || by_speed || by_op)) {
            /* the pictures the engine sees are DELIVERY_S old */
            double run = tfps(t) * (now - d->moving_t < 0.3 ? t->run_on_young : t->run_on);
            if (by_op) {
                run = tfps(t) * t->ops->run_s[fwd][d->op_i] * (0.9 + 0.2 * chance(d)) / tape_per(t, d->p);
            } else if (by_speed) {
                const double per = tape_per(t, d->p);
                double s = run_on_s(t, wind_speed(t, d, now) * per, ff);
                if (t->run_young_s > 0 && t->up_n && now - d->moving_t < t->up_s[0])
                    s = t->run_young_s;
                else if (t->run_zone_s > 0 && wind_factor(t, d->p, !ff, 1e9) * per < 0.9)
                    s = t->run_zone_s;
                run = tfps(t) * s * (1 + t->run_jit[ff] * (2 * chance(d) - 1)) / per;
            } else if (t->run_search_jit > 0) {
                run *= 1 + t->run_search_jit * (2 * chance(d) - 1);
            }
            const double first = tape_first(t), end = tape_last(t);
            d->p += is_back(d->state) ? -run : run;
            d->p = d->p < first ? first : d->p > end && is_fwd(d->state) ? end : d->p;
            d->state = DECK_STOP;
        } else if (wind) {
            d->state = DECK_STOP;
        }
        d->want = DECK_PLAY;
        double picture = t->play_delay_s > 0 ? t->play_delay_s : PLAY_DELAY_S;
        if (t->play_delay_hi > 0 && wind)
            picture += chance(d) * (t->play_delay_hi - picture);
        if (t->play_delay_near > 0 && wind && tape_x(t, d->p) < 30)
            picture = t->play_delay_near;
        if (by_op)
            picture = t->ops->pic_lo[fwd][d->op_i] + chance(d) * (t->ops->pic_hi[fwd][d->op_i] - t->ops->pic_lo[fwd][d->op_i]);
        if (held)
            picture = 0.3 + 0.2 * chance(d);
        d->cue_on = d->cue_hold = 0;
        d->cue_wait = 0;
        const double when = now + (d->state == DECK_PLAY ? 0 : picture + coast + t->tdelay[was][DECK_PLAY]);
        /* (the three measured decks' long starts: another PLAY meanwhile does not begin them again) */
        d->switch_at = t->play_delay_hi > 0 && starting && d->switch_at < when ? d->switch_at : when;
        if (t->stuck_play > 0 && d->wound && d->stuck > 0) {
            d->stuck--;
            d->switch_at = now + 60;
        }
        if (t->stale && d->state != DECK_PLAY) {
            if (t->strict) {
                d->stale_due = 1;       /* sent as it starts to play */
            } else {
                inflight_t *f = &q[(*qt)++ % 4096];
                memset(f, 0, sizeof(*f));
                f->at = d->switch_at;
                f->k = d->last_k;
                f->cc = d->cc;
                f->slow = d->slow;
            }
        }
        if (!t->strict || was != DECK_PLAY)
            d->cc = (d->cc * 7 + 5) & 15;   /* a new run starts anywhere */
    } else if (a == MARVIN_RETRY_ACT_STOP) {
        if (is_wind(d->state) && t->sticky_wind == 2)
            return;
        d->state = d->want = DECK_STOP;
        g_stops++;
        d->stop_t = now;
    }
}

/* (strict: a wind that did not happen leaves no concealed frames) */
static void deck_take(const tape_t *t, deck_t *d, const cmd_t *c, double now, inflight_t *q, int *qt)
{
    const int conceal = d->conceal, want = d->want;
    deck_cmd(t, d, c, now, q, qt);
    if (t->strict && c->a != MARVIN_RETRY_ACT_PLAY && d->want == want && d->want == d->state)
        d->conceal = conceal;
}

/* The deck does something nobody asked for. */
static void deck_self(deck_t *d, double now)
{
    const double what = chance(d);
    if (d->state == DECK_PLAY && d->slow && what < 0.6) {       /* leaves slow play */
        d->slow = d->slow_wait = 0;
        d->slow_at = d->normal_at = 0;
    } else if (is_wind(d->state) && what < 0.5) {               /* plays instead (drum protection) */
        d->state = DECK_STOP;
        d->want = DECK_PLAY;
        d->switch_at = now + 1.0;
        d->brake_at = 0;
        d->cc = (d->cc * 7 + 5) & 15;
    } else {                                                    /* stops, or pauses */
        d->state = d->want = what < 0.8 ? DECK_STOP : DECK_PAUSE;
        d->slow = d->slow_wait = 0;
        d->slow_at = d->normal_at = 0;
        d->brake_at = 0;
    }
}

/* Runs the whole tape through the engine. Returns the engine's stats. */
static void run(tape_t *t, const marvin_retry_cfg_t *cfg, out_t *o, marvin_retry_stats_t *st)
{
    free(o->idx);
    free(o->bad);
    memset(o, 0, sizeof(*o));
    o->last_cc = -1;
    marvin_retry_cc_fix_init(&o->cc);
    marvin_retry_cfg_t waits = *cfg;
    waits.spool_waits = 1;
    waits.at_tape_start = t->cass_s > 0 && t->place_s < 1 && !t->start;      /* ("Automatic rewind & capture") */
    marvin_retry_t *r = marvin_retry_new(&waits, on_release, o);
    g_log_n = 0;
    g_log[0] = 0;
    marvin_retry_set_log(r, on_log, NULL);
    if (g_learned_in)
        marvin_retry_put_learned(r, g_learned_in);
    deck_t d;
    memset(&d, 0, sizeof(d));
    d.state = 1;
    d.cc = 3;
    d.fast_since = -10;
    d.trial_left = t->trial_s;
    d.slow = t->slow_tape;
    d.p = t->start;
    d.next = t->start;
    d.furthest = t->start;
    d.rng = t->seed * 2654435761u + 12345u;
    d.stop_t = -1;
    d.stuck = t->stuck_play;
    d.ignore_search_play = t->ignore_search_play;
    d.poll_t = 0.5;
    d.arng = t->seed * 3266489917u + 777u;
    d.rec_seen = d.long_ago = t->start;
    d.lead_p = -1e9;
    d.lead_done = 1;
    g_lead_sum = 0;
    g_leads = 0;
    g_giveups = g_dropped = g_atn_told = 0;
    g_atn_right = g_atn_none = g_atn_wrong = 0;
    g_atn_tape = t;
    g_landings.n = g_landings.late = 0;
    double aim = 0, before = 0;     /* of the wind running, frames: where to land, what the read has to begin before */
    int aiming = 0;                 /* 1: they are known, 2: and PLAY went out */
    marvin_playdir_t playdir;
    marvin_playdir_reset(&playdir);
    cmd_t pend;
    memset(&pend, 0, sizeof(pend));
    g_strict = t->strict;
    g_foreign = 0;
    g_unfinished = 0;
    const double deliver = t->deliver_s > 0 ? t->deliver_s : DELIVERY_S;
    const double max_s = t->max_s > 0 ? t->max_s : 2000;
    g_found = t->modes ? 0 : -1;
    double speeds[MARVIN_RETRY_SLOW_MODES] = { t->mode_rate[0] };
    if (t->mode_known)
        memcpy(speeds, t->mode_rate, sizeof(speeds));
    g_sound = t->sound;
    g_sound_wrong = g_mute_out = 0;
    g_sta14 = 0;
    g_reenc = t->reenc;
    g_dropouts = t->drop_len;
    uint8_t *frame = malloc(FRAME_LEN);
    const double fps = tfps(t);
    double dt = 1.0 / FPS / 4;
    double fail_t = 0;
    double t_end = 0, tc_until = -1, tc_next = 0;
    int64_t tc_said = 0;
    int winds_now = 0;
    g_stops = 0;
    g_idle_held = 0;
    g_phases = 0;
    g_stop_play_gap = 1e9;
    t->extra = t->grow;
    static inflight_t q[4096];
    int qh = 0, qt = 0;
    d.want = 1;
    double now;
    for (now = 0; now < max_s; now += dt) {
        if (pend.a != MARVIN_RETRY_ACT_NONE && now >= pend.at) {
            if (!d.dead)
                deck_take(t, &d, &pend, now, q, &qt);
            pend.a = MARVIN_RETRY_ACT_NONE;
        }
        if (d.brake_at > 0 && now >= d.brake_at) {
            if (is_wind(d.state))
                d.state = DECK_STOP;
            d.brake_at = 0;
        }
        if (d.want != d.state && now >= d.switch_at) {
            d.state = d.want;
            if (d.move_until < now + 1.0)
                d.move_until = now + 1.0;
            if (is_wind(d.state)) {
                d.moving_t = now;
                d.wound = 1;
                d.searched = d.state == DECK_SEARCH || d.state == DECK_FWD;
                d.long_ago = d.rec_seen;
                d.zeroed = 0;
                d.trick_t = now;
                d.trick_n = 0;
            }
            if (d.state == 1) {
                if (aiming == 2 && d.wound) {
                    landings_add(&g_landings, (d.p - fmax(aim, tape_first(t))) / fps);     /* (none can be before the tape's start) */
                    g_landings.late += d.p > before;
                    aiming = 0;
                }
                d.next = (int)ceil(d.p);
                d.played_t = now;
                d.lead_p = d.p;
                d.lead_done = 0;
                d.conceal = t->conceal_play;
                if (t->conceal_search && !d.searched)
                    d.conceal = 0;
                d.wound = 0;
                if (d.stale_due) {
                    inflight_t *f = &q[qt++ % 4096];
                    memset(f, 0, sizeof(*f));
                    f->at = now + deliver;
                    f->k = d.last_k;
                    f->cc = (d.cc + 15) & 15;
                    f->slow = d.slow;
                    d.stale_due = 0;
                }
            }
        }
        if (d.slow_wait && d.state == 1 && d.want == 1 && now - d.played_t >= 1.0 && (!marvin_retry_lead_in(r) || (t->strict ? d.trial_left > 0 : t->trial_s > 0))) {
            d.slow_wait = 0;
            d.slow_at = now + 0.1 + t->slow_delay_s;
        }
        if (d.state == 1 && ((d.slow_at > 0 && now >= d.slow_at) || (d.normal_at > 0 && now >= d.normal_at))) {
            if (d.slow && d.normal_at > 0)
                d.fast_since = now;
            d.slow = d.slow_at > 0;
            d.slow_t = now;
            d.mode = d.next_mode;
            d.mode_t = 0;
            d.conceal = t->conceal;
            d.slow_at = d.normal_at = 0;
            d.next += t->slow_skip;
            d.p += t->slow_skip;
        }
        int trial_bad = d.slow && d.trial_left > t->trial_s / 2;
        if (d.state == 1) {
            if (d.slow && d.trial_left > 0)
                d.trial_left -= dt;
            if (t->slow_pause_s > 0 && d.slow && now - d.slow_t > t->slow_pause_s) {
                t->slow_pause_s = -1;
                d.state = d.want = DECK_PAUSE;
                d.slow = 0;
            }
            d.mode_t += dt;
            d.p += fps * dt * (!d.slow ? 1.0 : t->modes ? t->mode_rate[d.mode] : t->slow_rate);
            while (d.next <= (int)floor(d.p)) {
                int k = d.next++;
                if (k < -t->front || k >= t->n + t->extra)
                    continue;
                if (k >= d.furthest)
                    d.furthest = k + 1;
                if (t->blank[k])
                    continue;
                if (t->quit_at && k == t->quit_at && t->reads[k] == 1) {
                    t->quit_at = 0;
                    d.state = d.want = DECK_STOP;
                    d.p = k;
                    break;
                }
                t->reads[k]++;
                /* a re-read of dirt: too soon after it began to play, it stays and does not count */
                const double played = tape_x(t, k) - tape_x(t, d.lead_p);
                if (t->lead_s > 0 && t->reads[k] > 1 && t->trans[k] && played < t->lead_s)
                    t->trans[k]++;
                if (!d.lead_done && t->reads[k] > 1 && (t->trans[k] || t->perm[k]) && d.lead_p > -1e8) {
                    d.lead_done = 1;
                    if (played >= 0 && played <= 60) {      /* (a longer way is not a lead-in) */
                        g_lead_sum += played;
                        g_leads++;
                    }
                }
                if (g_cue.on && g_cue.sent && g_cue.played && g_cue.first_played < -999999) {
                    g_cue.first_played = k;
                    g_cue.play_out = now - g_cue.play_at;
                }
                if (t->grow && k == t->n - 1 && t->reads[k] > 1 && t->extra + t->grow < TAPE_SLACK)
                    t->extra += t->grow;    /* a re-read gets a little further into the end */
                inflight_t *f = &q[qt++ % 4096];
                f->at = now + deliver;
                d.last_k = k;
                d.dts = t->strict ? hdv_dts(t, k) : DTS_BASE + (int64_t)k * dts_step(t);
                f->k = k;
                f->pic = 0;
                f->frozen = 0;
                f->drop = 0;
                f->dam = t->perm[k] || (k >= t->mess_at && k < t->mess_at + t->mess_n) || t->reads[k] <= t->trans[k] || k >= t->n ||
                         trial_bad || (t->slow_only[k] && !d.slow) ||
                         (t->needs[k] && (!d.slow || d.mode < t->needs[k]));
                f->lost = t->lost1[k] == 2 ? 2 : t->lost1[k] && t->reads[k] == 1;
                if (t->move_loss_p > 0 && now < d.move_until && t->got[k] && chance(&d) < t->move_loss_p)
                    f->lost = 2;
                if (d.conceal > 0 && t->lead_after_conceal)
                    d.lead_p = k + 1;
                f->sta14 = d.conceal > 0 ? d.conceal-- : t->reenc != 0;
                f->cc = d.cc;
                f->slow = d.slow;
                d.cc += 1;
                for (int s = 0; s < 4 && t->drop_len && !d.slow; s++) {
                    const int j = k - t->drop_at[s], a = t->drop_at[s];
                    if (!a || j < 0 || j >= t->drop_len || (t->drop_once && t->reads[k] > 1))
                        continue;
                    const int from = j * t->drop_n / t->drop_len, to = (j + 1) * t->drop_n / t->drop_len;
                    const inflight_t f0 = *f;
                    qt--;
                    for (int i = from; i < to; i++) {
                        inflight_t *g = &q[qt++ % 4096];
                        *g = f0;
                        g->drop = t->drop_kind == 1 ? 2 : 1;
                        g->old = t->drop_kind == 3 ? a + (i * t->drop_len + i * 7 % 5 * 12) / t->drop_n - 1 + (i > 0)
                               : t->drop_kind == 2 ? a - 40 + i * 37 % 90
                               : i == t->drop_n - 1 ? a + 1 : i % 7 == 3 && i < t->drop_len ? a + i : a - 1;
                    }
                    break;
                }
            }
            if (d.p > t->n + t->extra + 2 * fps && !t_end)
                t_end = now;
            if (t->end_rewind_s > 0 && d.p > t->n + t->extra + t->end_rewind_s * fps && d.want == DECK_PLAY) {
                if (!t_end)
                    t_end = now;
                d.state = d.want = DECK_REW;
                d.rewinding = 1;
                d.moving_t = now;
                d.slow = d.slow_wait = 0;
                d.slow_at = d.normal_at = 0;
                d.move_until = now + 1.5;
            }
            const double out = t->cass_s > 0 ? tape_last(t) : t->n + t->extra + 30 * fps;
            if (t->strict && d.p > out && d.want == DECK_PLAY) {   /* the tape runs out */
                d.p = out;
                d.state = d.want = DECK_STOP;
                d.slow = 0;
            }
        } else if (d.cue_on && is_wind(d.state)) {
            const double left = fabs(d.cue_p - d.p), crawl = CUE_CRAWL_S * fps;
            const int back = d.cue_p < d.p, slow_end = !d.cue_end && left <= crawl + 0.5;
            d.state = d.want = back ? DECK_SEARCH : DECK_FWD;
            double step = (slow_end ? 1 : wind_speed(t, &d, now)) * fps * dt;
            step = fmin(step, slow_end || d.cue_end ? left : left - crawl);
            d.p += back ? -step : step;
            const int k = (int)floor(d.p);
            if (k >= -t->front && k < t->n && !t->blank[k] && now - d.search_emit >= 1.0 / fps - 1e-9) {
                inflight_t *f = &q[qt++ % 4096];
                memset(f, 0, sizeof(*f));
                f->at = now + deliver;
                f->k = k;
                f->pic = slow_end ? 2 : 1;          /* clean pictures of the tape, or the deck's search pictures */
                f->dam = slow_end && (t->perm[k] || t->reads[k] < t->trans[k]);
                f->sta14 = !slow_end;
                f->cc = d.cc;
                d.search_emit = now;
                d.last_k = k;
                if (g_cue.on && slow_end && !g_cue.first_clean)
                    g_cue.first_clean = now - g_cue.at;
            }
            if (fabs(d.cue_p - d.p) < 1e-6) {
                d.p = d.cue_p;
                d.state = d.want = d.cue_end ? DECK_STOP : DECK_PAUSE;
                d.cue_hold = !d.cue_end;
                if (d.cue_hold && d.p >= -t->front && d.p < t->n)
                    d.last_k = (int)d.p;
                d.cue_on = 0;
                d.cue_wait = 0;
                if (g_cue.on) {
                    g_cue.there = now - g_cue.at;
                    g_cue.frame = (int)floor(d.p);
                    g_cue.state_end = d.state;
                }
            }
        } else if (is_wind(d.state)) {
            const double was = d.p, first = tape_first(t), end = tape_last(t);
            const int back = is_back(d.state);
            const double v = wind_speed(t, &d, now);
            d.p += (back ? -v : v) * fps * dt;
            if ((d.state == DECK_SEARCH || d.state == DECK_FWD) && t->search_pics && now - d.search_emit >= 1.0 / fps) {
                /* a search picture: the frame under the heads, not a read of it */
                int k = (int)floor(was);
                if (k >= -t->front && k < t->n && !t->blank[k]) {
                    inflight_t *f = &q[qt++ % 4096];
                    f->at = now + deliver;
                    f->k = k;
                    f->pic = 1;
                    f->frozen = 0;
                    f->drop = 0;
                    f->dam = 0;
                    f->sta14 = t->search_sta14;
                    if (t->freeze_paused)
                        d.last_k = k;
                    f->lost = 0;
                    if (t->move_loss_p > 0 && now < d.move_until && t->got[k] && chance(&d) < t->move_loss_p)
                        f->lost = 2;
                    f->cc = d.cc;
                    f->slow = d.slow;
                    d.search_emit = now;
                }
            }
            if (back && d.p <= first) {
                d.p = first;
                d.state = DECK_STOP;
                if (d.want != DECK_PLAY)    /* a PLAY given while it wound on still plays */
                    d.want = DECK_STOP;
                d.at_start = 1;
            } else if (!back && d.p >= end) {
                d.p = end;
                if (t->end_back_s > 0 && d.state == DECK_FF && d.want != DECK_PLAY) {   /* winds back a moment by itself */
                    d.state = DECK_REW;
                    d.switch_at = now + t->end_back_s;
                    d.moving_t = now;
                } else {
                    d.state = DECK_STOP;
                }
                if (d.want != DECK_PLAY)
                    d.want = DECK_STOP;
            }
        }
        if (t->trick && d.wound && now - d.trick_t >= 1.0 / fps &&
            (!t->strict || is_wind(d.state) || (d.want == DECK_PLAY && d.state != DECK_PLAY))) {
            inflight_t *f = &q[qt++ % 4096];
            memset(f, 0, sizeof(*f));
            f->at = now + deliver;
            f->k = JUNK;
            f->pic = 1;
            f->cc = d.cc++;
            if (t->trick_dts == 1 ? d.trick_n == 0 : t->trick_dts == 2 && d.want == DECK_PLAY && !d.zeroed) {
                d.dts = 0;
                d.zeroed = 1;
            }
            f->dts = d.dts = (d.dts + dts_step(t)) & DTS_MASK;
            f->opens = d.trick_n++ % 6 == 0;
            d.trick_t = now;
        }
        if (d.cue_hold && d.state == DECK_PAUSE && now - d.sent_t >= 1.0 / fps - 1e-9 && !on_blank(t, d.last_k)) {
            inflight_t *f = &q[qt++ % 4096];
            memset(f, 0, sizeof(*f));
            f->at = now + deliver;
            f->k = d.last_k;
            f->pic = 2;
            f->dam = t->perm[d.last_k] || t->reads[d.last_k] < t->trans[d.last_k];
            f->cc = d.cc;
            d.sent_t = now;
        } else if (t->freeze && !is_wind(d.state) && now - d.sent_t >= 1.0 / fps - 1e-9 && qt > 0 &&
                   (t->freeze_paused ? d.state == DECK_STOP || d.state == DECK_PAUSE
                    : d.state == DECK_STOP || d.p >= t->n + t->extra || d.p < -t->front || t->blank[(int)floor(d.p)])) {
            inflight_t *f = &q[qt++ % 4096];
            memset(f, 0, sizeof(*f));
            f->at = now + deliver;
            f->k = d.last_k;
            f->frozen = t->freeze;
            if (t->freeze_paused) {     /* the same picture as it was: damaged, or a search picture */
                f->dam = d.last_dam;
                f->sta14 = d.last_sta14;
                f->pic = d.last_pic;
                f->cc = d.cc;
            }
            d.sent_t = now;
        }
        while (qh < qt && q[qh % 4096].at <= now) {
            inflight_t *f = &q[qh++ % 4096];
            int k = f->k, dam = f->dam;
            if (t->freeze_paused && !f->frozen)
                d.last_dam = f->dam, d.last_sta14 = f->sta14, d.last_pic = f->pic;
            if (t->freeze && !t->hdv && !marvin_retry_busy(r) &&
                !marvin_playdir_feed(&playdir, f->frozen < 3, tape_key(t, k), FPS, 2))
                continue;
            if (f->lost) {
                if (f->lost == 2 && t->hdv)
                    d.gap = 1;
                marvin_retry_lost(r, 1);
                continue;
            }
            {
                d.last_emit = now;
                marvin_retry_unit_t u;
                memset(&u, 0, sizeof(u));
                u.fps = fps;
                u.meta = &k;
                u.meta_len = sizeof(k);
                const int mute = t->mute_n && k >= t->mute_at && k < t->mute_at + t->mute_n && t->reads[k] <= t->mute_reads;
                if (!t->hdv) {
                    make_dv(frame, k, dam && !t->sound);
                    if (t->still[k])
                        make_still(frame);
                    if (f->pic == 1 && t->strict && !t->still[k])
                        make_mosaic(frame, k, -t->front);
                    if (t->sound) {
                        static const int none[2];
                        put_sound(frame, k, mute ? 2 : t->sound, f->slow ? t->late : none, dam);
                        u.sound = f->slow ? MARVIN_RETRY_SOUND_LATE : MARVIN_RETRY_SOUND_TAPE;
                        marvin_mute_dv(&u.mu, frame, FRAME_LEN);
                    }
                    if (f->frozen > 1)
                        make_still(frame);
                    if (f->sta14)
                        all_sta14(frame);
                    if (f->drop) {
                        make_dv(frame, f->old, 0);
                        for (unsigned i = 0; i < NSEQ * 150; i++)
                            if (i % 150 >= 6 && (i % 150 - 6) % 16)
                                frame[i * 80 + 3] = 0x70;
                    }
                    if (t->atn_frames && t->atn_step) {
                        int bf = 1;
                        int64_t atn = f->drop == 2 || f->frozen > 1 ? ATN_NONE : tape_atn(t, f->drop ? f->old : k, &bf);
                        if (atn != ATN_NONE && t->atn_junk_p > 0 && atn_chance(&d) < t->atn_junk_p)
                            atn = (int64_t)(atn_chance(&d) * ATN_MASK);
                        if (f->pic == 1) {      /* a search picture */
                            const int lost = t->search_atn_lost > 0 && atn_chance(&d) < t->search_atn_lost;
                            if (lost)
                                atn = ATN_NONE;
                            if (g_cue.on)
                                g_cue.pics++, g_cue.pics_sta14 += f->sta14 != 0, g_cue.pics_no_atn += lost;
                        }
                        /* a damaged frame lost some of them, or all where its timecode is gone too */
                        put_atn(frame, atn, bf, tape_step(t, f->drop ? f->old : k), !dam ? 0 : t->notc[k] ? ~0u : (unsigned)(k * 7 + t->reads[k]) * 2654435761u >> 16);
                    }
                    u.data = frame;
                    u.len = FRAME_LEN;
                    u.key_valid = !(dam && t->notc[k]) && !(t->notc2[k] && t->reads[k] > 1);
                    u.key = tape_key(t, f->drop ? f->old : k);
                    u.key_valid &= f->drop != 2 && f->frozen < 3;
                    if (t->mess_n && !f->pic && !f->frozen && k >= t->mess_at && k < t->mess_at + t->mess_n) {
                        const int x = k + 7 * t->reads[k];
                        u.key_valid = x / 9 % 4 == 0;
                        u.key = tape_key(t, k - x % 9);
                    }
                    if (k == t->garble_at && t->garble_at && t->reads[k] <= 1)
                        u.key = KEY_BASE + 77777;
                    u.clock_valid = t->clock != CLOCK_NONE;
                    u.clock = tape_clock(t, k, now);
                    u.mu.clock_valid = u.clock_valid;
                    u.mu.clock = u.clock;
                } else {
                    memset(frame, 0xFF, 188);
                    frame[0] = 0x47;
                    frame[1] = (uint8_t)(0x40 | (VPID >> 8));
                    frame[2] = (uint8_t)(VPID & 0xFF);
                    frame[3] = (uint8_t)(0x10 | (f->cc & 15));
                    if (d.gap) {    /* a gap in the stream: the unit after it counts as damaged */
                        dam = 1;
                        u.lost_before = 1;
                        d.gap = 0;
                    }
                    frame[9] = dam ? 0xEE : mute ? 0xDD : 0x00;
                    u.mu.n = 40;
                    u.mu.zero[0] = mute ? ~(uint64_t)0 : 0;
                    const int still = k != JUNK && t->still[k];
                    make_hdv(frame, still ? STILL_NUMBER : k,
                             k == JUNK ? 0x80000000u + (uint32_t)(f->dts / 3600) + (uint32_t)(f->cc * 7919)
                                       : still ? 0x40000000u + (uint32_t)(k % GOP)
                                       : (uint32_t)k + (t->fresh ? (uint32_t)t->reads[k] << 20 : 0) +
                                         (t->misread_at && k / GOP == t->misread_at / GOP && t->reads[k] == 1 ? 1u << 18 : 0));
                    u.hdv = 1;
                    u.data = frame;
                    u.len = 188;
                    u.picture = 1;
                    u.opens_gop = k % GOP == 0;
                    u.damaged = dam;
                    u.key_valid = u.opens_gop && !(dam && k != JUNK && t->notc[k]);
                    u.key = k != JUNK ? hdv_dts(t, k) : 0;
                    u.dts_valid = !(dam && k != JUNK && t->notc[k]);
                    u.dts = u.key;
                    u.tc_valid = t->gop_tc && u.opens_gop && k != JUNK && !dam;
                    u.tc = k != JUNK ? tape_key(t, k) : 0;
                    if (k == JUNK) {
                        u.opens_gop = u.key_valid = f->opens;
                        u.dts_valid = 1;
                        u.key = u.dts = f->dts;
                    }
                }
                marvin_retry_push(r, now, &u);
                if (k >= -t->front && k < t->n + t->extra && !f->pic)
                    t->got[k] = 1;
            }
        }
        d.hist[d.hn++ & 1023] = d.p;
        if (t->self_p > 0 && !d.dead && marvin_retry_busy(r) && chance(&d) < t->self_p * dt)
            deck_self(&d, now);
        marvin_retry_deck_t dk;
        memset(&dk, 0, sizeof(dk));
        if (d.reset_at > 0 && now >= d.reset_at) {
            d.reset_at = 0;
            dk.bus_reset = 1;
            if (chance(&d) < 0.5) {     /* the command is lost */
                if (pend.a != MARVIN_RETRY_ACT_PLAY)
                    pend.a = MARVIN_RETRY_ACT_NONE;
                if (is_wind(d.want) && d.want != d.state)
                    d.want = d.state;       /* (a wind it had begun goes on) */
            }
        }
        dk.signal = now - d.last_emit < 1.0 && (d.state == DECK_PLAY || d.state == DECK_SEARCH || d.state == DECK_FWD);
        dk.can_send = !(pend.a != MARVIN_RETRY_ACT_NONE && pend.interim);
        if (t->strict && d.state != DECK_STOP)
            d.at_start = 0;
        dk.at_start = d.at_start;
        /* (strict: as the session tells it, marvin_deck_rewind_finished(): stopped, and 3 s after the wind command) */
        if (t->strict)
            dk.at_start = d.at_start && d.state == DECK_STOP && d.want == DECK_STOP && now - d.rew_t > 3.0 &&
                          (t->end_rewind_s <= 0 || d.engine_wind);  /* (the session looks only after a wind) */
        dk.cmd_failed = d.failed;
        d.failed = 0;
        if (fail_t > 0) {
            dk.can_send = 0;
            if (now >= fail_t) {
                dk.cmd_failed = MARVIN_RETRY_CMD_NO_ANSWER;
                dk.can_send = 1;
                fail_t = 0;
            }
        }
        if (t->blank_says == BLANK_HELD) {
            const int k = (int)floor(d.p), stopped = d.state == DECK_STOP;
            if (!on_blank(t, k))
                d.rec_seen = k;
            if (!stopped)
                d.stale_blank = 0;
            else if (!d.was_stopped)
                d.stale_blank = on_blank(t, k) && chance(&d) < 0.5;
            d.was_stopped = stopped;
        } else if (t->blank_says == BLANK_GUESS && !on_blank(t, (int)floor(d.p))) {
            d.rec_seen = (int)floor(d.p);
        }
        const int winding_unit = d.state == DECK_REW || d.state == DECK_FF;
        if (d.cue_wait > 0 && now - d.cue_wait >= CUE_WAIT_S) {     /* told once; the deck goes on */
            d.cue_wait = 0;
            dk.cmd_failed = MARVIN_RETRY_CMD_NO_ANSWER;
            if (g_cue.on)
                g_cue.unanswered = now - g_cue.at;
        }
        if (d.cue_wait <= 0 && (!winding_unit || t->tc_wind || d.want != d.state)) {
            dk.tc_valid = 1;
            const int lag = (int)(t->tc_lag / dt);
            const int at = (int)floor(d.hist[(d.hn - 1 - (lag < d.hn ? lag : d.hn - 1)) & 1023]);
            dk.tc_frames = tape_key(t, at);
            if (t->tc_counter)
                dk.tc_frames = 4321 + at - (int64_t)tape_first(t);
            if (t->strict && at >= -t->front && at < t->n && t->blank[at])
                dk.tc_valid = 0;
            if (t->cass_s > 0 && (at < -t->front || at >= t->n + t->extra) && !t->tc_counter)
                dk.tc_valid = 0;        /* blank */
            if (t->blank_says == BLANK_HELD && on_blank(t, at) && !t->tc_counter) {
                dk.tc_valid = 1;
                dk.tc_frames = tape_key(t, d.stale_blank ? d.long_ago : d.rec_seen);
            }
            if (t->tc_freeze_s > 0 && now >= t->tc_freeze_s) {
                if (!d.tc_frozen) {
                    d.tc_frozen = 1;
                    d.tc_last = dk.tc_frames;
                }
                dk.tc_frames = d.tc_last;
            }
        }
        if (t->no_tc)
            dk.tc_valid = 0;
        if (t->tc_session) {
            if (dk.tc_valid && now >= tc_next && ((winds_now && marvin_retry_busy(r)) || (t->hdv && !t->gop_tc))) {
                tc_said = dk.tc_frames;
                tc_until = now + 1.5;
                tc_next = now + 0.4;
                d.atn_next = fmax(d.atn_next, now + 0.2);
            }
            dk.tc_valid = now < tc_until;
            dk.tc_frames = tc_said;
        }
        if (t->atn_deck) {      /* ABSOLUTE TRACK NUMBER in turn with TIME CODE: between two of its polls; once a second while it plays */
            const int lag = (int)(t->atn_lag / dt);
            int bf;
            const int at = (int)floor(d.hist[(d.hn - 1 - (lag < d.hn ? lag : d.hn - 1)) & 1023]);
            int64_t atn = tape_atn(t, at, &bf);
            if (t->blank_says && t->atn_step && on_blank(t, at)) {
                if (t->blank_says == BLANK_HELD) {
                    atn = tape_atn(t, d.stale_blank ? d.long_ago : d.rec_seen, &bf);
                } else {
                    atn = t->blank_says == BLANK_ZERO ? 0 : blank_guess(t, d.rec_seen, at);
                    bf = 0;
                }
            }
            if (t->atn_play_only && is_wind(d.state))
                atn = ATN_NONE;
            if (atn != ATN_NONE && t->atn_freeze_s > 0 && now >= t->atn_freeze_s) {
                if (!d.atn_frozen) {
                    d.atn_frozen = 1;
                    d.atn_last = atn;
                }
                atn = d.atn_last;
            }
            if (atn != ATN_NONE && now >= d.atn_next) {
                if (t->atn_junk_p > 0 && atn_chance(&d) < t->atn_junk_p)
                    atn = (int64_t)(atn_chance(&d) * ATN_MASK);
                d.atn_said = atn;
                d.atn_said_bf = bf;
                d.atn_until = now + 1.5;
                d.atn_next = now + (winds_now && marvin_retry_busy(r) ? 0.4 : 1.0);
            }
            dk.atn_valid = now < d.atn_until;
            dk.atn = d.atn_said;
            dk.atn_bf = d.atn_said_bf;
            g_atn_told += dk.atn_valid;
        }
        dk.winding = t->says_winding && is_back(d.state) && now - d.moving_t > 1.0;
        if (t->early_state && (d.want == DECK_SEARCH || (t->strict && d.want == DECK_REW)) && now - d.rew_t > 0.5)
            dk.winding = 1;
        if (t->end_rewind_s > 0 && !d.engine_wind)
            dk.winding = 0;
        dk.cues = t->cue_kinds;
        if (d.cue_wait > 0) {       /* nothing goes out and nothing is answered until it is there */
            dk.can_send = 0;
            dk.tc_valid = 0;
            dk.atn_valid = 0;
        }
        if (now >= d.poll_t && d.cue_wait > 0)
            d.poll_t += 1.0;
        if (now >= d.poll_t) {      /* TRANSPORT STATE, once a second */
            d.poll_t += 1.0;
            const int m = t->early_state && is_wind(d.want) && now - d.rew_t > 0.5 ? d.want : d.state;
            d.state_said = m == DECK_STOP ? MARVIN_RETRY_DECK_STOPPED : m == DECK_PLAY ? (t->says_stopped ? MARVIN_RETRY_DECK_STOPPED : MARVIN_RETRY_DECK_PLAYING)
                         : is_back(m) ? MARVIN_RETRY_DECK_BACK : is_fwd(m) ? MARVIN_RETRY_DECK_FORWARD : MARVIN_RETRY_DECK_PAUSED;
            d.state_t = now;
        }
        if (!t->no_state) {
            dk.state = d.state_said;
            dk.state_t = d.state_t;
        }
        dk.slow = d.slow || now - d.fast_since < 1.5;
        dk.slow_now = d.slow && now - d.slow_t > deliver + 0.2;
        if (cfg->slow)
            marvin_retry_set_slow(r, 1, d.trial_left > 0 && (d.slow || d.slow_at > 0 || d.slow_wait), t->slow_rate);
        if (t->slow_tape)
            dk.slow = now - d.fast_since < 2.0;
        if (t->modes && (cfg->slow || t->slow_tape)) {     /* (as the session: else none are told) */
            if (d.slow && speeds[d.mode] == 0 && d.mode_t > 3.0)
                speeds[d.mode] = t->mode_rate[d.mode];
            marvin_retry_set_slow_modes(r, g_found, speeds);
        }
        marvin_retry_action_t a = marvin_retry_tick(r, now, &dk);
        if (g_cue.on) {
            a = MARVIN_RETRY_ACT_NONE;
            const int cue = !g_cue.sent && now >= g_cue.at, play = g_cue.sent && !g_cue.played && g_cue.play_at > 0 && now >= g_cue.play_at;
            if (cue || play) {
                cmd_t c;
                memset(&c, 0, sizeof(c));
                c.a = cue ? MARVIN_RETRY_ACT_CUE : MARVIN_RETRY_ACT_PLAY;
                c.cue_kind = g_cue.kind;
                c.cue_to = g_cue.to;
                deck_take(t, &d, &c, now, q, &qt);
                if (cue)
                    g_cue.sent = 1, g_cue.at = now, g_cue.first_played = -1000000;
                else
                    g_cue.played = 1, g_cue.play_at = now;
            }
        }
        {
            int m = marvin_retry_slow_best(r);
            CHECK(m < 0 || (t->modes && m != g_found), "another mode than the one found");
            if (m >= 0)
                g_found = m;
        }
        if (t->strict && getenv("MARVIN_TEST_LOG")) {
            static const char *const M[] = { "stop", "play", "rew", "search", "fwd", "ff", "pause" };
            static const char *const A[] = { "", "REW", "PLAY", "STOP", "SEARCH", "PLAY_ON", "SEARCH_FWD", "FF", "PAUSE", "CUE" };
            static int was = -1;
            if (d.state != was || a != MARVIN_RETRY_ACT_NONE)
                printf("deck: %7.2f s at %7.2f s of tape: %s%s%s%s%s\n", now, (d.p - t->start) / fps, M[d.state],
                       d.slow ? " slow" : "", a ? ", told " : "", A[a], d.dead ? " (dead)" : "");
            was = d.state;
        }
        if (a != MARVIN_RETRY_ACT_NONE) {
            cmd_t c;
            memset(&c, 0, sizeof(c));
            c.a = a;
            if (a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD)
                c.op = marvin_retry_search_operand(r);
            if (a == MARVIN_RETRY_ACT_CUE)
                c.cue_kind = marvin_retry_cue(r, &c.cue_to);
            if (a == MARVIN_RETRY_ACT_PLAY && (marvin_retry_plays_slow(r) || t->slow_tape)) {
                int m = marvin_retry_slow_mode(r);
                while (m >= 0 && t->mode_rate[m] < 0) {
                    speeds[m] = -1;
                    m = marvin_retry_slow_refused(r);
                }
                c.slow = 1;
                c.mode = m >= 0 ? m : g_found >= 0 ? g_found : 0;
                c.lead = marvin_retry_lead_in(r);
            }
            const int wind = a == MARVIN_RETRY_ACT_REW || a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD ||
                             a == MARVIN_RETRY_ACT_FF || a == MARVIN_RETRY_ACT_CUE;
            if (t->play_unanswered && a == MARVIN_RETRY_ACT_PLAY && winds_now)
                fail_t = now + 3.0;
            winds_now = wind;
            if (wind)
                aiming = true_frame(r, r->aim, &aim) && true_frame(r, r->aim + r->preroll, &before);
            else if (a == MARVIN_RETRY_ACT_PLAY && aiming)
                aiming = 2;
            if (d.dead) {
                if (t->seed & 1)
                    d.failed = MARVIN_RETRY_CMD_NO_ANSWER;
            } else if (t->ignore_p > 0 && chance(&d) < t->ignore_p) {
                /* accepted and ignored */
            } else if (t->late_p > 0 && chance(&d) < t->late_p) {
                pend = c;
                pend.at = now + 0.5 + chance(&d) * t->late_s;
                if (chance(&d) < 0.5)
                    pend.interim = 1;
            } else {
                pend.a = MARVIN_RETRY_ACT_NONE;  /* (the newer command wins) */
                deck_take(t, &d, &c, now, q, &qt);
            }
            if (wind && !d.dead) {
                if (t->reset_p > 0 && chance(&d) < t->reset_p)
                    d.reset_at = now + chance(&d) * 4;
                if (t->dead_after_wind && ++d.winds >= t->dead_after_wind)
                    d.dead = 1;
            }
        }
        {
            marvin_retry_stats_t hs;
            marvin_retry_get_stats(r, &hs);
            g_phases |= 1u << hs.phase;
            if (hs.phase == MARVIN_RETRY_IDLE && !hs.waiting && hs.held_s > g_idle_held)
                g_idle_held = hs.held_s;
        }
        /* the session ends a capture whose deck stays silent */
        if (t->strict && !marvin_retry_busy(r) && qh == qt && now - d.last_emit > 60 && now > 120)
            break;
        if (t_end && now - t_end > 10 && !marvin_retry_busy(r) && (qh == qt || t->freeze) &&
            (!t->strict || (d.state == d.want && d.p > t->n + t->extra))) {
            marvin_retry_stats_t ps;
            marvin_retry_get_stats(r, &ps);
            if ((ps.phase == MARVIN_RETRY_IDLE && !ps.waiting) || now - t_end > 40)
                break;
        }
    }
    g_total_s = t_end;
    g_end_s = now;
    g_unfinished = now >= max_s;
    g_furthest = d.furthest < t->n ? d.furthest : t->n;
    marvin_retry_flush(r);
    marvin_retry_log_totals(r);
    marvin_retry_get_stats(r, st);
    marvin_retry_get_learned(r, &g_learned);
    marvin_retry_free(r);
    g_atn_tape = NULL;
    free(frame);
}

/* every frame once, in order; returns the damaged ones */
__attribute__((unused)) static int check_complete(const tape_t *t, const out_t *o, const char *what)
{
    int ok = o->n == t->n;
    for (int i = 0; ok && i < o->n; i++)
        if (o->idx[i] != i) ok = 0;
    if (!ok) {
        printf("FAIL %s: output not the tape in order (%d of %d units)\n", what, o->n, t->n);
        for (int i = 1; i < o->n; i++)
            if (o->idx[i] != o->idx[i - 1] + 1) {
                printf("  first break at %d: %d -> %d\n", i, o->idx[i - 1], o->idx[i]);
                break;
            }
        g_failures++;
    }
    int bad = 0;
    for (int i = 0; i < o->n; i++)
        bad += o->bad[i];
    return bad;
}

static void cfg_def(marvin_retry_cfg_t *c)
{
    marvin_retry_cfg_defaults(c);
}

__attribute__((unused)) static out_t g_out;

#endif /* RETRY_SIM_H */
