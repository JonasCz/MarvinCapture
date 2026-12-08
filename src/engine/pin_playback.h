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
 * Playback of captured files (pin_api.h, "playback of captured files"): what the pin_player_* /
 * pin_media_* calls of pin_api.c run. libavformat demuxes, the core's libavcodec decoders decode
 * (dvvideo, mpeg2video, ffv1; pcm, mp2, flac); uncompressed YUY2 needs no decoder.
 *
 * One thread per player reads packets into a queue per stream and decodes from those queues:
 * video into a few planar frames (the shape the live preview hands a renderer), audio into a
 * 48 kHz s16 stereo ring (resampled with pin_audio_resample.h; the build has no swresample).
 * Queuing packets rather than pictures lets the sound run as far ahead as a container
 * interleaves it (an MPEG-TS can carry it half a second after the pictures) without holding
 * many decoded pictures.
 *
 * The clock: while it runs, media time = anchor_media + (pin_clock_now() - anchor_wall). A
 * frame's present_time follows from its timestamp; the audio read compares the timestamp of
 * the sample it is about to hand out with the media time it will be heard at and skips or
 * delays sound beyond a small tolerance. After play or a seek the clock waits ("preroll") for
 * the first picture and a little sound, so neither starts behind.
 */

#ifndef PIN_PLAYBACK_H
#define PIN_PLAYBACK_H

#include "../api/pin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

pin_status_t pin_playback_probe(const char *path, pin_media_info_t *out);
pin_status_t pin_playback_thumbnail(const char *path, int max_w, int max_h, uint32_t *argb,
                                    int *out_w, int *out_h);

pin_status_t pin_playback_open(const char *path, pin_player_t **out);
void pin_playback_close(pin_player_t *p);
pin_status_t pin_playback_info(pin_player_t *p, pin_media_info_t *out);
void pin_playback_play(pin_player_t *p);
void pin_playback_pause(pin_player_t *p);
void pin_playback_seek(pin_player_t *p, double seconds);
pin_status_t pin_playback_status(pin_player_t *p, pin_player_status_t *out);

int pin_playback_wait(pin_player_t *p, uint64_t after_seq, int timeout_ms);
pin_status_t pin_playback_lock_due(pin_player_t *p, double now, pin_frame_t *out);
void pin_playback_unlock(pin_player_t *p);
int pin_playback_next_time(pin_player_t *p, double *t);
int pin_playback_audio_read(pin_player_t *p, int16_t *out, int max_frames, double latency);

#ifdef __cplusplus
}
#endif

#endif /* PIN_PLAYBACK_H */
