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
 * Capture size / time estimates (pure, unit-tested in tests/engine/test_marvin_estimate.c).
 *
 *  - default data rates: DV and HDV are ~25 Mbit/s, 13 GB/h; analog AVI is
 *    computed from what the core writes (YUY2 720 x 576|480 at 25|29.97 fps
 *    plus 48 kHz 16-bit stereo PCM); analog FFV1 defaults to 30 GB/h until a
 *    capture has taught us the user's own rate.
 *  - the learned FFV1 rate is the average over the last 10 minutes of a
 *    capture (marvin_rate_window_t), kept in the core settings as
 *    core.ffv1_bytes_per_hour (section "core", key "ffv1_bytes_per_hour").
 *  - while capturing the measured rate wins over both.
 */

#ifndef MARVIN_ESTIMATE_H
#define MARVIN_ESTIMATE_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_EST_DV_BYTES_PER_HOUR 13.0e9
#define MARVIN_EST_HDV_BYTES_PER_HOUR 13.0e9
#define MARVIN_EST_FFV1_BYTES_PER_HOUR 30.0e9

typedef enum {
    MARVIN_EST_DV = 0,
    MARVIN_EST_HDV,
    MARVIN_EST_ANALOG_AVI,
    MARVIN_EST_ANALOG_FFV1
} marvin_est_kind_t;

/* ---- H.264 / HEVC: quality -> bit rate --------------------------------------------
 *
 * marvin_capture_opts_t.video_quality is on x264's CRF scale: 0..51, lower is better, 18 by
 * default, 6 steps double the size. Each encoder gets the nearest thing it has
 * (sink_hwenc.c / marvin_hwenc.c): Media Foundation a constant QP of the same number, Apple
 * Silicon's VideoToolbox constant quality (marvin_hwenc_vt_quality()), and everything else
 * (MediaCodec, whose constant-quality mode few phone encoders have and the NDK cannot
 * query; VideoToolbox on Intel) a variable bit rate from this formula:
 *
 *     bits per pixel = 0.30 * 2^((23 - quality) / 6)      (H.264)
 *                      x 0.65                             (HEVC: about a third smaller)
 *     bit rate       = bits per pixel * width * height * output frames per second
 *                      x 0.75 when deinterlacing doubled the frame rate (two pictures
 *                      from one frame have much in common, so 50p costs 1.5x 25i, not 2x)
 *
 * clamped to MARVIN_EST_VIDEO_MIN_BPS .. MARVIN_EST_VIDEO_MAX_BPS. For PAL at 25 fps that is
 * 5.5 Mbit/s at 18 and 3.1 Mbit/s at 23 for H.264, 3.6 / 2.0 Mbit/s for HEVC; a hardware
 * encoder needs about this much more than x264 for the same picture. The ceiling is the
 * 12 Mbit/s Android's software AVC encoder (the fallback on phones without a hardware one)
 * accepts; 20 Mbit/s elsewhere, beyond which SD has nothing left to gain. The same formula
 * is the size estimate for every encoder (marvin_est_hwenc_rate()). */
#define MARVIN_EST_VIDEO_BPP_AT_23 0.30
#define MARVIN_EST_VIDEO_HEVC_FACTOR 0.65
#define MARVIN_EST_VIDEO_DOUBLED_FACTOR 0.75
#define MARVIN_EST_VIDEO_MIN_BPS 250e3
#if defined(__ANDROID__)
#define MARVIN_EST_VIDEO_MAX_BPS 12e6
#else
#define MARVIN_EST_VIDEO_MAX_BPS 20e6
#endif
/* FLAC of 48 kHz 16-bit stereo comes to about 60 % of the 1.536 Mbit/s of PCM */
#define MARVIN_EST_FLAC_BPS 0.9e6

/* Video bits per second for quality q (clamped to 0..51) at width x height and fps_out
 * output frames per second; hevc 0/1; doubled = deinterlaced to twice the frame rate. */
static inline double marvin_est_video_bitrate(int hevc, int width, int height, double fps_out,
                                              int doubled, int q)
{
    if (q < 0) q = 0;
    if (q > 51) q = 51;
    double bpp = MARVIN_EST_VIDEO_BPP_AT_23 * pow(2.0, (23.0 - q) / 6.0);
    if (hevc)
        bpp *= MARVIN_EST_VIDEO_HEVC_FACTOR;
    double bps = bpp * (double)width * (double)height * fps_out;
    if (doubled)
        bps *= MARVIN_EST_VIDEO_DOUBLED_FACTOR;
    if (bps < MARVIN_EST_VIDEO_MIN_BPS) bps = MARVIN_EST_VIDEO_MIN_BPS;
    if (bps > MARVIN_EST_VIDEO_MAX_BPS) bps = MARVIN_EST_VIDEO_MAX_BPS;
    return bps;
}

/* Bytes per second of an H.264 / HEVC + FLAC file: SD of the standard (720 x 576 at 25 fps,
 * or 720 x 480 at 29.97 when is_60hz; width / height 0 = that size), deinterlace doubling the
 * frame rate or not, quality q. Container overhead ~1 %. */
double marvin_est_hwenc_rate(int hevc, int width, int height, int is_60hz, int deinterlace, int q);

/* FFV1 compression levels (marvin_ffv1_compression_t) against "fast": the default 30 GB/h and
 * the learned rate are for "fast" (the learned one is stored divided by the factor of the
 * level it was measured at). A rough 0.95 for both slower levels (see sink_ffv1.c); the
 * rate measured during the capture takes over after a minute anyway. */
double marvin_est_ffv1_factor(int ffv1_compression);

typedef enum {
    MARVIN_EST_SRC_DEFAULT = 0, /* built-in nominal rate */
    MARVIN_EST_SRC_LEARNED = 1, /* FFV1 rate learned from an earlier capture */
    MARVIN_EST_SRC_MEASURED = 2 /* measured on the running capture */
} marvin_est_source_t;

/* Nominal bytes per second. width/height/is_60hz describe the analog picture
 * (0 = unknown: the standard size for is_60hz is assumed); ignored for
 * DV/HDV. learned_bph > 0 replaces the FFV1 default; *source (optional) says
 * which one was used. */
double marvin_est_default_rate(marvin_est_kind_t kind, int width, int height, int is_60hz,
                               double learned_bph, int *source);

/* Rate to use: measured_bps > 0 wins (source MEASURED), else the default. */
double marvin_est_rate(marvin_est_kind_t kind, int width, int height, int is_60hz, double learned_bph,
                       double measured_bps, int *source);

/* free_bytes / rate, or -1 when the rate is unknown. */
double marvin_est_seconds_left(uint64_t free_bytes, double bytes_per_s);

/* Hysteresis for the reported time left: the measured rate and the free space wobble, and an
 * estimate on the edge of a whole minute (or hour) would make the text flip between two values.
 * Returns shown (the value reported last) unless now is at least the DOWN step below it (a
 * capture uses the time up: the text still counts down minute by minute) or the UP step above
 * it (rarer: files deleted, a slower rate), else now. So a wobble smaller than the UP step can
 * lower the text once but never bring it back. 9 h and more (hours only from 10 h) use the LONG
 * steps. Either < 0 (unknown) returns now. */
#define MARVIN_EST_LEFT_DOWN_S 60.0
#define MARVIN_EST_LEFT_UP_S 300.0
#define MARVIN_EST_LEFT_DOWN_LONG_S 900.0
#define MARVIN_EST_LEFT_UP_LONG_S 1800.0
double marvin_est_steady_left(double shown, double now);

/* Settings persistence of the learned FFV1 rate. load returns bytes/hour, or 0
 * when unset or implausible (< 1 GB/h, > 300 GB/h); store ignores implausible
 * values and returns 0 on success. path is the settings file. */
double marvin_est_load_ffv1(const char *settings_path);
int marvin_est_store_ffv1(const char *settings_path, double bytes_per_hour);

/* Rolling window of (time, total bytes) samples for the measured rate. */
#define MARVIN_RATE_SAMPLES 140
#define MARVIN_RATE_SPACING_S 5.0
#define MARVIN_RATE_WINDOW_S 600.0
/* the measured rate replaces the nominal one once this much is in the window: a shorter span
 * is noisy (FFV1, write bursts) and makes the time left jump */
#define MARVIN_RATE_MIN_SPAN_S 60.0

typedef struct {
    double t[MARVIN_RATE_SAMPLES];
    uint64_t b[MARVIN_RATE_SAMPLES];
    int head;       /* next slot */
    int count;
    double latest_t;
    uint64_t latest_b;
    int have_latest;
} marvin_rate_window_t;

void marvin_rate_reset(marvin_rate_window_t *w);
/* total_bytes must not decrease; t in seconds. Cheap, call as often as wanted. */
void marvin_rate_add(marvin_rate_window_t *w, double t, uint64_t total_bytes);
/* Average bytes/s over the last MARVIN_RATE_WINDOW_S, or -1 if the samples span
 * less than min_span_s. */
double marvin_rate_bytes_per_s(const marvin_rate_window_t *w, double min_span_s);
/* The same over the last window_s seconds (at most MARVIN_RATE_WINDOW_S). */
double marvin_rate_bytes_per_s_over(const marvin_rate_window_t *w, double window_s, double min_span_s);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_ESTIMATE_H */
