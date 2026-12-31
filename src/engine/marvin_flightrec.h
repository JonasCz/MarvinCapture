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
 * The retry's flight recorder: the last 2 minutes of what was sent to the deck, what it answered, and every unit that came and
 * what was decided about it. In memory, a fixed size; written to the log when the deck does something unexpected or a section is given up. The text can be read
 * back (marvin_flightrec_parse()), so that a problem from the field becomes a unit test.
 */

#ifndef MARVIN_FLIGHTREC_H
#define MARVIN_FLIGHTREC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_FLIGHTREC_S 120.0
#define MARVIN_FLIGHTREC_MAX 16384  /* entries kept: 2 minutes of 60 units a second and all the polls */

typedef enum {
    MARVIN_FR_COMMAND = 'C', /* a: the action (marvin_retry_action_t), b: its operand */
    MARVIN_FR_ANSWER = 'A',  /* a: a marvin_retry_cmd_result_t: done, refused, not answered */
    MARVIN_FR_STATE = 'S',   /* a: TRANSPORT STATE answered (marvin_retry_deck_state_t) */
    MARVIN_FR_TC = 'T',      /* key: TIME CODE answered, frames */
    MARVIN_FR_ATN = 'N',     /* a: ABSOLUTE TRACK NUMBER answered, b: its blank flag, + 2: of a DV frame, about one a second (a playback leaves it out) */
    MARVIN_FR_UNIT = 'U',    /* a unit (below) */
    MARVIN_FR_PLACE = 'P',   /* x: where the deck model thinks the deck is, err: give or take, s of tape */
    MARVIN_FR_RESET = 'R',   /* the 1394 bus was reset */
    MARVIN_FR_FLAGS = 'F',   /* a: MARVIN_FR_F_* as they are from now on (written when they change) */
    MARVIN_FR_LOST = 'L',    /* a: so many units lost in transit (marvin_retry_lost()) */
    MARVIN_FR_SLOW = 'V',    /* what the session told about slow play: a: MARVIN_FR_V_*, b, x: the values */
    MARVIN_FR_SETUP = 'G',   /* a: MARVIN_FR_G_*, b: which way, x, err, key: the values (the settings, and what was known at a section's start) */
} marvin_fr_kind_t;

/* MARVIN_FR_FLAGS */
#define MARVIN_FR_F_BUSY 1      /* a command in flight (can_send 0) */
#define MARVIN_FR_F_AT_START 2
#define MARVIN_FR_F_SLOW_NOW 4
#define MARVIN_FR_F_SLOW 8
#define MARVIN_FR_F_NO_SIGNAL 16
#define MARVIN_FR_F_NO_TC 32    /* TIME CODE does not answer */

/* a of a unit */
#define MARVIN_FR_U_OTHER 1       /* its picture is not the one the tape has at its timecode (a search picture, another recording) */
#define MARVIN_FR_U_NO_DTS 2      /* HDV: no decode time stamp */
#define MARVIN_FR_U_NOT_PICTURE 4 /* HDV: not a picture */

/* MARVIN_FR_SLOW: a */
enum { MARVIN_FR_V_SET = 0, MARVIN_FR_V_FOUND, MARVIN_FR_V_REFUSED, MARVIN_FR_V_MODE /* + the mode */ };

/* MARVIN_FR_SETUP: a */
enum {
    MARVIN_FR_G_CAPTURE = 1,  /* the capture's first unit: the record begins here */
    MARVIN_FR_G_ATTEMPTS, MARVIN_FR_G_WINDOW, MARVIN_FR_G_JOIN_SET, MARVIN_FR_G_PREROLL, MARVIN_FR_G_IGNORE, MARVIN_FR_G_MODE, MARVIN_FR_G_WIND,
    MARVIN_FR_G_SLOW, MARVIN_FR_G_TRIGGER, MARVIN_FR_G_GENTLE, MARVIN_FR_G_FPS,
    MARVIN_FR_G_JOIN,       /* a section begins: the join gap in use (x), sections given up in a row (b), paused (key) */
    MARVIN_FR_G_OK,         /* of way b: x = does it work */
    MARVIN_FR_G_V, MARVIN_FR_G_START, MARVIN_FR_G_RUN_ON, MARVIN_FR_G_PLAY, MARVIN_FR_G_MISS,  /* of way b: x mean, err spread, key count */
    MARVIN_FR_G_TC_LAG, MARVIN_FR_G_SLOW_MOVE, MARVIN_FR_G_BACK_MOVE,
    MARVIN_FR_G_CUES,       /* x: what the deck says it can search to by itself (MARVIN_RETRY_CUE_*) */
    MARVIN_FR_G_CUE,        /* the command that follows goes to: b a MARVIN_RETRY_CUE_*, key its value, x that place (s of tape) */
    MARVIN_FR_G_LEAD,       /* x the lead-in, err what was too short, key how often it did */
    MARVIN_FR_G_RUN,        /* way b ran on: x from this speed, err so far */
    MARVIN_FR_G_PROFILE,    /* b: 32 for FF, + 16 for ahead[], + the step; x mean, err spread, key count */
    MARVIN_FR_G_END,        /* end b of the tape is at x */
    MARVIN_FR_G_TAPE,       /* x: marvin_dm_t.tape_x */
};

/* What was decided about a unit. */
typedef enum {
    MARVIN_FR_TAPE = 't',    /* the tape: held or written */
    MARVIN_FR_ASIDE = 'a',   /* kept aside, not known yet */
    MARVIN_FR_DROPPED = 'd', /* not the tape, or read before */
    MARVIN_FR_MERGED = 'm',  /* a re-read of a held one */
} marvin_fr_fate_t;

typedef struct {
    double t;               /* the engine's clock, s */
    marvin_fr_kind_t kind;
    int a, b;
    /* units */
    marvin_fr_fate_t fate;
    int hdv, opens_gop, damaged, lost_before;
    int key_valid, clock_valid;
    int64_t key, clock;
    uint32_t len;
    uint32_t print;         /* a hash of the fingerprint: equal for equal pictures */
    /* (of a unit, damaged: HDV 1; DV a bit for each DIF sequence with damaged blocks, 1 << 14 damaged sound) */
    /* places */
    double x, err;
} marvin_fr_t;

typedef struct marvin_flightrec marvin_flightrec_t;

marvin_flightrec_t *marvin_flightrec_new(void);
void marvin_flightrec_free(marvin_flightrec_t *f);
/* One more; the oldest go. NULL f: nothing. */
void marvin_flightrec_add(marvin_flightrec_t *f, const marvin_fr_t *e);
int marvin_flightrec_count(const marvin_flightrec_t *f);

typedef void (*marvin_flightrec_line_fn)(void *user, const char *line);
/* Writes what is kept of the last MARVIN_FLIGHTREC_S before now as lines of at most 200 characters, each ending in a newline and beginning
 * with "fr ". So that a minute of play takes few lines, entries are put together into runs of at most 10 s:
 * - units that follow each other plainly (key and time going on, same fate, no damage, each length within 40 % of the run's mean, so
 *   that search pictures still show), whatever commands, answers and polls came between them;
 * - TRANSPORT STATE answers that say the same, and TIME CODE answers.
 * Reading a run back gives every entry again, keys and clocks exact, but: times spread evenly from the first to the last (within 0.25 s:
 * units arrive in bursts), the length of units is the run's mean, their print 0. Entries on their own are exact. A run is written when
 * it ends, so the lines are only roughly in order. Each entry is written once: a second dump goes on after the first. Returns the lines
 * written. */
int marvin_flightrec_dump(marvin_flightrec_t *f, double now, marvin_flightrec_line_fn line, void *user);

/* Reads lines of a dump back (other lines, and text before "fr " in a line such as the log's prefix, are skipped).
 * Returns the entries, sorted by time (those of one time as in the text), at most max; -1: a line
 * that is damaged. */
int marvin_flightrec_parse(const char *text, marvin_fr_t *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_FLIGHTREC_H */
