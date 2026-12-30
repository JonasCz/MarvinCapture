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
 * The session engine's analog source: the interface the analog capture modules plug into
 * (docs/reference/core-runtime.md#analog-in-the-app). The implementation is marvin_asrc_anacap.c (our acap /
 * araw images through marvin_anacap: frames from BT.656 or from raw samples decoded by the software
 * Y/C decoder, every frame once with 1920 samples per PAL frame, 8008 per 5 NTSC frames, the audio
 * fitted to the picture), registered by marvin_api.c at library init (marvin_session_set_analog_source). Without one
 * marvin_set_input() refuses MARVIN_INPUT_SVIDEO / MARVIN_INPUT_COMPOSITE with MARVIN_ERR_UNSUPPORTED and
 * marvin_input_available() says why.
 *
 * The session keeps everything above the source unchanged: the frame / audio callbacks below are
 * what its capture path (preview, meters, file writers, frame counters, the signal-gap logic) takes.
 */

#ifndef MARVIN_ASRC_H
#define MARVIN_ASRC_H

#include "../core/marvin_hw_analog.h"
#include "../core/marvin_hw_bringup.h"
#include "marvin_anacap.h"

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
    size_t received;         /* bytes that arrived: 0 never arrived, below width*height*2 short */
    int damaged;             /* a fresh frame with rows that came damaged or not at all, shown
                              * concealed (patched from the frame before) or as received (the
                              * concealment policy, marvin_anacap_policy_t): a frame with errors */
    unsigned rows_patched;   /* of those, rows shown from the frame before */
    int lost_in_transport;   /* records / packets were lost on the way while it was made (USB, the
                              * FPGA's FIFO): rows it lacks may be the transport's; 0: every record
                              * came, what it lacks the source (decoder, tape) never gave */
    int unlocked;            /* the decoder was vertically unlocked for it (no signal, snow, a rolling
                              * picture): the frame is what the unlocked policy made of it (as the
                              * decoder made it, black, or the frame before) */
} marvin_asrc_frame_t;

/* The audio of one stretch, in output order (16-bit LE stereo, 48 kHz). */
typedef struct {
    const uint8_t *pcm;
    unsigned samples;        /* sample frames (4 bytes each) */
    uint16_t seq;
    uint64_t device_time;
    int silence;             /* stand-in for audio that never arrived */
    int padded;              /* arrived short, padded with silence */
} marvin_asrc_audio_t;

/* What the source calls while it runs (marvin_asrc_ops_t.run), all on the thread that called run.
 * Non-zero from any of them stops run. tick: about every 20 ms even when nothing arrives (no
 * signal: no frames), for the session's commands and timeouts. */
typedef struct {
    int (*video)(const marvin_asrc_frame_t *f, void *user);
    int (*audio)(const marvin_asrc_audio_t *a, void *user);
    int (*tick)(void *user);
    void *user;
} marvin_asrc_sink_t;

typedef struct {
    uint64_t frames, frames_missing, frames_black, frames_truncated;
    uint64_t audio_blocks, audio_missing, audio_short;
} marvin_asrc_stats_t;

/* The host buffer between the USB thread and the run thread (marvin_keepup.h): its fill, how far the
 * run thread is behind the unit, and whether it keeps up (state: marvin_keepup_state_t; why: the
 * reason when not OK). */
typedef struct {
    size_t used, cap, max_used;
    unsigned lag_ms, max_lag_ms;
    uint64_t lost;             /* transfers thrown away (no room) in this run */
    int state;                 /* MARVIN_KEEPUP_OK / BEHIND / CANNOT */
    int valid;                 /* 0: no live run yet (a replay paces itself: never set) */
    char why[200];
} marvin_asrc_hostbuf_t;

/* What the session hands the source at open. */
typedef struct {
    /* our firmware on the unit with the mode's image loaded (bu->mode: MARVIN_HW_MODE_ACAP or
     * _ARAW; the session loads it with marvin_hw_bringup_load, which applies the platform rule:
     * araw never on phones). NULL: no device, a replay (replay_path). */
    marvin_hw_bringup_t *bu;
    const char *replay_path;      /* replay: an analog USB dump (MarvinFpgaTool fw-acap-capture --raw) */
    int raw;                      /* araw (raw samples + the software decoder), else acap (BT.656) */
    int bff;                      /* frames start with the bottom field (MARVIN_CTL_FIELD_ORDER) */
    const marvin_hw_analog_config_t *cfg;  /* input, standard, picture */
    unsigned usb_transfers;       /* reads queued per endpoint and their size (the session's
                                   * session_usbq: marvin_hw_mode_usbq + the [USB] settings) */
    unsigned usb_transfer_bytes;
    marvin_anacap_policy_t policy; /* concealment (marvin_anacap_policy_default + the session's) */
    unsigned rawdec_threads;       /* araw decompressor workers (0 = auto) */
    /* araw: the software decoder library (marvin_swdec.h) and its configuration (mcd_config_t);
     * required for araw (open refuses araw without it) */
    const struct marvin_swdec *swdec;
    const void *swdec_cfg;
    int swdec_auto_gain;          /* araw: the decoder steers the front-end gain (its gain_step) */
    int loop_through;             /* acap on a unit with a video encoder: the input on the video
                                   * outputs while the source is open (settings [Analog] loop_through) */
    size_t ring_bytes;            /* the host buffer (USB thread -> run thread); 0 = sized for a host
                                   * stall of MARVIN_KEEPUP_STALL_S (marvin_keepup_ring_bytes; tests: smaller) */
    int audio_direct;             /* developer switch (also the environment: MARVIN_AUDIO_DIRECT=1): the direct
                                   * audio route (EP 0x86) on a unit that has the CPU route too */
    /* araw: every run's raw samples (what the decoder gets) also into these files
     * (marvin_rawsamples.h, --write-raw-samples); NULL = none. The caller owns it and closes it
     * after the source is closed. */
    struct marvin_rawsamples *raw_samples;
} marvin_asrc_open_t;

typedef struct marvin_asrc_ops {
    const char *name;
    /* Brings the unit into analog capture with the image already loaded (o->bu, see above): the
     * streaming set-up, the image's identity checked, the decoder (SAA7113), codec and image
     * registers set up for o->cfg. *ctx gets the source's state. MARVIN_HW_OK or an error with the
     * reason in why. */
    marvin_hw_status_t (*open)(void **ctx, const marvin_asrc_open_t *o, char *why, size_t why_cap);
    marvin_hw_status_t (*set_input)(void *ctx, marvin_hw_input_t input);
    marvin_hw_status_t (*set_standard)(void *ctx, marvin_hw_std_t std);
    marvin_hw_status_t (*set_picture)(void *ctx, const marvin_hw_picture_t *p);
    marvin_hw_status_t (*set_fixed_field_rate)(void *ctx, int fixed);
    marvin_hw_status_t (*set_audio_gain)(void *ctx, int32_t db_tenths);
    marvin_hw_status_t (*get_status)(void *ctx, marvin_hw_analog_status_t *st);
    /* the frame size of the current standard */
    void (*geometry)(void *ctx, unsigned *width, unsigned *height);
    /* Starts the streams and delivers until *stop, a callback's non-zero, or an error (the device
     * gone: not MARVIN_HW_OK). Streams off again on return. */
    marvin_hw_status_t (*run)(void *ctx, const marvin_asrc_sink_t *sink, marvin_asrc_stats_t *stats, volatile int *stop);
    /* The concealment policy for the next run (may be NULL). */
    void (*set_policy)(void *ctx, const marvin_anacap_policy_t *p);
    /* The capture assembly's counters (the run in progress, else the last one) and whether the
     * source runs araw; any thread. 0, or -1 before the first run (may be NULL). */
    int (*counters)(void *ctx, marvin_anacap_stats_t *out, int *raw);
    void (*close)(void *ctx);
    /* araw: the software decoder's own options while running (from an mcd_config_t: chroma_delay,
     * h_offset, flags but MCD_FULL_FRAME; the rest is the source's) and whether it steers the front-end gain; set
     * before set_picture. Nothing for acap (may be NULL). */
    marvin_hw_status_t (*set_swdec)(void *ctx, const void *swdec_cfg, int auto_gain);
    /* The host buffer (marvin_asrc_hostbuf_t), any thread; 0, or -1 when the source has none (may be
     * NULL). The session ends a capture whose source says MARVIN_KEEPUP_CANNOT. */
    int (*hostbuf)(void *ctx, marvin_asrc_hostbuf_t *out);
    /* The video gain (dB * 10) the software decoder's automatic gain has set now, any thread; 0, or
     * -1 when the source has no such gain (acap, or the gain is fixed) (may be NULL). */
    int (*live_gain)(void *ctx, int *db10);
    /* The levels the software decoder measures (mcd_status_t peak_now / peak_recent), any thread;
     * 0, or -1 when there are none (yet) (may be NULL). */
    int (*live_peaks)(void *ctx, int *now, int *recent);
    /* The unit's own FIFOs (docs/reference/device-buffers.md), any thread: *cdc_max = image register 34
     * at the last poll (the LLC-to-IFCLK FIFO's highest fill this stream, words; 248 = full), -1 not
     * read yet in this stream or a replay; *fifo_bytes = the record FIFO's size (register 33); *fillq_ok = 1 when the image puts the record FIFO's fill
     * quartile in its packet headers (HDL rev 7; marvin_anacap_stats_t fillq). 0, or -1 when the source
     * has none (may be NULL). */
    int (*dev_fifo)(void *ctx, int *cdc_max, int *fillq_ok, unsigned *fifo_bytes);
    /* Another colour system of the same field rate while running (Auto: marvin_colstd.h): the
     * hardware decoder's chroma and level registers only, the stream goes on. NOT_READY for araw
     * (its decoder finds it itself) and for another field rate (may be NULL). */
    marvin_hw_status_t (*set_colour_standard)(void *ctx, marvin_hw_std_t std);
} marvin_asrc_ops_t;

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ASRC_H */
