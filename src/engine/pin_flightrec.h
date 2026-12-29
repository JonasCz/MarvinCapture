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
 * what was decided about it. In memory, a fixed size; written to the log when the deck does something unexpected. The text can be read
 * back (pin_flightrec_parse()), so that a problem from the field becomes a unit test.
 */

#ifndef PIN_FLIGHTREC_H
#define PIN_FLIGHTREC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_FLIGHTREC_S 120.0
#define PIN_FLIGHTREC_MAX 16384     /* entries kept: 2 minutes of 60 units a second and all the polls */

typedef enum {
    PIN_FR_COMMAND = 'C',   /* a: the action (pin_retry_action_t), b: its operand */
    PIN_FR_ANSWER = 'A',    /* a: a pin_retry_cmd_result_t: done, refused, not answered */
    PIN_FR_STATE = 'S',     /* a: TRANSPORT STATE answered (pin_retry_deck_state_t) */
    PIN_FR_TC = 'T',        /* key: TIME CODE answered, frames */
    PIN_FR_UNIT = 'U',      /* a unit (below) */
    PIN_FR_PLACE = 'P',     /* x: where the deck model thinks the deck is, err: give or take, s of tape */
    PIN_FR_RESET = 'R',     /* the 1394 bus was reset */
    PIN_FR_FLAGS = 'F',     /* a: PIN_FR_F_* as they are from now on (written when they change) */
    PIN_FR_LOST = 'L',      /* a: so many units lost in transit (pin_retry_lost()) */
    PIN_FR_SLOW = 'V',      /* what the session told about slow play: a: PIN_FR_V_*, b, x: the values */
    PIN_FR_SETUP = 'G',     /* a: PIN_FR_G_*, b: which way, x, err, key: the values (the settings, and what was known at a section's start) */
} pin_fr_kind_t;

/* PIN_FR_FLAGS */
#define PIN_FR_F_BUSY 1         /* a command in flight (can_send 0) */
#define PIN_FR_F_AT_START 2
#define PIN_FR_F_SLOW_NOW 4
#define PIN_FR_F_SLOW 8
#define PIN_FR_F_NO_SIGNAL 16
#define PIN_FR_F_NO_TC 32       /* TIME CODE does not answer */

/* a of a unit */
#define PIN_FR_U_OTHER 1        /* its picture is not the one the tape has at its timecode (a search picture, another recording) */
#define PIN_FR_U_NO_DTS 2       /* HDV: no decode time stamp */
#define PIN_FR_U_NOT_PICTURE 4  /* HDV: not a picture */

/* PIN_FR_SLOW: a */
enum { PIN_FR_V_SET = 0, PIN_FR_V_FOUND, PIN_FR_V_REFUSED, PIN_FR_V_MODE /* + the mode */ };

/* PIN_FR_SETUP: a */
enum {
    PIN_FR_G_CAPTURE = 1,   /* the capture's first unit: the record begins here */
    PIN_FR_G_ATTEMPTS, PIN_FR_G_WINDOW, PIN_FR_G_JOIN_SET, PIN_FR_G_PREROLL, PIN_FR_G_IGNORE, PIN_FR_G_MODE, PIN_FR_G_WIND,
    PIN_FR_G_SLOW, PIN_FR_G_TRIGGER, PIN_FR_G_GENTLE, PIN_FR_G_FPS,
    PIN_FR_G_JOIN,          /* a section begins: the join gap in use (x), sections given up in a row (b), paused (key) */
    PIN_FR_G_OK,            /* of way b: x = does it work */
    PIN_FR_G_V, PIN_FR_G_START, PIN_FR_G_RUN_ON, PIN_FR_G_PLAY, PIN_FR_G_MISS,     /* of way b: x mean, err spread, key count */
    PIN_FR_G_TC_LAG, PIN_FR_G_SLOW_MOVE, PIN_FR_G_BACK_MOVE,
};

/* What was decided about a unit. */
typedef enum {
    PIN_FR_TAPE = 't',      /* the tape: held or written */
    PIN_FR_ASIDE = 'a',     /* kept aside, not known yet */
    PIN_FR_DROPPED = 'd',   /* not the tape, or read before */
    PIN_FR_MERGED = 'm',    /* a re-read of a held one */
} pin_fr_fate_t;

typedef struct {
    double t;               /* the engine's clock, s */
    pin_fr_kind_t kind;
    int a, b;
    /* units */
    pin_fr_fate_t fate;
    int hdv, opens_gop, damaged, lost_before;
    int key_valid, clock_valid;
    int64_t key, clock;
    uint32_t len;
    uint32_t print;         /* a hash of the fingerprint: equal for equal pictures */
    /* (of a unit, damaged: HDV 1; DV a bit for each DIF sequence with damaged blocks, 1 << 14 damaged sound) */
    /* places */
    double x, err;
} pin_fr_t;

typedef struct pin_flightrec pin_flightrec_t;

pin_flightrec_t *pin_flightrec_new(void);
void pin_flightrec_free(pin_flightrec_t *f);
/* One more; the oldest go. NULL f: nothing. */
void pin_flightrec_add(pin_flightrec_t *f, const pin_fr_t *e);
int pin_flightrec_count(const pin_flightrec_t *f);

typedef void (*pin_flightrec_line_fn)(void *user, const char *line);
/* Writes what is kept of the last PIN_FLIGHTREC_S before now as lines of at most 200 characters, each ending in a newline and beginning
 * with "fr ". So that a minute of play takes few lines, entries are put together into runs of at most 10 s:
 * - units that follow each other plainly (key and time going on, same fate, no damage, each length within 40 % of the run's mean, so
 *   that search pictures still show), whatever commands, answers and polls came between them;
 * - TRANSPORT STATE answers that say the same, and TIME CODE answers.
 * Reading a run back gives every entry again, keys and clocks exact, but: times spread evenly from the first to the last (within 0.25 s:
 * units arrive in bursts), the length of units is the run's mean, their print 0. Entries on their own are exact. A run is written when
 * it ends, so the lines are only roughly in order. Each entry is written once: a second dump goes on after the first. Returns the lines
 * written. */
int pin_flightrec_dump(pin_flightrec_t *f, double now, pin_flightrec_line_fn line, void *user);

/* Reads lines of a dump back (other lines, and text before "fr " in a line such as the log's prefix, are skipped).
 * Returns the entries, sorted by time (those of one time as in the text), at most max; -1: a line
 * that is damaged. */
int pin_flightrec_parse(const char *text, pin_fr_t *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* PIN_FLIGHTREC_H */
