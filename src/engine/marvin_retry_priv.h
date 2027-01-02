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

/* Inside the retry of bad tape sections (marvin_retry.h): what its files share.
 *
 *   marvin_retry.c          settings, life cycle, what comes in (push, tick), flush, HDV continuity counters
 *   marvin_retry_fifo.c     the held frames: slots, the temporary file, letting them go; keys
 *   marvin_retry_section.c  sections and attempts, edges of recordings, scene changes, the join gap
 *   marvin_retry_merge.c    grading what arrives, merging a re-read into what is held
 *   marvin_retry_sound.c    the late sound of a slow re-read
 *   marvin_retry_slow.c     the slow modes
 *   marvin_retry_travel.c   winding back and reading up to the section again; what is learned about the deck
 *   marvin_retry_log.c      the debug log and its totals
 */
#ifndef MARVIN_RETRY_PRIV_H
#define MARVIN_RETRY_PRIV_H

#include "marvin_retry.h"
#include "dv_error.h"
#include "dv_audio.h"
#include "dv_subcode.h"
#include "marvin_slowtry.h"
#include "marvin_sndalign.h"
#include "marvin_deckmodel.h"
#include "marvin_flightrec.h"
#include "marvin_retryplan.h"
#include "marvin_tapemap.h"
#include "marvin_spool.h"
#include <stdarg.h>

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SND_FRAMES 750        /* frames whose late sound is kept (up to 17 MB); it is mended in pieces of that */
#define SND_KEEP 100          /* ... which overlap by this many */
#define SND_REFS 12           /* undamaged frames tried on either side of damaged sound */
#define SND_RUN_ON 8          /* frames read past the section when its last frames' sound is damaged: the
                                 delay (3 frames) and a frame to measure it on */
#define SND_BREAK_S 2.0       /* after another slow speed was sent */
#define ANCHOR_S 1.0          /* good tape kept in front of a section to line a re-read up on */
#define JOIN_MIN_S 1.0        /* the shortest join gap: one bad spot is re-read at once */
#define JOIN_MAX_S 600.0      /* the longest one */
#define GAPS 16               /* distances between bad places that the plan goes by */
#define HOLD_WAIT_MAX_S 180.0 /* no longer wait for the next bad place than this ... */
#define HOLD_MAX_S 1200.0     /* ... nor hold more: what a stop by the user would leave unmended */
#define DISK_SPARE ((uint64_t)1 << 30)
#define PASS_MIN_S 4.0        /* good tape between bad places that is worth a thought */
#define SLOW_PASS_S 8.0       /* a slow re-read goes on at normal speed when that saves so much */
#define STOP_SETTLE_S 0.25    /* PLAY after a STOP: this long after the deck answered the STOP (a
                                 PLAY right after it, the NV-GS17 of 2026-12-18, left the deck
                                 reporting "stopped" while it played) */
#define PREROLL_SLOW_S 1.5    /* learned preroll, slow re-read: this much more, for the deck to change
                                 from PLAY to slow motion before the section (never slow play straight
                                 from a search, docs/slow-play.md) */
#define SLOW_AFTER_S 2.5      /* slow re-reads: good tape held after the damage, for the frames late sound is measured on
                                 (SND_RUN_ON) and the way back to normal speed */
#define BUDGET_MIN_S 400.0  /* an attempt gets so long to reach its section, ... */
#define BUDGET_PER_S 6.0    /* ... and so much more for each second of tape held */
#define COSTLY_MIN_S 240.0  /* a section that took longer than this, ... */
#define COSTLY_ONCE_S 900.0 /* one such section of this length is enough */
#define COSTLY_TIMES 5.0    /* ... and so many times its estimate */
#define SAME_SPEED 1.2        /* slow modes closer than this are one speed (measured; 1/3, 1/5, 1/10, 1/15) */
#define SURVEY_MIN_S 1.0      /* another mode is not begun closer before the section than this */
#define SURVEY_MODE_S 4.5     /* measuring a mode takes this long ... */
#define SURVEY_MAX_S 10.0     /* ... and all of them get so much tape at most */
#define LEAD_BLIND_S 1.0      /* without a timecode to go by, slow play begins after so much tape */
#define REENC_YES 100         /* so many frames of STA 14 only in a row: a source that re-encodes ... */
#define REENC_NO 25           /* ... so many others: one that does not */
#define SPARE_S 0.8           /* tape kept beside what a change of speed takes, as learned */
#define LEAD_MAX_S 6.0
#define SLOWEST 15.0          /* a slow mode not known yet may run at 1/15 */
#define PLAY_ON_MIN_S 0.5     /* back to normal speed: not before this after the command ... */
#define PLAY_ON_MAX_S 10.0    /* ... and not waited for longer than this */
#define PLAY_ON_SEEN_S 2.0    /* pictures so long after it: the tape plays (what a deck sent before it stopped has arrived by then) */
#define LATE_S 1.0           /* a picture is on its way for less than this */
#define FROZEN_N 3            /* the same picture with the same timecode again so often in a row: the deck has nothing to read */
#define UNREADABLE_BAD 0.4    /* so much of a section is still bad after its re-reads, ... */
#define UNREADABLE_MENDED 0.2 /* ... which mended less than this share: the deck cannot read this tape (HDV on a DV deck, a ruined stretch) */
#define READS_AGAIN_S 3.0     /* ... until it was good for so long */
#define TREND_MAX 48          /* the newest timecodes that tell the place together (trend()) */
#define NOSIG_TRIGGER_S 2.0   /* a section open when the signal ends is retried after this */
#define NOSIG_WHOLE_S 15.0    /* WHOLE: the end of the recording (blank tape) */
#define STUCK_S 10.0        /* a re-read with pictures that does not get further for so long goes wrong */
#define UNASKED_S 2.0       /* TRANSPORT STATE saying so long after PLAY that the deck does something else counts */
#define TRACK_WRONG 2             /* the track number was wrong about so many places: not used any more in this capture */
#define LINE_MAX_CHARS 400        /* of a line of the log, with its newline: longer ones are cut */
#define MARVIN_DV_BLOCKS_MAX 1800 /* of a DV frame (PAL: 12 sequences of 150) */
#define SPOT_S 10.0         /* one spot of tape ... */
#define SPOTS 1440          /* ... of at most 4 hours */
#define SPOT_SLOW_MAX_S 60.0    /* so long it is read in slow play in a section, at most */
#define SPOT_READS_MORE 4   /* and so often more than the attempts set (other speeds) */
#define REREAD_NOSIG_S 5.0    /* a re-read that stops delivering ends its attempt */
#define MAX_RESEEKS 3         /* re-winds of one attempt after landing too late / too early */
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
    uint8_t *data;          /* NULL: with the temporary file (which has it in memory until it is written) */
    marvin_spool_block_t *blk;
    size_t len;
    void *meta;
    marvin_mute_unit_t mu;
} unit_t;

/* A unit kept aside, as it came. */
typedef struct {
    marvin_retry_unit_t u;  /* data and meta are copies of its own */
    double t;
} aside_t;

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
    int clock_valid;        /* DV: the recording date and time; not of a frame with damaged video */
    int64_t clock;
    int atn_valid;          /* DV: the frame's track number (dv_subcode_track()) */
    int32_t atn;
    int atn_bf;
    marvin_print_t print;   /* DV: the frame's, HDV: of the GOP's first picture */
    int pics, damaged;      /* HDV pictures, damaged ones */
    int hole;               /* data lost in transit before / in it */
    unsigned lost;          /* HDV: how many of its units say so (marvin_retry_unit_t.lost_before) */
    int complete;           /* HDV: closed by the next GOP */
    int seam;               /* HDV: from unit seam - 1 on (0: none) it is of another run of the deck: its continuity counters start anew */
    int ldts_valid;         /* HDV: the DTS of its last picture */
    int64_t ldts;
    int ldts_ago;           /* ... pictures after that one that had none (damage hid it) */
    int retried;            /* part of a section that was retried: never opens one again */
    int edge;               /* near an edge of a recording (cfg.ignore_s): damage here is kept */
    int silent_ms, sound_ms;    /* its sound: digital silence, and the rest */
    int mute;               /* in a mute (marvin_mute.h), or a re-read brought silence for sound: asks for a re-read */
    int mute_kept;          /* ... which brought the same silence: it is on the tape */
    int mu_n;               /* units of it told to r->mu, */
    int64_t mu_first, mu_last;  /* ... their numbers */
    int extra;              /* DV: one more than the tape has there: the deck made it up in a dropout (keys_repair()) */
    int mapped;             /* in r->map */
    int tail;               /* DV: came after a wind was asked for: its damage may be the deck's, leaving PLAY */
    unsigned mend_read;     /* read + 1 of the attempt that last counted this slot as mended */
    unsigned read;
    int mended;
    size_t bytes;
    /* DV sound, with cfg.slow (sound_mend()) */
    marvin_snd_layout_t snd; /* n: the samples per channel */
    int snd_sure;            /* snd is this frame's as on the tape (0: none found, or a slow read's) */
    int late;                /* only a slow read has this frame: its sound was late, the error code is in its place */
    int no_match;            /* its sound could not be mended for want of a delay */
    unsigned heard;          /* the frame in r->snd with the slow read of it, 0 none */
} slot_t;

/* The late sound of a slow re-read. */
typedef struct {
    int at, n;              /* its samples in sound_t.pcm */
    int ok[2];              /* the block group's samples are all good */
    int follows;            /* the sound runs on from the frame before */
    int breaks;             /* ... and not into the next */
    int key_valid;
    int64_t key;
    marvin_snd_layout_t snd;
    int match[4];           /* where the held frame's channel was found, + 1; 0 not tried, -1 not found */
    uint8_t hdr[MARVIN_SND_AUDIO_BLOCKS][8];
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
    unsigned mutes;         /* of them, muted ones */
    unsigned holes;         /* of them, with frames lost before them */
    unsigned long long video, sound, track[2];  /* DV: damaged blocks; those of video on even / odd tracks (the heads) */
    unsigned long long pics;    /* HDV: damaged pictures */
} damage_t;

/* what was done when the deck did not do as told, counted for the log */
enum { FB_STOP = 0, FB_PAUSE, FB_WAY, FB_AGAIN, FB_JUMP, FB_NORMAL, FB_GIVEN_UP, FB_WAIT, FB_N };
#define TRIES_MAX 12
#define SURPRISE_KINDS 16

typedef struct {
    double lap_t;           /* the last call, 0 none */
    unsigned fallbacks[FB_N];
    struct {
        const char *fmt;    /* the kind */
        unsigned n;
        char first[72];     /* what the first of them said */
    } surprise[SURPRISE_KINDS];
    /* the winds made to get to one place, until it is found or given up (rt_try_begin()) */
    struct {
        int way;
        const char *kind;   /* why it did not do: the kind (a string constant), NULL not known */
        char why[72];       /* ... in words */
        double t;           /* it began */
    } tries[TRIES_MAX];
    int tries_n;            /* (more than fit are only counted) */
    unsigned found, found_first, not_found, more_winds;     /* places in all: found, by the first wind, never; winds after the first */
    double more_s;          /* what the winds that did not do cost */
    struct {
        const char *kind;
        char first[72];
        unsigned n;
        double s;
    } failed_try[SURPRISE_KINDS];
    unsigned model_off;     /* landings that the model had elsewhere */
    double est_s;           /* what the retries were estimated to take */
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
    } by_way[MARVIN_RETRY_SLOW_MODES + 2];  /* the slow modes, a slow speed not told, normal speed */
} tally_t;

/* The track numbers that came since the last command, of the frames or of the deck's answers (marvin_tapemap.h: "Track numbers"). One alone says
 * nothing: it can be junk, stand still, or be of long ago. */
typedef struct {
    int n;                  /* so many in a row that go on as the tape plays; */
    double t0;              /* ... the first of them came then, */
    int32_t atn0;
    int odd;                /* numbers since the last one that do not go on from it */
    int went;               /* so many in a row that go the way of the wind */
    double t;               /* the last one */
    int32_t atn;
    int bf;
    marvin_track_t at;      /* what it tells, and where */
    double pos;
} tracks_t;
enum { TRACKS_FRAME = 0, TRACKS_DECK };

struct marvin_retry {
    marvin_retry_cfg_t cfg;
    marvin_retry_release_fn release;
    void *user;

    slot_t **s;             /* the FIFO, oldest first */
    int n, cap;
    double pos;             /* tape seconds appended so far */
    double fps;
    int hdv;
    size_t held_bytes;
    size_t budget;

    marvin_retry_phase_t phase;
    int sec_start, first_bad, last_bad, sec_end;
    int attempt;
    unsigned read;          /* the current read */
    double last_push;

    /* on the way: winding (REWINDING, also forward), then playing until the place is known (SEEKING) */
    marvin_dm_t dm;         /* what is known about the deck, and where it is */
    marvin_tapemap_t *map;  /* what was read of the tape: all of it since the capture's start, not only what is held */
    marvin_flightrec_t *fr;
    int fr_flags;           /* what the flight recorder was last told: MARVIN_FR_F_*, */
    int fr_slow, fr_found;  /* ... set_slow(), the mode found, */
    double fr_speed, fr_modes[MARVIN_RETRY_SLOW_MODES];
    int fr_started;         /* ... and that the capture began */
    double now;             /* of the last call with a time */
    marvin_retry_action_t act; /* to be handed out next */
    int way;                /* a way of marvin_deckmodel.h */
    double aim;             /* where to land, tape seconds */
    double preroll, dist_s; /* that far before the place; how far to wind */
    double wind_from;       /* where the deck was */
    int sent;               /* the wind command went out so many times */
    int steps;              /* what was tried to end the wind: 0 PLAY, 1 STOP before it, 2 PAUSE before it */
    double trigger_t, rew_t, play_t;    /* rew_t: the wind command went out, 0 not yet; play_t: the first PLAY after it */
    int stop_wait;          /* PLAY waits for the STOP before it to be answered ... */
    double stop_done_t;     /* ... (then, 0 not yet) and STOP_SETTLE_S more */
    int reseeks;            /* winds more than one in this attempt */
    unsigned sent_op;       /* the operand of the last search handed out */
    int deck_state;         /* marvin_retry_deck_state_t, told since the wind command; else UNKNOWN */
    int says, cmd_played;   /* TRANSPORT STATE as it came last; it did not say when the wind was told that the deck stood or wound back by itself */
    int need;               /* the first bad slot the read must not miss: the section's, or the next one after a forward wind */
    /* what comes while it is not known where the deck is: aside, in order */
    aside_t *as;
    int as_n, as_cap;
    size_t as_bytes;
    int as_lost;            /* some could not be kept: they are read again */
    int skipped;            /* the deck has played on after the end of what is held, and that was dropped: what comes now does not go on from there */
    /* finding the place: the last unit that told one */
    int at_n;               /* so many in a row that follow each other */
    double at_pos, at_dur;
    int at_sure, unsure;    /* HDV: a picture there was the tape's; GOPs that none confirmed */
    int cand_valid;
    int64_t cand_key;
    slot_t *before;         /* the unit before, not merged yet: it takes two in a row to tell the place */
    int64_t live_key;       /* rt_replays(): the newest key of the tape */
    int live_valid;
    int jump_left;          /* rt_replays(): units still to look at after a jump, which was at jump_pos */
    double jump_pos;
    double busy_t;          /* the engine last drove the deck then */
    int sec_last;           /* the section was re-read because the recording ended */
    int64_t last_key;       /* the newest unit with a key, whatever became of it */
    int last_key_valid;
    int64_t old_key;        /* ... of those from before the wind, still arriving after it */
    int old_valid;
    int64_t clock_key;      /* HDV: the last key the deck played before it wound, at clock_t: search pictures' clock can go on from it (runs_on()) */
    int clock_valid;
    double clock_t;
    double still_t;           /* after the wind command the tape still played, last seen then */
    double old_t;             /* the last of them came then */
    int went_on;              /* what came since the wind command was found to be the tape (never_wound()) */
    marvin_print_t prints[3]; /* of the last units, for places without a key */
    int prints_n;
    int went_n, tc_went_n;  /* so many pictures / TIME CODE answers in a row went the way of the wind */
    int key_jump;           /* the timecode jumped while it wound: the tape passed from one recording to another */
    int far_n, far_winds;   /* units at a place too far off to believe (far_fetched()) in this wind; there were some in the one before */
    int took_wind;          /* a wind command of this attempt was not refused: the deck may have moved */
    int landed_past;        /* for wind_again(): the deck plays after the end of what is held */
    int unanswered;         /* PLAY got no answer, and nothing shows yet that it was taken */
    uint64_t waited;        /* units let go by while waiting, counted as missing already ... */
    double waited_pos;      /* ... before this place */
    double follow_s;        /* so much of what came last goes on without a jump: it plays */
    int winds_n;            /* DV: so many pictures in a row since PLAY that go on the way of the wind, faster than play */
    double unread_s;        /* ... and so much of that shows pictures that are nowhere on the tape read */
    double after_s;         /* DV: ... or has timecodes that are in the recording after the end of what is held, nearer than in a held one */
    int print_doubt;        /* HDV: pictures at right places that were not the tape's though nothing was wrong with them: this deck does
                               not send the same data twice, fingerprints say nothing */
    int prints_same;        /* HDV: a picture was the tape's in this capture: this deck does */
    double way_t;           /* it was last seen to come nearer to the section, 0 not in this wind */
    int joining;            /* a section was given up: only the way back to the end of what is held, then on */
    int join_winds;
    int join_wait;          /* ... which failed: no more commands, until what comes is new tape for wait_s */
    double wait_s;
    unsigned long long wait_units;  /* left out while it waits */
    int join_moved;         /* the deck was seen winding back since the last tape that counted */
    int stop_first, stopped_first;  /* this deck needs a STOP (1), a PAUSE (2) to end a wind; this wind got one */
    int cand_follows;       /* the last keyed unit went on from the one before */
    marvin_retry_action_t after_stop;   /* what follows a STOP or PAUSE */
    double look_t;          /* look then whether an unanswered command worked, 0 not */
    double reset_t;         /* the bus was reset then, 0 not */
    double answered_t;      /* the last tick with a command still unanswered (can_send 0): no timeout counts from before it */
    double tc_place, tc_place_t;    /* where the last TIME CODE answer was on the tape, and when it came (0: nowhere) */
    int64_t tc_at_cmd;      /* TIME CODE when the wind command went out */
    double deck_tc_new_t, deck_state_t;     /* when it, and TRANSPORT STATE, last changed */
    int at_start;           /* this wind ended by itself, not by PLAY */
    int from_start;         /* ... at the tape's start */
    int to_start;           /* it was wound all the way to the tape's start to find the place again, in this section */
    int ran_out;            /* it played nothing and then stopped by itself: the tape's end */
    int bot;                /* REW ran into the tape's start */
    int cues;               /* what the deck says it can search to by itself (marvin_retry_deck_t) */
    int cue_kind;           /* the cue running goes to: a MARVIN_RETRY_CUE_* ... */
    int64_t cue_value;
    double cue_pos;         /* ... which is here on the tape */
    double lead_had;        /* s of tape between this attempt's landing and the first bad place, < 0: it did not land */
    double lead_failed;     /* ... with which a re-read of this section did not mend it, 0 none */
    int lead_again;         /* one more attempt was given for that */
    const char *cue_no;     /* why the last wind back was not one, NULL it was; for the log */
    int dumps;              /* the flight recorder was written to the log so often */
    int cue_late;           /* ... that it was not answered in time was told */
    int cue_wrong;          /* so many ended somewhere else, or nowhere */
    double blind_s;         /* tape read since PLAY with nothing to tell the place by (LEAD_BLIND_S) */
    int slow_measured;      /* slow modes were measured on the way: the landing says nothing about the wind */
    int unwound;            /* it is clear that the deck did not wind */
    unsigned char no_wind[MARVIN_DM_WAYS];  /* so often, by way */
    int frozen_n;           /* DV: units in a row with the timecode and the picture of the one before */
    int64_t frozen_key;
    uint64_t frozen_hash;
    int unreadable;         /* damage is kept as read: the re-reads of such a stretch mended next to nothing */
    double good_s;          /* ... good tape in a row since */
    double tr_off[TREND_MAX], tr_t[TREND_MAX];  /* DV, since PLAY: place minus time of each new timecode, and when it came */
    int tr_n;
    int64_t tr_key;
    int replay_hits;        /* rt_replays(): pictures in a row that go on through tape held */
    double replay_at;
    /* DV: a recording after the end of what is held, not read yet, that the deck played on into (after_end()) */
    int nr_valid;           /* it was last seen there; */
    int nr_known;           /* ... found so by a wind from the end of what is held: not worked out from where the deck may have been */
    int nr_sure;            /* ... and what has come since the wind was told begins with its first frame */
    int nr_left[2];         /* ... the wind has left it since, by the pictures' timecode, by TIME CODE */
    int64_t nr_last;        /* the highest timecode seen of it, */
    double nr_pos;          /* ... and where that is, about */
    int64_t nr_key[2];      /* the last one seen on the way back, */
    double nr_t[2];         /* ... then */
    int nr_n;               /* frames in a row that go on forward though it was told to wind back */
    int alien;              /* units in a row of this stream whose timecode is of tape held, but whose picture is nowhere on the tape read (HDV: not the one there) */
    double ver_t, ver_pos;  /* the deck was last seen at a place of the held tape for certain (its end), then */
    double ver_units;       /* DV: s of units that came since */
    int ver_ok;             /* ... and no wind was told or seen since: it can only be further on */
    aside_t *nw;            /* joining, what comes while ver_ok: it may be new tape */
    int nw_n, nw_cap, nw_lost, nw_from, fresh_n;
    int nw_cut;             /* HDV: in it, the beginning of a GOP that a jump cut short, the next picture beginning none; -1 none */
    size_t nw_bytes;
    int stray;              /* reread_slot() dropped the unit for a timecode that is nowhere in the section */
    int64_t stray_key;
    int stray_valid;
    double sec_t0, sec_est0;    /* when the section began, and what was estimated until then */
    int costly;             /* ... sections in a row that took many times their estimate */
    int alien_n, lost_place;    /* re-reading: frames in a row that are not those held at their timecode; it is another place */
    double prog_t;          /* the re-read last got further */
    unsigned nowhere;       /* ... and so many frames / pictures came since, which are none of those held after it */
    double ret_t;           /* for the log: on the way to the end of what is held since then, 0 not ... */
    double ret_from;        /* ... from this place (< 0: not known) */
    double ret_land;        /* ... where the last wind on it landed ... */
    int ret_way, ret_winds; /* ... which way that was, and how many landed */
    int given_up;           /* sections in a row given up for what the deck did */
    int jumped;             /* this attempt wound forward once already for a landing far too early (jump_ahead()) */
    /* one section's tape, by spots of SPOT_S from spot_pos on: how long slow play read it, how often it was read */
    double spot_pos, spot_t;    /* spot_t: the last tick counted */
    float spot_slow[SPOTS];
    unsigned char spot_reads[SPOTS];
    unsigned spot_read[SPOTS];  /* read + 1 of the last one counted */
    int no_slow;            /* a minute of slow play on one spot: the section goes on at normal speed */
    double budget_t;        /* an attempt that has not reached its section by then is given up (the fallbacks did not end) */
    /* seeking, for the log: units since PLAY without a key, not following the one before, before the section, not the tape */
    unsigned sk_nokey, sk_nofollow, sk_before, sk_nottape;
    uint64_t disk_free;
    int out_valid;          /* the last keyed slot that went to the file: what is missing before the next one (count_missing()) */
    int64_t out_key;
    double out_dur;
    unsigned out_read;
    int out_bad;            /* ... and it is damaged */
    int left;               /* the deck was not brought back to the end of what was read, ... */
    double left_pos;        /* ... which was here: what is missing there was not for the tape */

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
    double snd_from;        /* no use before this time (marvin_retry_sound_break()) */
    uint8_t *mutebuf;       /* a frame with the error code for its sound */
    size_t mutecap;
    int coast;              /* the damage is passed: the deck goes back to the tape's speed within the held tape ... */
    double coast_t;         /* ... told so then */
    int from_cursor;        /* the next wind starts where the re-read is, not after the held tape */
    int slow_found;         /* marvin_retry_set_slow_modes() */
    double mode_speed[MARVIN_RETRY_SLOW_MODES];
    int mode;               /* the running attempt's, -1 the one found */
    unsigned mode_mask;     /* the modes this section was read in */
    int mode_best, mode_take;   /* better than the one found: in this section so far, to be handed out; -1 */
    double found_share, best_share;     /* damaged blocks in what they read of this section, -1 not read */
    unsigned bad_before;    /* bad slots when the attempt began */
    double rd_bad, rd_blocks;   /* read in it */
    int mode_judged;
    int slow_asked;         /* cfg.slow as given */
    int lead_in;            /* marvin_retry_lead_in() */
    int replay;             /* the PLAY to come is another one after the same wind, in another mode (survey()) */
    double seek_t;          /* the last PLAY went out */
    int probing;            /* the attempt's mode is not known yet: measured on the way to the section */
    int repeated;           /* the section was read in all the deck's speeds, and this attempt or one before is again in one */
    int64_t read_key;       /* DV, re-reading: the timecode of the frame before */
    int read_key_valid;
    int reenc;              /* marvin_retry_reencodes() */
    int run14, run_other;   /* until that is known: frames in a row that are STA 14 only, that are not */
    int slow_missed;        /* that came too late for the damage once in this section */
    int64_t slow_key;       /* slow play was asked for at this timecode ... */
    int slow_key_valid;
    double on_t;            /* it is to go on after a section since then: until the tape was seen playing. 0 not */
    int on_told;            /* ... told so, at the tape's speed (after a slow one) */
    int settle_again;       /* ... it stood still: the seam from settle_pos on is looked at once it is back at the end of what is held */
    double back_pos, back_from_t;   /* MARVIN_RETRY_ACT_PLAY_ON went out there, then (0: not, or measured) */
    int join_pass;          /* the attempt running reads the seam, at normal speed */
    slot_t *pend;           /* HDV: the re-read GOP being assembled */

    int64_t deck_tc;
    double deck_tc_t;
    int deck_tc_valid;
    unsigned long lost_pending;

    tracks_t trk[2];        /* TRACKS_* */
    int32_t deck_atn;       /* the deck's last answer */
    int deck_atn_valid;
    int trk_wrong;          /* a place known for certain was another than the track number's: from TRACK_WRONG times on it is not used in this capture; */
    unsigned trk_judged;    /* read + 1 of the last time that was counted */
    int trk_tc_off;         /* in this wind TIME CODE told other places than the track number: not looked at */
    int trk_told;           /* ... for the log: it was said that the tape before the capture's start plays */
    marvin_dm_est_t trk_lag;    /* DV: how old the deck's answer is, s */
    int trk_frames;         /* DV: the frames have numbers */
    int trk_other;          /* so many units had a timecode that is not where their track number is */
    int trk_logged;         /* so many stretches of them were looked at for the log, */
    int trk_starts;         /* ... so many of those began anew (not only a rate a little off) */
    double trk_rec_t;       /* a frame's was put into the flight recorder last then */
    int trk_away;           /* the place found last is worked out from a number over a break: a guess */
    double tc_fed_t;        /* TIME CODE last told the model a place then */
    int said_back, said_not;    /* TRANSPORT STATE said in this wind that it winds back; that it does something else, when it should have */
    int low_valid, low_seen, low_more;  /* the furthest back that the deck can be was low at low_t; a wind back was seen (1: is likely); PLAY did not end it */
    int low_fwd;            /* one of these winds was forward */
    int low_live;           /* the first of these winds began while the tape played: no blank tape after the held tape can be where it ended */
    double low, low_t;
    unsigned low_wind;      /* read of the wind counted in it last */
    double wait_from;       /* before the capture's start in blank tape, last then */
    double back_most;       /* given up there: it can take so long until tape comes that is known, s */

    uint8_t *prev;          /* the previous DV frame of the running read (block grades) */
    size_t prev_len, prev_cap;
    uint8_t *mapbuf;        /* block grades of the frame being graded */
    size_t mapcap;

    /* adaptive join gap */
    double join;            /* rt_join_gap() */
    marvin_mute_t mu;       /* of the tape as it is appended */
    unsigned mutes_kept;    /* slots of this section with mute_kept */
    double gaps[GAPS];      /* the last distances between bad places, the newest last */
    int gaps_n;
    double place_end;       /* where the last one ended */
    int passed;             /* sweep: the good tape up to this slot was looked at */
    int leaving;            /* nothing in the section is read again: only on to the end of what is held, at normal speed. 1: how is still to be looked
                               at, 2: it was */
    int whole;              /* holding from the first damage to the end of the recording */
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
    double end_sec_pos;     /* the tape position where that recording ended */

    /* the temporary file */
    marvin_spool_t *sp;
    int spool_failed;
    int spool_behind;       /* too much waits for the drive: no more goes there until it has caught up */
    int ahead_need, ahead_cursor;   /* what rt_spool_ahead() last asked for */
    uint8_t *iobuf, *mbuf;
    size_t iocap, mcap;

    marvin_retry_stats_t st;
    tally_t tl;
    marvin_retry_log_fn log;
    void *log_user;
};

/* marvin_retry_fifo.c */
int64_t rt_key_diff(const marvin_retry_t *r, int64_t a, int64_t b);
double rt_key_rate(const marvin_retry_t *r);
double rt_key_rate_tc(const marvin_retry_t *r);
double rt_key_seconds(const marvin_retry_t *r, int64_t a, int64_t b);
int rt_key_next(const marvin_retry_t *r, int64_t a, int64_t b);
int rt_key_skips(const marvin_retry_t *r, int64_t a, int64_t b);
int rt_key_near(const marvin_retry_t *r, int64_t a, int64_t b);
int rt_dts_follows(const marvin_retry_t *r, int64_t a, int64_t b, int between);
int rt_spool_open(marvin_retry_t *r);
void rt_spool_check(marvin_retry_t *r);
void rt_spool_ahead(marvin_retry_t *r);
int rt_front_ready(marvin_retry_t *r, int limit);
int rt_spool_wanted(const marvin_retry_t *r);
uint8_t *rt_unit_get(marvin_retry_t *r, const unit_t *d, uint8_t **buf, size_t *cap);
void rt_unit_set(marvin_retry_t *r, unit_t *d, const uint8_t *src);
slot_t *rt_slot_new(void);
void rt_slot_free(slot_t *s);
int rt_slot_add(marvin_retry_t *r, slot_t *s, const marvin_retry_unit_t *u, int disk);
int rt_slot_bad(const marvin_retry_t *r, const slot_t *s);
int rt_slot_judged(const marvin_retry_t *r, const slot_t *s);
void rt_slot_spool(marvin_retry_t *r, slot_t *s);
int rt_fifo_insert(marvin_retry_t *r, int at, slot_t *s);
void rt_release_front(marvin_retry_t *r, int k);
void rt_release_ready(marvin_retry_t *r);

/* marvin_retry_section.c */
double rt_join_gap(const marvin_retry_t *r);
double rt_join_max(const marvin_retry_t *r);
int rt_tail_bad(const marvin_retry_t *r, const slot_t *s);
unsigned rt_tape_bad(const marvin_retry_t *r);
int rt_anchor_start(const marvin_retry_t *r, int bad);
void rt_section_close(marvin_retry_t *r);
int rt_spot(const marvin_retry_t *r, double pos);
void rt_spots_reset(marvin_retry_t *r, double pos);
unsigned rt_section_bad(const marvin_retry_t *r, int *first);
void rt_settle_check(marvin_retry_t *r, double now, int slow);
void rt_settle_begin(marvin_retry_t *r, int seam, double t);
int rt_stands_still(marvin_retry_t *r, double now, const marvin_retry_deck_t *d);
void rt_attempt_end(marvin_retry_t *r, double now, int at_end);
void rt_reread_covered(marvin_retry_t *r, double now);
void rt_judge_slot(marvin_retry_t *r, int i, double now);
void rt_holding_check(marvin_retry_t *r, double now, double nosig);
void rt_recording_end(marvin_retry_t *r);
void rt_break_watch(marvin_retry_t *r, const slot_t *s, const marvin_retry_unit_t *u);
void rt_signal_back(marvin_retry_t *r);

/* marvin_retry_merge.c */
void rt_keys_repair(marvin_retry_t *r);
void rt_extras_drop(marvin_retry_t *r);
unsigned rt_mark_gaps(marvin_retry_t *r, double from);
int rt_audio_bad(const slot_t *s, int group);
double rt_mute_from(const marvin_retry_t *r);
void rt_mute_feed(marvin_retry_t *r, slot_t *s, int j, double now);
int rt_video_bad(const slot_t *s);
int rt_mostly_bad(const slot_t *s);
slot_t *rt_make_slot(marvin_retry_t *r, const marvin_retry_unit_t *u, double now, int disk);
void rt_append_live(marvin_retry_t *r, const marvin_retry_unit_t *u, double now);
void rt_count_mended(marvin_retry_t *r, slot_t *s);
void rt_merge_into(marvin_retry_t *r, int i, slot_t *n);
void rt_hole_check(marvin_retry_t *r, int i);

/* marvin_retry_sound.c */
void rt_sound_forget(sound_t *q, int k);
void rt_sound_keep(marvin_retry_t *r, const marvin_retry_unit_t *u, double now);
int rt_sound_wants_more(const marvin_retry_t *r);
int rt_only_unmatched_sound(const marvin_retry_t *r);
void rt_sound_finish(marvin_retry_t *r);

/* marvin_retry_slow.c */
double rt_lead_len(const marvin_retry_t *r);
double rt_after_len(const marvin_retry_t *r);
int rt_next_mode(const marvin_retry_t *r, unsigned mask);
int rt_attempts_max(const marvin_retry_t *r);
void rt_mode_judge(marvin_retry_t *r);
void rt_modes_done(marvin_retry_t *r);
double rt_reread_speed(const marvin_retry_t *r);
void rt_slow_late(marvin_retry_t *r);
void rt_survey(marvin_retry_t *r);

/* marvin_retry_travel.c */
double rt_preroll_for(marvin_retry_t *r, int way);
void rt_wind_back(marvin_retry_t *r, double now, double at);
void rt_wind_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d);
void rt_seek_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d);
void rt_handed_out(marvin_retry_t *r, double now, marvin_retry_action_t a);
void rt_deck_says(marvin_retry_t *r, double now, const marvin_retry_deck_t *d);
void rt_wind_push(marvin_retry_t *r, const marvin_retry_unit_t *u, double now);
void rt_reread_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *d);
void rt_reread_push(marvin_retry_t *r, const marvin_retry_unit_t *u, double now);
void rt_plan_deck(const marvin_retry_t *r, marvin_plan_deck_t *d);
int rt_pass_on(marvin_retry_t *r, int to, double at);
int rt_replays(marvin_retry_t *r, const marvin_retry_unit_t *u, double now);
void rt_return_begin(marvin_retry_t *r, double now, double from);
void rt_return_log(marvin_retry_t *r, double now);
void rt_join_begin(marvin_retry_t *r, double now, int playing);
void rt_pend_flush(marvin_retry_t *r, double now);
void rt_join_tail(marvin_retry_t *r);
int rt_ahead(const marvin_retry_t *r, double *far);
void rt_give_up(marvin_retry_t *r, double now, const char *why);
void rt_count_given_up(marvin_retry_t *r);
void rt_surprise(marvin_retry_t *r, double now, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
;
void rt_aside_drop(marvin_retry_t *r);
void rt_nw_free(marvin_retry_t *r);
void rt_verified(marvin_retry_t *r, double now, double pos);
void rt_unverified(marvin_retry_t *r);
int rt_aside_commit(marvin_retry_t *r, double now);
void rt_map_add(marvin_retry_t *r, slot_t *s);
void rt_map_insert(marvin_retry_t *r, slot_t *s);
void rt_map_fix(marvin_retry_t *r, const slot_t *s);
void rt_record(marvin_retry_t *r, const marvin_retry_unit_t *u, double now, marvin_fr_fate_t fate);
const char *rt_way_name(int way, char *buf, size_t cap);
void rt_record_setup(marvin_retry_t *r, double now);
void rt_record_add(marvin_retry_t *r, marvin_fr_kind_t kind, int a, int b, double x);

/* marvin_retry_log.c */
/* A line for the debug log (marvin_retry_set_log()). */
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void rt_rlog(const marvin_retry_t *r, const char *fmt, ...);
void rt_try_begin(marvin_retry_t *r, double now, int way);
void rt_try_why(marvin_retry_t *r, const char *kind, const char *why);
void rt_try_end(marvin_retry_t *r, double now, const char *given_up);
void rt_surprise_note(marvin_retry_t *r, const char *fmt, const char *what);
void rt_lap(marvin_retry_t *r, double now);
damage_t rt_damage_now(const marvin_retry_t *r);
const char *rt_place_text(const marvin_retry_t *r, const slot_t *s, char *out, size_t cap);
const char *rt_where_text(const marvin_retry_t *r, char *out, size_t cap);
void rt_attempt_log(marvin_retry_t *r);
void rt_section_log(marvin_retry_t *r, const char *how);
void rt_landing_note(marvin_retry_t *r, double err, int late);
/* Where the last wind was seen, once. */
void rt_wind_log(marvin_retry_t *r);
/* A TIME CODE in frames, as hh:mm:ss:ff. */
const char *rt_tc_text(const marvin_retry_t *r, int64_t frames, char *out, size_t cap);
/* The track numbers: a new stretch of them began. */
void rt_tracks_log(marvin_retry_t *r);
void rt_count_failed(marvin_retry_t *r, const char *why);
void rt_sound_log(marvin_retry_t *r);

#endif
