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
 * Muted sound: digital silence (every sample of every channel 0) of 20 ms to 5 s with sound on both sides. Cameras and
 * decks write that where they cannot read the sound; the stream itself is intact, so dv_error.c / hdv_error.c see nothing
 * (docs/reference/hdv.md "Muted sound"). Not a mute:
 *  - silence where a recording starts: cameras mute the first moment of each (Sony DV: 0.68 s). The recording clock
 *    jumps there, or HDV's AUX-V marks the start;
 *  - silence with no sound before it (a file, a tape without sound) or longer than 5 s.
 * Whether it is one is known only once the sound is back, MARVIN_MUTE_SETTLE_MS later: the units are named then.
 *
 * Hardware-free. Each unit (DV frame, HDV picture) says for every millisecond of its sound whether it is silent.
 */

#ifndef MARVIN_MUTE_H
#define MARVIN_MUTE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_MUTE_MIN_MS 19       /* 20 ms, of which the ends can lie within a millisecond */
#define MARVIN_MUTE_MAX_MS 5000
#define MARVIN_MUTE_SETTLE_MS 200   /* a recording's start this close to the silence explains it */
#define MARVIN_MUTE_UNIT_MS 128     /* the most sound of one unit */
#define MARVIN_MUTE_UNITS 512       /* units looked back on: more than 5.2 s of 60 a second */

/* The sound of one unit. */
typedef struct {
    uint64_t zero[2];       /* bit k: millisecond k is digital silence */
    int n;                  /* milliseconds; 0: no sound in it, or not known */
    int clock_valid;        /* the recording date and time, s (marvin_retry_clock_s()) */
    int64_t clock;
    int rec_start;          /* the stream says that a recording starts here */
} marvin_mute_unit_t;

/* How many of its milliseconds are silent. */
int marvin_mute_silent_ms(const marvin_mute_unit_t *u);

/* Fills zero[] and n from a DV frame (samples with the error code count as silent). */
void marvin_mute_dv(marvin_mute_unit_t *u, const uint8_t *frame, size_t len);

/* One MPEG-1 Layer II frame: 1 it decodes to silence (every scale factor in it is too small for a 16-bit sample), 0 it does
 * not, -1 it is no such frame. Nothing is decoded. */
int marvin_mute_mp2_silent(const uint8_t *frame, size_t len);

/* Reads the MP2 frames of a transport stream's audio PID. Zeroed = empty. */
typedef struct {
    uint8_t buf[4096];
    size_t len;
    int on;                 /* buf starts at a frame */
    int cc;                 /* the last continuity counter + 1, 0 none */
} marvin_mute_hdv_t;
/* Fills zero[] and n with the MP2 frames that end in these packets. */
void marvin_mute_hdv(marvin_mute_hdv_t *h, marvin_mute_unit_t *u, const uint8_t *ts_packets, size_t n_packets, int audio_pid);

typedef struct {
    int64_t pos;            /* ms fed */
    int64_t units;          /* units fed: the number of the next one */
    int silent;
    int64_t start;          /* the silence began */
    int64_t back_at;        /* ... and the sound came back here, */
    int back_n;             /* for so long by now */
    int64_t heard;          /* ms of sound since the start or the last long silence */
    struct { int64_t a, b; } run[16];   /* over, not decided yet */
    int runs;
    int cut_valid;
    int64_t cut;            /* the last recording started here */
    int clock_valid, cand_valid;
    int64_t clock, clock_pos, cand, cand_pos;
    struct { int64_t pos; int n; } u[MARVIN_MUTE_UNITS];
} marvin_mute_t;

/* What comes next does not go on from what came before. The numbering goes on. */
void marvin_mute_reset(marvin_mute_t *m);
/* The next unit; its number is m->units before the call. Then marvin_mute_next() until it returns 0. */
void marvin_mute_feed(marvin_mute_t *m, const marvin_mute_unit_t *u);

typedef struct {
    int64_t first, last;    /* the units in it, by number */
    int ms;
} marvin_mute_run_t;
int marvin_mute_next(marvin_mute_t *m, marvin_mute_run_t *out);

/* The first unit of a silence that may still turn out to be a mute, -1 none. */
int64_t marvin_mute_undecided(const marvin_mute_t *m);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_MUTE_H */
