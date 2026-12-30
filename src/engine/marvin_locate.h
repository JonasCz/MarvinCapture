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

/* Winding the tape to a timecode (the script's --seek): FF / REW close to it, then PLAY up to it
 * and PAUSE there. Hardware-free: the caller (marvin_script_run.c) feeds it what the deck says and
 * sends the commands it asks for.
 *
 * The ideas are the retry engine's (marvin_retry.c, docs/retry.md "Wind back"), without its held
 * tape:
 *   - While the deck winds, its TIME CODE answers (the session asks every 0.2 s during a seek,
 *     one answer about every 0.4 s) say where the tape is and how fast it winds; STOP goes out
 *     early by a stop lead, the time the deck winds on after it was told to stop, learned from
 *     each landing.
 *   - Winding lands only roughly (tens of seconds of tape at 20x and more), so it aims
 *     MARVIN_LOCATE_PREROLL_S before the timecode and the last stretch is played: during PLAY every
 *     frame carries its timecode, and PAUSE goes out a moment (the pause lead, learned) before
 *     the frame wanted. It ends paused within a few frames of it.
 *   - A landing after the timecode, or too far before it, winds again (MARVIN_LOCATE_MAX_WINDS).
 *   - A deck that answers no TIME CODE while stopped is played for a moment to read the timecode
 *     from the pictures.
 *   - A PAUSE further than MARVIN_LOCATE_LAND_MAX_S from the timecode, by the pictures, is a failure.
 * Positions are ticks (marvin_locate_ticks(), 150 a second), not frame counts: whether the tape is
 * 25 or 30 frames per second is only known once its pictures arrive, and a seek usually starts
 * on a stopped deck. In frame counts a position taken before that and one taken after it are not
 * in the same unit (a Canon ZR85, NTSC: 00:03:56:00 counted at 25 is 5900, and the seek paused at
 * frame 5901 of the 30 fps pictures, 00:03:16;21). In ticks only the frames' part of a timecode
 * depends on the rate, a fraction of a second, and it is right as soon as pictures arrive.
 *
 * Test: tests/engine/test_marvin_locate.c (a simulated deck). */
#ifndef MARVIN_LOCATE_H
#define MARVIN_LOCATE_H

#include "../api/marvin_api.h"
#include <stddef.h>
#include <stdint.h>

#define MARVIN_LOCATE_PREROLL_S 6.0   /* winding aims this far before the timecode */
#define MARVIN_LOCATE_APPROACH_S 75.0 /* closer than this (before it): play there instead of winding */
#define MARVIN_LOCATE_MAX_WINDS 6
#define MARVIN_LOCATE_LAND_MAX_S 2.0  /* paused further off than this: not reached */
#define MARVIN_LOCATE_TICKS 150       /* a second; 6 a frame at 25, 5 at 30 */
#define MARVIN_LOCATE_WIND_GUESS 20.0 /* x real time, until measured */

typedef enum {
    MARVIN_LOCATE_ACT_NONE = 0,
    MARVIN_LOCATE_ACT_REW,
    MARVIN_LOCATE_ACT_FF,
    MARVIN_LOCATE_ACT_STOP,
    MARVIN_LOCATE_ACT_PLAY,
    MARVIN_LOCATE_ACT_PAUSE,
} marvin_locate_action_t;

typedef enum {
    MARVIN_LOCATE_RUNNING = 0,
    MARVIN_LOCATE_DONE,
    MARVIN_LOCATE_FAILED,
} marvin_locate_status_t;

/* What the caller sees, every tick (10-20 times a second). */
typedef struct {
    double now;
    double fps;                 /* the tape's rate as far as known now; may change when pictures arrive */
    marvin_deck_state_t deck;   /* the deck's transport state as last reported */
    int tc_valid;               /* the latest timecode known: */
    int64_t tc;                 /*   ticks (marvin_locate_ticks()) */
    double tc_t;                /*   when it was got (the answer, or the frame's arrival) */
    int tc_stream;              /*   it came with a picture (playing), not a TIME CODE answer */
    int cmd_busy;               /* the last command asked for has not been answered yet */
    int cmd_failed;             /* ... and was refused or not answered (cleared by the caller
                                   with the next command) */
    const char *cmd_fail;       /* ... how, marvin_deck_fail_text(); NULL: "refused" */
} marvin_locate_obs_t;

typedef struct {
    /* what to reach */
    int hour, minute, second, frame;
    int64_t target;             /* ticks, at the rate known now */
    double fps;
    /* learned, per direction (0 REW, 1 FF): speed (x real time, 0 = not measured), stop lead (s);
     * and the pause lead (s). A caller may keep them across seeks. */
    double rate[2], lead_s[2], pause_lead_s;

    marvin_locate_status_t status;
    char why[160];              /* FAILED: why; DONE: "" */
    int64_t landed;             /* DONE: where the deck paused, ticks */
    int winds;

    /* internal */
    int phase;
    double t0, phase_t, cmd_t;
    int dir;                    /* the wind's direction: 0 REW, 1 FF */
    int64_t aim, wind_from;
    int moving, hit_end, learn_ok;
    int64_t prev_tc;
    double prev_tc_t;
    int prev_valid;
    double stop_v;              /* the speed the STOP was timed with */
    int playing;                /* the deck plays (since our PLAY, pictures arriving) */
    int64_t last_stream_tc;
    double last_stream_t;
} marvin_locate_t;

/* A timecode as ticks; fps matters for the frames only. */
int64_t marvin_locate_ticks(int hour, int minute, int second, int frame, double fps);
/* Ticks as "HH:MM:SS:FF". */
void marvin_locate_text(int64_t ticks, double fps, char *out, size_t cap);
void marvin_locate_init(marvin_locate_t *l, int hour, int minute, int second, int frame);
/* One tick: the command to send now (NONE most of the time). l->status says when it is over. */
marvin_locate_action_t marvin_locate_tick(marvin_locate_t *l, const marvin_locate_obs_t *o);

#endif
