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

/* Raw analog source: analog capture with the software decoder. The rawcap FPGA design streams the
 * SAA7113's ADC samples (line-locked) and the line-in audio; the decoder (pin_swdec.h) makes the
 * frames. Delivers through the same pinnacle_capture_sink_t as the hardware path, so the session
 * treats both alike.
 *
 * Threads: pin_rawsrc_run() services USB on the caller's thread and copies the packets into a
 * ring; a delivery thread of its own parses them, runs the decoder and calls the sink's video,
 * audio and tick callbacks (tick about every 20 ms). pin_rawsrc_set_opts() / _get_status() are for
 * the tick (the delivery thread) only.
 *
 * Audio and video stay in step by the design's time stamps: every audio packet carries the
 * sample-pair counter of its first frame, and every decoded frame its pair position; an audio
 * block is delivered once the video has been delivered past its stamp, and audio from before the
 * first frame is left out. Both clocks come from LLC, so nothing drifts. */

#ifndef PIN_RAWSRC_H
#define PIN_RAWSRC_H

#include "pin_swdec.h"
#include "pinnacle_analog.h"
#include "pinnacle_device.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int svideo;           /* 1 S-Video (Y/C), 0 composite */
    int auto_gain;        /* the decoder steers the front-end gain */
    int gain_db10;        /* fixed front-end gain (or the start value with auto_gain), -30..60 */
    int audio_gain_db10;  /* line-in gain */
    mcd_config_t dec;     /* picture options (standard / input / y_phase set by the source) */
} pin_rawsrc_opts_t;

typedef struct {
    mcd_status_t dec;
    int gain_db10;              /* front-end gain now */
    uint64_t fpga_dropped_pairs;  /* the FPGA's drops (USB too slow), filled in */
    uint64_t lost_packets;      /* packet sequence gaps */
    uint64_t ring_overflows;    /* packets the delivery thread had no room for */
    uint64_t frames, audio_blocks;
} pin_rawsrc_status_t;

typedef struct pin_rawsrc pin_rawsrc_t;

/* Bring-up: the rawcap design, the decoder in bypass, the codec. NULL on failure (*err). */
pin_rawsrc_t *pin_rawsrc_open(pinnacle_device_t *dev, const char *bitstream, const pin_swdec_t *lib,
                              const pin_rawsrc_opts_t *opts, pinnacle_status_t *err);

/* Streams until a callback returns non-zero, *stop is set or the USB fails. */
pinnacle_status_t pin_rawsrc_run(pin_rawsrc_t *r, const pinnacle_capture_sink_t *sink, volatile int *stop);

void pin_rawsrc_set_opts(pin_rawsrc_t *r, const pin_rawsrc_opts_t *opts);
void pin_rawsrc_get_status(pin_rawsrc_t *r, pin_rawsrc_status_t *out);

void pin_rawsrc_close(pin_rawsrc_t *r);

#ifdef __cplusplus
}
#endif

#endif
