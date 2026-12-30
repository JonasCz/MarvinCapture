/* Pinnacle Studio 500-USB open driver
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

/* Fits the audio of an analog capture to its frames (marvin_anacap): every output frame is one nominal
 * frame period long (the file is constant 25 / 29.97 fps), whatever time its source frame took, so
 * the audio is read a little faster or slower until it starts with its frame again.
 *
 * Two parts, neither knows about video data:
 *
 *   the controller (marvin_afit_*): from the sample position where each frame starts it says how many
 *   source samples the next output frame takes. As long as frames start where they should it says
 *   exactly the output count: the samples are copied bit for bit.
 *     - filter: the offset (frame start - audio position) is the median of the last 5 frames, and
 *       nothing happens below MARVIN_AFIT_DEADBAND (1 ms): single outliers, the +-1 sample of the
 *       positions and a decoder that moves its frame start by a few lines change nothing;
 *     - an offset (a phase jump: an edit, a player restart) is worked off at MARVIN_AFIT_MAX_RATE (1 %)
 *       at most, eased in and out, down to 0; then it copies again;
 *     - a source whose frames are steadily longer or shorter than nominal (524 or 624 lines, trick
 *       play) is followed at its own rate, so no offset builds up;
 *     - more than MARVIN_AFIT_CUT of a frame (jumps faster than they can be worked off): a cut with a
 *       crossfade.
 *   Offsets of frames whose position is not to be trusted (unlocked decoder) are not used.
 *
 *   the resampler (marvin_afit_resample): c source samples to exactly n output samples, windowed sinc,
 *   16-bit stereo. No state: a block starts exactly on a source sample, the samples around the block
 *   are read from the buffer, so blocks join without a step and an unchanged block is the source. */

#ifndef MARVIN_AFIT_H
#define MARVIN_AFIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_AFIT_DEADBAND 48.0  /* samples (1 ms = 15 lines) */
#define MARVIN_AFIT_MAX_RATE 0.01  /* working off an offset */
#define MARVIN_AFIT_MAX_DRIFT 0.05 /* following the source's own frame length */
#define MARVIN_AFIT_CUT 0.75       /* frames */
#define MARVIN_AFIT_TAPS 16        /* samples the resampler reads before and after a position */
#define MARVIN_AFIT_XFADE 240      /* the crossfade of a cut (5 ms) */
#define MARVIN_AFIT_HIST 5
#define MARVIN_AFIT_WIN 50         /* frames the source's frame length is measured over */

typedef struct {
    double spf;                    /* nominal samples per frame */
    double e[MARVIN_AFIT_HIST];    /* offsets of the last trusted frames, as of the next frame */
    unsigned ne;
    int active;
    double corr, acc;              /* the correction per frame now; the part of a sample left over */
    double drift;                  /* the source's frame length - spf, 0 = nominal */
    int64_t win_pos[MARVIN_AFIT_WIN + 1]; /* frame starts since the last jump */
    uint64_t win_k[MARVIN_AFIT_WIN + 1];
    unsigned nwin;
    /* counters */
    double off, off_max;           /* the offset now (filtered) / the largest, samples */
    uint64_t fitted;               /* frames whose audio was resampled */
    uint64_t cuts;
} marvin_afit_t;

void marvin_afit_init(marvin_afit_t *f, double spf);

/* Output frame k (counted from 0) starts at source position frame_pos (trusted 0: a stand-in, or a
 * position not to be used), the audio stands at audio_pos; the frame gets n output samples. Returns the
 * source samples to take for it; *cut: samples to skip first (negative: go back), usually 0. */
int marvin_afit_next(marvin_afit_t *f, uint64_t k, int64_t frame_pos, int64_t audio_pos, unsigned n, int trusted,
                     int64_t *cut);

/* The filter table, shared (made on the first call; call once before threads use it). */
void marvin_afit_table(void);

/* c source frames from buf[at] on to n output frames. buf holds `len` stereo frames; positions outside
 * it read as its first / last frame. */
void marvin_afit_resample(const int16_t *buf, size_t len, size_t at, unsigned c, int16_t *out, unsigned n);

/* A cut: the first MARVIN_AFIT_XFADE frames of out (n frames) fade over from the source at old_at. */
void marvin_afit_crossfade(const int16_t *buf, size_t len, size_t old_at, int16_t *out, unsigned n);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_AFIT_H */
