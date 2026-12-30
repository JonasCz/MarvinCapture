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
 * Playback of captured files (marvin_api.h, "playback of captured files"): what the marvin_player_* /
 * marvin_media_* calls of marvin_api.c run. libavformat demuxes, the core's libavcodec decoders decode
 * (dvvideo, mpeg2video, ffv1; pcm, mp2, flac); uncompressed YUY2 needs no decoder.
 *
 * One thread per player reads packets into a queue per stream and decodes from those queues:
 * video into a few planar frames (the shape the live preview hands a renderer), audio into a
 * 48 kHz s16 stereo ring (resampled with marvin_audio_resample.h; the build has no swresample).
 * Queuing packets rather than pictures lets the sound run as far ahead as a container
 * interleaves it (an MPEG-TS can carry it half a second after the pictures) without holding
 * many decoded pictures.
 *
 * The clock: while it runs, media time = anchor_media + (marvin_clock_now() - anchor_wall). A
 * frame's present_time follows from its timestamp; the audio read compares the timestamp of
 * the sample it is about to hand out with the media time it will be heard at and skips or
 * delays sound beyond a small tolerance. After play or a seek the clock waits ("preroll") for
 * the first picture and a little sound, so neither starts behind.
 */

#ifndef MARVIN_PLAYBACK_H
#define MARVIN_PLAYBACK_H

#include "../api/marvin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

marvin_status_t marvin_playback_probe(const char *path, marvin_media_info_t *out);
marvin_status_t marvin_playback_thumbnail(const char *path, int max_w, int max_h, uint32_t *argb,
                                          int *out_w, int *out_h);

marvin_status_t marvin_playback_open(const char *path, marvin_player_t **out);
void marvin_playback_close(marvin_player_t *p);
marvin_status_t marvin_playback_info(marvin_player_t *p, marvin_media_info_t *out);
void marvin_playback_play(marvin_player_t *p);
void marvin_playback_pause(marvin_player_t *p);
void marvin_playback_seek(marvin_player_t *p, double seconds);
marvin_status_t marvin_playback_status(marvin_player_t *p, marvin_player_status_t *out);

int marvin_playback_wait(marvin_player_t *p, uint64_t after_seq, int timeout_ms);
marvin_status_t marvin_playback_lock_due(marvin_player_t *p, double now, marvin_frame_t *out);
void marvin_playback_unlock(marvin_player_t *p);
int marvin_playback_next_time(marvin_player_t *p, double *t);
int marvin_playback_audio_read(marvin_player_t *p, int16_t *out, int max_frames, double latency);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_PLAYBACK_H */
