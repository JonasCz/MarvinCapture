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
 * DV played at half speed (AV/C PLAY SLOW FORWARD 1), made into the DV of a play at normal speed.
 *
 * What a deck sends then (measured on a Sony, PAL LP, 2026-12-23): every tape frame twice, the
 * compressed video bit for bit the same (not encoded again) and with the same timecode; the audio
 * slowed down 2:1 by interpolation (an octave lower, other samples in each of the two); the AAUX
 * SOURCE CONTROL pack's speed at half (0x10, normal 0x20); in the first of the two the VAUX SOURCE
 * CONTROL pack's FF flag 0 ("show one field twice"), though both fields are there.
 *
 * What comes out: each tape frame once, its video untouched (a block damaged in one of the two is
 * taken from the other); the audio of both, low-pass filtered and every second sample kept, packed into the
 * frame's audio blocks again; speed and FF flag as at normal speed. So a raw .dv file is right too.
 *
 * Twins are found by their timecode (without one by the video, and if that differs too, as they
 * come), not by counting, so a lost frame does not shift the pairs. Frames that come once (the deck
 * plays at normal speed after all, or searches) pass unchanged. A tape frame of which one twin was
 * lost keeps its video; its audio is marked as error (dv_error.h), so it counts and a retry re-reads it.
 */

#ifndef DV_HALF_H
#define DV_HALF_H

#include "dv_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The AV/C PLAY operand: SLOW FORWARD 1. */
#define DV_HALF_PLAY_OPERAND 0x37

#define DV_HALF_TAPS 95     /* the half-band low-pass filter */

typedef struct {
    uint8_t *held;          /* the frame that waits for its twin */
    uint8_t *out;           /* the frame being made */
    size_t held_cap, out_cap, held_len;
    int have;
    int held_speed;         /* its speed class */
    int held_tc;            /* its timecode as a number, -1 none */
    int last_pair_tc;       /* the timecode of the pair made last if nothing came since, else -1 */
    int copies;             /* more copies of it that came (a deck slower than half speed) */
    int since_pair;         /* frames since the last pair (whether the deck plays at half speed) */
    uint64_t pairs, singles, passed, extra;
    /* the audio: filter history and samples not yet in a frame, pair 1 and 2 interleaved */
    float taps[DV_HALF_TAPS];
    int layout;             /* sample rate and channels the history belongs to, 0 none */
    int odd;                /* the next input sample is one to leave out */
    int hist_n;
    int16_t hist[DV_HALF_TAPS][4];
    int fifo_n;
    int16_t fifo[DV_AUDIO_MAX_PAIR_SAMPLES * 2][4];
} dv_half_t;

typedef void (*dv_half_out_fn)(void *user, const uint8_t *frame, size_t len);

/* A zeroed dv_half_t is ready to use. Reset: another stream begins (the counters too). */
void dv_half_reset(dv_half_t *h);
void dv_half_free(dv_half_t *h);

/* A frame as it arrived; out gets 0, 1 or 2 frames (valid during the call). */
void dv_half_push(dv_half_t *h, const uint8_t *frame, size_t len, dv_half_out_fn out, void *user);

/* What is held has no twin to come: the stream has a hole here (at_end 0) or ends (1). */
void dv_half_flush(dv_half_t *h, int at_end, dv_half_out_fn out, void *user);

/* 1 while the deck plays at half speed (twins keep coming). */
int dv_half_slow(const dv_half_t *h);

#ifdef __cplusplus
}
#endif

#endif /* DV_HALF_H */
