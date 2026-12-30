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

#include "marvin_av_level.h"

void marvin_av_level(uint64_t frames, uint64_t samples, int is_60hz, uint64_t *pad_frames,
                     uint64_t *pad_samples)
{
    *pad_frames = *pad_samples = 0;
    if (!frames)
        return;
    /* samples per frame as num / den: 1920 (PAL), 48000 * 1001 / 30000 = 1601.6 (60 Hz) */
    uint64_t num = is_60hz ? (uint64_t)MARVIN_AV_LEVEL_RATE * 1001 : MARVIN_AV_LEVEL_RATE;
    uint64_t den = is_60hz ? 30000 : 25;
    uint64_t video = (frames * num + den / 2) / den;   /* the video's length in samples */
    if (samples > video) {
        uint64_t n = ((samples - video) * den + num / 2) / num;
        *pad_frames = n > MARVIN_AV_LEVEL_MAX_FRAMES ? MARVIN_AV_LEVEL_MAX_FRAMES : n;
    } else {
        *pad_samples = video - samples;
    }
}
