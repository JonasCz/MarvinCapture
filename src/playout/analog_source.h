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
 * MarvinPlayoutAnalog's input: a file or stdin read with FFmpeg's demuxers, uncompressed video
 * converted to woven YUYV and PCM to 16-bit stereo, one frame and its audio per item, read ahead
 * on a thread of its own into a ring.
 */

#ifndef ANALOG_SOURCE_H
#define ANALOG_SOURCE_H

#include "pinnacle_render.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct analog_source analog_source_t;

typedef struct {
    unsigned width, height;
    int field_order;        /* -1 unknown, 0 progressive, 1 top first, 2 bottom first */
    int fps_num, fps_den;   /* the stream's frame rate, 0/0 if unknown */
    const char *pix_fmt;
    int has_audio;
    unsigned audio_rate;
    int audio_channels;
    const char *audio_fmt;
    double duration_s;      /* 0 if unknown */
    const char *container;
} analog_source_info_t;

/* path "-" = stdin. Fails (NULL, err) on anything that is not uncompressed video of a size the
 * device takes, or audio it cannot play. */
analog_source_t *analog_source_open(const char *path, analog_source_info_t *info, char *err,
                                    size_t err_cap);

/* Starts the reader thread for rc (its frame size, standard, rate). ring: frames read ahead at
 * most. loop: start over at the end (files only). */
int analog_source_start(analog_source_t *s, const pinnacle_render_config_t *rc, unsigned ring,
                        int loop, char *err, size_t err_cap);

/* Blocks until n frames are read ahead, the input ended, or *stop. */
void analog_source_wait(analog_source_t *s, unsigned n, volatile int *stop);

/* Non-blocking: 1 = the next frame (valid until the next call), 0 = none ready yet, -1 = the
 * end (or a read error: analog_source_error()). */
int analog_source_next(analog_source_t *s, const uint8_t **yuyv, const uint8_t **pcm,
                       unsigned *samples);

/* Frames read ahead now; frames delivered so far. */
unsigned analog_source_queued(analog_source_t *s);
unsigned long analog_source_delivered(analog_source_t *s);
const char *analog_source_error(analog_source_t *s);   /* NULL if none */

void analog_source_close(analog_source_t *s);

/* Pure conversions, for the tests. */
int analog_convert_video(int av_pix_fmt, const uint8_t *src, size_t src_len, unsigned w, unsigned h,
                         int interlaced, uint8_t *yuyv);
size_t analog_convert_audio(int av_codec_id, int channels, const uint8_t *src, size_t len,
                            int16_t *stereo, size_t max_frames);

#ifdef __cplusplus
}
#endif

#endif /* ANALOG_SOURCE_H */
