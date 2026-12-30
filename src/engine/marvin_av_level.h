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
 * Levelling an analog file's two streams at its end. Hardware-free.
 *
 * The sinks count frames and samples, not time, and a file closes whenever the capture ends:
 * a stop while the decoder sends nothing (black frames follow the audio a little behind it,
 * marvin_hw_analog.c keep_video_up()), or a packet of either stream still on its way, leaves
 * one stream a few frames longer. The shorter one is padded up to the other: video with
 * repeats of its last frame, audio with silence.
 */

#ifndef MARVIN_AV_LEVEL_H
#define MARVIN_AV_LEVEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_AV_LEVEL_RATE 48000u       /* the analog audio's sample rate */
#define MARVIN_AV_LEVEL_MAX_FRAMES 30000u /* at most this much video is added (20 min PAL) */

/* What a file of frames video frames (25 fps, or 30000/1001 when is_60hz) and samples audio
 * samples needs to end level: *pad_frames repeats of the last frame (audio longer by half a
 * frame or more; the remainder under half a frame stays), or *pad_samples samples of silence
 * (video longer). At most one of them is non-zero; no frame at all: nothing to level. */
void marvin_av_level(uint64_t frames, uint64_t samples, int is_60hz, uint64_t *pad_frames,
                     uint64_t *pad_samples);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_AV_LEVEL_H */
