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
 * Preview decode: turns whatever is arriving (analog YUYV frames, DV
 * frames, HDV pictures) into planar YUV in a short queue a render thread
 * can lock/unlock without ever blocking the capture path; each frame carries
 * the time to show it at (a jitter buffer, see marvin_pace.h). Runs on its own
 * low-priority thread; drops a frame rather than fall behind. After
 * pictures were lost (dropped, or pushed while disabled) HDV starts again
 * at the next GOP; the last frame stays up until then.
 *
 *   - Analog: YUYV 4:2:2 -> planar Y/Cb/Cr, a straight byte shuffle, no
 *     decode needed.
 *   - DV: libavcodec's dvvideo decoder, one whole reassembled frame in, one
 *     AVFrame out (yuv420p for PAL, yuv411p for NTSC -- dvvideo's own
 *     output format per docs/reference/analog.md and FFmpeg's dv.c).
 *   - HDV: libavcodec's mpeg2video decoder, fed the video PID's elementary
 *     stream bytes extracted from each picture's TS packets. A GOP-aligned
 *     decode (first request after start/seek needs an I-frame) -- until
 *     one arrives, marvin_previewer_wait() simply times out and the caller sees
 *     no frame, exactly like "no signal".
 *
 * marvin_preview_t is owned by marvin_session_t (one per session); the functions
 * here are what src/api/marvin_api.c's marvin_preview_* wrappers call straight
 * through to, plus marvin_preview_push_* used internally by marvin_session.c's
 * capture/streaming paths to hand it new raw data.
 */

#ifndef MARVIN_PREVIEW_H
#define MARVIN_PREVIEW_H

#include "../api/marvin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct marvin_preview marvin_preview_t;

marvin_preview_t *marvin_previewer_create(void);
void marvin_previewer_destroy(marvin_preview_t *p);

/* Called from the capture/streaming path with new raw data. Never blocks.
 * Analog and DV queue at most one pending unit (drop-if-busy -- a unit arriving while
 * the decode thread is still busy on the previous one replaces it, so the
 * preview is always decoding the newest data, never backing up). HDV
 * pictures depend on each other and wait in a short queue instead. */
void marvin_previewer_push_analog(marvin_preview_t *p, const uint8_t *yuyv, unsigned width,
                              unsigned height, int is_pal);
void marvin_previewer_push_dv(marvin_preview_t *p, const uint8_t *frame, size_t len, int is_pal);
void marvin_previewer_push_hdv(marvin_preview_t *p, const uint8_t *ts_packets, size_t n_packets,
                           int video_pid);

void marvin_previewer_set_aspect_override(marvin_preview_t *p, marvin_aspect_t aspect);
/* The field order of the analog frames to come (MARVIN_CTL_FIELD_ORDER). */
void marvin_previewer_set_analog_bff(marvin_preview_t *p, int bff);

/* Frame seq numbers are unique and rising across every previewer of the process, so a render
 * thread's last seq from a session closed before never hides a newer session's frames. */
uint64_t marvin_previewer_next_seq(void);
int marvin_previewer_wait(marvin_preview_t *p, uint64_t after_seq, int timeout_ms);
marvin_status_t marvin_previewer_lock(marvin_preview_t *p, marvin_frame_t *out);
marvin_status_t marvin_previewer_lock_due(marvin_preview_t *p, double now, marvin_frame_t *out);
int marvin_previewer_next_time(marvin_preview_t *p, double *t);
void marvin_previewer_unlock(marvin_preview_t *p);

/* The clock frame present_time values are on (marvin_clock_now()), and the
 * jitter delay currently added to them (seconds), which audio monitoring
 * holds its output back by. */
double marvin_previewer_clock(void);
double marvin_previewer_delay(marvin_preview_t *p);
/* Shows every picture this much later still (reached over some frames): the audio monitor's reserve
 * (MARVIN_MONBUF_LAG) while it plays, 0 otherwise. Not part of marvin_previewer_delay(). */
void marvin_previewer_set_sound_lag(marvin_preview_t *p, double seconds);
void marvin_previewer_enable(marvin_preview_t *p, int enabled);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_PREVIEW_H */
