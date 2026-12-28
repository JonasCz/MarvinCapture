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

/* Retry of bad tape sections: see pin_retry.h for the method. */

#define _FILE_OFFSET_BITS 64
#include "pin_retry.h"
#include "dv_error.h"
#include "dv_audio.h"
#include "dv_subcode.h"
#include "pin_slowtry.h"
#include "pin_sndalign.h"
#include "../core/pin_fs.h"
#include <stdarg.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define SEEK64(f, o) _fseeki64((f), (o), SEEK_SET)
#else
#define SEEK64(f, o) fseeko((f), (off_t)(o), SEEK_SET)
#endif

#define SND_FRAMES 750        /* frames whose late sound is kept (up to 17 MB); it is mended in pieces of that */
#define SND_KEEP 100          /* ... which overlap by this many */
#define SND_REFS 12           /* undamaged frames tried on either side of damaged sound */
#define SND_RUN_ON 8          /* frames read past the section when its last frames' sound is damaged: the
                                 delay (3 frames) and a frame to measure it on */
#define SND_BREAK_S 2.0       /* after another slow speed was sent */
#define ANCHOR_S 1.0          /* good tape kept in front of a section to line a re-read up on */
#define REW_GUESS 20.0        /* wind speed before one was measured: landing short costs one
                                 more short wind, overshooting costs reading it all at 1x */
#define REW_LATENCY_S 0.5     /* from REW sent to the tape moving */
#define SEARCH_GUESS 10.0     /* reverse search speed before one was measured */
#define SEARCH_LONG_S 60.0    /* AUTO: a search longer than this (and twice a REW) takes REW */
#define SEARCH_PROBE_S 6.0    /* a search the deck accepted but still plays forward after this:
                                 it does not search back */
#define SEARCH_START_MAX_S 6.0 /* a deck may take this long from PLAY to searching back (the Canon
                                 ZR85: about 3 s of IN_TRANSITION); the wind time counts from when
                                 it is seen moving back, and PLAY waits for that up to here */
#define FRAME_LAG_S 0.3       /* a picture reaches the engine this long after the deck read it */
#define JOIN_MIN_S 1.0        /* the shortest join gap: one bad spot is re-read at once */
#define JOIN_MAX_S 30.0       /* the longest one */
#define SETTLE_S 1.0          /* learned preroll: the deck's moment to settle after PLAY */
#define STOP_SETTLE_S 0.25    /* PLAY after a STOP: this long after the deck answered the STOP (a
                                 PLAY right after it, the NV-GS17 of 2026-12-18, left the deck
                                 reporting "stopped" while it played) */
#define PREROLL_MIN_S 1.0
#define PREROLL_SLOW_S 1.5    /* learned preroll, slow re-read: this much more, for the deck to change
                                 from PLAY to slow motion before the section (never slow play straight
                                 from a search, docs/slow-play.md) */
#define SLOW_AFTER_S 2.5      /* slow re-reads: good tape held after the damage, for the frames late sound is measured on
                                 (SND_RUN_ON) and the way back to normal speed */
#define SAME_SPEED 1.2        /* slow modes closer than this are one speed (measured; 1/3, 1/5, 1/10, 1/15) */
#define SURVEY_MIN_S 1.0      /* another mode is not begun closer before the section than this */
#define SURVEY_MODE_S 4.5     /* measuring a mode takes this long ... */
#define SURVEY_MAX_S 10.0     /* ... and all of them get so much tape at most */
#define LEAD_BLIND_S 1.0      /* without a timecode to go by, slow play begins after so much tape */
#define REENC_YES 100         /* so many frames of STA 14 only in a row: a source that re-encodes ... */
#define REENC_NO 25           /* ... so many others: one that does not */
#define MOVE_MIN_S 0.4        /* PLAY goes out only when a search has moved the tape for this long: how far the deck runs on
                                 is steady from then on (Canon MV890: 5 to 7 s of tape, but 1 s from a search just begun) */
#define SPARE_S 0.8           /* tape kept beside what a change of speed takes, as learned */
#define LEAD_MAX_S 6.0
#define SLOWEST 15.0          /* a slow mode not known yet may run at 1/15 */
#define PLAY_ON_MIN_S 0.5     /* back to normal speed: not before this after the command ... */
#define PLAY_ON_MAX_S 10.0    /* ... and not waited for longer than this */
#define PREROLL_REW_S 6.0     /* learned preroll before a landing was measured: REW ... */
#define PREROLL_SEARCH_S 3.0  /* ... reverse search (DV pictures show where it is) */
#define DENSE_GUESS_S 10.0    /* sections closer than this (or the measured retry cycle) are dense */
#define WHOLE_CLEAN_S 120.0   /* AUTO turned to the whole tape: after this much clean tape it was only a bad stretch */
#define WHOLE_STREAK 3        /* AUTO: this many dense sections at the longest join gap: whole tape */
#define NOSIG_TRIGGER_S 2.0   /* a section open when the signal ends is retried after this */
#define NOSIG_WHOLE_S 15.0    /* WHOLE: the end of the recording (blank tape) */
#define REREAD_NOSIG_S 5.0    /* a re-read that stops delivering ends its attempt */
#define MAX_REW_S 180.0       /* a wind longer than this is not right: play */
#define MAX_RESEEKS 3         /* re-winds of one attempt after landing too late / too early */
#define LATE_WIND_S 1.5       /* HDV: after a landing too late the next wind is longer by this (twice, 3 times this) */
#define SEARCH_PICS_S 8.0     /* HDV: search pictures come for so long after PLAY at most (HDR-HC1E about 1 s, HV10 up to 6) ... */
#define SEARCH_PICS_MAX_S 30.0 /* ... with proof that the tape was wound back */
#define NEAR_S 600.0          /* keys further apart are not the same recording */
#define BREAK_JUMP_S 1.0      /* a key / clock off by more than this from the run: a scene change */
#define BREAK_HOLE_S 10.0     /* ... unless frames were lost in transit there (that far ahead) */
#define BREAK_CONFIRM_DV 3    /* frames in a row from the new run confirm a scene change */
#define BREAK_CONFIRM_HDV 2   /* GOPs */
#define END_AGAIN_S 10.0      /* a recording's end that comes back after it was retried */
#define DTS_WRAP (INT64_C(1) << 33)
#define KEYS_MAX_S 60.0       /* keys_repair(): the longest dropout */
#define KEYS_RATE_MIN 0.6     /* ... and the frames that came per timecode (2 frames more or less always pass). A deck that */
#define KEYS_RATE_MAX 1.6     /* loses a DVCAM tape falls back to DV speed, 1/1.5 of the tape's: 3 frames for 2; the other way
                                 round 2 for 3 */

typedef struct {
    uint8_t *data;          /* NULL: in the temporary file at off */
    int64_t off;
    size_t len;
    void *meta;
} unit_t;

typedef struct {
    unit_t *u;
    int n, cap;
    int key_valid;
    int64_t key;
    int dtc_valid;          /* the deck's TIME CODE when the slot arrived (HDV targets) */
    int64_t dtc;
    double pos;             /* tape seconds from the capture's first unit to this slot's start */
    double dur;             /* tape seconds in it */
    uint8_t *map;           /* DV block grades; NULL = all good */
    int grade;              /* DV worst grade */
    int pics, damaged;      /* HDV pictures, damaged ones */
    int hole;               /* data lost in transit before / in it */
    unsigned lost;          /* HDV: how many of its units say so (pin_retry_unit_t.lost_before) */
    int complete;           /* HDV: closed by the next GOP */
    int ldts_valid;         /* HDV: the DTS of its last picture */
    int64_t ldts;
    int retried;            /* part of a section that was retried: never opens one again */
    int edge;               /* near an edge of a recording (cfg.ignore_s): damage here is kept */
    int extra;              /* DV: one more than the tape has there: the deck made it up in a dropout (keys_repair()) */
    int tail;               /* DV: came after a wind was asked for: its damage may be the deck's, leaving PLAY */
    unsigned mend_read;     /* read + 1 of the attempt that last counted this slot as mended */
    unsigned read;
    int mended;
    size_t bytes;
    /* DV sound, with cfg.slow (sound_mend()) */
    pin_snd_layout_t snd;   /* n: the samples per channel */
    int snd_sure;           /* snd is this frame's as on the tape (0: none found, or a slow read's) */
    int late;               /* only a slow read has this frame: its sound was late, the error code is in its place */
    int no_match;           /* its sound could not be mended for want of a delay */
    unsigned heard;         /* the frame in r->snd with the slow read of it, 0 none */
} slot_t;

/* The late sound of a slow re-read. */
typedef struct {
    int at, n;              /* its samples in sound_t.pcm */
    int ok[2];              /* the block group's samples are all good */
    int follows;            /* the sound runs on from the frame before */
    int breaks;             /* ... and not into the next */
    int key_valid;
    int64_t key;
    pin_snd_layout_t snd;
    int match[4];           /* where the held frame's channel was found, + 1; 0 not tried, -1 not found */
    uint8_t hdr[PIN_SND_AUDIO_BLOCKS][8];
} heard_t;

typedef struct {
    int16_t *pcm[4];
    int cap, used;
    heard_t f[SND_FRAMES];
    int n;
    unsigned base;          /* the number of f[0] (slot_t.heard), never used twice */
    dv_audio_pcm_t held;    /* the sound of held_of */
    const slot_t *held_of;
    /* of the attempt, for its log line */
    int delay[4], delay_known[4];
    unsigned fixed, kept;
    const char *why;
} sound_t;

/* What the log tells (rlog()): nothing else depends on it. */
enum { LAP_WIND = 0, LAP_SEEK, LAP_READ, LAP_SPEED, LAPS };

typedef struct {
    unsigned slots;         /* bad ones */
    unsigned holes;         /* of them, with frames lost before them */
    unsigned long long video, sound, track[2];  /* DV: damaged blocks; those of video on even / odd tracks (the heads) */
    unsigned long long pics;    /* HDV: damaged pictures */
} damage_t;

typedef struct {
    double lap_t;           /* the last call, 0 none */
    double lap[LAPS], lap0[LAPS], sec_lap0[LAPS];   /* in all; when the attempt, the section began */
    damage_t before, first;     /* the same */
    unsigned winds0;        /* rewinds when the section began */
    double fwd_t;           /* the deck played forward again after this wind, 0 not yet */
    double back_t;          /* the deck was told to go back to the tape's speed, 0 not, or it is */
    int way;                /* how the attempt reads: index of by_way */
    unsigned read_n, read_bad;  /* frames / GOPs read in the attempt, damaged ones */
    /* of the capture */
    unsigned long long bad_first, bad_left, by_attempt[4];
    unsigned landings, late;
    double land_err, land_abs, land_max;
    struct {
        unsigned n;
        unsigned long long read, bad, mended;
        double blocks, bad_blocks, s;
    } by_way[PIN_RETRY_SLOW_MODES + 2];     /* the slow modes, a slow speed not told, normal speed */
} tally_t;

struct pin_retry {
    pin_retry_cfg_t cfg;
    pin_retry_release_fn release;
    void *user;

    slot_t **s;             /* the FIFO, oldest first */
    int n, cap;
    double pos;             /* tape seconds appended so far */
    double fps;
    int hdv;
    size_t held_bytes;
    size_t budget;

    pin_retry_phase_t phase;
    int sec_start, first_bad, last_bad, sec_end;
    int attempt;
    unsigned read;          /* the current read */
    double last_push;

    /* winding */
    pin_retry_action_t act;
    double trigger_t, rew_t, play_t, wind_start_t;
    double pos_at_rew, dist_s;
    int tc_seen;            /* the deck answered TIME CODE during this wind */
    int reseeks;
    int play_failed;
    int stop_wait;          /* PLAY waits for the STOP before it to be answered ... */
    double stop_done_t;     /* ... (then, 0 not yet) and STOP_SETTLE_S more */
    int tail_ok;            /* units still continue the held tape (REW not effective yet) */
    int seek_tail;          /* HDV, seeking: the GOP being read continues the held tape */
    int cand_valid;         /* seeking: the last keyed unit, which the next one must follow before
                               it counts (a deck can send a stale frame right after PLAY) */
    int64_t cand_key;
    /* seeking, for the log: units since PLAY without a key, not following the one before, and
     * keyed but before the section; the last of the latter */
    unsigned sk_nokey, sk_nofollow, sk_before;
    int64_t sk_last_key;
    int gated;             /* PLAY of this wind waited for the deck to start winding: its landing
                               says nothing about the stop lead */
    int64_t rew_tc;         /* the deck's TIME CODE when the REW went out */
    int rew_tc_valid;
    int64_t wtc;            /* the deck's last TIME CODE while this wind runs, for its speed */
    double wtc_t;
    int wtc_valid;
    /* the way of winding: -1 REW, else the index of the reverse search operand */
    int wind_op;
    unsigned sent_op;       /* the operand of the last PIN_RETRY_ACT_SEARCH handed out */
    signed char srch_ok[PIN_RETRY_SEARCH_OPS];  /* pin_retry_learned_t.search_ok */
    double srch_rate[PIN_RETRY_SEARCH_OPS];
    double srch_lead[PIN_RETRY_SEARCH_OPS];
    /* DV pictures the deck sends while it searches back: where it is, 25 times a second */
    int64_t ftc, ftc0, pk;
    double ftc_t, ftc0_t;
    int ftc_valid, ftc0_valid, pk_valid;
    int go_measured;        /* PLAY of this wind went out on a measured speed: the landing says
                               something about the stop lead */
    double preroll;         /* this wind's preroll (preroll_for()) */
    double rew_spread, srch_spread[PIN_RETRY_SEARCH_OPS];  /* pin_retry_learned_t *_spread_s */
    const char *go_why;     /* what made PLAY go out (debug log) */
    double go_ahead;        /* where the deck was then, seconds after the section start (log) */
    double moving_t;        /* when the deck was first seen moving back in this wind (0: not yet) */

    /* re-read */
    int cursor, matched;
    double seek_s;          /* tape seconds read since PLAY before the first match */
    unsigned mended_now;    /* slots mended in this attempt */
    unsigned mended_sec;    /* ... in this section */

    /* slow re-reads (cfg.slow; see the header) */
    int slow_trying;        /* the slow mode is being looked for */
    double slow_speed;      /* 0 not known */
    int slow_play;          /* the last PLAY handed out was a slow one */
    int bonus;              /* 1: this section gets one attempt more, the mode was looked for in it */
    int ext;                /* the re-read passed the section and plays on until the mode is found ... */
    double ext_pos;         /* ... from this tape position on */
    int settling;           /* the section is done, the deck goes back to normal speed (HOLDING) */
    double settle_pos;      /* tape position where the section ended */
    double settle_t;        /* the command for it went out (0: not yet) */
    sound_t *snd;           /* the slow read's sound, NULL until there is some */
    unsigned heard;         /* the frame arriving is this one in it, 0 none */
    int run_on;             /* frames read past the section for it */
    double snd_from;        /* no use before this time (pin_retry_sound_break()) */
    uint8_t *mutebuf;       /* a frame with the error code for its sound */
    size_t mutecap;
    int coast;              /* the damage is passed: the deck goes back to the tape's speed within the held tape ... */
    double coast_t;         /* ... told so then */
    int from_cursor;        /* the next wind starts where the re-read is, not after the held tape */
    int slow_found;         /* pin_retry_set_slow_modes() */
    double mode_speed[PIN_RETRY_SLOW_MODES];
    int mode;               /* the running attempt's, -1 the one found */
    unsigned mode_mask;     /* the modes this section was read in */
    int mode_best, mode_take;   /* better than the one found: in this section so far, to be handed out; -1 */
    double found_share, best_share;     /* damaged blocks in what they read of this section, -1 not read */
    unsigned bad_before;    /* bad slots when the attempt began */
    double rd_bad, rd_blocks;   /* read in it */
    int mode_judged;
    int slow_asked;         /* cfg.slow as given */
    int lead_in;            /* pin_retry_lead_in() */
    int replay;             /* the PLAY to come is another one after the same wind, in another mode (survey()) */
    double seek_t;          /* the last PLAY went out */
    int probing;            /* the attempt's mode is not known yet: measured on the way to the section */
    int repeated;           /* the section was read in all the deck's speeds, and this attempt or one before is again in one */
    int64_t read_key;       /* DV, re-reading: the timecode of the frame before */
    int read_key_valid;
    int reenc;              /* pin_retry_reencodes() */
    int run14, run_other;   /* until that is known: frames in a row that are STA 14 only, that are not */
    /* how far the tape moves with a transport command (s of tape; 0 not known yet) */
    double rew_coast, srch_coast[PIN_RETRY_SEARCH_OPS];     /* winding back, from PLAY until it plays */
    double slow_move, back_move;    /* playing on, from the command until it plays slowly / at normal speed */
    int go_pos;             /* PLAY of this wind went out on a position ... */
    double go_at;           /* ... this far after the section start */
    int slow_missed;        /* that came too late for the damage once in this section */
    int64_t slow_key;       /* slow play was asked for at this timecode ... */
    int slow_key_valid;
    double back_pos, back_from_t;   /* PIN_RETRY_ACT_PLAY_ON went out there, then (0: not, or measured) */
    int join_pass;          /* the attempt running reads the seam, at normal speed */
    slot_t *pend;           /* HDV: the re-read GOP being assembled */

    int64_t deck_tc;
    double deck_tc_t;
    int deck_tc_valid;
    unsigned long lost_pending;

    int tail_dts_valid;     /* HDV: the DTS of the newest picture held (or left out since, see tail_cut()) */
    int64_t tail_dts;
    int wind_seen;          /* the deck's TRANSPORT STATE said that it winds back, since the last wind */
    int cut_due;            /* HDV: ... and goes once it is known that the deck wound back */
    double way_t;           /* the re-read was last seen to come nearer to the section, 0 not in this wind */
    double cut_pos;         /* HDV: what is held from here on came after the wind was asked for */
    unsigned long long not_tape;    /* HDV, for the log: GOPs not taken for the tape in this wind (not_there_yet()) */
    int skip_valid;         /* given up with the deck somewhere before the held tape's end: what it plays until it has
                               passed this key was read already */
    int64_t skip_key;
    double skip_pos;        /* its tape position */
    double skip_s;          /* ... and how much was left out */
    uint8_t *prev;          /* the previous DV frame of the running read (block grades) */
    size_t prev_len, prev_cap;
    uint8_t *mapbuf;        /* block grades of the frame being graded */
    size_t mapcap;

    /* adaptive join gap */
    double join;
    double last_sec_end;    /* tape position where the previous section ended */
    int have_last_sec;
    int dense_streak;
    double last_span;       /* from the first to the last damage of the previous section (s of tape) */
    int whole;              /* holding from the first damage to the end of the recording */
    double rew_from;
    /* edges of recordings (cfg.ignore_s): the capture's start, the signal ending or coming back,
     * scene changes */
    double edge_until;      /* slots starting before this tape position are near an edge */
    int gap_marked;         /* the signal is away and the end before it was marked */
    int run_valid;          /* the last keyed slot of the running recording */
    int64_t run_key;
    double run_pos;
    int run_clock_valid;
    int64_t run_clock;
    int brk_n;              /* keyed slots in a row that do not continue the run (0 = none) */
    double brk_pos;         /* where the first of them starts */
    int64_t brk_key;        /* the last of them */
    double brk_kpos;
    int brk_clock_valid;
    int64_t brk_clock;
    int end_sec_valid;      /* a section was retried when the signal ended: where the end was */
    double end_sec_pos;        /* tape position when this attempt's wind was asked for */

    /* the temporary file */
    FILE *sf;
    char spath[1200];
    int64_t send;
    int spool_failed;
    uint8_t *iobuf, *mbuf;
    size_t iocap, mcap;

    pin_retry_stats_t st;
    tally_t tl;
    pin_retry_log_fn log;
    void *log_user;
};

/* A line for the debug log (pin_retry_set_log()). */
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void rlog(const pin_retry_t *r, const char *fmt, ...);
static int slot_bad(const pin_retry_t *r, const slot_t *s);

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void rlog(const pin_retry_t *r, const char *fmt, ...)
{
    if (!r->log)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    r->log(r->log_user, buf);
}

void pin_retry_set_audio_whole(pin_retry_t *r, int on)
{
    r->cfg.audio_whole = on;
}

void pin_retry_set_log(pin_retry_t *r, pin_retry_log_fn fn, void *user)
{
    if (!r) return;
    r->log = fn;
    r->log_user = user;
}

/* ---- small helpers ---------------------------------------------------- */

void pin_retry_cfg_defaults(pin_retry_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->attempts = PIN_RETRY_ATTEMPTS_DEFAULT;
    c->window_s = PIN_RETRY_WINDOW_DEFAULT;
    c->trigger = PIN_RETRY_TRIGGER_ANY;
    c->preroll_s = PIN_RETRY_PREROLL_DEFAULT;
    c->join_s = 0;
    c->mode = PIN_RETRY_MODE_AUTO;
    c->storage = PIN_RETRY_STORE_AUTO;
}

void pin_retry_cfg_clamp(pin_retry_cfg_t *c)
{
    if (c->attempts < 1 || c->attempts > PIN_RETRY_ATTEMPTS_MAX)
        c->attempts = c->attempts > PIN_RETRY_ATTEMPTS_MAX ? PIN_RETRY_ATTEMPTS_MAX
                                                          : PIN_RETRY_ATTEMPTS_DEFAULT;
    if (!(c->window_s > 0))
        c->window_s = 0;    /* automatic */
    else if (c->window_s < PIN_RETRY_WINDOW_MIN)
        c->window_s = PIN_RETRY_WINDOW_MIN;
    if (c->storage != PIN_RETRY_STORE_FILE && c->storage != PIN_RETRY_STORE_RAM)
        c->storage = PIN_RETRY_STORE_AUTO;
    if (c->mode != PIN_RETRY_MODE_SECTIONS && c->mode != PIN_RETRY_MODE_WHOLE)
        c->mode = PIN_RETRY_MODE_AUTO;
    if (c->wind != PIN_RETRY_WIND_REW && c->wind != PIN_RETRY_WIND_SEARCH)
        c->wind = PIN_RETRY_WIND_AUTO;
    double wmax = c->storage == PIN_RETRY_STORE_RAM ? PIN_RETRY_WINDOW_MAX_RAM : PIN_RETRY_WINDOW_MAX;
    if (c->window_s > wmax) c->window_s = wmax;
    c->spool_dir[sizeof(c->spool_dir) - 1] = 0;
    if (c->trigger != PIN_RETRY_TRIGGER_UNCORRECTED)
        c->trigger = PIN_RETRY_TRIGGER_ANY;
    if (!(c->preroll_s >= 0)) c->preroll_s = 0;
    if (c->preroll_s > PIN_RETRY_PREROLL_MAX) c->preroll_s = PIN_RETRY_PREROLL_MAX;
    if (!(c->ignore_s >= 0)) c->ignore_s = 0;
    if (c->ignore_s > PIN_RETRY_IGNORE_MAX) c->ignore_s = PIN_RETRY_IGNORE_MAX;
    if (!(c->join_s >= 0)) c->join_s = 0;
    double jmax = c->window_s > 0 && c->window_s / 2 < JOIN_MAX_S ? c->window_s / 2 : JOIN_MAX_S;
    if (c->join_s > jmax) c->join_s = jmax;
}

int64_t pin_retry_tc_frames(int hour, int minute, int second, int frame, double fps)
{
    int nominal = fps > 27 ? 30 : 25;
    if (fps > 45) nominal = fps > 55 ? 60 : 50;
    return (((int64_t)hour * 60 + minute) * 60 + second) * nominal + frame;
}

int64_t pin_retry_clock_s(int year, int month, int day, int hour, int minute, int second)
{
    /* days from civil (H. Hinnant) */
    int64_t y = year - (month <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return ((days * 24 + hour) * 60 + minute) * 60 + second;
}

/* a - b in key units, for DTS modulo 2^33 */
static int64_t key_diff(const pin_retry_t *r, int64_t a, int64_t b)
{
    int64_t d = a - b;
    if (r->hdv) {
        d %= DTS_WRAP;
        if (d < 0) d += DTS_WRAP;
        if (d >= DTS_WRAP / 2) d -= DTS_WRAP;
    }
    return d;
}

/* key units per second */
static double key_rate(const pin_retry_t *r)
{
    if (r->hdv)
        return 90000.0;
    return r->fps > 27 ? 30.0 : 25.0;
}

/* TIME CODE frames per second (pin_retry_tc_frames()'s nominal rate) */
static double key_rate_tc(const pin_retry_t *r)
{
    return r->fps > 27 ? 30.0 : 25.0;
}

static double key_seconds(const pin_retry_t *r, int64_t a, int64_t b)
{
    return (double)key_diff(r, a, b) / key_rate(r);
}

/* DV: timecode b is the one after a, allowing for drop-frame timecode. */
static int key_next(const pin_retry_t *r, int64_t a, int64_t b)
{
    return b == a + 1 || (r->fps > 27 && b == a + 3);
}

static int key_near(const pin_retry_t *r, int64_t a, int64_t b)
{
    double d = key_seconds(r, a, b);
    return d > -NEAR_S && d < NEAR_S;
}

/* HDV: picture b decodes right after picture a (one picture's DTS step, 90 kHz). */
static int dts_follows(const pin_retry_t *r, int64_t a, int64_t b)
{
    int64_t d = b - a;
    d %= DTS_WRAP;
    if (d < 0) d += DTS_WRAP;
    double step = 90000.0 / (r->fps > 1 ? r->fps : 25.0);
    return d > 0 && d <= 1.6 * step;
}

static double join_gap(const pin_retry_t *r)
{
    if (r->cfg.join_s > 0)
        return r->cfg.join_s;
    return r->join > 0 ? r->join : JOIN_MIN_S;
}

/* The longest section held: as set, or automatic (a whole tape with the temporary file; the
 * RAM limit without one). */
static double window_eff(const pin_retry_t *r)
{
    int ram = r->cfg.storage == PIN_RETRY_STORE_RAM || r->spool_failed;
    double w = r->cfg.window_s > 0 ? r->cfg.window_s : ram ? PIN_RETRY_WINDOW_MAX_RAM
                                                           : PIN_RETRY_WINDOW_AUTO;
    return ram && w > PIN_RETRY_WINDOW_MAX_RAM ? PIN_RETRY_WINDOW_MAX_RAM : w;
}

static double join_max(const pin_retry_t *r)
{
    double w = window_eff(r) / 2;
    return w < JOIN_MAX_S ? w : JOIN_MAX_S;
}

/* Gaps between sections below this make the tape "dense": the cost of a retry cycle, when
 * measured, at least twice the join gap. */
static double dense_gap(const pin_retry_t *r)
{
    double c = r->st.cycle_s > 0 ? r->st.cycle_s : DENSE_GUESS_S;
    double j = 2 * join_gap(r);
    return c > j ? c : j;
}

static void learn(double *v, double x)
{
    if (!(x > 0) || !isfinite(x))
        return;
    *v = *v > 0 ? 0.5 * *v + 0.5 * x : x;
}

/* ---- ways of winding back --------------------------------------------- */

static const uint8_t SEARCH_OPS[PIN_RETRY_SEARCH_OPS] = { 0x4f, 0x4e, 0x4d, 0x4c, 0x4b, 0x4a, 0x49 };

unsigned pin_retry_search_op(int i)
{
    return i >= 0 && i < PIN_RETRY_SEARCH_OPS ? SEARCH_OPS[i] : 0;
}

/* The learned speed / stop lead of this wind's way of winding. */
static double *wind_rate_p(pin_retry_t *r)
{
    return r->wind_op >= 0 ? &r->srch_rate[r->wind_op] : &r->st.rew_rate;
}

static double *wind_lead_p(pin_retry_t *r)
{
    return r->wind_op >= 0 ? &r->srch_lead[r->wind_op] : &r->st.stop_lead_s;
}

static double *coast_p(pin_retry_t *r)
{
    return r->wind_op >= 0 ? &r->srch_coast[r->wind_op] : &r->rew_coast;
}

/* A tape movement measured: x s of tape, may be backward. */
static void learn_move(double *v, double x)
{
    if (!isfinite(x) || fabs(x) > 60)
        return;
    x = *v != 0 ? 0.6 * *v + 0.4 * x : x;
    *v = x != 0 ? x : 0.001;    /* 0: not known */
}

/* How long before the section slow play is asked for. */
static double lead_len(const pin_retry_t *r)
{
    if (r->slow_move == 0)
        return PIN_RETRY_SLOW_LEAD_S;
    double d = (r->slow_move > 0 ? r->slow_move : 0) + SPARE_S;
    return d < SPARE_S + 0.5 ? SPARE_S + 0.5 : d > LEAD_MAX_S ? LEAD_MAX_S : d;
}

/* How much good tape after the damage a slow re-read needs. */
static double after_len(const pin_retry_t *r)
{
    double d = r->back_move + SPARE_S;
    return d < SLOW_AFTER_S ? SLOW_AFTER_S : d > PLAY_ON_MAX_S ? PLAY_ON_MAX_S : d;
}

static double *spread_p(pin_retry_t *r, int op)
{
    return op >= 0 ? &r->srch_spread[op] : &r->rew_spread;
}

int pin_retry_plays_slow(const pin_retry_t *r)
{
    return r && r->cfg.slow && !r->hdv && !r->join_pass;
}

void pin_retry_set_slow(pin_retry_t *r, int on, int trying, double speed)
{
    if (!r)
        return;
    if (!on)
        r->cfg.slow = 0;
    r->slow_trying = trying && r->cfg.slow;
    r->slow_speed = speed;
}

/* ---- the deck's other slow modes (see the header) ----------------------- */

void pin_retry_set_slow_modes(pin_retry_t *r, int found, const double speed[PIN_RETRY_SLOW_MODES])
{
    if (!r)
        return;
    r->slow_found = found >= 0 && found < PIN_RETRY_SLOW_MODES ? found : -1;
    memcpy(r->mode_speed, speed, sizeof(r->mode_speed));
}

int pin_retry_slow_mode(const pin_retry_t *r)
{
    return r && !r->join_pass ? r->mode : -1;
}

int pin_retry_slow_best(pin_retry_t *r)
{
    int m = r ? r->mode_take : -1;
    if (r)
        r->mode_take = -1;
    return m;
}

/* A mode a section read in those of mask can still be read in, from the one found on; -1 none. One that is as fast as one
 * of them is the same to the deck. */
static int next_mode(const pin_retry_t *r, unsigned mask)
{
    if (r->slow_found < 0 || r->hdv || r->slow_trying)
        return -1;
    for (int k = 0; k < PIN_RETRY_SLOW_MODES; k++) {
        int i = (r->slow_found + k) % PIN_RETRY_SLOW_MODES, same = mask >> i & 1;
        double v = r->mode_speed[i];
        for (int j = 0; j < PIN_RETRY_SLOW_MODES && v > 0; j++)
            same |= (mask >> j & 1) && r->mode_speed[j] > v / SAME_SPEED && r->mode_speed[j] < v * SAME_SPEED;
        if (!same && v >= 0)
            return i;
    }
    return -1;
}

/* The attempts this section gets at most, as far as is known now. */
static int attempts_max(const pin_retry_t *r)
{
    int n = r->attempt, set = r->cfg.attempts + r->bonus;
    unsigned mask = r->mode_mask;
    if (r->slow_found >= 0)
        mask |= 1u << (r->mode >= 0 ? r->mode : r->slow_found);
    for (int i; (i = next_mode(r, mask)) >= 0; n++)
        mask |= 1u << i;
    n += r->cfg.slow && r->slow_found >= 0 && !r->repeated;
    return n > set ? n : set;
}

int pin_retry_slow_refused(pin_retry_t *r)
{
    if (!r || r->mode < 0)
        return -1;
    r->mode_speed[r->mode] = -1;
    r->mode_mask |= 1u << r->mode;
    int m = next_mode(r, r->mode_mask);
    r->mode = m == r->slow_found ? -1 : m;
    r->repeated |= m < 0;
    r->probing = m >= 0 && r->mode_speed[m] == 0;
    r->lead_in = r->phase == PIN_RETRY_SEEKING && !r->matched && r->cfg.slow && !r->probing;
    if (m >= 0)
        r->mode_mask |= 1u << m;
    else if (!r->cfg.slow)
        r->slow_play = 0;       /* the tape's own mode */
    return r->mode;
}

int pin_retry_reencodes(const pin_retry_t *r)
{
    return r ? r->reenc : -1;
}

int pin_retry_lead_in(const pin_retry_t *r)
{
    return r && r->lead_in;
}

static int video_bad(const slot_t *s);

/* Damaged by the deck as it left PLAY: no slow read for that, it is read at normal speed after the damage (or with the
 * seam, settle_check()). */
static int tail_bad(const pin_retry_t *r, const slot_t *s)
{
    return s->tail && r->cfg.slow && !r->hdv && !r->join_pass && slot_bad(r, s);
}

/* Slots still bad, but for those that only wait for their sound at normal speed (slot_t.late). */
static unsigned tape_bad(const pin_retry_t *r)
{
    unsigned n = 0;
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++) {
        const slot_t *s = r->s[i];
        n += slot_bad(r, s) && !tail_bad(r, s) && (!s->late || s->hole || video_bad(s));
    }
    return n;
}

/* How well the attempt's mode read: is it better than the one found? */
static void mode_judge(pin_retry_t *r)
{
    unsigned bad = tape_bad(r);
    if (r->mode_judged || r->slow_found < 0 || !(r->rd_blocks > 0))
        return;
    r->mode_judged = 1;
    double share = r->rd_bad / r->rd_blocks;
    if (r->mode < 0) {
        if ((r->mode_mask >> r->slow_found & 1) && r->found_share < 0)
            r->found_share = share;
    } else if (bad * 2 <= r->bad_before && (r->found_share < 0 || share <= r->found_share) &&
               (r->mode_best < 0 || share < r->best_share)) {
        r->mode_best = r->mode;
        r->best_share = share;
    }
}

/* The section gets no more attempts. */
static void modes_done(pin_retry_t *r)
{
    if (r->mode_best < 0)
        return;
    r->mode_take = r->mode_best;
    if (!r->cfg.slow && r->mode == r->mode_best)
        r->slow_play = 0;       /* the tape plays on in it */
    r->mode_best = -1;
}

/* How fast a slow re-read plays now, 0 not known. */
static double reread_speed(const pin_retry_t *r)
{
    if (r->slow_found < 0)
        return r->slow_speed;
    double v = r->mode_speed[r->mode >= 0 ? r->mode : r->slow_found];
    return v > 0 ? v : 0;
}

/* ---- for the log --------------------------------------------------------- */

static void lap(pin_retry_t *r, double now)
{
    tally_t *q = &r->tl;
    int i = r->phase == PIN_RETRY_REWINDING ? LAP_WIND : r->phase == PIN_RETRY_SEEKING ? LAP_SEEK
          : r->phase == PIN_RETRY_REREADING ? (r->coast ? LAP_SPEED : LAP_READ)
          : r->phase == PIN_RETRY_HOLDING && r->settling ? LAP_SPEED : -1;
    if (i >= 0 && q->lap_t > 0 && now > q->lap_t)
        q->lap[i] += now - q->lap_t;
    q->lap_t = now;
}

/* "31.3 s (winding 1.8, finding it 22.2, reading 3.5)" */
static const char *laps_text(const pin_retry_t *r, const double from[LAPS], char *out, size_t cap)
{
    static const char *const name[LAPS] = { "winding", "finding it", "reading", "back to the tape's speed" };
    double d[LAPS], all = 0;
    for (int i = 0; i < LAPS; i++)
        all += d[i] = r->tl.lap[i] - from[i];
    size_t o = (size_t)snprintf(out, cap, "%.1f s (", all);
    int any = 0;
    for (int i = 0; i < LAPS && o < cap; i++)
        if (d[i] >= 0.05)
            o += (size_t)snprintf(out + o, cap - o, "%s%s %.1f", any++ ? ", " : "", name[i], d[i]);
    if (o < cap)
        snprintf(out + o, cap - o, any ? ")" : "-)");
    return out;
}

/* The damage in the section that asks for a re-read. */
static damage_t damage_now(const pin_retry_t *r)
{
    damage_t d;
    memset(&d, 0, sizeof(d));
    for (int i = r->sec_start < 0 ? 0 : r->sec_start; i <= r->sec_end && i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (!slot_bad(r, s) || tail_bad(r, s))
            continue;
        d.slots++;
        d.holes += s->hole != 0;
        d.pics += (unsigned)s->damaged;
        if (!s->map || !s->n)
            continue;
        for (size_t b = 0; b < s->u[0].len / DV_BLOCK_SIZE; b++) {
            if (s->map[b] <= DV_BLOCK_SUSPECT)
                continue;
            if (b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0) {
                d.sound++;
            } else {
                d.video++;
                d.track[b / DV_SEQ_BLOCKS & 1]++;
            }
        }
    }
    return d;
}

/* "damaged blocks: video 1200 -> 30, sound 8 -> 0"; what there was none of is left out. */
static const char *damage_text(const pin_retry_t *r, const damage_t *a, const damage_t *b, char *out, size_t cap)
{
    size_t o = (size_t)(r->hdv ? snprintf(out, cap, "damaged pictures %llu -> %llu", a->pics, b->pics)
                               : snprintf(out, cap, "damaged blocks: video %llu -> %llu", a->video, b->video));
    if (o < cap && (a->sound || b->sound))
        o += (size_t)snprintf(out + o, cap - o, ", sound %llu -> %llu", a->sound, b->sound);
    if (o < cap && (a->holes || b->holes))
        snprintf(out + o, cap - o, ", places with frames missing %u -> %u", a->holes, b->holes);
    return out;
}

/* ", 1.67 % of the blocks" (DV) */
static const char *share_text(double bad, double blocks, char *out, size_t cap)
{
    if (blocks > 0)
        snprintf(out, cap, ", %.2f %% of the blocks", 100 * bad / blocks);
    else
        out[0] = 0;
    return out;
}

/* A slot's place: its timecode (DV), or its tape position. */
static const char *place_text(const pin_retry_t *r, const slot_t *s, char *out, size_t cap)
{
    if (r->hdv || !s->key_valid) {
        snprintf(out, cap, "%.1f s", s->pos);
    } else {
        long long k = (long long)s->key, f = (long long)key_rate(r);
        snprintf(out, cap, "%02lld:%02lld:%02lld:%02lld", k / f / 3600, k / f / 60 % 60, k / f % 60, k % f);
    }
    return out;
}

/* Where the section is still bad: runs (half a second of good tape ends one), with the bad slots in each. */
static const char *where_text(const pin_retry_t *r, char *out, size_t cap)
{
    size_t o = 0;
    int runs = 0, more = 0;
    out[0] = 0;
    for (int i = r->sec_start < 0 ? 0 : r->sec_start; i <= r->sec_end && i < r->n; i++) {
        if (!slot_bad(r, r->s[i]))
            continue;
        int last = i, k = i + 1, n = 1;
        for (; k <= r->sec_end && k < r->n && r->s[k]->pos - r->s[last]->pos <= 0.5 + r->s[last]->dur; k++)
            if (slot_bad(r, r->s[k])) {
                last = k;
                n++;
            }
        if (++runs > 8) {
            more++;
        } else if (o < cap) {
            char a[32], b[32];
            o += (size_t)snprintf(out + o, cap - o, "%s%s-%s (%d)", o ? ", " : "", place_text(r, r->s[i], a, sizeof(a)),
                                  place_text(r, r->s[last], b, sizeof(b)), n);
        }
        i = last;
    }
    if (more && o < cap)
        snprintf(out + o, cap - o, " and %d more places", more);
    return out;
}

static const char *way_of_reading(int way)
{
    return way < PIN_RETRY_SLOW_MODES ? pin_slowtry_name(0x37 - (unsigned)way)
         : way == PIN_RETRY_SLOW_MODES ? "slow" : "normal speed";
}

/* An attempt (or the join pass) is over. */
static void attempt_log(pin_retry_t *r)
{
    tally_t *q = &r->tl;
    const damage_t d = damage_now(r);
    char laps[160], dmg[240], name[64], share[48];
    if (r->join_pass)
        snprintf(name, sizeof(name), "the tape after section %llu", (unsigned long long)r->st.sections);
    else
        snprintf(name, sizeof(name), "section %llu attempt %d/%d", (unsigned long long)r->st.sections, r->attempt,
                 attempts_max(r));
    double s = 0;
    for (int i = 0; i < LAPS; i++)
        s += q->lap[i] - q->lap0[i];
    rlog(r, "retry: %s (%s): %u mended, %u bad left; %s; read %u %s, %u damaged%s; %s\n", name,
         way_of_reading(q->way), r->mended_now, d.slots, damage_text(r, &q->before, &d, dmg, sizeof(dmg)), q->read_n,
         r->hdv ? "GOP(s)" : "frame(s)", q->read_bad, share_text(r->rd_bad, r->rd_blocks, share, sizeof(share)),
         laps_text(r, q->lap0, laps, sizeof(laps)));
    q->by_way[q->way].n++;
    q->by_way[q->way].read += q->read_n;
    q->by_way[q->way].bad += q->read_bad;
    q->by_way[q->way].mended += r->mended_now;
    q->by_way[q->way].blocks += r->rd_blocks;
    q->by_way[q->way].bad_blocks += r->rd_bad;
    q->by_way[q->way].s += s;
    if (!r->join_pass && r->attempt > 0)
        q->by_attempt[r->attempt > 4 ? 3 : r->attempt - 1] += r->mended_now;
}

/* A section gets no more attempts; how: "all mended", ... */
static void section_log(pin_retry_t *r, const char *how)
{
    tally_t *q = &r->tl;
    if (r->join_pass) {
        rlog(r, "retry: the tape after section %llu: %s\n", (unsigned long long)r->st.sections, how);
        return;
    }
    const damage_t d = damage_now(r);
    char laps[160], dmg[240], where[420], sums[460] = "";
    q->bad_left += d.slots;
    where_text(r, where, sizeof(where));
    /* (after one attempt its own line says the rest) */
    if (r->attempt > 1 || r->st.rewinds - q->winds0 > 1)
        snprintf(sums, sizeof(sums), "; %s; %llu wind(s) back, %s", damage_text(r, &q->first, &d, dmg, sizeof(dmg)),
                 (unsigned long long)r->st.rewinds - q->winds0, laps_text(r, q->sec_lap0, laps, sizeof(laps)));
    rlog(r, "retry: section %llu: %s after %d attempt(s), %u of %u bad left%s%s%s\n", (unsigned long long)r->st.sections,
         how, r->attempt, d.slots, q->first.slots, sums, where[0] ? "; still bad: " : "", where);
}

void pin_retry_log_totals(const pin_retry_t *r)
{
    if (!r || !r->st.sections)
        return;
    const tally_t *q = &r->tl;
    static const double zero[LAPS];
    char laps[160], share[48];
    rlog(r, "retry: in all: %llu section(s): %llu mended, %llu partly, %llu unchanged; %llu bad %s at first, %llu left; "
             "mended by attempt 1: %llu, 2: %llu, 3: %llu, later: %llu\n", (unsigned long long)r->st.sections,
         (unsigned long long)r->st.sections_fixed, (unsigned long long)r->st.sections_partly,
         (unsigned long long)r->st.sections_failed, q->bad_first, r->hdv ? "GOP(s)" : "frame(s)", q->bad_left,
         q->by_attempt[0], q->by_attempt[1], q->by_attempt[2], q->by_attempt[3]);
    rlog(r, "retry: in all: %llu wind(s) back (%llu by reverse search), %s; %u landing(s), off by %+.1f s on average, "
             "%.1f s without the sign, %.1f s at most, %u too late\n", (unsigned long long)r->st.rewinds,
         (unsigned long long)r->st.searches, laps_text(r, zero, laps, sizeof(laps)), q->landings,
         q->landings ? q->land_err / q->landings : 0.0, q->landings ? q->land_abs / q->landings : 0.0, q->land_max,
         q->late);
    for (int i = 0; i < PIN_RETRY_SLOW_MODES + 2; i++)
        if (q->by_way[i].n)
            rlog(r, "retry: in all: %s: %u re-read(s), %.1f s; read %llu %s, %llu damaged%s; %llu mended\n", way_of_reading(i), q->by_way[i].n, q->by_way[i].s, q->by_way[i].read,
                 r->hdv ? "GOP(s)" : "frame(s)", q->by_way[i].bad,
                 share_text(q->by_way[i].bad_blocks, q->by_way[i].blocks, share, sizeof(share)),
                 q->by_way[i].mended);
}

/* A landing measured, for the totals (err as in learn_spread()). */
static void landing_note(pin_retry_t *r, double err, int late)
{
    tally_t *q = &r->tl;
    q->landings++;
    q->late += late != 0;
    q->land_err += err;
    q->land_abs += fabs(err);
    if (fabs(err) > q->land_max)
        q->land_max = fabs(err);
}

/* A section nothing could be done for (the join pass is not one of the sections counted). why: given up with an
 * attempt under way, for that reason; NULL: the attempts are over. */
static void count_failed(pin_retry_t *r, const char *why)
{
    if (!r->join_pass)
        r->st.sections_failed++;
    if (why) {
        char how[240];
        snprintf(how, sizeof(how), "given up (%s)", why);
        section_log(r, how);
    }
}

/* The speed of the slow mode found, 0 not known. */
static double reread_found(const pin_retry_t *r)
{
    return r->slow_found >= 0 && r->mode_speed[r->slow_found] > 0 ? r->mode_speed[r->slow_found] : 0;
}

/* The preroll for winding by op (-1 REW): as set, or learned from how far landings scatter. */
static double preroll_for(pin_retry_t *r, int op)
{
    if (r->cfg.preroll_s > 0)
        return r->cfg.preroll_s;
    double sp = *spread_p(r, op), slow = pin_retry_plays_slow(r) ? PREROLL_SLOW_S + lead_len(r) - PIN_RETRY_SLOW_LEAD_S : 0;
    /* room to measure the modes not known yet on the way (survey()), as long as they are as fast as the one found */
    if (slow > 0 && r->mode >= 0 && r->mode_speed[r->mode] == 0) {
        double room = 0;
        for (int i = 0; i < PIN_RETRY_SLOW_MODES; i++)
            room += r->mode_speed[i] == 0 ? SURVEY_MODE_S * reread_found(r) : 0;
        slow += room > SURVEY_MAX_S ? SURVEY_MAX_S : room;
    }
    if (!(sp > 0))
        return (op >= 0 ? PREROLL_SEARCH_S : PREROLL_REW_S) + slow;
    double p = SETTLE_S + 2 * sp + slow;
    return p < PREROLL_MIN_S ? PREROLL_MIN_S : p > PIN_RETRY_PREROLL_MAX ? PIN_RETRY_PREROLL_MAX : p;
}

static const char *way_name(int op, char *buf, size_t cap)
{
    if (op < 0)
        snprintf(buf, cap, "REW");
    else
        snprintf(buf, cap, "search %02x", (unsigned)pin_retry_search_op(op));
    return buf;
}

/* A landing measured against its aim (err = aim - landing, tape seconds; positive: it wound too
 * far): the scatter widens at once to a miss, and narrows slowly while landings stay close. */
static void learn_spread(pin_retry_t *r, double err)
{
    double a = fabs(err);
    if (!isfinite(a))
        return;
    double *sp = spread_p(r, r->wind_op);
    if (!(*sp > 0) || a > *sp)
        *sp = a > 0.05 ? a : 0.05;
    else
        *sp = 0.7 * *sp + 0.3 * a;
}

/* ... the speed, or the first guess */
static double wind_rate(const pin_retry_t *r)
{
    double v = r->wind_op >= 0 ? r->srch_rate[r->wind_op] : r->st.rew_rate;
    return v > 0 ? v : r->wind_op >= 0 ? SEARCH_GUESS : REW_GUESS;
}

/* How to wind back r->dist_s: the first search operand not known to fail, unless REW is asked
 * for or (AUTO) much quicker over a long way. -1 = REW. */
static int choose_wind(const pin_retry_t *r)
{
    if (r->cfg.wind == PIN_RETRY_WIND_REW)
        return -1;
    for (int i = 0; i < PIN_RETRY_SEARCH_OPS; i++) {
        if (r->srch_ok[i] < 0)
            continue;
        if (r->cfg.wind == PIN_RETRY_WIND_AUTO) {
            double vs = r->srch_rate[i] > 0 ? r->srch_rate[i] : SEARCH_GUESS;
            double vr = r->st.rew_rate > 0 ? r->st.rew_rate : REW_GUESS;
            double ts = r->dist_s / vs, tr = r->dist_s / vr;
            if (ts > SEARCH_LONG_S && ts > 2 * tr)
                return -1;
        }
        return i;
    }
    return -1;
}

/* After landing: how far this wind took the tape back. A search that did not go back is no
 * use on this deck; one that did, works. */
static void note_wound(pin_retry_t *r, double wound)
{
    if (r->wind_op < 0)
        return;
    if (wound > 1.0)
        r->srch_ok[r->wind_op] = 1;
    else if (r->play_t - r->rew_t > 2.0 && r->srch_ok[r->wind_op] == 0)
        r->srch_ok[r->wind_op] = -1;
}

/* ---- the temporary file ----------------------------------------------- */

static int spool_open(pin_retry_t *r)
{
    if (r->sf)
        return 0;
    if (r->spool_failed)
        return -1;
    static unsigned seq;
    const char *dir = r->cfg.spool_dir[0] ? r->cfg.spool_dir : ".";
    size_t dl = strlen(dir);
    int sep = dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\');
    snprintf(r->spath, sizeof(r->spath), "%s%s.marvin-retry-%lx-%u.tmp", dir, sep ? "" : "/",
             (unsigned long)(uintptr_t)r & 0xffffffu, ++seq);
    r->sf = pin_fs_fopen(r->spath, "w+b");
    if (!r->sf) {
        r->spool_failed = 1;
        return -1;
    }
    r->send = 0;
    return 0;
}

static void spool_close(pin_retry_t *r)
{
    if (r->sf) {
        fclose(r->sf);
        r->sf = NULL;
        pin_fs_remove(r->spath);
    }
}

static int spool_wanted(const pin_retry_t *r)
{
    if (r->spool_failed)
        return 0;
    if (r->cfg.storage == PIN_RETRY_STORE_FILE || r->whole)
        return 1;
    /* AUTO: RAM for a short hold, the file once a long one builds up */
    return r->cfg.storage == PIN_RETRY_STORE_AUTO && r->n &&
           r->pos - r->s[0]->pos > PIN_RETRY_RAM_HOLD_S;
}

/* Stores len bytes for a unit: in the file when it is wanted and works, else in RAM. */
static int unit_put(pin_retry_t *r, unit_t *d, const uint8_t *src, size_t len, int disk)
{
    d->data = NULL;
    d->off = -1;
    d->len = len;
    if (disk && spool_open(r) == 0) {
        if (SEEK64(r->sf, r->send) == 0 && fwrite(src, 1, len, r->sf) == len) {
            d->off = r->send;
            r->send += (int64_t)len;
            return 0;
        }
        /* the drive is full or failing: RAM from here on, and no more holding the whole tape */
        r->spool_failed = 1;
        r->whole = 0;
    }
    d->data = malloc(len ? len : 1);
    if (!d->data)
        return -1;
    memcpy(d->data, src, len);
    return 0;
}

/* The unit's bytes: its RAM copy, or read into buf (grown as needed). NULL on a read error. */
static uint8_t *unit_get(pin_retry_t *r, const unit_t *d, uint8_t **buf, size_t *cap)
{
    if (d->data)
        return d->data;
    if (*cap < d->len) {
        uint8_t *b = realloc(*buf, d->len);
        if (!b) return NULL;
        *buf = b;
        *cap = d->len;
    }
    if (!r->sf || SEEK64(r->sf, d->off) != 0 || fread(*buf, 1, d->len, r->sf) != d->len)
        return NULL;
    return *buf;
}

/* Writes a mended unit back where it is kept. */
static void unit_set(pin_retry_t *r, unit_t *d, const uint8_t *src)
{
    if (d->data) {
        if (d->data != src)
            memcpy(d->data, src, d->len);
        return;
    }
    if (r->sf && SEEK64(r->sf, d->off) == 0)
        fwrite(src, 1, d->len, r->sf);
}

/* ---- slots ------------------------------------------------------------ */

static slot_t *slot_new(void)
{
    return calloc(1, sizeof(slot_t));
}

static void slot_free(slot_t *s)
{
    if (!s) return;
    for (int i = 0; i < s->n; i++) {
        free(s->u[i].data);
        free(s->u[i].meta);
    }
    free(s->u);
    free(s->map);
    free(s);
}

static int slot_add(pin_retry_t *r, slot_t *s, const pin_retry_unit_t *u, int disk)
{
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 4;
        unit_t *nu = realloc(s->u, (size_t)nc * sizeof(unit_t));
        if (!nu) return -1;
        s->u = nu;
        s->cap = nc;
    }
    unit_t *d = &s->u[s->n];
    d->meta = u->meta_len ? malloc(u->meta_len) : NULL;
    if ((u->meta_len && !d->meta) || unit_put(r, d, u->data, u->len, disk) != 0) {
        free(d->data);
        free(d->meta);
        return -1;
    }
    if (u->meta_len) memcpy(d->meta, u->meta, u->meta_len);
    s->n++;
    s->bytes += u->len;
    return 0;
}

/* The slot asks for a re-read. */
static int slot_bad(const pin_retry_t *r, const slot_t *s)
{
    if (s->extra) return 0;     /* it goes once the frames around it are there (extras_drop()) */
    if (s->late) return 1;      /* no usable sound yet: near an edge too, it is not the tape's damage */
    if (s->edge) return 0;      /* the start / end of a recording, a scene change: ignored */
    if (s->hole) return 1;
    if (r->hdv) return s->damaged > 0;
    if (r->cfg.trigger == PIN_RETRY_TRIGGER_UNCORRECTED)
        return s->grade >= DV_BLOCK_ERROR;
    return s->grade >= DV_BLOCK_CONCEALED;
}

/* For HDV only complete GOPs are judged (the open one is still growing). */
static int slot_judged(const pin_retry_t *r, const slot_t *s)
{
    return !r->hdv || s->complete;
}

/* Moves a slot's RAM units into the temporary file, when units are kept there. */
static void slot_spool(pin_retry_t *r, slot_t *s)
{
    if (!spool_wanted(r))
        return;
    for (int i = 0; i < s->n; i++) {
        unit_t *d = &s->u[i];
        if (!d->data)
            continue;
        uint8_t *ram = d->data;
        if (unit_put(r, d, ram, d->len, 1) == 0 && !d->data)
            free(ram);
        else if (d->data != ram) {
            free(d->data);      /* unit_put fell back to a new RAM copy: keep the old one */
            d->data = ram;
        }
    }
}

static int fifo_insert(pin_retry_t *r, int at, slot_t *s)
{
    if (r->n == r->cap) {
        int nc = r->cap ? r->cap * 2 : 256;
        slot_t **ns = realloc(r->s, (size_t)nc * sizeof(slot_t *));
        if (!ns) return -1;
        r->s = ns;
        r->cap = nc;
    }
    memmove(r->s + at + 1, r->s + at, (size_t)(r->n - at) * sizeof(slot_t *));
    r->s[at] = s;
    r->n++;
    r->held_bytes += s->bytes;
    return 0;
}

/* Lets the k oldest slots go. */
static void release_front(pin_retry_t *r, int k)
{
    for (int i = 0; i < k; i++) {
        slot_t *s = r->s[i];
        for (int j = 0; j < s->n; j++) {
            uint8_t *data = unit_get(r, &s->u[j], &r->iobuf, &r->iocap);
            if (data)
                r->release(r->user, data, s->u[j].len, s->u[j].meta, s->read, s->mended);
        }
        r->held_bytes -= s->bytes;
        slot_free(s);
    }
    memmove(r->s, r->s + k, (size_t)(r->n - k) * sizeof(slot_t *));
    r->n -= k;
    r->sec_start -= k; r->first_bad -= k; r->last_bad -= k; r->sec_end -= k;
    if (r->cursor >= 0) r->cursor -= k;
    if (r->sec_start < 0) r->sec_start = 0;
    if (!r->n)
        r->send = 0;    /* nothing held: the temporary file starts over */
}

/* How many of the oldest slots may go now: everything older than the anchor margin, but not an
 * open section, not an HDV GOP that is still growing, and within the release budget. */
static void release_ready(pin_retry_t *r)
{
    if (!r->n)
        return;
    int limit = r->n;
    if (r->phase != PIN_RETRY_IDLE)
        limit = r->sec_start;
    double newest = r->pos;
    size_t spent = 0;
    int k = 0;
    while (k < limit) {
        slot_t *s = r->s[k];
        if (!slot_judged(r, s) && k == r->n - 1)     /* (one with others after it does not grow any more) */
            break;
        if (r->phase == PIN_RETRY_IDLE && s->pos + s->dur > newest - ANCHOR_S)
            break;
        if (r->budget != SIZE_MAX && spent + s->bytes > r->budget && k > 0)
            break;
        if (r->budget != SIZE_MAX && s->bytes > r->budget)
            break;
        spent += s->bytes;
        k++;
    }
    if (k) {
        if (r->budget != SIZE_MAX)
            r->budget -= spent < r->budget ? spent : r->budget;
        release_front(r, k);
    }
}

/* ---- life cycle ------------------------------------------------------- */

pin_retry_t *pin_retry_new(const pin_retry_cfg_t *cfg, pin_retry_release_fn release, void *user)
{
    pin_retry_t *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    if (cfg) r->cfg = *cfg; else pin_retry_cfg_defaults(&r->cfg);
    pin_retry_cfg_clamp(&r->cfg);
    r->slow_asked = r->cfg.slow;
    r->release = release;
    r->user = user;
    r->budget = SIZE_MAX;
    r->fps = 25;
    r->st.attempts = r->cfg.attempts;
    r->cursor = -1;
    r->wind_op = -1;
    r->join = JOIN_MIN_S;
    r->edge_until = r->cfg.ignore_s;    /* the capture's start */
    r->slow_found = r->mode = r->mode_best = r->mode_take = -1;
    r->reenc = -1;
    if (r->cfg.mode == PIN_RETRY_MODE_WHOLE && spool_open(r) == 0)
        r->whole = 1;
    return r;
}

void pin_retry_free(pin_retry_t *r)
{
    if (!r) return;
    for (int i = 0; i < r->n; i++)
        slot_free(r->s[i]);
    free(r->s);
    slot_free(r->pend);
    free(r->prev);
    free(r->mapbuf);
    free(r->iobuf);
    free(r->mbuf);
    if (r->snd)
        for (int c = 0; c < 4; c++)
            free(r->snd->pcm[c]);
    free(r->snd);
    free(r->mutebuf);
    spool_close(r);
    free(r);
}

void pin_retry_set_learned(pin_retry_t *r, double rew, double cycle)
{
    if (rew > 0) r->st.rew_rate = rew;
    if (cycle > 0) r->st.cycle_s = cycle;
}

void pin_retry_get_learned(const pin_retry_t *r, pin_retry_learned_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!r)
        return;
    out->rew_rate = r->st.rew_rate;
    out->rew_lead_s = r->st.stop_lead_s;
    out->cycle_s = r->st.cycle_s;
    for (int i = 0; i < PIN_RETRY_SEARCH_OPS; i++) {
        out->search_ok[i] = r->srch_ok[i];
        out->search_rate[i] = r->srch_rate[i];
        out->search_lead_s[i] = r->srch_lead[i];
        out->search_spread_s[i] = r->srch_spread[i];
    }
    out->rew_spread_s = r->rew_spread;
    out->rew_coast_s = r->rew_coast;
    memcpy(out->search_coast_s, r->srch_coast, sizeof(out->search_coast_s));
    out->slow_move_s = r->slow_move;
    out->back_move_s = r->back_move;
}

void pin_retry_put_learned(pin_retry_t *r, const pin_retry_learned_t *in)
{
    if (!r || !in)
        return;
    pin_retry_set_learned(r, in->rew_rate, in->cycle_s);
    if (in->rew_lead_s >= -1.0 && in->rew_lead_s <= 3.0)
        r->st.stop_lead_s = in->rew_lead_s;
    for (int i = 0; i < PIN_RETRY_SEARCH_OPS; i++) {
        r->srch_ok[i] = in->search_ok[i] < 0 ? -1 : in->search_ok[i] > 0 ? 1 : 0;
        r->srch_rate[i] = in->search_rate[i] > 0 && in->search_rate[i] < 400 ? in->search_rate[i] : 0;
        r->srch_lead[i] = in->search_lead_s[i] >= -1.0 && in->search_lead_s[i] <= 3.0
                              ? in->search_lead_s[i] : 0;
        r->srch_spread[i] = in->search_spread_s[i] > 0 && in->search_spread_s[i] < 60
                                ? in->search_spread_s[i] : 0;
    }
    r->rew_coast = in->rew_coast_s;
    memcpy(r->srch_coast, in->search_coast_s, sizeof(r->srch_coast));
    r->slow_move = in->slow_move_s;
    r->back_move = in->back_move_s;
    r->rew_spread = in->rew_spread_s > 0 && in->rew_spread_s < 60 ? in->rew_spread_s : 0;
}

unsigned pin_retry_search_operand(const pin_retry_t *r)
{
    return r ? r->sent_op : 0;
}

void pin_retry_set_release_budget(pin_retry_t *r, size_t bytes)
{
    r->budget = bytes;
}

int pin_retry_busy(const pin_retry_t *r)
{
    return r && (r->phase == PIN_RETRY_REWINDING || r->phase == PIN_RETRY_SEEKING ||
                 r->phase == PIN_RETRY_REREADING);
}

void pin_retry_lost(pin_retry_t *r, unsigned long frames)
{
    if (r && frames && !pin_retry_busy(r))
        r->lost_pending += frames;
}

/* ---- sections --------------------------------------------------------- */

static int anchor_start(const pin_retry_t *r, int bad);
static void keys_repair(pin_retry_t *r);
static void extras_drop(pin_retry_t *r);
static void judge_slot(pin_retry_t *r, int i, double now);
static void count_mended(pin_retry_t *r, slot_t *s);

/* No section any more; what is held is let go as it is. */
static void section_reset(pin_retry_t *r)
{
    r->phase = PIN_RETRY_IDLE;
    r->attempt = 0;
    r->act = PIN_RETRY_ACT_NONE;
    r->matched = r->cut_due = 0;
    r->cursor = -1;
    r->ext = r->bonus = r->join_pass = r->settling = r->coast = r->from_cursor = 0;
    r->lead_in = r->probing = 0;
    r->mode = -1;
    slot_free(r->pend);
    r->pend = NULL;
}

static void section_close(pin_retry_t *r)
{
    /* what has only a slow read's late sound is read at normal speed with the seam */
    int seam_coast = r->coast;
    int seam = r->sec_end + 1 < r->n ? r->sec_end + 1 : r->n;
    if (seam < 0)
        seam = 0;
    for (int i = r->sec_start > 0 ? r->sec_start : 0; i < seam; i++)
        if (r->s[i]->late || tail_bad(r, r->s[i]))
            seam = i;
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (i >= 0) r->s[i]->retried = 1;
    if (r->sec_end >= 0 && r->sec_end < r->n) {
        r->last_sec_end = r->s[r->sec_end]->pos + r->s[r->sec_end]->dur;
        r->have_last_sec = 1;
    }
    section_reset(r);
    if (r->slow_play || seam_coast) {
        /* back to the tape's speed, or told so already; what comes until then is held (settle_check()) */
        if (r->slow_play)
            r->act = PIN_RETRY_ACT_PLAY_ON;
        if (r->n) {
            r->phase = PIN_RETRY_HOLDING;
            r->settling = 1;
            r->settle_pos = seam < r->n ? r->s[seam]->pos : r->pos;
            r->settle_t = r->slow_play ? 0 : r->coast_t;
            r->last_bad = r->sec_end = r->n - 1;
            r->first_bad = seam < r->n ? seam : r->n - 1;
            r->sec_start = anchor_start(r, r->first_bad);
        }
    }
}

static unsigned section_bad(const pin_retry_t *r, int *first)
{
    unsigned n = 0;
    *first = -1;
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (slot_bad(r, r->s[i]) && !tail_bad(r, r->s[i])) {
            if (*first < 0) *first = i;
            n++;
        }
    return n;
}

/* The first slot of a section: the anchor margin in front of `bad`. */
static int anchor_start(const pin_retry_t *r, int bad)
{
    int i = bad;
    while (i > 0 && r->s[i - 1]->pos > r->s[bad]->pos - ANCHOR_S - 1e-9 && !r->s[i - 1]->hole)
        i--;
    if (i == bad && bad > 0)
        i = bad - 1;
    return i;
}

static int section_keyed(const pin_retry_t *r)
{
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (r->s[i]->key_valid) return 1;
    return 0;
}

/* Drops the k oldest frames of the slow read's sound. */
static void sound_forget(sound_t *q, int k)
{
    int gone = k < q->n ? q->f[k].at : q->used;
    for (int c = 0; c < 4; c++)
        if (q->pcm[c])
            memmove(q->pcm[c], q->pcm[c] + gone, (size_t)(q->used - gone) * sizeof(int16_t));
    q->used -= gone;
    memmove(q->f, q->f + k, (size_t)(q->n - k) * sizeof(q->f[0]));
    q->n -= k;
    q->base += (unsigned)k;
    for (int i = 0; i < q->n; i++) {
        q->f[i].at -= gone;
        memset(q->f[i].match, 0, sizeof(q->f[i].match));
    }
    if (q->n)
        q->f[0].follows = 0;
}

/* Wind back from where the deck is now (`at` tape seconds) to the section's start. */
static void wind_back(pin_retry_t *r, double now, double at, int tail)
{
    if (r->snd)
        sound_forget(r->snd, r->snd->n);
    r->run_on = r->lead_in = r->probing = r->replay = 0;
    r->tl.fwd_t = r->tl.back_t = 0;
    r->phase = PIN_RETRY_REWINDING;
    r->pos_at_rew = at;
    double base = at - r->s[r->sec_start]->pos;
    if (base < 0) base = 0;
    r->dist_s = base + preroll_for(r, -1);     /* to choose the way by */
    r->wind_op = choose_wind(r);
    r->preroll = preroll_for(r, r->wind_op);
    /* The wind before landed too late: the same again would as well. A deck may take seconds to begin (and say meanwhile that
     * it winds): each further one is LATE_WIND_S longer. */
    if (r->hdv && r->reseeks > 0)
        r->preroll += r->reseeks * LATE_WIND_S * wind_rate(r);
    r->dist_s = base + r->preroll;
    r->st.preroll_s = r->preroll;
    r->act = r->wind_op >= 0 ? PIN_RETRY_ACT_SEARCH : PIN_RETRY_ACT_REW;
    {
        char w[16];
        double v = *wind_rate_p(r);
        rlog(r,
                 "retry: section %llu attempt %d/%d: wind back %.1f s (deck at %.1f s, section at "
                 "%.1f s, preroll %.1f s%s) by %s, speed %.1fx%s, stop lead %.2f s%s\n",
                 (unsigned long long)r->st.sections, r->attempt, attempts_max(r), r->dist_s, at,
                 r->s[r->sec_start]->pos, r->preroll, r->cfg.preroll_s > 0 ? " set" : "",
                 way_name(r->wind_op, w, sizeof(w)), wind_rate(r), v > 0 ? "" : " (guess)",
                 *wind_lead_p(r), r->reseeks ? " (again)" : "");
    }
    r->ftc_valid = r->ftc0_valid = r->pk_valid = 0;
    r->go_measured = r->go_pos = r->slow_key_valid = 0;
    r->back_from_t = 0;
    r->go_why = "";
    r->go_ahead = 0;
    r->moving_t = 0;
    r->rew_t = r->play_t = r->wind_start_t = 0;
    r->rew_from = r->pos;
    r->tc_seen = r->wind_seen = 0;
    r->not_tape = 0;
    if (!r->cut_due)        /* (else from the wind before on, which showed nothing) */
        r->cut_pos = r->n && !r->s[r->n - 1]->complete ? r->s[r->n - 1]->pos : r->pos;
    r->cut_due = r->hdv;
    r->way_t = 0;
    r->wtc_valid = 0;
    r->seek_tail = 0;
    r->gated = 0;
    r->cand_valid = 0;
    r->sk_nokey = r->sk_nofollow = r->sk_before = 0;
    r->sk_last_key = -1;
    r->tail_ok = tail;
    r->matched = 0;
    r->cursor = -1;
    r->seek_s = 0;
    r->play_failed = 0;
    r->stop_wait = 0;
    r->stop_done_t = 0;
    slot_free(r->pend);
    r->pend = NULL;
    (void)now;
}

static void attempt_begin(pin_retry_t *r, double now)
{
    r->attempt++;
    r->st.attempt = r->attempt;
    r->mended_sec += r->mended_now;
    r->mended_now = 0;
    r->reseeks = 0;
    r->sec_end = r->n - 1;
    keys_repair(r);
    r->coast = 0;
    r->rd_bad = r->rd_blocks = 0;
    r->mode_judged = 0;
    r->bad_before = tape_bad(r);
    r->tl.before = damage_now(r);
    r->tl.read_n = r->tl.read_bad = 0;
    memcpy(r->tl.lap0, r->tl.lap, sizeof(r->tl.lap0));
    if (r->from_cursor && r->cursor >= 0 && r->cursor < r->n) {
        r->from_cursor = 0;
        wind_back(r, now, r->s[r->cursor]->pos + r->s[r->cursor]->dur, 0);
        return;
    }
    /* With the signal gone (the end of the recording) the deck has played on into blank tape
     * since the last unit: that is further to wind back. */
    double blank = r->last_push > 0 && now - r->last_push > 0.5 ? now - r->last_push : 0;
    wind_back(r, now, r->pos + blank, 1);
}

/* Whether the timecode of slot i can be relied on: an undamaged picture, and one next to it follows. */
static int key_sure(const pin_retry_t *r, int i)
{
    const slot_t *s = r->s[i], *p = i > 0 ? r->s[i - 1] : NULL, *q = i + 1 < r->n ? r->s[i + 1] : NULL;
    return s->key_valid && !s->extra && !video_bad(s) &&
           ((p && p->key_valid && !p->extra && key_next(r, p->key, s->key)) ||
            (q && q->key_valid && !q->extra && key_next(r, s->key, q->key)));
}

/* Gives slot s the timecode key. What a frame with another one shows is not this frame: all of it is to be replaced. */
static void key_give(slot_t *s, int64_t key)
{
    if (s->key_valid && s->key != key) {
        const size_t nb = s->u[0].len / DV_BLOCK_SIZE;
        if (!s->map)
            s->map = malloc(nb ? nb : 1);
        if (s->map)
            memset(s->map, DV_BLOCK_ERROR, nb);
        s->grade = DV_BLOCK_ERROR;
        s->snd_sure = 0;
    }
    s->key = key;
    s->key_valid = 1;
}

/* Which of n frames from slot `at` on go with which of m timecodes from `key` on, in order, all of the fewer ones used: so that
 * most keep the timecode they came with (*own). Returns which of the more to leave out (n > m: frames, else timecodes; to be
 * freed), NULL without memory. */
static uint8_t *keys_align(const pin_retry_t *r, int at, int n, int64_t key, int m, int *own)
{
    const int many = n > m ? n : m, few = n > m ? m : n, off = many - few, w = off + 1;
    /* best[i][o]: the first i of the many, o of them left out */
    int *best = malloc((size_t)(many + 1) * (size_t)w * sizeof(int));
    uint8_t *skip = calloc((size_t)many + 1, 1);
    if (!best || !skip) {
        free(best);
        free(skip);
        return NULL;
    }
    for (int i = 0; i <= many; i++)
        for (int o = 0; o < w; o++) {
            int b = i == 0 && o == 0 ? 0 : -1000000;
            if (i > 0 && o > 0 && best[(i - 1) * w + o - 1] > b)
                b = best[(i - 1) * w + o - 1];
            if (i > 0 && i - o >= 1 && i - o <= few) {
                const int f = i - 1, g = i - o - 1;     /* this one of the many, that of the few */
                const slot_t *s = r->s[at + (n > m ? f : g)];
                const int v = best[(i - 1) * w + o] + (s->key_valid && s->key == key + (n > m ? g : f));
                if (v > b)
                    b = v;
            }
            best[i * w + o] = b;
        }
    *own = best[many * w + off];
    for (int i = many, o = off; i > 0; i--)
        if (o > 0 && best[(i - 1) * w + o - 1] == best[i * w + o]) {
            skip[i - 1] = 1;
            o--;
        }
    free(best);
    return skip;
}

/* DV: in a dropout the deck loses its hold of the tape: it repeats and skips timecodes (Panasonic NV-GS17: 50 frames for 41
 * timecodes, each a mixture of two frames) or shows old ones, so it sends more or fewer frames than the tape has there. Where the timecodes before and after it can be relied on, and are as far apart as the time that
 * passed (the frames that came) says, the frames between get the ones they must have; what is too many is marked
 * (extras_drop()), what is missing a re-read puts in. */
static void keys_repair(pin_retry_t *r)
{
    if (r->hdv)
        return;
    int a = -1;
    for (int b = r->sec_start > 0 ? r->sec_start : 0; b < r->n; b++) {
        if (!key_sure(r, b))
            continue;
        const int from = a;
        a = b;
        if (from < 0 || b == from + 1)
            continue;
        /* n frames for m timecodes */
        const int64_t k0 = r->s[from]->key, k1 = r->s[b]->key, m = k1 - k0 - 1;
        int n = 0, wrong = 0, had = 0;
        for (int i = from + 1; i < b; i++) {
            had += r->s[i]->extra;
            if (r->s[i]->extra)
                continue;
            n++;
            wrong += !r->s[i]->key_valid || r->s[i]->key != k0 + n;
        }
        if (!wrong && n == m)
            continue;
        if (had || m < 1 || n < 1 || n > KEYS_MAX_S * r->fps || n < KEYS_RATE_MIN * (double)m - 2 ||
            n > KEYS_RATE_MAX * (double)m + 2) {
            if (wrong && !had)
                rlog(r, "retry: timecodes at %.1f s of tape: %d frame(s) came for %lld between the good ones: left as read\n",
                     r->s[from + 1]->pos, n, (long long)m);
            continue;
        }
        int best = 0;
        uint8_t *skip = keys_align(r, from + 1, n, k0 + 1, (int)m, &best);
        if (!skip)
            continue;
        char was[160];
        size_t o = 0;
        was[0] = 0;
        for (int i = from + 1; i < b && o + 24 < sizeof(was); i++) {
            const slot_t *s = r->s[i], *p = r->s[i - 1];
            char t[32];
            if (i > from + 1 && s->key_valid && p->key_valid && key_next(r, p->key, s->key))
                continue;
            o += (size_t)snprintf(was + o, sizeof(was) - o, " %s", s->key_valid ? place_text(r, s, t, sizeof(t)) : "none");
        }
        int fixed = 0;
        const int few = n < m ? n : (int)m;
        for (int i = 0, k = 0; i < n || (n < m && k < m);) {
            /* skip: by frame if they are too many, by timecode if too few */
            if (n < m && skip[k]) {
                k++;
                r->s[from + 1 + i]->hole = 1;   /* the next one, or the good one after: the re-read has to come this far */
                continue;
            }
            slot_t *s = r->s[from + 1 + i];
            if (n >= m && skip[i++]) {
                s->extra = 1;
                s->key_valid = 0;
                continue;
            }
            if (n < m)
                i++;
            const int64_t key = k0 + 1 + k++;
            fixed += !s->key_valid || s->key != key;
            key_give(s, key);
        }
        free(skip);
        char t0[32], t1[32];
        rlog(r, "retry: timecodes in a dropout between %s and %s: %d frame(s) came for %lld; %d right, %d put right, %d too many, "
                 "%lld missing (runs began at%s)\n", place_text(r, r->s[from], t0, sizeof(t0)),
             place_text(r, r->s[b], t1, sizeof(t1)), n, (long long)m, best, fixed, n - few,
             (long long)m - few, was);
    }
    /* what is bad may be more now */
    if (r->sec_start >= 0)
        for (int i = r->sec_start; i < r->n; i++)
            if (slot_bad(r, r->s[i])) {
                if (i < r->first_bad)
                    r->first_bad = i;
                break;
            }
}

/* Takes the frames the deck made up out where the tape's own around them are there, good, and follow each other. */
static void extras_drop(pin_retry_t *r)
{
    int out = 0;
    for (int i = r->sec_start > 0 ? r->sec_start : 1; i < r->n; i++) {
        if (!r->s[i]->extra)
            continue;
        int e = i;
        while (e < r->n && r->s[e]->extra)
            e++;
        const slot_t *p = r->s[i - 1], *q = e < r->n ? r->s[e] : NULL;
        if (!q || !p->key_valid || !q->key_valid || !key_next(r, p->key, q->key) || slot_bad(r, p) || slot_bad(r, q)) {
            i = e;
            continue;
        }
        const int k = e - i;
        for (int j = i; j < e; j++) {
            r->held_bytes -= r->s[j]->bytes;
            if (r->snd && r->snd->held_of == r->s[j])
                r->snd->held_of = NULL;
            slot_free(r->s[j]);
        }
        memmove(r->s + i, r->s + e, (size_t)(r->n - e) * sizeof(slot_t *));
        r->n -= k;
        int *const at[] = { &r->first_bad, &r->last_bad, &r->sec_end, &r->cursor };
        for (int j = 0; j < 4; j++)
            if (*at[j] >= e)
                *at[j] -= k;
            else if (*at[j] >= i)
                *at[j] = i - 1;
        out += k;
    }
    if (out)
        rlog(r, "retry: %d frame(s) taken out that the tape does not have (the deck repeated old ones in a dropout)\n", out);
}

/* Frames the deck itself skipped (it changed its speed): the timecode runs ahead from one slot to the
 * next, from tape position `from` on, and goes on from there. Marked as holes, which a re-read fills. */
static unsigned mark_gaps(pin_retry_t *r, double from)
{
    unsigned n = 0;
    for (int i = 1; i < r->n; i++) {
        const slot_t *p = r->s[i - 1], *q = i + 1 < r->n ? r->s[i + 1] : NULL;
        slot_t *s = r->s[i];
        if (s->pos < from - 1e-9 || s->hole || !p->key_valid || !s->key_valid)
            continue;
        double d = key_seconds(r, s->key, p->key);
        double step = (p->dur > 0 ? p->dur : 1.0 / r->fps) + 0.5 / r->fps + (r->fps > 27 ? 2.0 / 30 : 0);
        if (d <= step || d >= BREAK_HOLE_S)
            continue;
        if (q && q->key_valid) {
            double e = key_seconds(r, q->key, s->key);
            if (e <= 0 || e >= BREAK_HOLE_S)
                continue;       /* a misread timecode */
        }
        s->hole = 1;
        n++;
    }
    return n;
}

/* The join pass is over, or cannot be done: what is still bad after the section is new damage. */
static void join_done(pin_retry_t *r, double now)
{
    double from = r->settle_pos;
    section_reset(r);
    for (int i = 0; i < r->n; i++)
        if (r->s[i]->pos >= from - 1e-9) {
            r->s[i]->hole = 0;      /* not on the tape either, or it cannot be had: kept as read */
            r->s[i]->retried = r->s[i]->tail = 0;
            r->s[i]->late = 0;      /* had its chance at normal speed: plain damage now */
        }
    for (int i = 0; i < r->n; i++)
        if (r->s[i]->pos >= from - 1e-9)
            judge_slot(r, i, now);
}

/* After a slow section, each tick: once the tape plays at normal speed again, see whether the change cost
 * anything, and read the seam once more if so. */
static void settle_check(pin_retry_t *r, double now, int slow)
{
    double dt = now - r->settle_t;
    if (r->settle_t <= 0 || dt < PLAY_ON_MIN_S || (slow && dt < PLAY_ON_MAX_S))
        return;
    unsigned gaps = mark_gaps(r, r->settle_pos), bad = 0;
    int first = -1;
    for (int i = 0; i < r->n; i++)
        if (r->s[i]->pos >= r->settle_pos - 1e-9 && slot_bad(r, r->s[i])) {
            if (first < 0) first = i;
            bad++;
        }
    if (first < 0) {
        section_reset(r);
        return;
    }
    r->settling = 0;
    r->first_bad = first;
    r->last_bad = r->sec_end = r->n - 1;
    r->sec_start = anchor_start(r, first);
    if (!section_keyed(r)) {
        join_done(r, now);
        return;
    }
    rlog(r, "retry: back at the tape's speed: %u place(s) with frames skipped, %u bad frame(s): read once more\n",
         gaps, bad);
    r->join_pass = 1;
    r->trigger_t = now;
    r->attempt = 0;
    attempt_begin(r, now);
}

/* The section is complete (join gap, window, signal end): retry it or let it go. */
static void section_trigger(pin_retry_t *r, double now, const char *why)
{
    r->sec_end = r->n - 1;
    if (!section_keyed(r)) {
        /* nothing to line a re-read up on: keep what there is */
        rlog(r, "retry: damage at %.1f s of tape kept as read: no timecode there to line a re-read up on\n",
             r->s[r->sec_start]->pos);
        section_close(r);
        return;
    }
    r->last_span = r->s[r->last_bad]->pos - r->s[r->first_bad]->pos;
    keys_repair(r);
    r->st.sections++;
    r->trigger_t = now;
    r->attempt = 0;
    r->bonus = r->ext = r->repeated = r->slow_missed = 0;
    r->mode = r->mode_best = -1;
    r->mode_mask = 0;
    r->found_share = -1;
    r->mended_sec = 0;
    r->mended_now = 0;
    {
        const slot_t *a = r->s[r->sec_start], *e = r->s[r->sec_end];
        const damage_t d = r->tl.first = damage_now(r);
        char where[420];
        r->tl.bad_first += d.slots;
        r->tl.winds0 = (unsigned)r->st.rewinds;
        memcpy(r->tl.sec_lap0, r->tl.lap, sizeof(r->tl.sec_lap0));
        char dmg[160];
        if (r->hdv)
            snprintf(dmg, sizeof(dmg), "damaged pictures %llu", d.pics);
        else    /* a head that reads badly has its damage on every other track */
            snprintf(dmg, sizeof(dmg), "damaged blocks: video %llu (even/odd tracks %llu/%llu), sound %llu", d.video,
                     d.track[0], d.track[1], d.sound);
        rlog(r, "retry: section %llu: %.1f-%.1f s of tape (%.1f s), %u bad %s, join gap %.1f s%s, re-read because %s; "
                 "%s%s; at %s\n", (unsigned long long)r->st.sections, a->pos, e->pos + e->dur,
             e->pos + e->dur - a->pos, d.slots, r->hdv ? "GOP(s)" : "frame(s)", join_gap(r),
             r->whole ? ", whole tape" : "", why, dmg, d.holes ? ", frames missing" : "",
             where_text(r, where, sizeof(where)));
    }
    attempt_begin(r, now);
}

/* ---- the late sound of a slow re-read (see the header) ------------------ */

/* Damage in the audio blocks of a group (pin_sndalign.h). */
static int audio_bad(const slot_t *s, int group)
{
    if (!s->map || !s->n)
        return 0;
    int half = (int)(s->u[0].len / DV_SEQ_SIZE) / 2;
    for (int i = group * half; i < (group + 1) * half; i++)
        for (int j = 0; j < 9; j++)
            if (s->map[i * DV_SEQ_BLOCKS + 6 + j * 16] > DV_BLOCK_SUSPECT)
                return 1;
    return 0;
}

static int video_bad(const slot_t *s)
{
    if (!s->map || !s->n)
        return 0;
    for (size_t b = 0; b < s->u[0].len / DV_BLOCK_SIZE; b++)
        if (s->map[b] > DV_BLOCK_SUSPECT && !(b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0))
            return 1;
    return 0;
}

void pin_retry_sound_break(pin_retry_t *r, double now)
{
    if (!r)
        return;
    r->snd_from = now + SND_BREAK_S;
    if (r->snd && r->snd->n)
        r->snd->f[r->snd->n - 1].breaks = 1;
}

static heard_t *heard_of(const pin_retry_t *r, const slot_t *s)
{
    sound_t *q = r->snd;
    if (!q || !s->heard || s->heard < q->base || s->heard - q->base >= (unsigned)q->n)
        return NULL;
    return &q->f[s->heard - q->base];
}

/* The samples around f that run on without a break and are all good, for a group. */
static void good_stretch(const sound_t *q, const heard_t *f, int group, int *lo, int *hi)
{
    int a = (int)(f - q->f), b = a;
    while (a > 0 && q->f[a].follows && q->f[a - 1].ok[group])
        a--;
    while (b + 1 < q->n && q->f[b + 1].follows && q->f[b + 1].ok[group])
        b++;
    *lo = q->f[a].at;
    *hi = q->f[b].at + q->f[b].n;
}

/* Where the sound of a frame can be in the slow read, from the start of its slow read: a little before
 * to 9000 samples at 48 kHz after (twice the longest delay seen). */
static int delay_min(const pin_snd_layout_t *l) { return -l->rate / 50; }
static int delay_max(const pin_snd_layout_t *l) { return l->rate * 3 / 16; }

/* The start of held slot i's sound in the slow read, for a channel; -1 not found. */
static int sound_find(pin_retry_t *r, int i, int group, int ch)
{
    sound_t *q = r->snd;
    slot_t *s = r->s[i];
    heard_t *f = heard_of(r, s);
    if (!f || !f->ok[group] || audio_bad(s, group) || !pin_snd_same_kind(&f->snd, &s->snd))
        return -1;
    if (f->match[ch])
        return f->match[ch] - (f->match[ch] > 0);
    f->match[ch] = -1;
    if (q->held_of != s) {
        uint8_t *d = unit_get(r, &s->u[0], &r->mbuf, &r->mcap);
        q->held_of = NULL;
        if (!d || dv_audio_extract(d, s->u[0].len, &q->held) != 0 || !q->held.valid)
            return -1;
        q->held_of = s;
    }
    int16_t ref[DV_AUDIO_MAX_PAIR_SAMPLES];
    const int16_t *p = ch >= 2 ? q->held.pair2 : q->held.pair1;
    for (int k = 0; k < s->snd.n; k++)
        ref[k] = p[2 * k + (ch & 1)];
    int lo, hi, at = 0;
    good_stretch(q, f, group, &lo, &hi);
    pin_snd_match_t m = pin_snd_match(ref, s->snd.n, q->pcm[ch], lo, hi, f->at + delay_min(&f->snd),
                                      f->at + delay_max(&f->snd), &at);
    if (m != PIN_SND_MATCH) {
        q->why = m == PIN_SND_AMBIGUOUS ? "silent or repeating sound" : "no match";
        return -1;
    }
    q->delay[ch] = at - f->at;
    q->delay_known[ch] = 1;
    f->match[ch] = at + 1;
    return at;
}

/* Slot i's sound runs on from the one before it, as far as is known. */
static int sound_runs_on(const pin_retry_t *r, int i)
{
    const slot_t *p = r->s[i - 1], *s = r->s[i];
    if (s->hole)
        return 0;
    if (!p->key_valid || !s->key_valid)
        return 1;
    double d = key_seconds(r, s->key, p->key);
    return d > 0 && d < 1.5 / r->fps + (r->fps > 27 ? 2.0 / 30 : 0);
}

typedef struct {
    int found;
    int at;             /* where in the slow read the damaged stretch begins, or what follows it */
    int lo, hi;         /* the samples around it that can be used */
} side_t;

/* Measures the delay on the undamaged frames before slot a (dir -1), or from slot a on (dir 1). */
static side_t sound_side(pin_retry_t *r, int a, int dir, int group, int ch)
{
    side_t d = { 0, 0, 0, 0 };
    int sum = 0;
    for (int k = 0; k < SND_REFS; k++) {
        int i = dir < 0 ? a - 1 - k : a + k;
        if (i < r->sec_start || i < 0 || i >= r->n || (dir < 0 ? !sound_runs_on(r, i + 1) : i > 0 && !sound_runs_on(r, i)) ||
            !r->s[i]->snd_sure)
            break;
        if (dir < 0)
            sum += r->s[i]->snd.n;
        int at = sound_find(r, i, group, ch);
        if (at >= 0) {
            d.found = 1;
            d.at = at + dir * -sum;
            good_stretch(r->snd, heard_of(r, r->s[i]), group, &d.lo, &d.hi);
            return d;
        }
        if (dir > 0)
            sum += r->s[i]->snd.n;
    }
    return d;
}

/* The slow read has one value all over where this frame's sound can be: any delay gives the same. */
static int sound_flat(const pin_retry_t *r, const slot_t *s, int group, int ch)
{
    const heard_t *f = heard_of(r, s);
    int lo, hi;
    if (!f || !f->ok[group])
        return 0;
    good_stretch(r->snd, f, group, &lo, &hi);
    int a = f->at + delay_min(&f->snd), b = f->at + f->n + delay_max(&f->snd);
    if (b > hi)
        return 0;
    const int16_t *p = r->snd->pcm[ch];
    for (int k = a > lo ? a : lo; k < b; k++)
        if (p[k] != p[f->at])
            return 0;
    return 1;
}

/* A group's sound of slot s is good now. */
static void sound_fixed(pin_retry_t *r, slot_t *s, int group)
{
    int was_bad = slot_bad(r, s), worst = 0;
    size_t nb = s->u[0].len / DV_BLOCK_SIZE;
    int half = (int)(nb / DV_SEQ_BLOCKS) / 2;
    for (int i = group * half; i < (group + 1) * half; i++)
        for (int j = 0; j < 9; j++)
            s->map[i * DV_SEQ_BLOCKS + 6 + j * 16] = DV_BLOCK_GOOD;
    for (size_t b = 0; b < nb; b++)
        if (s->map[b] > worst) worst = s->map[b];
    s->grade = worst;
    if (!audio_bad(s, 0) && !audio_bad(s, 1))
        s->late = 0;
    if (worst == DV_BLOCK_GOOD) {
        free(s->map);
        s->map = NULL;
    }
    if (!s->mended) s->mended = 1;
    if (s->mend_read != r->read + 1)
        r->st.frames_mended++;
    if (was_bad) count_mended(r, s);
    r->snd->fixed++;
}

/* Mends a group's sound in slots a .. b, all of them damaged in it. open: what follows b is not known. */
static void sound_stretch(pin_retry_t *r, int group, int a, int b, int open)
{
    sound_t *q = r->snd;
    side_t before[2], after[2];
    int ch[2], unsure = 0, total = 0, agreed = 0, delta = 0;
    const pin_snd_layout_t *l = NULL;
    const char *why = NULL;
    for (int i = a; i <= b; i++) {
        slot_t *s = r->s[i];
        const heard_t *f = heard_of(r, s);
        if (!s->snd_sure) {
            if (!f || !f->n) {
                why = "a frame not read";
                break;
            }
            s->snd = f->snd;
            unsure++;
        }
        if (i > a && !sound_runs_on(r, i)) {
            why = "frames missing";
            break;
        }
        if (l && !pin_snd_same_kind(l, &s->snd)) {
            why = "another kind of sound";
            break;
        }
        l = &s->snd;
        total += s->snd.n;
    }
    if (why) {
        q->why = why;
        q->kept += (unsigned)(b - a + 1);
        return;
    }
    int nch = pin_snd_group_channels(l, group, ch);
    for (int c = 0; c < nch; c++) {
        before[c] = sound_side(r, a, -1, group, ch[c]);
        after[c] = open ? (side_t){ 0, 0, 0, 0 } : sound_side(r, b + 1, 1, group, ch[c]);
        if (before[c].found && after[c].found && before[c].lo == after[c].lo) {
            int d = after[c].at - (before[c].at + total);
            if (agreed && d != delta)
                why = "the channels do not agree";
            agreed = 1;
            delta = d;
        }
    }
    /* both sides measured: the frames between them have to fill the time exactly. Those whose sample count is not
     * known take up a difference (the slow read has another count than the tape). */
    if (!why && delta) {
        for (int i = a; i <= b && delta && unsure; i++) {
            slot_t *s = r->s[i];
            int lo, hi;
            if (s->snd_sure || dv_audio_sample_range(s->u[0].len == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE, s->snd.rate,
                                                     s->snd.bits, &lo, &hi) != 0)
                continue;
            int n = s->snd.n + delta;
            n = n < lo ? lo : n > hi ? hi : n;
            delta -= n - s->snd.n;
            total += n - s->snd.n;
            s->snd.n = n;
        }
        if (delta)
            why = "the delay before and after the damage differs";
    } else if (!why && nch && unsure && !agreed && !open) {
        why = "the delay is not known on both sides";
    }
    int sum = 0;
    for (int i = a; i <= b; i++) {
        slot_t *s = r->s[i];
        const heard_t *f = heard_of(r, s);
        const int n = s->snd.n;
        const int16_t *src[2] = { NULL, NULL };
        int ok = !why, matched = !why;
        for (int c = 0; c < nch && ok; c++) {
            int p = before[c].at + sum, e = after[c].at - total + sum;
            if (before[c].found && p >= before[c].lo && p + n <= before[c].hi) {
                src[c] = q->pcm[ch[c]] + p;
            } else if (after[c].found && e >= after[c].lo && e + n <= after[c].hi) {
                src[c] = q->pcm[ch[c]] + e;
            } else if (sound_flat(r, s, group, ch[c])) {
                src[c] = q->pcm[ch[c]] + f->at;
            } else {
                ok = 0;
                matched = before[c].found || after[c].found;
            }
        }
        sum += n;
        uint8_t *d = ok ? unit_get(r, &s->u[0], &r->mbuf, &r->mcap) : NULL;
        if (d && pin_snd_put(d, s->u[0].len, group, f ? (const uint8_t (*)[8])f->hdr : NULL, src[0], src[1], n) == 0) {
            unit_set(r, &s->u[0], d);
            q->held_of = NULL;
            s->snd_sure = 1;
            s->no_match = 0;
            sound_fixed(r, s, group);
        } else {
            q->kept++;
            s->no_match = !matched;
            if (why)
                q->why = why;
            else if (matched)
                q->why = "the slow read is damaged there too";
        }
    }
}

/* Mends the held sound with what was heard so far; last: the attempt is over, else the newest frames
 * wait for the next time. */
static void sound_mend(pin_retry_t *r, int last)
{
    sound_t *q = r->snd;
    q->held_of = NULL;
    int first = -1, end = -1;
    for (int i = r->sec_start; i < r->n; i++)
        if (heard_of(r, r->s[i])) {
            if (first < 0) first = i;
            end = i;
        }
    if (first < 0)
        return;
    if (!last)
        end -= SND_KEEP / 2;
    for (int g = 0; g < 2; g++)
        for (int i = first; i <= end; i++) {
            if (!audio_bad(r->s[i], g))
                continue;
            int b = i;
            while (b < end && audio_bad(r->s[b + 1], g))
                b++;
            sound_stretch(r, g, i, b, b + 1 >= r->n || audio_bad(r->s[b + 1], g));
            i = b;
        }
}

static void sound_log(pin_retry_t *r)
{
    sound_t *q = r->snd;
    char d[96];
    size_t o = 0;
    d[0] = 0;
    for (int c = 0; c < 4; c++)
        if (q->delay_known[c] && o < sizeof(d))
            o += (size_t)snprintf(d + o, sizeof(d) - o, "%s%d: %d", o ? ", " : "", c + 1, q->delay[c]);
    rlog(r, "retry: the slow read's sound is late (samples, by channel): %s; damaged sound (frames x channels or "
             "pairs): %u mended, %u kept as it was%s%s%s\n", o ? d : "not measured", q->fixed, q->kept,
             q->kept && q->why ? " (" : "", q->kept && q->why ? q->why : "", q->kept && q->why ? ")" : "");
    memset(q->delay_known, 0, sizeof(q->delay_known));
    q->fixed = q->kept = 0;
    q->why = NULL;
}

/* A frame of the slow re-read with late sound, before the error code goes in its place: r->heard is its number. */
static void sound_keep(pin_retry_t *r, const pin_retry_unit_t *u, double now)
{
    if (!r->snd) {
        r->snd = calloc(1, sizeof(*r->snd));
        if (!r->snd)
            return;
        r->snd->base = 1;
    }
    sound_t *q = r->snd;
    if (q->n >= SND_FRAMES) {
        sound_mend(r, 0);
        sound_forget(q, q->n - SND_KEEP);
    } else if (!r->matched && q->n >= SND_KEEP) {
        sound_forget(q, q->n - SND_RUN_ON);     /* still before the section */
    }
    heard_t *f = &q->f[q->n];
    const heard_t *p = q->n ? f - 1 : NULL;
    memset(f, 0, sizeof(*f));
    f->at = q->used;
    f->key_valid = u->key_valid;
    f->key = u->key;
    f->breaks = 1;
    uint8_t map[DV_SEQ_COUNT_PAL * DV_SEQ_BLOCKS];
    if (u->sound == PIN_RETRY_SOUND_LATE && now >= r->snd_from && pin_snd_layout(u->data, u->len, &f->snd) &&
        dv_error_block_map(u->data, u->len, NULL, 0, map) >= 0 &&
        dv_audio_extract(u->data, u->len, &q->held) == 0 && q->held.valid) {
        int nseq = (int)(u->len / DV_SEQ_SIZE), good = 0;
        q->held_of = NULL;
        f->ok[0] = f->ok[1] = 1;
        for (int i = 0; i < nseq; i++)
            for (int j = 0; j < 9; j++) {
                int bad = map[i * DV_SEQ_BLOCKS + 6 + j * 16] > DV_BLOCK_SUSPECT;
                f->ok[i / (nseq / 2)] &= !bad;
                good += !bad;
            }
        int need = q->used + f->snd.n;
        if (need > q->cap) {
            int cap = need + need / 2 + 64 * DV_AUDIO_MAX_PAIR_SAMPLES;
            for (int c = 0; c < 4; c++) {
                int16_t *b = realloc(q->pcm[c], (size_t)cap * sizeof(int16_t));
                if (!b)
                    return;
                q->pcm[c] = b;
            }
            q->cap = cap;
        }
        for (int k = 0; k < f->snd.n; k++) {
            q->pcm[0][q->used + k] = q->held.pair1[2 * k];
            q->pcm[1][q->used + k] = q->held.pair1[2 * k + 1];
            q->pcm[2][q->used + k] = q->held.pair2[2 * k];
            q->pcm[3][q->used + k] = q->held.pair2[2 * k + 1];
        }
        f->n = f->snd.n;
        q->used += f->n;
        pin_snd_headers(u->data, u->len, f->hdr);
        f->breaks = !good;      /* dv_slow.h lost a copy: the samples do not run on after it */
        double d = p && p->key_valid && f->key_valid ? key_seconds(r, f->key, p->key) : 0;
        f->follows = p && !p->breaks && good && !u->lost_before && pin_snd_same_kind(&p->snd, &f->snd) &&
                     d > 0 && d < 1.5 / r->fps + (r->fps > 27 ? 2.0 / 30 : 0);
    }
    r->heard = q->base + (unsigned)q->n;
    q->n++;
}

/* The re-read is at the section's end, but the sound of its last damaged frames is still to come. */
static int sound_wants_more(const pin_retry_t *r)
{
    if (!r->heard || r->run_on >= SND_RUN_ON || !pin_retry_plays_slow(r))
        return 0;
    for (int i = r->sec_end; i >= r->sec_start && i > r->sec_end - SND_RUN_ON; i--)
        if (audio_bad(r->s[i], 0) || audio_bad(r->s[i], 1))
            return 1;
    return 0;
}

/* All that is still bad in the section is sound for which no delay could be measured: the first read's sound
 * decides that, so another slow read would not either. */
static int only_unmatched_sound(const pin_retry_t *r)
{
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (slot_bad(r, s) && !tail_bad(r, s) && (s->hole || video_bad(s) || !s->no_match))
            return 0;
    }
    return 1;
}

/* Mends the sound with what the re-read brought, and drops that. */
static void sound_finish(pin_retry_t *r)
{
    if (!r->snd || !r->snd->n)
        return;
    sound_mend(r, 1);
    sound_log(r);
    sound_forget(r->snd, r->snd->n);
}

/* Whether damage left in the section gets another attempt; *mode: the slow mode for it (-1 the one found). */
static int attempt_again(const pin_retry_t *r, int *mode)
{
    int left = r->attempt < r->cfg.attempts + r->bonus, m = next_mode(r, r->mode_mask), same = only_unmatched_sound(r);
    *mode = m >= 0 ? (m == r->slow_found ? -1 : m) : r->mode_best;
    /* read at every speed the deck has: once more in the best one, a second pass often mends what the first left */
    if (m < 0 && r->cfg.slow && r->slow_found >= 0 && !r->repeated && !same)
        return 1;
    return (m >= 0 && (!same || (left && r->bonus))) || (left && (r->bonus || !same));
}

/* The re-read is past the damage and the deck does not even play slowly yet: slow play is asked for earlier from now on, and
 * the section gets one more attempt for it. */
static void slow_late(pin_retry_t *r)
{
    if (!r->slow_key_valid || !r->slow_play || r->join_pass || r->cursor < 0 || r->cursor >= r->n || !r->s[r->cursor]->key_valid)
        return;
    int first;
    double x = key_seconds(r, r->s[r->cursor]->key, r->slow_key) + SPARE_S;
    r->slow_key_valid = 0;
    if (!section_bad(r, &first) || x <= 0 || x > 60)
        return;
    if (x > r->slow_move)
        r->slow_move = x;
    rlog(r, "retry: slow play had not begun when the damage was over: %.1f s before the section next\n", lead_len(r));
    if (r->slow_missed)
        return;
    r->slow_missed = 1;
    r->bonus++;
    r->mode_mask &= ~(1u << (r->mode >= 0 ? r->mode : r->slow_found >= 0 ? r->slow_found : 0));
}

/* After a re-read passed the section: again, or let it go. */
static void attempt_end(pin_retry_t *r, double now)
{
    int first, mode;
    extras_drop(r);
    if (r->join_pass) {
        attempt_log(r);
        join_done(r, now);
        return;
    }
    if (r->ext)
        mark_gaps(r, r->ext_pos);
    r->ext = 0;
    sound_finish(r);
    /* the last frames of a stretch only the slow read has: their sound comes after its end. No damage to wind back
     * for slowly, the join pass reads them at normal speed */
    if (r->slow_play)
        while (r->sec_end > r->sec_start && r->sec_end < r->n && r->s[r->sec_end]->late &&
               !r->s[r->sec_end]->hole && !video_bad(r->s[r->sec_end]))
            r->sec_end--;
    slow_late(r);
    unsigned bad = section_bad(r, &first);
    r->st.bad_slots = bad;
    attempt_log(r);
    mode_judge(r);
    if (bad == 0) {
        modes_done(r);
        r->st.sections_fixed++;
        section_log(r, "all mended");
        section_close(r);
        return;
    }
    /* Dirt can take more than one more read to come off (a clog that clears on the third pass):
     * every attempt is used while damage is left, and every slow mode. */
    if (attempt_again(r, &mode)) {
        r->mode = mode;
        r->repeated |= next_mode(r, r->mode_mask) < 0;
        /* again, from the first slot still bad; what is before it is done */
        r->sec_start = anchor_start(r, first);
        r->first_bad = first;
        r->trigger_t = now;
        attempt_begin(r, now);
        return;
    }
    modes_done(r);
    if (r->mended_sec + r->mended_now > 0)
        r->st.sections_partly++;
    else
        count_failed(r, NULL);
    section_log(r, r->mended_sec + r->mended_now > 0 ? "partly mended" : "nothing mended");
    section_close(r);
}

/* A frame of a slow re-read was merged. Once all the damage is passed, and its sound measured: wind back from here if it
 * is to be read again, else back to the tape's speed, over the rest of the held tape. */
static void reread_covered(pin_retry_t *r, double now)
{
    int first, mode;
    if (r->phase != PIN_RETRY_REREADING || !r->matched || !r->slow_play || r->join_pass || r->slow_trying || r->ext ||
        r->coast || r->cursor < 0 || r->cursor >= r->sec_end)
        return;
    for (int i = r->cursor + 1; i <= r->sec_end && i < r->n; i++)
        if (slot_bad(r, r->s[i]) && !tail_bad(r, r->s[i]))
            return;
    for (int i = r->cursor; r->heard && i >= r->sec_start && i > r->cursor - SND_RUN_ON; i--)
        if (audio_bad(r->s[i], 0) || audio_bad(r->s[i], 1))
            return;
    sound_finish(r);
    slow_late(r);
    unsigned bad = section_bad(r, &first);
    if (bad && attempt_again(r, &mode)) {
        r->from_cursor = 1;
        attempt_end(r, now);
        return;
    }
    mode_judge(r);
    modes_done(r);
    if (!r->slow_play)
        return;
    r->coast = 1;
    r->act = PIN_RETRY_ACT_PLAY_ON;
}

/* A slot was completed while passing through or holding. */
static void judge_slot(pin_retry_t *r, int i, double now)
{
    slot_t *s = r->s[i];
    if (s->retried || !slot_bad(r, s))
        return;
    if (r->phase == PIN_RETRY_IDLE) {
        if (r->have_last_sec && r->cfg.join_s <= 0) {
            /* How dense is the damage? A section soon after the last one: wait longer for the
             * next bad spot, so one rewind takes more of them; a long clean stretch: back to
             * short waits, so a lone spot is re-read at once. */
            double gap = s->pos - r->last_sec_end;
            double dense = dense_gap(r);
            if (gap < dense) {
                r->join = r->join * 2 > join_max(r) ? join_max(r) : r->join * 2;
                /* (a lone spot or two between long clean stretches is no very poor tape, however soon it came) */
                if (r->join >= join_max(r))
                    r->dense_streak = r->last_span > join_max(r) ? r->dense_streak + 1 : 0;
            } else {
                r->dense_streak = 0;
                while (gap > 4 * dense && r->join > JOIN_MIN_S) {
                    r->join = r->join / 2 < JOIN_MIN_S ? JOIN_MIN_S : r->join / 2;
                    gap /= 2;
                }
            }
            if (r->cfg.mode == PIN_RETRY_MODE_AUTO && !r->whole && r->dense_streak >= WHOLE_STREAK &&
                spool_open(r) == 0) {
                /* a very poor tape: the rest of it in one go, re-read at the end */
                r->whole = 1;
                rlog(r, "retry: damage is dense (%d sections in a row at a %.1f s join "
                         "gap): holding the rest of the recording, re-read at its end\n",
                         r->dense_streak, r->join);
            }
        }
        r->phase = PIN_RETRY_HOLDING;
        r->first_bad = r->last_bad = i;
        r->sec_start = anchor_start(r, i);
        r->sec_end = r->n - 1;
    } else if (r->phase == PIN_RETRY_HOLDING) {
        r->last_bad = i;
    }
    (void)now;
}

/* nosig: seconds the signal has been away (0 while it is there). */
static void holding_check(pin_retry_t *r, double now, double nosig)
{
    if (r->phase != PIN_RETRY_HOLDING || r->settling)
        return;
    r->sec_end = r->n - 1;
    if (r->whole) {
        /* everything to the end of the recording, then the passes */
        if (nosig >= NOSIG_WHOLE_S) {
            section_trigger(r, now, "the recording ended");
        } else if (r->cfg.mode == PIN_RETRY_MODE_AUTO) {
            const slot_t *b = r->s[r->last_bad];
            if (r->pos - (b->pos + b->dur) >= WHOLE_CLEAN_S) {
                r->whole = 0;
                r->dense_streak = 0;
                section_trigger(r, now, "a long clean stretch followed: section by section again");
            }
        }
        return;
    }
    slot_t *lb = r->s[r->last_bad];
    double clean = r->pos - (lb->pos + lb->dur);
    double span = r->pos - r->s[r->sec_start]->pos;
    double gap = join_gap(r);
    if (r->cfg.slow && !r->hdv && gap < after_len(r))
        gap = after_len(r);
    if (clean >= gap || span >= window_eff(r)) {
        section_trigger(r, now, clean >= gap ? "clean tape followed" : "the window is full");
    } else if (nosig >= NOSIG_TRIGGER_S) {
        /* The end of the recording. A re-read that ran past a section there brings the frames
         * after it again (partial frames into blank tape, each read a little different): that is
         * the same end, retried already, not a new section with attempts of its own. */
        if (r->end_sec_valid && fabs(r->s[r->first_bad]->pos - r->end_sec_pos) < END_AGAIN_S) {
            rlog(r, "retry: damage at the end of the recording again (%.1f s of tape), retried "
                     "already: kept as read\n", r->s[r->first_bad]->pos);
            section_close(r);
            return;
        }
        r->end_sec_valid = 1;
        r->end_sec_pos = r->pos;
        section_trigger(r, now, "the signal ended");
    }
}

/* ---- edges of recordings (cfg.ignore_s) -------------------------------- */

/* After slots were marked as near an edge: a held section with no damage left that counts is let
 * go without a retry; otherwise it starts at its first damage that counts. */
static void holding_recheck(pin_retry_t *r)
{
    if (r->phase != PIN_RETRY_HOLDING || r->settling)
        return;
    int first = -1, last = -1;
    for (int i = r->sec_start; i < r->n; i++) {
        const slot_t *s = r->s[i];
        if (!s->retried && slot_judged(r, s) && slot_bad(r, s)) {
            if (first < 0) first = i;
            last = i;
        }
    }
    if (first < 0) {
        rlog(r, "retry: the damage held is near the start or end of a recording or a scene "
                 "change: kept as read, not re-read\n");
        r->phase = PIN_RETRY_IDLE;
        r->cursor = -1;
        return;
    }
    if (first != r->first_bad) {
        r->first_bad = first;
        r->sec_start = anchor_start(r, first);
    }
    r->last_bad = last;
}

/* An edge of a recording at tape position `at` (what: the log's name for it): slots that start
 * within ignore_s of it are near it, those held now and those still to come. */
static void edge_mark(pin_retry_t *r, double at, const char *what)
{
    double w = r->cfg.ignore_s;
    if (w <= 0)
        return;
    unsigned bad = 0;
    for (int i = 0; i < r->n; i++) {
        slot_t *s = r->s[i];
        if (s->edge || s->pos + s->dur <= at - w + 1e-9 || s->pos >= at + w - 1e-9)
            continue;
        if (!s->retried && slot_judged(r, s) && slot_bad(r, s))
            bad++;
        s->edge = 1;
    }
    if (at + w > r->edge_until)
        r->edge_until = at + w;
    rlog(r, "retry: %s at %.1f s of tape: damage within %.0f s of it is kept as read (%u %s "
             "held)\n", what, at, w, bad, r->hdv ? "GOP(s)" : "frame(s)");
    holding_recheck(r);
}

/* The signal ended (blank tape, the end of a recording). */
static void recording_end(pin_retry_t *r)
{
    if (r->n)
        edge_mark(r, r->pos, "the recording ends");
}

/* Half of the frame's video blocks or more are damaged. */
static int mostly_bad(const slot_t *s)
{
    unsigned bad = 0, n = 0;
    for (size_t b = 0; s->map && b < s->u[0].len / DV_BLOCK_SIZE; b++) {
        const unsigned k = b % DV_SEQ_BLOCKS;
        if (k < 6 || (k - 6) % 16 == 0)
            continue;
        n++;
        bad += s->map[b] > DV_BLOCK_SUSPECT;
    }
    return n && bad * 2 >= n;
}

/* Whether a slot at pos with key (and clock) continues a run whose last keyed slot is at rpos
 * with rkey (rclock): the key moved as far as the tape did, within BREAK_JUMP_S, and so did the
 * recording clock. A hole (frames lost in transit) lets the key run ahead. */
static int run_continues(const pin_retry_t *r, double rpos, int64_t rkey, int rcv, int64_t rclock,
                         double pos, int64_t key, int cv, int64_t clock, int hole)
{
    if (!key_near(r, key, rkey))
        return 0;
    double moved = pos - rpos;
    double off = key_seconds(r, key, rkey) - moved;
    if (off < -BREAK_JUMP_S || off > (hole ? BREAK_HOLE_S : BREAK_JUMP_S))
        return 0;
    if (rcv && cv) {
        double c = (double)(clock - rclock);
        if (c < -BREAK_JUMP_S || c > moved + (hole ? BREAK_HOLE_S : 0) + BREAK_JUMP_S + 1.0)
            return 0;
    }
    return 1;
}

/* A new live slot (DV frame / HDV GOP; its unit u): a scene change is a run of keyed slots that
 * do not continue the recording before them but each other, BREAK_CONFIRM_* in a row (a frame
 * with a garbled timecode goes back to the old run and is no change). */
static void break_watch(pin_retry_t *r, const slot_t *s, const pin_retry_unit_t *u)
{
    if (!s->key_valid || (!r->hdv && mostly_bad(s)))
        return;     /* (nor does a dropout's timecode, or its clock, say anything) */
    int cv = !r->hdv && u->clock_valid;
    if (!r->run_valid || run_continues(r, r->run_pos, r->run_key, r->run_clock_valid, r->run_clock,
                                       s->pos, s->key, cv, u->clock, s->hole)) {
        r->run_valid = 1;
        r->run_key = s->key;
        r->run_pos = s->pos;
        r->run_clock_valid = cv;
        r->run_clock = u->clock;
        r->brk_n = 0;
        return;
    }
    if (r->brk_n > 0 && run_continues(r, r->brk_kpos, r->brk_key, r->brk_clock_valid, r->brk_clock,
                                      s->pos, s->key, cv, u->clock, s->hole)) {
        r->brk_n++;
    } else {
        r->brk_n = 1;
        r->brk_pos = s->pos;
    }
    r->brk_key = s->key;
    r->brk_kpos = s->pos;
    r->brk_clock_valid = cv;
    r->brk_clock = u->clock;
    if (r->brk_n >= (r->hdv ? BREAK_CONFIRM_HDV : BREAK_CONFIRM_DV)) {
        double p = r->brk_pos;
        r->run_valid = 1;
        r->run_key = s->key;
        r->run_pos = s->pos;
        r->run_clock_valid = cv;
        r->run_clock = u->clock;
        r->brk_n = 0;
        edge_mark(r, p, "a scene change");
    }
}

/* A unit arrives after the signal was away (blank tape between recordings): the end before the
 * gap, if the clock did not mark it yet, and a new recording from here. */
static void signal_back(pin_retry_t *r)
{
    if (!r->gap_marked)
        recording_end(r);
    r->run_valid = 0;
    r->brk_n = 0;
    if (r->cfg.ignore_s > 0 && r->pos + r->cfg.ignore_s > r->edge_until) {
        r->edge_until = r->pos + r->cfg.ignore_s;
        rlog(r, "retry: the signal is back at %.1f s of tape: damage up to %.1f s is kept as read\n",
                 r->pos, r->edge_until);
    }
}

/* Whether the source re-encodes all it sends (pct: STA 14, of this frame's video blocks): found out once, from the tape as it
 * plays. A deck sends such frames for up to a second after a search too, and a few as it changes its speed: those are its
 * concealment, so nothing read while it winds or re-reads counts. */
static void reenc_watch(pin_retry_t *r, int pct)
{
    if (r->reenc >= 0 || (r->phase != PIN_RETRY_IDLE && r->phase != PIN_RETRY_HOLDING) || r->settling)
        return;
    const int all = pct >= DV_REENCODED_PCT;
    if (!all && pct > 50)
        return;     /* with damage besides: says nothing */
    r->run14 = all ? r->run14 + 1 : 0;
    r->run_other = all ? 0 : r->run_other + 1;
    if (r->run_other >= REENC_NO)
        r->reenc = 0;
    if (r->run14 >= REENC_YES) {
        r->reenc = 1;
        rlog(r, "retry: every video block of %d frames in a row is STA 14: the source re-encodes, that is no damage\n",
             REENC_YES);
    }
}

/* ---- arriving units --------------------------------------------------- */

/* Grades a DV frame (data, len: the bytes as they arrived); the map is kept only for a frame with
 * something wrong (a whole tape of good frames keeps none). */
static void dv_grade(pin_retry_t *r, slot_t *s, const uint8_t *data, size_t len)
{
    if (r->reenc < 0)
        reenc_watch(r, dv_error_sta14_pct(data, len));
    size_t nb = len / 80;
    if (r->mapcap < nb) {
        uint8_t *m = realloc(r->mapbuf, nb ? nb : 1);
        if (!m) { s->grade = DV_BLOCK_ERROR; return; }
        r->mapbuf = m;
        r->mapcap = nb;
    }
    const uint8_t *prev = r->prev && r->prev_len == len ? r->prev : NULL;
    int g = dv_error_block_map(data, len, prev, r->reenc != 0, r->mapbuf);
    if (g < 0) {
        memset(r->mapbuf, DV_BLOCK_ERROR, nb);
        g = DV_BLOCK_ERROR;
    }
    s->grade = g;
    free(s->map);
    s->map = NULL;
    if (g > DV_BLOCK_GOOD) {
        s->map = malloc(nb ? nb : 1);
        if (s->map)
            memcpy(s->map, r->mapbuf, nb);
        else
            s->grade = DV_BLOCK_ERROR;
    }
    if (r->prev_cap < len) {
        uint8_t *p = realloc(r->prev, len);
        if (!p) { r->prev_len = 0; return; }
        r->prev = p;
        r->prev_cap = len;
    }
    memcpy(r->prev, data, len);
    r->prev_len = len;
}

/* A new slot from one DV frame / the start of an HDV GOP, at the live end. */
static slot_t *make_slot(pin_retry_t *r, const pin_retry_unit_t *u, double now, int disk)
{
    slot_t *s = slot_new();
    if (!s) return NULL;
    if (slot_add(r, s, u, disk) != 0) { slot_free(s); return NULL; }
    s->key_valid = u->key_valid;
    s->key = u->key;
    if (r->deck_tc_valid && now - r->deck_tc_t < 2.0) {
        s->dtc_valid = 1;
        s->dtc = r->deck_tc;
    }
    s->read = r->read;
    s->hole = u->lost_before ? 1 : 0;
    s->lost = r->hdv && u->lost_before;
    if (r->hdv) {
        s->ldts_valid = u->dts_valid;
        s->ldts = u->dts;
        s->pics = u->picture ? 1 : 0;
        s->damaged = u->damaged ? 1 : 0;
        s->dur = u->picture ? 1.0 / r->fps : 0;
    } else {
        s->dur = 1.0 / r->fps;
        dv_grade(r, s, u->data, u->len);
        if (r->slow_asked) {
            s->snd_sure = pin_snd_layout(u->data, u->len, &s->snd) && u->sound == PIN_RETRY_SOUND_TAPE;
            s->late = u->sound != PIN_RETRY_SOUND_TAPE;
            s->heard = r->heard;
        }
    }
    return s;
}

/* Appends a unit at the live end (passing through, holding, the tail before a wind). */
static void append_live(pin_retry_t *r, const pin_retry_unit_t *u, double now)
{
    /* frames that never arrived: a hole in front of this unit */
    int hole = r->lost_pending ? 1 : 0;
    r->lost_pending = 0;
    if (r->hdv) {
        slot_t *cur = r->n ? r->s[r->n - 1] : NULL;
        if (!cur || (u->opens_gop && cur->n) || cur->complete) {
            if (cur && !cur->complete) {
                cur->complete = 1;
                judge_slot(r, r->n - 1, now);
            }
            slot_t *s = make_slot(r, u, now, spool_wanted(r));
            if (!s) return;
            s->pos = r->pos;
            s->hole |= hole;
            s->edge = s->pos < r->edge_until - 1e-9;
            r->pos += s->dur;
            if (fifo_insert(r, r->n, s) != 0) { slot_free(s); return; }
            break_watch(r, s, u);
        } else {
            if (slot_add(r, cur, u, spool_wanted(r)) != 0) return;
            r->held_bytes += u->len;
            if (u->picture) {
                cur->pics++;
                cur->dur += 1.0 / r->fps;
                r->pos += 1.0 / r->fps;
            }
            if (u->damaged) cur->damaged++;
            if (u->lost_before || hole) cur->hole = 1;
            cur->lost += u->lost_before != 0;
            if (u->dts_valid) {
                cur->ldts_valid = 1;
                cur->ldts = u->dts;
            }
        }
        if (u->dts_valid) {
            r->tail_dts_valid = 1;
            r->tail_dts = u->dts;
        }
    } else {
        slot_t *s = make_slot(r, u, now, spool_wanted(r));
        if (!s) return;
        s->pos = r->pos;
        s->hole |= hole;
        s->edge = s->pos < r->edge_until - 1e-9;
        r->pos += s->dur;
        if (fifo_insert(r, r->n, s) != 0) { slot_free(s); return; }
        break_watch(r, s, u);
        judge_slot(r, r->n - 1, now);
    }
}

/* A unit (or a GOP slot g) of the tape after the section, while the deck is about to wind: it is
 * re-read with the section next time, so the section grows by it. */
static void tail_fix(pin_retry_t *r)
{
    r->s[r->n - 1]->tail = !r->hdv;
    r->sec_end = r->n - 1;
    r->pos_at_rew = r->pos;
    r->dist_s = r->pos - r->s[r->sec_start]->pos + r->preroll;
}

/* Whether a unit read after REW was sent still continues the held tape (the deck has not
 * started winding yet). */
/* A DV picture that arrived while the deck searches back (it does not continue the held tape):
 * where the deck is, and how fast it goes. Only once the pictures go back (frames of the play
 * before, still on their way, go forward), from before where the wind began, and not further on
 * than the last one (a stray). */
static void search_picture(pin_retry_t *r, double now, int64_t key)
{
    int back = r->pk_valid && key < r->pk;
    r->pk = key;
    r->pk_valid = 1;
    if (!back)
        return;
    int64_t ref = 0;
    int rv = 0;
    if (r->rew_tc_valid) {
        ref = r->rew_tc;
        rv = 1;
    } else {
        for (int i = r->n - 1; i >= 0 && i >= r->n - 8; i--)
            if (r->s[i]->key_valid) {
                ref = r->s[i]->key;
                rv = 1;
                break;
            }
    }
    /* clearly behind where the wind began (half a second): a frame or two out of order around
     * the switch from play to search is not the deck moving back */
    if (!rv || !key_near(r, key, ref) || key >= ref - (int64_t)(key_rate(r) / 2))
        return;
    if (r->ftc_valid && key > r->ftc + (int64_t)(key_rate(r) / 2))
        return;
    if (!r->tc_seen)
        r->moving_t = now;
    r->tc_seen = 1;
    if (!r->ftc0_valid) {
        r->ftc0 = key;
        r->ftc0_t = now;
        r->ftc0_valid = 1;
    } else if (now - r->ftc0_t >= 0.4) {
        if (r->ftc0 > key) {
            double v = (double)(r->ftc0 - key) / key_rate_tc(r) / (now - r->ftc0_t);
            if (v > 1.5 && v < 400)
                learn(wind_rate_p(r), v);
        }
        r->ftc0 = key;
        r->ftc0_t = now;
    }
    r->ftc = key;
    r->ftc_t = now - FRAME_LAG_S;
    r->ftc_valid = 1;
}

static int continues_tail(const pin_retry_t *r, const pin_retry_unit_t *u)
{
    if (!r->n)
        return 0;
    if (r->hdv && u->dts_valid && r->tail_dts_valid)
        return dts_follows(r, r->tail_dts, u->dts);
    if (r->hdv && !u->opens_gop)
        return r->tail_ok;
    if (!u->key_valid)
        return r->tail_ok;
    for (int i = r->n - 1; i >= 0 && i >= r->n - 4; i--) {
        const slot_t *s = r->s[i];
        if (!s->key_valid) continue;
        double d = key_seconds(r, u->key, s->key);
        double step = s->dur > 0 ? s->dur : 1.0 / r->fps;
        return d > 0 && d < step * (r->n - i) + 1.0;
    }
    return r->tail_ok;
}

/* The key is the very next one after the newest held slot (DV: the next frame; HDV: the next
 * GOP), allowing for drop-frame timecode. */
static int next_after_tail(const pin_retry_t *r, int64_t key)
{
    const slot_t *s = r->s[r->n - 1];
    if (!s->key_valid)
        return 0;
    double d = key_seconds(r, key, s->key);
    double step = s->dur > 0 ? s->dur : 1.0 / r->fps;
    return d > 0 && d < step + 0.5 / r->fps + (!r->hdv && r->fps > 27 ? 2.0 / 30 : 0);
}

/* Find the slot a re-read key belongs to: from `from` on, then anywhere in the section. */
static int find_key(const pin_retry_t *r, int64_t key, int from)
{
    if (from < r->sec_start) from = r->sec_start;
    for (int i = from; i <= r->sec_end && i < r->n; i++)
        if (r->s[i]->key_valid && r->s[i]->key == key)
            return i;
    for (int i = r->sec_start; i < from && i < r->n; i++)
        if (r->s[i]->key_valid && r->s[i]->key == key)
            return i;
    return -1;
}

static int64_t section_last_key(const pin_retry_t *r, int *valid)
{
    for (int i = r->sec_end; i >= r->sec_start && i >= 0; i--)
        if (i < r->n && r->s[i]->key_valid) {
            *valid = 1;
            return r->s[i]->key;
        }
    *valid = 0;
    return 0;
}

/* A bad slot made better by this attempt: counted once per attempt, however often the deck sends
 * the same frame (a still frame repeated around PLAY). */
static void count_mended(pin_retry_t *r, slot_t *s)
{
    if (s->mend_read == r->read + 1)
        return;
    s->mend_read = r->read + 1;
    r->mended_now++;
}

/* Merges a re-read slot (n = the re-read DV frame / HDV GOP, owned by the caller) into slot i. */
static void merge_into(pin_retry_t *r, int i, slot_t *n)
{
    slot_t *s = r->s[i];
    int better = 0;
    r->tl.read_n++;
    r->tl.read_bad += r->hdv ? n->damaged > 0 : n->map && (n->late ? video_bad(n) : n->grade > DV_BLOCK_SUSPECT);
    if (r->hdv) {
        int before = slot_bad(r, s);
        if (s->hole && !n->hole && n->damaged <= s->damaged)
            better = 1;
        else if (n->damaged < s->damaged || (n->damaged == s->damaged && n->pics > s->pics && !n->hole))
            better = 1;
        if (better) {
            /* swap the contents, keep the place */
            if (!n->hole)
                r->st.lost_mended += s->lost;
            slot_t tmp = *s;
            double pos = s->pos;
            int retried = s->retried, was = s->mended, edge = s->edge;
            *s = *n;
            *n = tmp;
            s->pos = pos;
            s->retried = retried;
            s->edge = edge;
            s->mended = was == 2 ? 2 : 1;
            s->complete = 1;
            r->held_bytes = r->held_bytes - n->bytes + s->bytes;
            slot_spool(r, s);
            if (before) count_mended(r, s);
            r->st.frames_mended++;
        }
        return;
    }
    /* DV: block by block. (A slow read's late sound carries the error code here: it never wins.) */
    if (n->heard)
        s->heard = n->heard;
    for (size_t b = 0; b < n->u[0].len / DV_BLOCK_SIZE; b++) {
        int is_audio = b % DV_SEQ_BLOCKS >= 6 && (b % DV_SEQ_BLOCKS - 6) % 16 == 0;
        if (is_audio && n->late)
            continue;           /* the error code is ours */
        r->rd_blocks++;
        r->rd_bad += n->map && n->map[b] > DV_BLOCK_SUSPECT;
    }
    /* a slot without a map is all good: nothing to mend */
    if (!s->map)
        return;
    if (r->slow_asked && !n->late && n->snd_sure && !s->snd_sure && s->u[0].len == n->u[0].len) {
        s->snd = n->snd;
        s->snd_sure = 1;
    }
    int was_bad = slot_bad(r, s);
    uint8_t *nd = n->u[0].data;     /* a re-read is always in RAM */
    if (s->u[0].len != n->u[0].len || !nd) {
        if (n->grade < s->grade && nd && s->u[0].len == n->u[0].len) {
            unit_set(r, &s->u[0], nd);
            free(s->map);
            s->map = n->map;
            n->map = NULL;
            s->grade = n->grade;
            s->mended = s->mended ? s->mended : 1;
            count_mended(r, s);
            r->st.frames_mended++;
        }
        return;
    }
    if (!n->map) {
        /* the re-read is clean everywhere: it replaces the frame */
        unit_set(r, &s->u[0], nd);
        free(s->map);
        s->map = NULL;
        s->grade = DV_BLOCK_GOOD;
        s->late = 0;
        if (!s->mended) s->mended = 1;
        r->st.frames_mended++;
        if (was_bad) count_mended(r, s);
        return;
    }
    uint8_t *sd = unit_get(r, &s->u[0], &r->mbuf, &r->mcap);
    if (!sd)
        return;
    size_t nb = s->u[0].len / 80;
    int changed = 0, worst = 0, aud = 1;
    if (r->cfg.audio_whole) {
        /* fewer bad audio blocks than the frame has: all of them from the re-read, else none */
        int as = 0, an = 0;
        for (size_t b = 0; b < nb; b++)
            if (b % 150 >= 6 && (b % 150 - 6) % 16 == 0) {
                as += s->map[b] > DV_BLOCK_SUSPECT;
                an += n->map[b] > DV_BLOCK_SUSPECT;
            }
        aud = an < as ? 2 : 0;
    }
    /* TODO: could be shared with copy_add() (dv_slow.c), see there: dv_error_merge() */
    for (size_t b = 0; b < nb; b++) {
        int is_audio = b % 150 >= 6 && (b % 150 - 6) % 16 == 0;
        if (is_audio && aud != 1 ? aud == 2 : n->map[b] < s->map[b]) {
            memcpy(sd + b * 80, nd + b * 80, 80);
            s->map[b] = n->map[b];
            changed = 1;
        }
        if (s->map[b] > worst) worst = s->map[b];
    }
    s->grade = worst;
    if (s->late && !audio_bad(s, 0) && !audio_bad(s, 1))
        s->late = 0;
    if (changed)
        unit_set(r, &s->u[0], sd);
    if (worst == DV_BLOCK_GOOD) {
        free(s->map);
        s->map = NULL;
    }
    if (changed) {
        if (!s->mended) s->mended = 1;
        r->st.frames_mended++;
        if (was_bad) count_mended(r, s);
    }
}

/* Clears the hole flag of slot i when its key follows the previous slot's without a gap. */
static void hole_check(pin_retry_t *r, int i)
{
    if (i <= 0 || i >= r->n || !r->s[i]->hole)
        return;
    const slot_t *p = r->s[i - 1], *s = r->s[i];
    if (!p->key_valid || !s->key_valid)
        return;
    double d = key_seconds(r, s->key, p->key);
    double step = p->dur > 0 ? p->dur : 1.0 / r->fps;
    if (d > 0 && d < step + 0.5 / r->fps + (r->fps > 27 && !r->hdv ? 2.0 / 30 : 0)) {
        r->s[i]->hole = 0;
        r->st.lost_mended += r->s[i]->lost;
        r->s[i]->lost = 0;
        if (!slot_bad(r, r->s[i]))
            count_mended(r, r->s[i]);
    }
}

/* The re-read began at tape position `landing`: how far the deck ran on after PLAY. */
static double run_on_learn(pin_retry_t *r, double landing)
{
    if (!r->go_pos)
        return 0;
    double x = r->s[r->sec_start]->pos + r->go_at - landing;
    if (!r->gated) {
        /* what counts for the preroll is how far it differs from what was expected, wherever PLAY went out */
        if (r->go_measured)
            learn_spread(r, x - *coast_p(r));
        learn_move(coast_p(r), x);
    }
    double t = r->play_t - r->wind_start_t, d = r->pos_at_rew - (r->s[r->sec_start]->pos + r->go_at);
    if (t > 1.0 && r->wind_start_t > 0 && d / t > 1.5 && d / t < 400)
        learn(wind_rate_p(r), d / t);
    return x;
}

/* How far (s of tape) a frame with this key is before the section; 0: it does not tell. */
static int to_section(const pin_retry_t *r, int64_t key, double *far)
{
    for (int i = r->sec_start; i <= r->sec_end && i < r->n; i++)
        if (r->s[i]->key_valid) {
            *far = key_seconds(r, r->s[i]->key, key) - (r->s[i]->pos - r->s[r->sec_start]->pos);
            return key_near(r, key, r->s[i]->key);
        }
    return 0;
}

/* On the way to the section, each tick: the speed of the attempt's mode is measured now. As fast as one the section was
 * read in: the next mode, without another wind. Else on at normal speed until the section is near. */
static void survey(pin_retry_t *r)
{
    double far = 0;
    if (!r->probing || r->mode < 0 || !(r->mode_speed[r->mode] > 0) || r->act != PIN_RETRY_ACT_NONE || r->play_t <= 0)
        return;
    r->probing = 0;
    int known = r->cand_valid && to_section(r, r->cand_key, &far), same = 0;
    double v = r->mode_speed[r->mode];
    for (int j = 0; j < PIN_RETRY_SLOW_MODES; j++)
        same |= j != r->mode && (r->mode_mask >> j & 1) && r->mode_speed[j] > v / SAME_SPEED &&
                r->mode_speed[j] < v * SAME_SPEED;
    if (same) {
        int m = next_mode(r, r->mode_mask);
        if (m >= 0 && (!known || far < SURVEY_MIN_S))
            return;             /* too near: this read is one more at that speed, the others have the next wind */
        rlog(r, "retry: this slow mode is as fast as one before (%.2fx): %s\n", v,
             m >= 0 ? "on to the next" : "no other speed left, the best one again");
        if (m >= 0) {
            r->mode = m;
            r->act = PIN_RETRY_ACT_PLAY;
            r->replay = 1;
            return;
        }
        r->repeated = 1;
        if (known && far > lead_len(r) + SURVEY_MIN_S)
            r->mode = r->mode_best;
    }
    if (r->cfg.slow && known && far > lead_len(r) + SURVEY_MIN_S)
        r->act = PIN_RETRY_ACT_PLAY;
    r->replay = r->act == PIN_RETRY_ACT_PLAY;
}

/* The deck was seen winding back in this wind. */
static int going_back(const pin_retry_t *r)
{
    return r->tc_seen || r->wind_seen;
}

/* HDV: the deck winds back. What came since it was told to can be search pictures: some decks send them with a clock
 * that runs on from the last picture played, so they look like the next ones of the tape. They go, and so does the GOP
 * the wind cut short: the re-read brings that tape again, after the section. (Only now: a deck that does not wind plays on,
 * and then they are the tape.) */
static void tail_cut(pin_retry_t *r)
{
    if (!r->hdv || !r->cut_due)
        return;
    r->tail_ok = r->cut_due = 0;
    while (r->n - 1 > r->sec_start && r->s[r->n - 1]->pos >= r->cut_pos - 1e-6) {
        slot_t *s = r->s[--r->n];
        r->pos = s->pos;
        r->held_bytes -= s->bytes;
        slot_free(s);
    }
    r->sec_end = r->n - 1;
    r->last_bad = r->last_bad > r->sec_end ? r->sec_end : r->last_bad;
    r->first_bad = r->first_bad > r->sec_end ? r->sec_end : r->first_bad;
}

/* HDV: whether a GOP that says it is at tape position `at` cannot be from there. Decks send pictures while they wind back
 * too, and for a moment after PLAY: low resolution ones, with a DTS that need not be the tape's (the Sony HDR-HC1E's runs on
 * from the last picture played, as if the tape did). But a tape that was wound back is not further on than where the wind
 * began, less the way it went back as TIME CODE says, plus what it played since PLAY. */
static int not_there_yet(const pin_retry_t *r, double at, double now)
{
    if (!r->hdv || r->play_t <= 0 || !going_back(r))
        return 0;
    double back = r->rew_tc_valid && r->deck_tc_valid && r->deck_tc_t > r->rew_t
                      ? (double)(r->rew_tc - r->deck_tc) / key_rate_tc(r) : 0;
    /* Not for ever: a deck that says it winds may have taken PLAY before the tape moved, and what it sends is the tape. TIME
     * CODE well behind where the wind began is proof that it did go back. */
    if (now - r->play_t > (back > 2.0 ? SEARCH_PICS_MAX_S : SEARCH_PICS_S))
        return 0;
    /* (the answer may be a second old) */
    return at > r->pos_at_rew + (now - r->play_t) + (back > 1.0 ? 1.0 - back : 0.0);
}

/* A re-read slot (DV frame or complete HDV GOP) while seeking or re-reading. Returns 1 when it
 * is past the section (new tape): the caller appends it live. Takes ownership of n otherwise. */
static int reread_slot(pin_retry_t *r, slot_t *n, double now)
{
    if (!r->matched) {
        r->seek_s += n->dur;
        if (!n->key_valid) {
            r->sk_nokey++;
            if (r->seek_s > LEAD_BLIND_S)
                r->lead_in = 0;
            slot_free(n);
            return 0;
        }
        /* Where the deck is counts only once two units in a row say so: a stale frame (the one
         * shown before the wind, sent again as PLAY starts) must not move anything. */
        {
            double gap = r->cand_valid ? key_seconds(r, n->key, r->cand_key) : -1;
            double step = r->hdv ? 1.0 : 1.5 / r->fps;
            int follows = r->cand_valid && gap > 0 && gap <= step;
            int back = r->cand_valid && gap < 0;
            r->cand_key = n->key;
            r->cand_valid = 1;
            if (!follows) {
                r->sk_nofollow++;
                /* going back (late pictures of a reverse search, or the stale frame before it):
                 * the tape read since PLAY starts here */
                if (back)
                    r->seek_s = n->dur;
                slot_free(n);
                return 0;
            }
            if (!(r->tl.fwd_t > 0))
                r->tl.fwd_t = now;
            double far;
            if (r->lead_in && (to_section(r, n->key, &far) ? far <= lead_len(r) : r->seek_s > LEAD_BLIND_S)) {
                r->lead_in = 0;
                r->slow_key = n->key;
                r->slow_key_valid = 1;
            }
        }
        int i = find_key(r, n->key, r->sec_start);
        if (i < 0) {
            /* not in the section: before it (read on), or past its end (wind again) */
            int lv;
            int64_t last = section_last_key(r, &lv);
            if (lv && key_near(r, n->key, last) && key_diff(r, n->key, last) > 0) {
                const slot_t *e = r->s[r->sec_end];
                if (not_there_yet(r, e->pos + key_seconds(r, n->key, last), now)) {
                    if (!r->not_tape++)
                        rlog(r, "retry: the deck still sends search pictures, their clock running on (%.1f s after the "
                                 "section's end, but the deck is before that): not the tape, waiting for it to play\n",
                                 key_seconds(r, n->key, last));
                    r->seek_s = 0;
                    slot_free(n);
                    return 0;
                }
                if (r->reseeks++ >= MAX_RESEEKS) {
                    /* past the section and cannot get back to it: carry on from here */
                    count_failed(r, "every wind landed after it");
                    section_close(r);
                    return 1;
                }
                double over = key_seconds(r, n->key, last);
                double at = r->s[r->sec_end]->pos + r->s[r->sec_end]->dur + over;
                double wound = r->pos_at_rew - (at - r->seek_s);
                double err = r->s[r->sec_start]->pos - r->preroll - (at - r->seek_s);
                if (!r->gated && r->go_measured && !r->go_pos)
                    learn_spread(r, err);
                run_on_learn(r, at - r->seek_s);
                landing_note(r, err, 1);
                rlog(r, "retry: landed past the section (%.1f s after its end, aim "
                         "missed by %.1f s), winding again\n", over, -err);
                if (!r->go_pos && r->play_t - r->wind_start_t > 0.5 && r->wind_start_t > 0 && wound > 0) {
                    double v = wound / (r->play_t - r->wind_start_t);
                    if (v > 1.5 && v < 400)
                        learn(wind_rate_p(r), v);
                }
                note_wound(r, wound);
                wind_back(r, now, at, 0);
            } else {
                r->sk_before++;
                double left;
                if (to_section(r, n->key, &left) && left > 0)
                    r->way_t = now;     /* it plays towards the section: that takes as long as it takes */
                r->sk_last_key = n->key;
            }
            slot_free(n);
            return 0;
        }
        /* landed: learn the wind speed, and how much earlier PLAY must go out to land a preroll
         * before the section (positive: it wound too far, negative: not far enough) */
        double landing = r->s[i]->pos - (r->seek_s - n->dur);
        double wound = r->pos_at_rew - landing;
        const double ran_on = run_on_learn(r, landing);
        if (!r->go_pos && r->play_t - r->wind_start_t > 0.5 && r->wind_start_t > 0 && wound > 0) {
            double v = wound / (r->play_t - r->wind_start_t);
            if (v > 1.5 && v < 400)
                learn(wind_rate_p(r), v);
        }
        note_wound(r, wound);
        double want = r->s[r->sec_start]->pos - r->preroll;
        double err = want - landing;
        if (!r->gated && r->go_measured) {
            if (!r->go_pos) {
                double *lp = wind_lead_p(r);
                double l = *lp + 0.7 * err / wind_rate(r);
                *lp = l < -1.0 ? -1.0 : l > 3.0 ? 3.0 : l;
                learn_spread(r, err);
            }
        }
        {
            char w[16];
            char mv[40] = "", ro[48] = "";
            if (r->go_pos)
                snprintf(ro, sizeof(ro), ", ran on %.1f s of tape", ran_on);
            if (r->moving_t > r->rew_t)
                snprintf(mv, sizeof(mv), ", moving back after %.1f s", r->moving_t - r->rew_t);
            landing_note(r, err, i > r->first_bad && i > r->sec_start);
            rlog(r,
                     "retry: landed %.1f s before the section (aim %.1f s, error %+.2f s; PLAY went "
                     "on %s, %.1f s from the section start%s) after %.1f s of winding by %s%s, forward again %.1f s "
                     "after PLAY%s: speed %.1fx, stop lead %.2f s, scatter %.2f s -> preroll %.1f s next\n",
                     r->s[r->sec_start]->pos - landing, r->preroll, err, r->go_why, r->go_ahead,
                     r->gated ? ", held back until the deck wound" : r->go_measured ? "" : ", unmeasured",
                     r->play_t - r->rew_t, way_name(r->wind_op, w, sizeof(w)), mv,
                     r->tl.fwd_t > 0 ? r->tl.fwd_t - r->play_t : 0.0, ro, wind_rate(r),
                     *wind_lead_p(r), *spread_p(r, r->wind_op), preroll_for(r, r->wind_op));
        }
        if (i > r->first_bad && i > r->sec_start && landing < r->s[r->first_bad]->pos - 0.5) {
            /* The deck played from before the damage, but nothing up to here lined up by key: the
             * timecode there is unreadable or not the first read's (both reads damaged). Winding
             * again would land the same way every time (it did, up to MAX_RESEEKS times per
             * attempt): this read is what the deck gives, lined up from here on. */
            const slot_t *a = r->s[r->sec_start], *b = r->s[r->first_bad];
            rlog(r, "retry: the re-read lines up only %.1f s after the first bad %s, though the "
                     "deck played from %.1f s before the section: re-read from there, not wound "
                     "again (since PLAY: %u without a timecode, %u not following the one before, "
                     "%u before the section, last %lld; held: section start key %lld%s, first bad "
                     "key %lld%s, lined up on key %lld)\n",
                     r->s[i]->pos - b->pos, r->hdv ? "GOP" : "frame", a->pos - landing,
                     r->sk_nokey, r->sk_nofollow, r->sk_before, (long long)r->sk_last_key,
                     (long long)a->key, a->key_valid ? "" : " (none)", (long long)b->key,
                     b->key_valid ? "" : " (none)", (long long)n->key);
        } else if (i > r->first_bad && i > r->sec_start) {
            /* too late: the start of the damage went by unread */
            rlog(r, "retry: too late, %.1f s after the first bad %s: winding again\n",
                     r->s[i]->pos - r->s[r->first_bad]->pos, r->hdv ? "GOP" : "frame");
            slot_free(n);
            if (r->reseeks++ >= MAX_RESEEKS) {
                attempt_end(r, now);
                return 0;
            }
            wind_back(r, now, r->s[i]->pos, 0);
            return 0;
        }
        double reading = r->s[i]->pos - landing;
        learn(&r->st.cycle_s, (now - r->trigger_t) - (reading > 0 ? reading : 0));
        if (i < r->n - 1)
            tail_cut(r);    /* it wound back, whether it said so or not */
        r->cut_due = 0;
        r->matched = 1;
        r->read_key_valid = 0;
        r->lead_in = r->probing = 0;
        r->phase = PIN_RETRY_REREADING;
        r->cursor = i;
        merge_into(r, i, n);
        hole_check(r, i);
        slot_free(n);
        return 0;
    }

    /* lined up: the next slot, by key or by position */
    int i = -1;
    if (!r->hdv && n->key_valid) {
        /* a damaged frame whose timecode does not go on from the one before: the deck shows an old one in a dropout, and
         * what is in the frame is as old */
        const slot_t *c = r->s[r->cursor];
        const int on = (c->key_valid && key_next(r, c->key, n->key)) || (r->read_key_valid && key_next(r, r->read_key, n->key));
        r->read_key = n->key;
        r->read_key_valid = 1;
        if (!on && video_bad(n)) {
            slot_free(n);
            return 0;
        }
    }
    if (n->key_valid) {
        i = find_key(r, n->key, r->cursor + 1);
        if (i < 0 && r->s[r->cursor]->key_valid) {
            /* held slots without a key of their own (damage hid it): by the distance from the
             * last keyed one */
            const slot_t *c = r->s[r->cursor];
            double d = key_seconds(r, n->key, c->key);
            double step = c->dur > 0 ? c->dur : 1.0 / r->fps;
            int j = (int)floor(d / step + 0.5);
            if (j >= 1 && r->cursor + j <= r->sec_end && !r->s[r->cursor + j]->key_valid && !r->s[r->cursor + j]->extra) {
                i = r->cursor + j;
                r->s[i]->key = n->key;
                r->s[i]->key_valid = 1;
            }
        }
        if (i < 0) {
            const slot_t *c = r->s[r->cursor];
            const slot_t *nx = r->cursor + 1 <= r->sec_end ? r->s[r->cursor + 1] : NULL;
            if (c->key_valid && key_near(r, n->key, c->key) && key_diff(r, n->key, c->key) > 0 &&
                nx && nx->key_valid && key_diff(r, nx->key, n->key) > 0 &&
                key_seconds(r, nx->key, c->key) < BREAK_HOLE_S) {
                /* (a gap of frames lost in transit, not a held key that was misread) */
                /* between two held slots: a frame / GOP lost in the first read */
                n->pos = c->pos + c->dur;
                n->dur = n->dur > 0 ? n->dur : 1.0 / r->fps;
                n->retried = 1;
                n->edge = c->edge;
                n->mended = 2;      /* a unit the first read lost: the session counted it dropped */
                slot_spool(r, n);
                if (fifo_insert(r, r->cursor + 1, n) == 0) {
                    r->sec_end++;
                    if (r->first_bad > r->cursor) r->first_bad++;
                    if (r->last_bad > r->cursor) r->last_bad++;
                    r->cursor++;
                    r->mended_now++;
                    r->st.frames_mended++;
                    hole_check(r, r->cursor + 1);
                    return 0;
                }
                slot_free(n);
                return 0;
            }
            int lv;
            int64_t last = section_last_key(r, &lv);
            if (r->cursor >= r->sec_end || (lv && key_near(r, n->key, last) && key_diff(r, n->key, last) > 0))
                return 1;   /* past the section */
            slot_free(n);   /* a stray key: drop it */
            return 0;
        }
    } else {
        i = r->cursor + 1;
        while (i <= r->sec_end && r->s[i]->extra)
            i++;
        if (i > r->sec_end)
            return 1;
    }
    merge_into(r, i, n);
    if (i > r->cursor)
        r->cursor = i;
    hole_check(r, i);
    slot_free(n);
    return 0;
}

static void reread_push(pin_retry_t *r, const pin_retry_unit_t *u, double now)
{
    if (!r->matched && r->phase == PIN_RETRY_SEEKING) {
        /* A unit that continues the held tape is one the deck sent before it started winding (it
         * plays on for a moment after REW), arriving late: it is the next frame of the tape, not
         * where the deck landed. */
        int cont = 0;
        if (!r->tail_ok || !r->n)
            cont = 0;
        else if (!r->hdv)
            cont = u->key_valid && next_after_tail(r, u->key);
        else if (u->dts_valid && r->tail_dts_valid)
            cont = r->seek_tail = dts_follows(r, r->tail_dts, u->dts);
        else if (u->opens_gop)
            cont = r->seek_tail = u->key_valid && next_after_tail(r, u->key);
        else
            cont = r->seek_tail;
        if (cont && r->hdv && going_back(r)) {
            if (u->dts_valid)
                r->tail_dts = u->dts;
            return;     /* search pictures still (tail_cut()) */
        }
        if (cont) {
            append_live(r, u, now);
            tail_fix(r);
            return;
        }
    }
    if (!r->hdv) {
        slot_t *n = make_slot(r, u, now, 0);
        if (!n) return;
        n->read = r->read;
        if (reread_slot(r, n, now)) {
            slot_free(n);
            r->prev_len = 0;    /* graded again below: not against itself */
            if (r->phase == PIN_RETRY_REREADING && r->slow_trying && pin_retry_plays_slow(r)) {
                /* past the section, but the slow mode is still being looked for: on, and this is part
                 * of the section (pin_retry_tick() ends it) */
                if (!r->ext) {
                    r->ext = 1;
                    r->ext_pos = r->pos;
                }
                append_live(r, u, now);
                r->sec_end = r->cursor = r->n - 1;
                return;
            }
            if (r->phase == PIN_RETRY_REREADING && sound_wants_more(r)) {
                /* new tape, after the section: it goes live, and its sound is that of the section's end */
                r->run_on++;
                append_live(r, u, now);
                return;
            }
            /* the first frame after the section: wind again, or carry on */
            if (pin_retry_busy(r))
                attempt_end(r, now);
            append_live(r, u, now);
            if (r->phase == PIN_RETRY_REWINDING)
                tail_fix(r);
            else
                holding_check(r, now, 0.0);
        } else {
            reread_covered(r, now);
        }
        return;
    }
    /* HDV: assemble the re-read GOP first */
    if (r->pend && u->opens_gop && r->pend->n) {
        slot_t *g = r->pend;
        r->pend = NULL;
        g->complete = 1;
        int past = reread_slot(r, g, now);
        if (past) {
            if (r->phase != PIN_RETRY_IDLE)
                attempt_end(r, now);
            /* the GOP is new tape (or the tail before the next wind): it goes live */
            g->pos = r->pos;
            g->retried = 0;
            g->edge = g->pos < r->edge_until - 1e-9;
            r->pos += g->dur;
            slot_spool(r, g);
            if (fifo_insert(r, r->n, g) != 0)
                slot_free(g);
            else
                judge_slot(r, r->n - 1, now);
            append_live(r, u, now);
            if (r->phase == PIN_RETRY_REWINDING)
                tail_fix(r);
            return;
        }
        if (r->phase == PIN_RETRY_REWINDING) {
            /* reread_slot() decided to wind again: this unit was read before the wind */
            return;
        }
    }
    if (r->pend && u->dts_valid && r->pend->ldts_valid && !dts_follows(r, r->pend->ldts, u->dts)) {
        /* the deck jumped (a stale picture, the wind taking effect): what was assembled is not
         * one stretch of tape */
        slot_free(r->pend);
        r->pend = NULL;
        if (!u->opens_gop)
            return;
    }
    if (!r->pend) {
        r->pend = make_slot(r, u, now, 0);
        if (r->pend) r->pend->read = r->read;
        return;
    }
    if (slot_add(r, r->pend, u, 0) != 0)
        return;
    if (u->picture) {
        r->pend->pics++;
        r->pend->dur += 1.0 / r->fps;
    }
    if (u->damaged) r->pend->damaged++;
    if (u->lost_before) r->pend->hole = 1;
    r->pend->lost += u->lost_before != 0;
    if (u->dts_valid) {
        r->pend->ldts_valid = 1;
        r->pend->ldts = u->dts;
    }
}

/* A section is given up with the tape wound back: the deck plays what is held again, up to where the wind began. */
static void skip_begin(pin_retry_t *r)
{
    for (int i = r->n - 1; i >= 0; i--)
        if (r->s[i]->key_valid) {
            /* it says so, or what it played was from before */
            const int wound = going_back(r) || (r->cand_valid && key_near(r, r->cand_key, r->s[i]->key) &&
                                                key_diff(r, r->cand_key, r->s[i]->key) < 0);
            if (!wound)
                return;
            if (r->cut_due) {
                tail_cut(r);
                i = r->n;
                continue;
            }
            r->skip_valid = 1;
            r->skip_key = r->s[i]->key;
            r->skip_pos = r->s[i]->pos;
            r->skip_s = 0;
            return;
        }
}

/* Whether a unit that arrives after that was read already (or is a search picture still). */
static int skip_unit(pin_retry_t *r, const pin_retry_unit_t *u, double now)
{
    if (!r->skip_valid)
        return 0;
    if (u->key_valid && !(r->hdv && !u->opens_gop)) {
        double d = key_seconds(r, u->key, r->skip_key);
        if (!key_near(r, u->key, r->skip_key) || (d > 0 && !not_there_yet(r, r->skip_pos + d, now)) || r->skip_s > NEAR_S) {
            r->skip_valid = 0;
            rlog(r, "retry: the deck has passed the tape that was read already (%.1f s, not written again)\n", r->skip_s);
            return 0;
        }
    }
    if (!r->hdv || u->picture)
        r->skip_s += 1.0 / r->fps;
    return 1;
}

void pin_retry_push(pin_retry_t *r, double now, const pin_retry_unit_t *u)
{
    if (!r || !u || !u->data)
        return;
    lap(r, now);
    if (u->fps > 1 && u->fps < 100)
        r->fps = u->fps;
    if (u->hdv != r->hdv) {
        /* DV <-> HDV: a new stream, nothing to line up across it */
        pin_retry_flush(r);
        r->hdv = u->hdv;
        r->prev_len = 0;
    }
    if ((r->phase == PIN_RETRY_IDLE || r->phase == PIN_RETRY_HOLDING) && r->n && !r->settling &&
        r->last_push > 0 && now - r->last_push >= NOSIG_TRIGGER_S)
        signal_back(r);
    r->gap_marked = 0;
    r->last_push = now;
    pin_retry_unit_t muted;
    r->heard = 0;
    if (!r->hdv && r->slow_asked && u->sound != PIN_RETRY_SOUND_TAPE) {
        if ((r->phase == PIN_RETRY_SEEKING || r->phase == PIN_RETRY_REREADING) && !r->coast)
            sound_keep(r, u, now);
        if (r->mutecap < u->len) {
            uint8_t *b = realloc(r->mutebuf, u->len);
            if (!b)
                return;
            r->mutebuf = b;
            r->mutecap = u->len;
        }
        memcpy(r->mutebuf, u->data, u->len);
        pin_snd_mute(r->mutebuf, u->len);
        muted = *u;
        muted.data = r->mutebuf;
        u = &muted;
    }
    switch (r->phase) {
    case PIN_RETRY_IDLE:
    case PIN_RETRY_HOLDING:
        if (skip_unit(r, u, now))
            break;
        append_live(r, u, now);
        holding_check(r, now, 0.0);
        break;
    case PIN_RETRY_REWINDING:
        if (r->hdv && going_back(r))
            break;          /* search pictures (tail_cut()) */
        if (continues_tail(r, u)) {
            append_live(r, u, now);
            if (r->pos - r->rew_from > (r->whole ? 120.0 : join_max(r) + 30.0)) {
                /* the deck goes on playing (a REW it ignored): give up this section */
                count_failed(r, "the deck plays on after the wind command");
                skip_begin(r);
                section_close(r);
            } else {
                tail_fix(r);
            }
        } else {
            r->tail_ok = 0;
            r->prev_len = 0;
            if (!r->hdv && u->key_valid && r->rew_t > 0)
                search_picture(r, now, u->key);
        }
        break;
    case PIN_RETRY_SEEKING:
    case PIN_RETRY_REREADING:
        reread_push(r, u, now);
        break;
    }
    release_ready(r);
}

/* ---- the clock and the deck ------------------------------------------- */

pin_retry_action_t pin_retry_tick(pin_retry_t *r, double now, const pin_retry_deck_t *d)
{
    if (!r)
        return PIN_RETRY_ACT_NONE;
    pin_retry_deck_t none;
    if (!d) {
        memset(&none, 0, sizeof(none));
        none.signal = 1;
        none.can_send = 1;
        d = &none;
    }
    lap(r, now);
    if (r->tl.back_t > 0 && !d->slow && now - r->tl.back_t >= PLAY_ON_MIN_S) {
        /* what is left of the held tape is what a deck that takes longer has to spare */
        const slot_t *c = r->phase == PIN_RETRY_REREADING && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor] : NULL;
        rlog(r, "retry: back at the tape's speed %.1f s after the command, %.1f s %s the held tape's end\n",
             now - r->tl.back_t, c ? r->pos - (c->pos + c->dur) : r->settling ? r->pos - r->settle_pos : 0.0,
             c ? "before" : "after");
        r->tl.back_t = 0;
    }
    if (r->slow_key_valid && d->slow_now) {
        const slot_t *c = r->matched && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor] : NULL;
        r->slow_key_valid = 0;
        if (c ? c->key_valid && key_near(r, c->key, r->slow_key) : r->cand_valid && key_near(r, r->cand_key, r->slow_key)) {
            double x = key_seconds(r, c ? c->key : r->cand_key, r->slow_key);
            learn_move(&r->slow_move, x);
            rlog(r, "retry: the tape moved %.1f s until it played slowly: slow play %.1f s before the section next\n", x,
                 lead_len(r));
        }
    }
    if (r->back_from_t > 0 && !d->slow && now - r->back_from_t >= PLAY_ON_MIN_S) {
        const slot_t *c = r->phase == PIN_RETRY_REREADING && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor] : NULL;
        r->back_from_t = 0;
        if (c || r->settling)
            learn_move(&r->back_move, (c ? c->pos + c->dur : r->pos) - r->back_pos);
    }
    if (d->tc_valid) {
        /* the deck answers TIME CODE while it winds: it has started moving back */
        if (r->phase == PIN_RETRY_REWINDING && r->rew_t > 0 && r->rew_tc_valid &&
            d->tc_frames < r->rew_tc) {
            if (!r->tc_seen)
                r->moving_t = now;
            r->tc_seen = 1;
        }
        if (r->phase == PIN_RETRY_REWINDING && r->rew_t > 0) {
            /* the deck says where it is while it winds: its speed, measured */
            if (r->wtc_valid && d->tc_frames < r->wtc && now - r->wtc_t > 0.2) {
                double v = (double)(r->wtc - d->tc_frames) / key_rate_tc(r) / (now - r->wtc_t);
                if (v > 1.5 && v < 400)
                    learn(wind_rate_p(r), v);
            }
            if (!r->wtc_valid || d->tc_frames != r->wtc) {
                r->wtc = d->tc_frames;
                r->wtc_t = now;
                r->wtc_valid = 1;
            }
        }
        r->deck_tc = d->tc_frames;
        r->deck_tc_t = now;
        r->deck_tc_valid = 1;
    }

    if (r->hdv && r->phase == PIN_RETRY_REWINDING && r->rew_t > 0 && d->winding && !r->wind_seen) {
        r->wind_seen = 1;
        if (!r->tc_seen)
            r->moving_t = now;
    }
    if (r->phase == PIN_RETRY_REWINDING && r->rew_t > 0 && going_back(r))
        tail_cut(r);

    if (r->slow_trying && (r->phase == PIN_RETRY_SEEKING || r->phase == PIN_RETRY_REREADING))
        r->bonus = 1;

    switch (r->phase) {
    case PIN_RETRY_IDLE:
    case PIN_RETRY_HOLDING: {
        if (r->settling) {
            settle_check(r, now, d->slow);
            break;
        }
        double nosig = d->signal ? 0.0 : now - r->last_push;
        if (r->phase == PIN_RETRY_HOLDING && r->n && nosig >= NOSIG_TRIGGER_S && r->hdv &&
            !r->s[r->n - 1]->complete) {
            /* the last GOP will get no successor: judge it now */
            r->s[r->n - 1]->complete = 1;
            judge_slot(r, r->n - 1, now);
        }
        if (nosig >= NOSIG_TRIGGER_S && !r->gap_marked && r->n) {
            /* the end of a recording: partial frames there are normal */
            r->gap_marked = 1;
            recording_end(r);
        }
        holding_check(r, now, nosig);
        break;
    }
    case PIN_RETRY_REWINDING:
        if (r->act != PIN_RETRY_ACT_NONE)
            break;
        if (d->cmd_failed) {
            if (r->play_t <= 0 && r->wind_op >= 0) {
                /* the deck refused this search: the next one, or REW */
                rlog(r, "retry: reverse search %02x refused: not tried again\n",
                         (unsigned)SEARCH_OPS[r->wind_op]);
                r->srch_ok[r->wind_op] = -1;
                if (r->st.rewinds) r->st.rewinds--;
                if (r->st.searches) r->st.searches--;
                double base = r->dist_s - r->preroll;
                r->wind_op = choose_wind(r);
                r->preroll = preroll_for(r, r->wind_op);
                r->dist_s = base + r->preroll;
                r->st.preroll_s = r->preroll;
                r->act = r->wind_op >= 0 ? PIN_RETRY_ACT_SEARCH : PIN_RETRY_ACT_REW;
                r->rew_t = r->wind_start_t = 0;
                break;
            }
            if (r->play_t > 0 && !r->play_failed) {
                /* PLAY straight from winding refused: stop first */
                r->play_failed = 1;
                r->act = PIN_RETRY_ACT_STOP;
                break;
            }
            count_failed(r, "the deck refused or did not answer the command");
            skip_begin(r);
            section_close(r);
            break;
        }
        if (r->rew_t <= 0)
            break;
        if (r->wind_op >= 0 && r->play_t <= 0 && !going_back(r) && r->tail_ok &&
            now - r->rew_t > SEARCH_PROBE_S && now - r->last_push < 0.5) {
            /* accepted, but the deck plays on forward: it does not search back with this */
            rlog(r, "retry: reverse search %02x accepted but the deck plays on: "
                     "not tried again\n", (unsigned)SEARCH_OPS[r->wind_op]);
            r->srch_ok[r->wind_op] = -1;
            wind_back(r, now, r->pos, 1);
            break;
        }
        /* when the tape started moving back: as seen (a search picture, TIME CODE going back),
         * else after the usual latency of a REW */
        if (going_back(r) && r->moving_t > 0)
            r->wind_start_t = r->moving_t;
        else if (r->wind_start_t <= 0 || r->wind_op >= 0)
            r->wind_start_t = r->rew_t + (r->wind_op >= 0 ? SEARCH_START_MAX_S : REW_LATENCY_S);
        {
            int go = 0;
            const slot_t *t = r->s[r->sec_start];
            int64_t target = 0;
            int tv = 0;
            if (!r->hdv && t->key_valid) { target = t->key; tv = 1; }
            else if (t->dtc_valid) { target = t->dtc; tv = 1; }
            /* PLAY goes out early by the stop lead (the deck winds on until it takes it) */
            double lead = *wind_lead_p(r) * wind_rate(r);
            const int young = r->wind_op >= 0 && r->tc_seen && now - r->moving_t < MOVE_MIN_S;
            /* where the deck is: a DV picture it sends while it searches back (fresh), else its
             * TIME CODE answer */
            int have = 0;
            int64_t at_tc = 0;
            double age = 0;
            const char *why = "";
            int pic = 0;
            if (r->ftc_valid && now - r->ftc_t < 0.5 + FRAME_LAG_S) {
                have = 1;
                at_tc = r->ftc;
                age = now - r->ftc_t;
                why = "a search picture";
                pic = 1;
            } else if (r->tc_seen && d->tc_valid && now - r->deck_tc_t < 1.0) {
                have = 1;
                at_tc = d->tc_frames;
                age = now - r->deck_tc_t;
                why = "TIME CODE";
            }
            if (have && tv) {
                double ahead = (double)(at_tc - target) / key_rate_tc(r);
                /* where it will be at the next answer: only with a measured speed (a guess that
                 * is too high stops it short, which costs another wind) */
                double v = *wind_rate_p(r) > 0 ? *wind_rate_p(r) : 0;
                /* how far it runs on from there is learned as tape; a TIME CODE answer is of a moment ago besides */
                double coast = *coast_p(r), old = pic ? 0 : age * v;
                double on = coast != 0 ? coast + old : (age + 0.2) * v;
                if (ahead - on <= -r->preroll && !young) {
                    go = 1;
                    r->go_measured = coast != 0;
                    r->go_pos = 1;
                    r->go_at = ahead - old;
                    r->go_why = why;
                    r->go_ahead = ahead;
                }
            } else if (now > r->wind_start_t &&
                       (now - r->wind_start_t) * wind_rate(r) + lead >= r->dist_s) {
                go = 1;
                /* a wind that showed where it was but has nothing fresh now: the time is a
                 * stopgap, its landing says nothing about the stop lead or the scatter */
                r->go_measured = *wind_rate_p(r) > 0 && !r->tc_seen;
                r->go_why = "the wind time";
                /* estimated: what is left of the way to the section start */
                r->go_ahead = (r->dist_s - r->preroll) - ((now - r->wind_start_t) * wind_rate(r) + lead);
            }
            double max_rew = r->dist_s / 2 + 60 > MAX_REW_S ? r->dist_s / 2 + 60 : MAX_REW_S;
            /* Not before the deck is winding: it plays on for a moment after REW, and a PLAY in that
             * moment leaves the tape where it is. Its TIME CODE going back shows it; a deck that
             * does not answer while winding gets a second. */
            double hold = r->wind_op >= 0 ? SEARCH_START_MAX_S : 3.0;
            if (go && !going_back(r) && (r->rew_tc_valid || r->wind_op >= 0 || now - r->rew_t < 1.0) &&
                now - r->rew_t < hold) {
                go = 0;
                r->gated = 1;
            }
            if (d->at_start || now - r->rew_t > max_rew) {
                go = 1;
                r->go_measured = r->go_pos = 0;     /* where it stopped is not where PLAY put it */
                r->go_why = d->at_start ? "the tape start" : "a wind too long";
            }
            if (go) {
                rlog(r, "retry: PLAY after %.1f s of winding, on %s (deck %+.1f s from "
                         "the section start, aim -%.1f s)\n", now - r->rew_t, r->go_why, r->go_ahead,
                         r->preroll);
                r->act = PIN_RETRY_ACT_PLAY;
                r->phase = PIN_RETRY_SEEKING;
                r->seek_s = 0;
                r->prev_len = 0;
            }
        }
        break;
    case PIN_RETRY_SEEKING:
        survey(r);
        if (r->act == PIN_RETRY_ACT_NONE && d->cmd_failed && r->play_t > 0 && !r->play_failed) {
            r->play_failed = 1;
            r->act = PIN_RETRY_ACT_STOP;
            break;
        }
        if (r->play_t > 0 && now - r->last_push > 6.0 && r->act == PIN_RETRY_ACT_NONE &&
            !d->signal) {
            /* Nothing since PLAY (or since the last search picture): the deck landed in blank
             * tape after the recording (it played on into it before the wind). Back again, by
             * that much more. */
            if (r->reseeks++ >= MAX_RESEEKS) {
                count_failed(r, "no picture after PLAY");
                skip_begin(r);
                section_close(r);
                break;
            }
            const slot_t *e = r->s[r->sec_end];
            rlog(r, "retry: no picture %.1f s after PLAY: winding again, further\n", now - r->play_t);
            wind_back(r, now, e->pos + e->dur + (now - r->play_t) + r->dist_s, 0);
            break;
        }
        if (r->play_t > 0 && now - (r->way_t > r->seek_t ? r->way_t : r->seek_t) > 30.0 + 2 * r->dist_s *
                                 (!pin_retry_plays_slow(r) && (r->slow_found < 0 || r->join_pass) ? 1.0
                                      : reread_speed(r) > 0 ? 1.0 / reread_speed(r) : SLOWEST)) {
            /* never found the section: let it go as it is */
            char why[200];
            snprintf(why, sizeof(why), "nothing read in %.0f s since PLAY is in it: %u without a timecode, %u not "
                     "following the one before, %u before it", now - r->play_t, r->sk_nokey, r->sk_nofollow, r->sk_before);
            count_failed(r, why);
            skip_begin(r);
            section_close(r);
        }
        break;
    case PIN_RETRY_REREADING:
        if (now - r->last_push > REREAD_NOSIG_S)
            rlog(r, "retry: the re-read stopped: no picture for %.1f s\n", now - r->last_push);
        if (now - r->last_push > REREAD_NOSIG_S || (r->ext && !r->slow_trying))
            attempt_end(r, now);
        break;
    }

    if (r->act == PIN_RETRY_ACT_PLAY && r->stop_wait) {
        /* the STOP before it: answered (nothing in flight any more), then a moment for the
         * deck's mechanism to come to rest before PLAY */
        if (r->stop_done_t <= 0 && d->can_send)
            r->stop_done_t = now;
        if (r->stop_done_t > 0 && now - r->stop_done_t >= STOP_SETTLE_S)
            r->stop_wait = 0;
    }
    pin_retry_action_t a = PIN_RETRY_ACT_NONE;
    if (r->act != PIN_RETRY_ACT_NONE && d->can_send && !(r->act == PIN_RETRY_ACT_PLAY && r->stop_wait)) {
        a = r->act;
        r->act = PIN_RETRY_ACT_NONE;
        if (a == PIN_RETRY_ACT_REW || a == PIN_RETRY_ACT_SEARCH) {
            if (a == PIN_RETRY_ACT_SEARCH) {
                r->st.searches++;
                r->sent_op = SEARCH_OPS[r->wind_op];
            }
            r->rew_t = now;
            r->rew_tc = r->deck_tc;
            r->rew_tc_valid = r->deck_tc_valid && now - r->deck_tc_t < 3.0;
            r->st.rewinds++;
            r->read++;
        } else if (a == PIN_RETRY_ACT_PLAY) {
            if (!r->replay)     /* (not where the wind ended) */
                r->play_t = now;
            r->replay = 0;
            r->seek_t = r->last_push = now;
            r->slow_play = pin_retry_plays_slow(r) || pin_retry_slow_mode(r) >= 0;
            r->tl.way = !r->slow_play ? PIN_RETRY_SLOW_MODES + 1 : r->mode >= 0 ? r->mode
                      : r->slow_found >= 0 ? r->slow_found : PIN_RETRY_SLOW_MODES;
            if (r->slow_found >= 0 && !r->join_pass)
                r->mode_mask |= 1u << (r->mode >= 0 ? r->mode : r->slow_found);
            r->probing = r->mode >= 0 && !r->join_pass && r->mode_speed[r->mode] == 0;
            r->lead_in = pin_retry_plays_slow(r) && !r->probing;
        } else if (a == PIN_RETRY_ACT_PLAY_ON) {
            r->lead_in = 0;
            r->back_from_t = r->cfg.slow ? now : 0;
            r->back_pos = r->coast && r->cursor >= 0 && r->cursor < r->n ? r->s[r->cursor]->pos + r->s[r->cursor]->dur : r->pos;
            r->slow_play = 0;
            r->settle_t = r->coast_t = r->tl.back_t = now;
        } else if (a == PIN_RETRY_ACT_STOP) {
            r->act = PIN_RETRY_ACT_PLAY;   /* PLAY follows once STOP was answered, and settled */
            r->stop_wait = 1;
            r->stop_done_t = 0;
        }
    }
    release_ready(r);
    return a;
}

/* Ends any section, with everything held about to go: nothing to wait for after a slow one. */
static void section_drop(pin_retry_t *r)
{
    if (pin_retry_busy(r))
        section_log(r, "cut short (the capture or the recording format ended)");
    else if (r->phase == PIN_RETRY_HOLDING && !r->settling)
        rlog(r, "retry: damage held at the capture's end, not re-read: %u bad\n", damage_now(r).slots);
    if (r->phase != PIN_RETRY_IDLE)
        section_close(r);
    r->phase = PIN_RETRY_IDLE;
    r->settling = 0;
}

void pin_retry_flush(pin_retry_t *r)
{
    if (!r)
        return;
    section_drop(r);
    size_t b = r->budget;
    r->budget = SIZE_MAX;
    if (r->n && r->hdv)
        r->s[r->n - 1]->complete = 1;
    release_front(r, r->n);
    r->budget = b;
    r->pos = 0;
    r->prev_len = 0;
    r->lost_pending = 0;
    r->edge_until = r->cfg.ignore_s;    /* tape positions start over: a new start */
    r->skip_valid = 0;
    r->run_valid = r->brk_n = r->end_sec_valid = 0;
}

int pin_retry_flush_some(pin_retry_t *r)
{
    if (!r)
        return 0;
    section_drop(r);
    if (r->n && r->hdv)
        r->s[r->n - 1]->complete = 1;
    size_t spent = 0;
    int k = 0;
    while (k < r->n) {
        size_t b = r->s[k]->bytes;
        if (r->budget != SIZE_MAX && spent + b > r->budget)
            break;
        spent += b;
        k++;
    }
    if (k)
        release_front(r, k);
    if (r->budget != SIZE_MAX)
        r->budget -= spent < r->budget ? spent : r->budget;
    if (!r->n) {
        r->pos = 0;
        r->prev_len = 0;
        r->lost_pending = 0;
        r->edge_until = r->cfg.ignore_s;
        r->run_valid = r->brk_n = r->end_sec_valid = 0;
    }
    return r->n;
}

void pin_retry_get_stats(const pin_retry_t *r, pin_retry_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!r)
        return;
    *out = r->st;
    out->phase = r->phase;
    out->attempt = r->phase == PIN_RETRY_IDLE || r->phase == PIN_RETRY_HOLDING ? 0 : r->attempt;
    out->attempts = r->join_pass ? 1 : attempts_max(r);
    out->held_s = r->n ? r->pos - r->s[0]->pos : 0;
    if (r->phase != PIN_RETRY_IDLE && r->n && r->sec_start < r->n) {
        int e = r->sec_end < r->n ? r->sec_end : r->n - 1;
        out->section_s = r->s[e]->pos + r->s[e]->dur - r->s[r->sec_start]->pos;
        int f;
        out->bad_slots = section_bad(r, &f);
    }
    out->join_s = join_gap(r);
    out->whole = r->whole;
    out->spooling = r->sf != NULL && spool_wanted(r);
    out->spool_bytes = r->send > 0 ? (uint64_t)r->send : 0;
    out->spool_failed = r->spool_failed;
    /* the search in use: the one winding now, else the first that worked */
    int op = r->wind_op;
    if (op < 0)
        for (int i = 0; i < PIN_RETRY_SEARCH_OPS; i++)
            if (r->srch_ok[i] > 0) {
                op = i;
                break;
            }
    if (op >= 0) {
        out->search_op = SEARCH_OPS[op];
        out->search_rate = r->srch_rate[op];
    }
}

/* ---- HDV continuity counters ------------------------------------------ */

void pin_retry_cc_fix_init(pin_retry_cc_fix_t *f)
{
    memset(f->last, -1, sizeof(f->last));
    memset(f->off, 0, sizeof(f->off));
    memset(f->gen, 0, sizeof(f->gen));
    f->cur = 0;
}

void pin_retry_cc_fix_apply(pin_retry_cc_fix_t *f, uint8_t *ts, size_t n, unsigned read)
{
    uint32_t g = read + 1;
    if (f->cur != g)
        f->cur = g;     /* a seam: each PID takes a new offset at its next packet */
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = ts + i * 188;
        if (p[0] != 0x47)
            continue;
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pid == 0x1FFF)
            continue;
        int afc = (p[3] >> 4) & 3;
        int payload = afc & 1;
        int cc = p[3] & 0x0F;
        if (f->gen[pid] != g) {
            /* first packet of this PID in this read: continue from what was written */
            if (f->last[pid] >= 0 && payload)
                f->off[pid] = (int8_t)(((f->last[pid] + 1) - cc) & 0x0F);
            else if (f->last[pid] >= 0)
                f->off[pid] = (int8_t)((f->last[pid] - cc) & 0x0F);
            else
                f->off[pid] = 0;
            f->gen[pid] = g;
        }
        int ncc = (cc + f->off[pid]) & 0x0F;
        p[3] = (uint8_t)((p[3] & 0xF0) | ncc);
        f->last[pid] = (int8_t)ncc;
    }
}
