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
 * What was read of the tape so far: for every DV frame / HDV picture its place (tape seconds since the capture's
 * start), its timecode and a fingerprint of its picture. Hardware-free. marvin_retry uses it to tell where the deck is.
 *
 *   Runs. A timecode is no place by itself: on home tapes it starts at 00:00:00:00 again whenever the camera was off. The
 *   tape is a list of runs, stretches where the key (and the TIME CODE) goes on as the tape does. A key gives one candidate
 *   for every run that has it; which one is meant is decided by where the deck is expected, then by the fingerprint.
 *
 *   Fingerprints. DV: a 32-bit hash of the picture data of 64 of the frame's video blocks, without the ID bytes (decks change
 *   them between reads) and the STA nibble. The same frame read twice has all of them equal in the median, two different frames none
 *   (Canon MV890, 2026-12-28). HDV: one 64-bit hash of a picture's transport packets without their headers (the continuity
 *   counters may differ); 675 of 675 pictures read twice were equal (Sony HDR-HC1E). Black, blue or still pictures are alike:
 *   a fingerprint found at more than one place does not count.
 *
 *   Track numbers. ABSOLUTE TRACK NUMBER counts the tracks from the tape's start on, over all recordings, so it can tell of tape that was never
 *   read, before the capture's start and after its end. But it can begin anew after blank tape, be guessed there, stand still or be junk. So it is
 *   kept as stretches where it goes on at the rate of one of the tape's speeds; what does not is worth nothing.
 *
 *   Size: about 310 bytes a DV frame (256 of them the fingerprint), about 50 an HDV picture. The arrays grow by doubling: an
 *   hour of PAL DV takes up to 39 MB, of HDV 7 MB. All of it stays in memory.
 */

#ifndef MARVIN_TAPEMAP_H
#define MARVIN_TAPEMAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_PRINT_HASHES 64

/* n: how many hashes there are: MARVIN_PRINT_HASHES (DV), 2 (HDV: the halves of one hash, equal only together), 0 none. A hash of
 * 0 is a block that says nothing (it carried an error): it matches nothing and is not counted. */
typedef struct {
    int n;
    uint32_t h[MARVIN_PRINT_HASHES];
} marvin_print_t;

/* Of a DV frame (120000 / 144000 bytes; else n = 0). reencoded: the source sends every block as STA 14 (a camera that
 * re-encodes), which then is no reason for a hash of 0. */
void marvin_print_dv(const uint8_t *frame, size_t len, int reencoded, marvin_print_t *out);
/* Of an HDV picture: len bytes of 188-byte packets. Only its video counts: a deck sends that as it is on the tape, but puts the
 * clock (PCR), the sound and the tables between it in another order on every read (Sony HDR-HC1E). n = 0 without the start of a picture. */
void marvin_print_hdv(const uint8_t *ts, size_t len, marvin_print_t *out);
/* The share (0..1) of a's and b's hashes that are equal, of those both have; 0 when they share fewer than 8 (DV). */
double marvin_print_match(const marvin_print_t *a, const marvin_print_t *b);

typedef struct {
    double pos, dur;        /* tape seconds */
    int key_valid;          /* DV: the timecode (marvin_retry_tc_frames()), HDV: the DTS */
    int64_t key;
    int tc_valid;           /* the deck's TIME CODE for this place (DV: the same as the key) */
    int64_t tc;
    int clock_valid;        /* DV: the recording date and time, s */
    int64_t clock;
    int atn_valid;          /* DV: the frame's track number (dv_subcode_track()) */
    int32_t atn;
    int atn_bf;
    marvin_print_t print;
} marvin_tapemap_unit_t;

typedef struct marvin_tapemap marvin_tapemap_t;

/* key_rate: key units per second (DV 25 or 30, HDV 90000); key_wrap: the key counts modulo this (HDV 2^33), 0 not; tc_rate:
 * TIME CODE frames per second. */
marvin_tapemap_t *marvin_tapemap_new(double key_rate, int64_t key_wrap, double tc_rate);
void marvin_tapemap_free(marvin_tapemap_t *m);
void marvin_tapemap_clear(marvin_tapemap_t *m);
size_t marvin_tapemap_bytes(const marvin_tapemap_t *m);
int marvin_tapemap_count(const marvin_tapemap_t *m);
int marvin_tapemap_runs(const marvin_tapemap_t *m);
double marvin_tapemap_end(const marvin_tapemap_t *m);  /* the end of the newest unit, 0 when empty */

/* The next unit of the tape. The units are kept sorted by pos: one with a pos behind the end is put in its place, as by
 * marvin_tapemap_insert(). 0, or -1 without memory. */
int marvin_tapemap_add(marvin_tapemap_t *m, const marvin_tapemap_unit_t *u);
/* A unit the first read missed, put in after those with the same or a smaller pos. */
int marvin_tapemap_insert(marvin_tapemap_t *m, const marvin_tapemap_unit_t *u);
/* The unit at pos (the nearest, within half a unit) has this key / shows this picture (NULL, 0: leave it): a re-read told better.
 * Where the TIME CODE is the key (DV), a unit whose TIME CODE was its key or missing gets the new one too. Returns 1 when a
 * unit was there, else 0. */
int marvin_tapemap_fix(marvin_tapemap_t *m, double pos, int key_valid, int64_t key, const marvin_print_t *print);
/* Takes out the units with from <= pos < to (frames a deck made up in a dropout). The positions of the others stay. */
void marvin_tapemap_remove(marvin_tapemap_t *m, double from, double to);

/* The run of the unit at pos (as in marvin_tapemap_fix(); in a hole inside a run, that run), -1 none. */
int marvin_tapemap_run_at(const marvin_tapemap_t *m, double pos);
/* The reliable key / TIME CODE of the unit at pos, or the one its neighbours imply (interpolated between two of the same
 * run). Returns 1, or 0 when there is none. */
int marvin_tapemap_key_at(const marvin_tapemap_t *m, double pos, int64_t *key);
/* The fingerprint kept for the unit at pos; 0 none. */
int marvin_tapemap_print_at(const marvin_tapemap_t *m, double pos, marvin_print_t *out);
/* Whether what is at pos can have been recorded at clock: 1 yes, 0 no (more than tol s off), -1 not known. A unit without a clock (damage) lies between
 * the nearest ones of its run that have one. */
int marvin_tapemap_clock_fits(const marvin_tapemap_t *m, double pos, int64_t clock, double tol);
int marvin_tapemap_tc_at(const marvin_tapemap_t *m, double pos, int64_t *tc);

/* A place the tape map gives. */
typedef struct {
    double pos;             /* the start of the unit there */
    int run;
    int places;             /* so many separate places fit (in lo..hi): 1 is unmistakable */
    double match;           /* marvin_tapemap_by_print(): the share of equal hashes, the mean over the n units */
} marvin_tapemap_place_t;

/* Where key (or TIME CODE tc) is, between tape positions lo and hi: the candidate nearest to `near_pos`. A key no unit has, but which
 * lies inside a run (a unit was lost there) or up to `beyond` seconds before its start or after its end, gives the place it would have. Returns 1
 * when there is one, else 0. */
int marvin_tapemap_by_key(const marvin_tapemap_t *m, int64_t key, double lo, double hi, double near_pos, double beyond,
                          marvin_tapemap_place_t *out);
int marvin_tapemap_by_tc(const marvin_tapemap_t *m, int64_t tc, double lo, double hi, double near_pos, double beyond,
                         marvin_tapemap_place_t *out);
/* The track number of the tape at pos was told by the deck (HDV, whose stream has none; tol: how well pos and number belong together, s). The units
 * bring their own. */
void marvin_tapemap_track(marvin_tapemap_t *m, double pos, int32_t atn, int bf, double tol);
typedef enum {
    MARVIN_TRACK_NONE = 0,  /* it tells nothing: no numbers were read, or it is on the tape twice */
    MARVIN_TRACK_AT,        /* a place on tape read */
    MARVIN_TRACK_BEFORE,    /* before the first unit: *pos < 0, worked out */
    MARVIN_TRACK_AFTER,     /* after the last one: worked out too */
    MARVIN_TRACK_AWAY,      /* before the first unit, *pos < 0 is a guess: no break came before it (bf 1), and one before what was read */
    MARVIN_TRACK_PAST,      /* after the last unit, *pos is a guess: a break came before it (bf 0), and none up to the end of what was read. (In a
                             * frame. What a deck says on blank tape has bf 0 too, and means nothing.) */
} marvin_track_t;
marvin_track_t marvin_tapemap_by_track(const marvin_tapemap_t *m, int32_t atn, int bf, double *pos);
/* The track number of the tape at pos, inside a stretch where it goes on, and only if no other place read has it: 1, else 0. */
int marvin_tapemap_track_at(const marvin_tapemap_t *m, double pos, int32_t *atn, int *bf);
/* Tracks per second of tape there (300 SP, 200 LP, 450 DVCAM); 0: no numbers were read. */
double marvin_tapemap_track_rate(const marvin_tapemap_t *m);
/* For the log: how many stretches there are, and where stretch i begins (NULLs: not asked). */
int marvin_tapemap_tracks(const marvin_tapemap_t *m, int i, double *pos, int32_t *atn, int *bf, double *rate);

/* Where n units that came one after the other are: in step at one place, each with at least a quarter of its hashes equal (HDV: all).
 * out->pos is the place of the last of them. out->places counts the other places that fit too, also one unit further on (a still picture):
 * more than one is no answer to rely on. Returns 1 when any fits. Fast enough for 25 calls a second over a whole tape. */
int marvin_tapemap_by_print(const marvin_tapemap_t *m, const marvin_print_t *p, int n, double lo, double hi, double near_pos,
                            marvin_tapemap_place_t *out);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_TAPEMAP_H */
