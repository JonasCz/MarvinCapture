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
 * Retry of bad tape sections during a DV / HDV capture. Hardware-free: the session feeds it
 * the units that arrive (DV frames, HDV pictures) and the deck's state, and it hands back the
 * units to write (in order, possibly mended) and the deck commands to send.
 *
 * How it works
 *
 *   Every unit goes through a FIFO of "slots" before it reaches the file (in RAM, or in a
 *   temporary file next to the output: marvin_retry_cfg_t.storage): a DV frame is
 *   one slot, an HDV GOP (a picture with a sequence header up to the next one) is one slot.
 *   Normally a slot is let go about a second after it arrived (the anchor margin: the frames
 *   a re-read lines up on). When a slot is bad, the FIFO stops letting go: a "section" is
 *   open. When to go back is decided by cost (marvin_retryplan.h): from the distances between
 *   the bad places seen so far, how long to wait for the next one. It is also retried when
 *   the held tape reaches the hold window (cfg.window_s; automatic: 1200 s), when the drive of the temporary file
 *   is nearly full, or when the signal ends.
 *
 *   Retry: wind back, then PLAY a little before the section (the preroll: by default learned per
 *   way of winding, marvin_retry_cfg_t.preroll_s 0: 3 s (search) or 6 s (REW) at first, then
 *   1 s plus twice how far landings are off). Winding back is a reverse search (PLAY with a
 *   FAST REVERSE operand) when the deck has one: the tape stays threaded on the drum, and a DV
 *   deck keeps sending pictures with their timecode while it searches. The operands are tried
 *   fastest first (marvin_retry_search_op()); one that fails is not tried again in this capture;
 *   with none left (or marvin_retry_cfg_t.wind) it is REW. Between bad places far apart in one
 *   section, good tape is passed by forward search or FF where that is cheaper.
 *
 *   The deck (marvin_deckmodel.h): every command is a prediction, and what comes is compared with
 *   it. Nothing about a camera is built in. Units that come after a command to wind are kept
 *   aside until it is clear whether they are the tape. A place on the tape is taken from
 *   timecode, recording run and picture fingerprint (marvin_tapemap.h), never from a timecode
 *   alone. A deck that does something else is a surprise: the next fallback follows, and in the
 *   end the section is given up without loss (back to the end of what is held, then on; or
 *   waiting for tape that goes on). Frames that cannot be had are counted as missing.
 *   MARVIN_RETRY_PAUSE_AFTER sections given up in a row for what the deck did: no more retries in
 *   this capture.
 *
 *   The re-read is lined up with the held slots by key: the DV subcode timecode, the HDV
 *   video decode time (DTS) of the GOP's first picture (the Canon writes 00:00:00:00 in every
 *   GOP header, DTS is what the tape carries). A unit without a key takes the slot after the
 *   previous one. A key between two held slots fills a hole (frames lost in transit).
 *   DV is mended block by block (dv_error_block_map(): the better grade wins); an HDV GOP is
 *   replaced whole when the re-read one has fewer damaged pictures (or as many, more of them).
 *   Once the re-read runs past the section, it either winds back again (damage left and
 *   attempts left) or the section is let go and the capture simply goes on from there: what
 *   the deck plays now is the tape after the section.
 *
 *   The units of each read carry a read number: HDV continuity counters are re-phased where
 *   reads join (marvin_retry_cc_fix_t), so a raw .m2t and the MOV / MKV repair see one stream.
 *
 * Every section gets all its attempts while damage is left: an attempt that mended nothing does
 * not end it (a head clog can take several passes to clear). With marvin_retry_cfg_t.while_better (the GUIs' "Auto") it does.
 *
 * Modes (marvin_retry_cfg_t.mode): SECTIONS as above; AUTO (the default) does the same; WHOLE holds
 * everything from the first damage to the end of the recording (the signal stays away) in the
 * temporary file, then winds back once and re-reads it, pass after pass, each from the first
 * frame still bad: fewer rewinds, less deck and tape wear, the file is written at the end.
 *
 * Slow re-reads (marvin_retry_cfg_t.slow, DV): the tape plays at normal speed, a re-read in slow motion
 * (docs/slow-play.md). Two things follow from that:
 *   While the session still looks for the deck's best slow mode (marvin_retry_set_slow() trying), a
 *   re-read that reaches the section's end plays on, and the section grows by that tape, until the
 *   mode is found. Damage left then gets one more attempt than set, in the mode found.
 *   Known the mode, a re-read plays at normal speed up to MARVIN_RETRY_SLOW_LEAD_S before the section
 *   (marvin_retry_lead_in()): the way there would take most of the time otherwise.
 *   A section that mode does not mend is read at the deck's other speeds too, one wind each, until it is mended or
 *   all were tried (marvin_retry_set_slow_modes()), and then once more in the best one, however few attempts are set. Many
 *   decks have fewer speeds than modes: a mode not known yet is measured on the way to the section, and one as fast as
 *   another the section was read in makes room for the next at once, in the same wind. A
 *   mode that mends at least half of what was left, and has no more damage in what it read than the one found, is
 *   the one to begin with from then on (marvin_retry_slow_best()). The same goes for re-reads of a tape that plays slowly
 *   as a whole; they end in the mode the tape plays in.
 *   A deck that slows the sound down sends it late (marvin_retry_unit_t.sound). Such a re-read mends the picture at
 *   once; its sound is kept until the re-read is over (30 s at most at a time) and then mended with the delay
 *   taken out, measured per channel on frames whose sound is good in the first read (marvin_sndalign.h). Late sound
 *   never goes into the file as it is: where no delay can be measured the sound stays as first read, and in frames only
 *   the slow read has, it carries the error code until the join pass below reads it at normal speed.
 *   The deck goes back to normal speed (MARVIN_RETRY_ACT_PLAY_ON) once the damage is passed, and the few frames after it
 *   that late sound is measured on. Damage the deck itself made as it left PLAY for the wind (frames it conceals, at the
 *   held tape's end) is read on that way, at normal speed. For that at least 2.5 s of good tape after the damage are held before the
 *   first wind: the deck changes its speed over tape that was read already, so what it skips or sends with
 *   late sound there costs nothing. With damage left it winds back from there at once.
 *   Only if it is not back by the end of the held tape (the damage was at its end, a deck that takes long, after the
 *   search for the mode) can frames be missing or bad after it: then the deck winds back once more and reads
 *   that stretch over the seam (the "join" pass; one only, whatever it brings). What is still bad after it is
 *   damage like any other.
 */

#ifndef MARVIN_RETRY_H
#define MARVIN_RETRY_H

#include "marvin_deckmodel.h"
#include "marvin_mute.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MARVIN_RETRY_TRIGGER_ANY = 0,      /* any damage, concealed included (the default) */
    MARVIN_RETRY_TRIGGER_UNCORRECTED = 1, /* only what nobody concealed: DV STA 7/15, missing
                                          blocks, audio error code, lost frames; HDV damage */
} marvin_retry_trigger_t;

typedef enum {
    MARVIN_RETRY_MODE_AUTO = 0,     /* as SECTIONS */
    MARVIN_RETRY_MODE_SECTIONS = 1, /* each bad section at once */
    MARVIN_RETRY_MODE_WHOLE = 2,    /* everything from the first damage, re-read at the end */
} marvin_retry_mode_t;

typedef enum {
    MARVIN_RETRY_WIND_AUTO = 0,     /* reverse search when the deck has one, REW for a long way */
    MARVIN_RETRY_WIND_REW = 1,      /* always REW (WIND rewind) */
    MARVIN_RETRY_WIND_SEARCH = 2,   /* reverse search whenever the deck has one, however far */
} marvin_retry_wind_t;

typedef enum {
    MARVIN_RETRY_STORE_RAM = 0,
    MARVIN_RETRY_STORE_FILE = 1,    /* a temporary file in spool_dir (WHOLE always uses one) */
    MARVIN_RETRY_STORE_AUTO = 2,    /* RAM for the first MARVIN_RETRY_RAM_HOLD_S of held tape, the
                                       temporary file beyond (the default) */
} marvin_retry_store_t;

typedef struct {
    int attempts;       /* re-reads of one section, 1..10 */
    int while_better;   /* another one only as long as the last one mended something; else all of them while damage is left */
    double window_s;    /* longest section held, seconds of tape (RAM: at most 600); 0 = automatic:
                           1200 (MARVIN_RETRY_WINDOW_MAX_RAM without a temporary file). Not for WHOLE. */
    int trigger;        /* marvin_retry_trigger_t */
    double preroll_s;   /* PLAY starts this long before the section; 0 = learned (see above) */
    double join_s;      /* clean run that closes a section; <= 0: by cost (see above) */
    int mode;           /* marvin_retry_mode_t */
    int storage;        /* marvin_retry_store_t */
    int wind;           /* marvin_retry_wind_t */
    double ignore_s;    /* damage this close (s of tape) to an edge of a recording asks for no
                           re-read and counts as clean: the capture's start, where the signal
                           ends or comes back, and a scene change (a confirmed jump of the
                           timecode / HDV DTS or the DV recording date and time); 0 = off */
    int audio_whole;    /* DV: the audio of two reads of a frame differs even where both are good (slowed
                           sound, dv_slow.h): mend a frame's audio all or not at all */
    int slow;           /* DV: re-reads play in slow motion (see above) */
    int at_tape_start;  /* the tape was rewound before this capture */
    int gentle;         /* wear of deck and tape counts three times as much when plans are compared (marvin_retryplan.h) */
    char spool_dir[1024]; /* folder of the temporary file ("" = the current one) */
    int spool_waits;    /* tests: units go when they are due, waiting for the drive if need be (a simulated tape runs a
                           thousand times faster than a real one, the drive does not) */
} marvin_retry_cfg_t;

/* Limits and defaults (also what the GUIs offer). */
#define MARVIN_RETRY_ATTEMPTS_DEFAULT 2 /* of the engine alone; captures: MARVIN_RETRY_ATTEMPTS_AUTO_DEFAULT (marvin_api.h) */
#define MARVIN_RETRY_ATTEMPTS_MAX 10
#define MARVIN_RETRY_WINDOW_DEFAULT 0  /* automatic */
#define MARVIN_RETRY_WINDOW_MIN 10
#define MARVIN_RETRY_WINDOW_MAX 3600  /* with a temporary file, when set */
#define MARVIN_RETRY_WINDOW_MAX_RAM 600
#define MARVIN_RETRY_WINDOW_AUTO 14400 /* automatic, with a temporary file (a section still ends at 1200 s) */
#define MARVIN_RETRY_RAM_HOLD_S 60     /* STORE_AUTO: held tape beyond this goes to the file */
#define MARVIN_RETRY_PREROLL_DEFAULT 0 /* learned */
#define MARVIN_RETRY_PREROLL_MAX 30
#define MARVIN_RETRY_IGNORE_MAX 600
#define MARVIN_RETRY_IGNORE_DEFAULT 5  /* a deck locks on after PLAY; partial frames where a
                                       recording starts or ends are normal */

void marvin_retry_cfg_defaults(marvin_retry_cfg_t *c);
/* Clamps every field into its range (0 or out-of-range values get the default). */
void marvin_retry_cfg_clamp(marvin_retry_cfg_t *c);

typedef enum {
    MARVIN_RETRY_IDLE = 0,   /* passing through (anchor margin only) */
    MARVIN_RETRY_HOLDING,    /* a section is open: damage seen, waiting for it to end */
    MARVIN_RETRY_REWINDING,  /* winding back to the section */
    MARVIN_RETRY_FORWARDING, /* (marvin_retry_stats_t only) winding forward: to the next bad place, or the end of what is held */
    MARVIN_RETRY_SEEKING,    /* playing toward the section, nothing lined up yet */
    MARVIN_RETRY_REREADING,  /* reading the section again, mending it */
} marvin_retry_phase_t;

typedef enum {
    MARVIN_RETRY_ACT_NONE = 0,
    MARVIN_RETRY_ACT_REW,
    MARVIN_RETRY_ACT_PLAY,
    MARVIN_RETRY_ACT_STOP,
    MARVIN_RETRY_ACT_SEARCH,  /* PLAY with the reverse search operand marvin_retry_search_operand() */
    MARVIN_RETRY_ACT_PLAY_ON, /* the damage is read: on at the speed the tape plays at (normal, or the slow mode found) */
    MARVIN_RETRY_ACT_SEARCH_FWD,  /* PLAY with the forward search operand marvin_retry_search_operand(): over good tape */
    MARVIN_RETRY_ACT_FF,
    MARVIN_RETRY_ACT_PAUSE,  /* a wind that PLAY and STOP do not end */
    MARVIN_RETRY_ACT_CUE,    /* the deck's own search to a place, marvin_retry_cue(): it winds there by itself, either way, and pauses */
} marvin_retry_action_t;

/* The reverse search operands tried (AV/C tape PLAY, opcode C3): fastest first. */
#define MARVIN_RETRY_SEARCH_OPS 7
/* The i-th of them (0..MARVIN_RETRY_SEARCH_OPS-1): 4F FASTEST REVERSE (mandatory in AV/C Tape
 * Recorder/Player 2.4, 4.15), 4E..49 FAST REVERSE 6..1 (optional, slower with each). */
unsigned marvin_retry_search_op(int i);
/* The same forward: 3F FASTEST FORWARD, 3E..39 FAST FORWARD 6..1. */
unsigned marvin_retry_search_fwd_op(int i);

/* What was learned about the deck, kept across captures: `deck` is what the engine goes by, the rest tells of it what the log and the
 * tests look at (0: not measured). */
typedef struct {
    marvin_dm_learned_t deck;
    int unproven;           /* it is from a file: MARVIN_DM_UNPROVEN, less the landings that agreed (marvin_dm_t.unproven) */
    double rew_rate, rew_spread_s, rew_coast_s;         /* REW: speed, how far landings are off, how far it runs on after PLAY (s of tape) */
    signed char search_ok[MARVIN_RETRY_SEARCH_OPS];     /* reverse search: 0 not tried, 1 works, -1 does not */
    double search_rate[MARVIN_RETRY_SEARCH_OPS], search_spread_s[MARVIN_RETRY_SEARCH_OPS], search_coast_s[MARVIN_RETRY_SEARCH_OPS];
    double slow_move_s, back_move_s;                    /* s of tape until slow play begins, until normal speed is back */
} marvin_retry_learned_t;

/* The sound of a DV frame (dv_slow_sound_t). Looked at with cfg.slow only. */
typedef enum {
    MARVIN_RETRY_SOUND_TAPE = 0, /* the frame's */
    MARVIN_RETRY_SOUND_LATE,     /* slowed by the deck: the tape's samples, but of a moment before */
    MARVIN_RETRY_SOUND_UNSURE,   /* not known which */
} marvin_retry_sound_t;

/* One unit as it arrived. */
typedef struct {
    int hdv;                /* 0 DV frame, 1 HDV unit */
    const uint8_t *data;
    size_t len;
    const void *meta;       /* the caller's descriptor of the unit, copied (meta_len bytes) */
    size_t meta_len;
    /* HDV only: */
    int picture;            /* a picture (0: PAT/PMT and other non-picture units) */
    int opens_gop;          /* carries a sequence header: starts a slot */
    int damaged;            /* hdv_unit_errors_t.frame_error */
    int dts_valid;          /* the picture's decode time stamp: which pictures follow each other */
    int64_t dts;
    /* DV and HDV: the key a re-read is lined up by. DV: the subcode timecode as
     * marvin_retry_tc_frames(); HDV: the DTS of the GOP's first picture (on the unit with opens_gop). */
    int key_valid;
    int64_t key;
    int lost_before;        /* data was lost in transit just before this unit */
    /* DV: the recording date and time (marvin_retry_clock_s()): a jump of it is a scene change even
     * where the timecode runs on */
    int clock_valid;
    int64_t clock;
    /* HDV: the tape's timecode in the stream (GOP header) as marvin_retry_tc_frames(), where it has one: what the deck's TIME CODE says there */
    int tc_valid;
    int64_t tc;
    int sound;              /* DV: a marvin_retry_sound_t */
    marvin_mute_unit_t mu;  /* its sound: a mute (marvin_mute.h) asks for a re-read */
    double fps;             /* frames per second of the stream (DV 25 / 29.97, HDV its rate) */
} marvin_retry_unit_t;

/* A unit the session writes now, in order. read = which read it came from (0, 1, ...; HDV
 * continuity counters are re-phased where it changes). mended: 1 = a DV frame whose blocks came
 * partly from a re-read, or an HDV GOP replaced by one (its error statistics must be taken
 * anew); 2 = a frame / GOP the first read lost in transit, found by a re-read (marvin_retry_lost()).
 * The data is the engine's: valid during the call, the callee may modify it. */
typedef void (*marvin_retry_release_fn)(void *user, uint8_t *data, size_t len, const void *meta,
                                        unsigned read, int mended);

/* What TRANSPORT STATE says. It tells that a command was taken, not that the tape moves. */
typedef enum {
    MARVIN_RETRY_DECK_UNKNOWN = 0,  /* not asked, no answer, or a mode not listed here */
    MARVIN_RETRY_DECK_STOPPED,
    MARVIN_RETRY_DECK_PLAYING,      /* slow play too */
    MARVIN_RETRY_DECK_BACK,         /* REW or a reverse search */
    MARVIN_RETRY_DECK_FORWARD,      /* FF or a forward search */
    MARVIN_RETRY_DECK_PAUSED,
} marvin_retry_deck_state_t;

/* marvin_retry_deck_t.cmd_failed */
typedef enum {
    MARVIN_RETRY_CMD_OK = 0,
    MARVIN_RETRY_CMD_REFUSED,       /* NOT IMPLEMENTED, REJECTED */
    MARVIN_RETRY_CMD_NO_ANSWER,
} marvin_retry_cmd_result_t;

/* What the deck says, for marvin_retry_tick(). */
typedef struct {
    int signal;             /* data arrived in the last second */
    int tc_valid;           /* the deck's TIME CODE poll answered recently (tc_frames) */
    int64_t tc_frames;      /* that answer as frames (marvin_retry_tc_frames()) */
    int at_start;           /* stopped at the tape start (BOT) after a REW */
    int winding;            /* since the last wind command the deck's TRANSPORT STATE says that it rewinds or searches back */
    int cmd_failed;         /* a marvin_retry_cmd_result_t: the last command was refused or not answered (told once) */
    int state;              /* a marvin_retry_deck_state_t: the last TRANSPORT STATE answer ... */
    double state_t;         /* ... and when it came (0: none yet) */
    int bus_reset;          /* the 1394 bus was reset since the last tick: a command may be lost */
    int can_send;           /* nothing in flight: a command can go out */
    int slow_now;           /* the pictures say that it plays slowly, since the last command for it */
    int slow;               /* the tape plays slowly, or it is not known yet that it does not any more (a tape that
                               plays slowly as a whole: the mode was changed just now) */
    /* its ABSOLUTE TRACK NUMBER poll, in turn with TIME CODE while it winds; HDV: also now and then while the tape plays (a DV frame carries its own,
     * dv_subcode_track()) */
    int atn_valid;          /* it answered recently */
    int64_t atn;            /* the number, 23 bits: counts up along the tape, as recorded: it can jump, start again or be a guess */
    int atn_bf;             /* the answer's blank flag: 1 = it says that the numbers are continuous from the tape's start */
    int cues;               /* it says that it can search to (a TIME CODE: MARVIN_RETRY_CUE_TC, a track number: MARVIN_RETRY_CUE_TRACK) by itself */
} marvin_retry_deck_t;
#define MARVIN_RETRY_CUE_TC 1
#define MARVIN_RETRY_CUE_TRACK 2

typedef struct {
    marvin_retry_phase_t phase;
    int attempt;            /* the running attempt of the current section, 1-based; 0 = none */
    int attempts;           /* configured maximum */
    double held_s;          /* tape held in RAM (seconds) */
    double section_s;       /* length of the open / retried section */
    unsigned bad_slots;     /* bad slots in it */
    uint64_t sections;      /* sections retried so far (this capture) */
    uint64_t sections_fixed;    /* ... all damage mended */
    uint64_t sections_partly;   /* ... some mended, some left */
    uint64_t sections_failed;   /* ... nothing mended */
    uint64_t frames_mended; /* DV frames / HDV GOPs made better by a re-read */
    uint64_t lost_mended;   /* HDV: units with lost_before set whose GOP a re-read replaced by a whole one */
    uint64_t rewinds;       /* REW commands sent */
    double rew_rate;        /* learned REW speed (x real time), 0 = not known yet */
    double cycle_s;         /* learned cost of one retry cycle (seconds), 0 = not known */
    double join_s;          /* join gap in use */
    int whole;              /* holding the whole tape (mode WHOLE) */
    int spooling;           /* units go to the temporary file */
    uint64_t spool_bytes;   /* its size now */
    int spool_failed;       /* it could not be written, or not fast enough for now: RAM, sections only */
    uint64_t searches;      /* winds back by reverse search (counted in rewinds too) */
    unsigned search_op;     /* the search operand in use (works or being tried), 0 = REW only */
    double search_rate;     /* its learned speed, 0 = not known */
    double preroll_s;       /* the preroll of the last wind (learned or set) */
    uint64_t forwards;      /* good tape passed by forward search or FF, to the next bad place or the end of what is held */
    uint64_t surprises;     /* the deck did something else than expected */
    uint64_t missing;       /* frames of the tape known to be missing from the output: the deck could not be brought back to them */
    uint64_t unread;        /* HDV: others missing from the output: a dropout that no read got over. The deck was there */
    int waiting;            /* the deck could not be brought back: nothing goes to the file until tape comes that was not read yet */
    int paused;             /* MARVIN_RETRY_PAUSE_AFTER sections in a row given up for what the deck did: no more retries in this capture */
} marvin_retry_stats_t;

#define MARVIN_RETRY_PAUSE_AFTER 3

typedef struct marvin_retry marvin_retry_t;

marvin_retry_t *marvin_retry_new(const marvin_retry_cfg_t *cfg, marvin_retry_release_fn release, void *user);
void marvin_retry_free(marvin_retry_t *r);
/* marvin_retry_cfg_t.audio_whole, once it is known. */
void marvin_retry_set_audio_whole(marvin_retry_t *r, int on);

/* Slow re-reads (marvin_retry_cfg_t.slow), before each marvin_retry_tick(): on 0: the deck turned out to have no
 * slow motion; trying: the deck's best slow mode is being looked for right now; speed: the slow
 * speed (0.33 ...), 0 not known. */
void marvin_retry_set_slow(marvin_retry_t *r, int on, int trying, double speed);
/* The deck's slow modes, before each marvin_retry_tick(): found, the one it does best (-1: not known yet, or the user chose
 * one: the others are not tried); speed, of each: 0 not known, < 0 not usable. */
#define MARVIN_RETRY_SLOW_MODES 7
void marvin_retry_set_slow_modes(marvin_retry_t *r, int found, const double speed[MARVIN_RETRY_SLOW_MODES]);
/* The mode of the MARVIN_RETRY_ACT_PLAY that marvin_retry_tick() just returned; -1: the one found. */
int marvin_retry_slow_mode(const marvin_retry_t *r);
/* The deck does not play in that mode: the one to send instead, -1 the one found. */
int marvin_retry_slow_refused(marvin_retry_t *r);
/* After marvin_retry_tick(), before its action is carried out: a mode that did better than the one found, to be that from
 * now on; else -1. Told once. */
int marvin_retry_slow_best(marvin_retry_t *r);
/* The deck was told another slow speed: its sound has another delay from here on, and none to rely on for
 * a moment. */
void marvin_retry_sound_break(marvin_retry_t *r, double now);
/* The slow PLAY is not to begin yet: PLAY at normal speed until this is 0. (Not for a deck whose slow mode is still to
 * be found: that takes the way to the section.) */
#define MARVIN_RETRY_SLOW_LEAD_S 2.0  /* until it is known how far the tape moves meanwhile (slow_move_s) */
int marvin_retry_lead_in(const marvin_retry_t *r);
/* Whether the source re-encodes all it sends (dv_error_block_map()), found out once per capture while the tape plays: -1 not
 * known yet (then taken for one that does). */
int marvin_retry_reencodes(const marvin_retry_t *r);
/* Whether the MARVIN_RETRY_ACT_PLAY that marvin_retry_tick() just returned is to be in slow motion. */
int marvin_retry_plays_slow(const marvin_retry_t *r);

void marvin_retry_get_learned(const marvin_retry_t *r, marvin_retry_learned_t *out);
void marvin_retry_put_learned(marvin_retry_t *r, const marvin_retry_learned_t *in);

/* Where the engine's debug lines go (sections, winds, landings, what it learned): one line each,
 * ending in a newline. NULL: nowhere (the default). */
typedef void (*marvin_retry_log_fn)(void *user, const char *line);
void marvin_retry_set_log(marvin_retry_t *r, marvin_retry_log_fn fn, void *user);
/* The capture's retries in all, there too (nothing without any): what was mended by which attempt, where the time
 * went, how winds landed, how well each speed read. After marvin_retry_flush() / marvin_retry_flush_some(). */
void marvin_retry_log_totals(const marvin_retry_t *r);
/* What is known of the deck now, there too. when: "known before", "learned". */
void marvin_retry_log_deck(const marvin_retry_t *r, const char *when);

/* The PLAY operand of the MARVIN_RETRY_ACT_SEARCH that marvin_retry_tick() just returned. */
unsigned marvin_retry_search_operand(const marvin_retry_t *r);
/* Where the MARVIN_RETRY_ACT_CUE that marvin_retry_tick() just returned is to go: MARVIN_RETRY_CUE_TC (*to as marvin_retry_tc_frames() counts) or
 * MARVIN_RETRY_CUE_TRACK. */
int marvin_retry_cue(const marvin_retry_t *r, int64_t *to);

/* A unit arrived (now = seconds, any monotonic clock). Units that are part of the tape go into
 * the FIFO; units read while the deck is finding its place are dropped. May release units. */
void marvin_retry_push(marvin_retry_t *r, double now, const marvin_retry_unit_t *u);

/* Room left on the drive of the temporary file, before each marvin_retry_tick(); UINT64_MAX: not known (the default). What is held
 * is re-read before it runs out. */
void marvin_retry_set_disk_free(marvin_retry_t *r, uint64_t bytes);

/* Units lost in transit that never arrived (dv_output_t.on_loss frames): a hole after the
 * newest slot that a re-read can fill. */
void marvin_retry_lost(marvin_retry_t *r, unsigned long frames);

/* Called often (dv_tick, ~10+ Hz): the timers, and the deck command to send now, if any. */
marvin_retry_action_t marvin_retry_tick(marvin_retry_t *r, double now, const marvin_retry_deck_t *deck);

/* Lets every held unit go (the capture ends): best-so-far, in order. */
void marvin_retry_flush(marvin_retry_t *r);

/* The same within the release budget (marvin_retry_set_release_budget()): ends any section, lets go
 * as many of the oldest units as the budget takes. Returns how many slots are still held; call it
 * again (with a new budget) until 0. */
int marvin_retry_flush_some(marvin_retry_t *r);

/* Whether the units now arriving are read while the deck winds back or seeks (not part of the
 * output yet): the session does not count them, and the no-signal timer stands still. */
int marvin_retry_busy(const marvin_retry_t *r);

/* The session may let go of at most this much more now (writer queue room); the engine keeps
 * the rest and tries again on the next push / tick. SIZE_MAX = no limit (the default). */
void marvin_retry_set_release_budget(marvin_retry_t *r, size_t bytes);

/* The size of what goes next (a DV frame, an HDV GOP), 0 for nothing held: a smaller budget lets nothing go. */
size_t marvin_retry_front_bytes(const marvin_retry_t *r);

void marvin_retry_get_stats(const marvin_retry_t *r, marvin_retry_stats_t *out);

/* Timecode as a frame count at the nominal rate (non-drop arithmetic: an ordering key). */
int64_t marvin_retry_tc_frames(int hour, int minute, int second, int frame, double fps);

/* A recording date and time as seconds (proleptic Gregorian, an ordering key). */
int64_t marvin_retry_clock_s(int year, int month, int day, int hour, int minute, int second);

/* HDV continuity counter re-phasing where reads join. */
typedef struct {
    int8_t last[8192];      /* last CC written per PID, -1 none */
    int8_t off[8192];       /* added to this read's CCs */
    uint32_t gen[8192];     /* the read the offset was taken for */
    uint32_t cur;           /* current read + 1 */
} marvin_retry_cc_fix_t;

void marvin_retry_cc_fix_init(marvin_retry_cc_fix_t *f);
/* Rewrites the CCs of n 188-byte packets in place; read = the unit's read number. */
void marvin_retry_cc_fix_apply(marvin_retry_cc_fix_t *f, uint8_t *ts, size_t n, unsigned read);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_RETRY_H */
