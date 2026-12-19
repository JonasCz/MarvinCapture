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
 * The session engine's analog source: the interface our analog capture modules plug into
 * (docs/handoff/app-integration.md "Analog: the hook"). The vendor Capture image's path that used to
 * feed the session was removed (2026-12-19); the replacement, built on our acap / araw images
 * (frames from BT.656 or raw samples + per-line audio, frame slots from the audio count: 1920
 * samples per PAL frame, 8008 per 5 NTSC frames), implements these ops. Until one is registered
 * (pin_session_set_analog_source) the app has no analog input: pin_set_input() refuses
 * PIN_INPUT_SVIDEO / PIN_INPUT_COMPOSITE with PIN_ERR_UNSUPPORTED and pin_input_available() says
 * why.
 *
 * The session keeps everything above the source unchanged: the frame / audio callbacks below are
 * what its capture path (preview, meters, file writers, frame counters, the signal-gap logic) takes.
 */

#ifndef PIN_ASRC_H
#define PIN_ASRC_H

#include "../core/pinnacle_analog.h"
#include "../core/pinnacle_bringup.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One frame in output order. The source keeps the timeline intact: a frame that never arrived is a
 * stand-in (repeated: the previous frame again, or black), and every such repair is flagged. */
typedef struct {
    const uint8_t *yuyv;     /* width * height * 2 bytes, YUYV 4:2:2, both fields interleaved */
    unsigned width, height;
    uint32_t index;          /* position in the output, from 0 */
    uint16_t seq;            /* the source's frame counter */
    uint64_t device_time;
    int repeated;            /* a stand-in: the previous frame again, or black */
    int black;               /* the stand-in is a black frame */
    int same_as_previous;    /* a stand-in whose pixels are those of the frame before (a reference will do) */
    int duplicate;           /* arrived whole but bit for bit the frame before: lost upstream */
    size_t received;         /* bytes that arrived: 0 never arrived, below width*height*2 short */
} pin_asrc_frame_t;

/* The audio of one stretch, in output order (16-bit LE stereo, 48 kHz). */
typedef struct {
    const uint8_t *pcm;
    unsigned samples;        /* sample frames (4 bytes each) */
    uint16_t seq;
    uint64_t device_time;
    int silence;             /* stand-in for audio that never arrived */
    int padded;              /* arrived short, padded with silence */
} pin_asrc_audio_t;

/* What the source calls while it runs (pin_asrc_ops_t.run), all on the thread that called run.
 * Non-zero from any of them stops run. tick: about every 20 ms even when nothing arrives (no
 * signal: no frames), for the session's commands and timeouts. */
typedef struct {
    int (*video)(const pin_asrc_frame_t *f, void *user);
    int (*audio)(const pin_asrc_audio_t *a, void *user);
    int (*tick)(void *user);
    void *user;
} pin_asrc_sink_t;

typedef struct {
    uint64_t frames, frames_missing, frames_black, frames_truncated, frames_duplicate;
    uint64_t audio_blocks, audio_missing, audio_short;
} pin_asrc_stats_t;

typedef struct pin_asrc_ops {
    const char *name;
    /* Brings the unit into analog capture: the mode's image (bu: our firmware runs; load with
     * pinnacle_bringup_load(bu, PINNACLE_MODE_ACAP or _ARAW, ...); which one: araw only where
     * pinnacle_mode_available(model, PINNACLE_MODE_ARAW) says so (the platform rule: phones are acap
     * only, the load refuses araw there too; pin_capture_image_available()), the decoder and codec set up
     * for cfg. *ctx gets the source's state. PINNACLE_OK or an error with the reason in bu->msg. */
    pinnacle_status_t (*open)(void **ctx, pinnacle_bringup_t *bu, const pinnacle_analog_config_t *cfg);
    pinnacle_status_t (*set_input)(void *ctx, pinnacle_input_t input);
    pinnacle_status_t (*set_standard)(void *ctx, pinnacle_std_t std);
    pinnacle_status_t (*set_picture)(void *ctx, const pinnacle_picture_t *p);
    pinnacle_status_t (*set_fixed_field_rate)(void *ctx, int fixed);
    pinnacle_status_t (*set_audio_gain)(void *ctx, int32_t db_tenths);
    pinnacle_status_t (*get_status)(void *ctx, pinnacle_analog_status_t *st);
    /* the frame size of the current standard */
    void (*geometry)(void *ctx, unsigned *width, unsigned *height);
    /* Starts the streams and delivers until *stop, a callback's non-zero, or an error (the device
     * gone: not PINNACLE_OK). Streams off again on return. */
    pinnacle_status_t (*run)(void *ctx, const pin_asrc_sink_t *sink, pin_asrc_stats_t *stats, volatile int *stop);
    void (*close)(void *ctx);
} pin_asrc_ops_t;

#ifdef __cplusplus
}
#endif

#endif /* PIN_ASRC_H */
