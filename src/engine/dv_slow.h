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
 * DV played in slow motion (AV/C PLAY SLOW FORWARD n), made into the DV of a play at normal speed.
 *
 * What a deck sends then (measured 2026-12-23, docs/slow-play.md): every tape frame several times in a
 * row, the compressed video bit for bit the same and with the same timecode: 2 times (Sony), 3 (Canon ZR85), 4 to 6
 * (Panasonic NV-GS17; 13 to 16 at its slowest). The sound is one of two:
 *   repeated  each copy has the frame's own audio blocks, unchanged (Canon, Panasonic)
 *   slowed    the sound is stretched over the copies by linear interpolation, so with 2 copies every
 *             other sample is one of the tape, bit for bit, and the ones between are means (Sony)
 * and the packs say so: the AAUX speed is lower or "unknown", the VAUX FF flag off.
 *
 * What comes out: each tape frame once, its video untouched (a block damaged in one copy is taken
 * from another); repeated sound as it is, of slowed sound the tape's samples, packed into the frame's
 * audio blocks again; the packs as in a normal play. So a raw .dv file is right too.
 *
 * Copies are told by timecode and video, not by counting, so the speed may vary and lost frames do
 * no harm; the speed is measured from them. Frames that come once (normal speed, a search) pass unchanged.
 * A frame with slowed sound of which copies were lost keeps its video; its audio is marked as error
 * (dv_error.h), so it counts and a retry re-reads it. Slowed sound may be late against the picture
 * (the Sony: 60 and 40 ms left / right); that is left as the deck sends it.
 */

#ifndef DV_SLOW_H
#define DV_SLOW_H

#include "dv_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DV_SLOW_COPIES 16   /* copies whose slowed sound is kept */
#define DV_SLOW_RUNS 32     /* tape frames the speed is measured over */
#define DV_SLOW_STILL 60    /* a picture that comes this often in a row is a deck standing still: from
                               there each copy is passed on, the session must see it (pin_playdir.h) */

typedef enum { DV_SLOW_AUDIO_UNKNOWN = 0, DV_SLOW_AUDIO_REPEATED, DV_SLOW_AUDIO_SLOWED } dv_slow_audio_t;

/* The sound of a frame that goes out: the tape's for this picture; the tape's own samples, but late against it
 * (slowed sound, docs/slow-play.md); or it could not be told which. */
typedef enum { DV_SLOW_SOUND_TAPE = 0, DV_SLOW_SOUND_LATE, DV_SLOW_SOUND_UNSURE } dv_slow_sound_t;

typedef struct {
    /* the tape frame that is arriving: its copies so far */
    uint8_t *best;          /* the best of every block */
    uint8_t *prev;          /* the copy that came last */
    uint8_t *map;           /* best's grades (dv_error_block_map()) */
    int16_t (*pcm)[4];      /* the copies' samples in a row (DV_SLOW_COPIES copies at most) */
    int pcm_n, pcm_copies, pcm_len[DV_SLOW_COPIES];
    size_t len;             /* 0: none */
    int tc, copies, speed;
    int same_sound, other_sound;    /* copies with the sound of the one before, with another one */
    uint8_t aerr[12][9];    /* audio blocks damaged in a copy */
    int done;               /* it went out already: more copies are no news */
    /* the stream */
    dv_slow_audio_t audio;
    int runs[DV_SLOW_RUNS], nruns;  /* copies per tape frame, a ring */
    int parity;             /* which of two samples is the tape's */
    int fifo_n;             /* samples not in a frame yet */
    int16_t fifo[DV_AUDIO_MAX_PAIR_SAMPLES * 2][4];
    dv_slow_sound_t sound;  /* of the frame that goes out */
    uint64_t out, copies_in, passed, incomplete;
} dv_slow_t;

typedef void (*dv_slow_out_fn)(void *user, const uint8_t *frame, size_t len);

/* A zeroed dv_slow_t is ready to use. Reset: another stream begins (the counters too). */
void dv_slow_reset(dv_slow_t *h);
void dv_slow_free(dv_slow_t *h);

/* A frame as it arrived; out gets the finished ones (valid during the call), one frame later. */
void dv_slow_push(dv_slow_t *h, const uint8_t *frame, size_t len, dv_slow_out_fn out, void *user);

/* What came so far goes out: whole tape frames are missing next (at_end 0) or the stream ends (1). */
void dv_slow_flush(dv_slow_t *h, int at_end, dv_slow_out_fn out, void *user);

/* The speed the deck plays at, from the copies per frame: 0.5, 0.33, 0.2, 1.0 ...; 0 not known yet.
 * dv_slow_restart_speed(): the deck was told another speed, measure anew. */
double dv_slow_speed(const dv_slow_t *h);
/* The same over the last DV_SLOW_STEADY tape frames only, without the first ones after a change of speed; 0 until then. */
#define DV_SLOW_STEADY 6
double dv_slow_speed_steady(const dv_slow_t *h);
void dv_slow_restart_speed(dv_slow_t *h);
/* 1 while frames come more than once. */
int dv_slow_now(const dv_slow_t *h);

/* Whether two frames as they arrived are copies of one tape frame. */
int dv_slow_same_frame(const uint8_t *a, const uint8_t *b, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* DV_SLOW_H */
