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

#include "marvin_estimate.h"
#include "marvin_settings.h"
#include "marvin_stop.h"
#include <stdio.h>
#include <string.h>

double marvin_est_default_rate(marvin_est_kind_t kind, int width, int height, int is_60hz,
                               double learned_bph, int *source)
{
    if (source) *source = MARVIN_EST_SRC_DEFAULT;
    switch (kind) {
    case MARVIN_EST_DV:  return MARVIN_EST_DV_BYTES_PER_HOUR / 3600.0;
    case MARVIN_EST_HDV: return MARVIN_EST_HDV_BYTES_PER_HOUR / 3600.0;
    case MARVIN_EST_ANALOG_FFV1:
        if (learned_bph > 0) {
            if (source) *source = MARVIN_EST_SRC_LEARNED;
            return learned_bph / 3600.0;
        }
        return MARVIN_EST_FFV1_BYTES_PER_HOUR / 3600.0;
    case MARVIN_EST_ANALOG_AVI:
    default: {
        if (width <= 0 || height <= 0) { width = 720; height = is_60hz ? 480 : 576; }
        double fps = is_60hz ? 30000.0 / 1001.0 : 25.0;
        /* YUY2 is 2 bytes per pixel; audio is 48 kHz, 16-bit, stereo */
        return (double)width * height * 2.0 * fps + 48000.0 * 2 * 2;
    }
    }
}

double marvin_est_hwenc_rate(int hevc, int width, int height, int is_60hz, int deinterlace, int q)
{
    if (width <= 0 || height <= 0) { width = 720; height = is_60hz ? 480 : 576; }
    double fps = is_60hz ? 30000.0 / 1001.0 : 25.0;
    if (deinterlace)
        fps *= 2.0;
    double bits = marvin_est_video_bitrate(hevc, width, height, fps, deinterlace != 0, q) + MARVIN_EST_FLAC_BPS;
    return bits / 8.0 * 1.01;
}

double marvin_est_ffv1_factor(int ffv1_compression)
{
    /* MARVIN_FFV1_SMALLER / SMALLEST: the range coder saved 2-11 % on synthetic test pictures,
     * the large context model nothing more with 16 slices (sink_ffv1.c) */
    return ffv1_compression == 1 || ffv1_compression == 2 ? 0.95 : 1.0;
}

double marvin_est_rate(marvin_est_kind_t kind, int width, int height, int is_60hz, double learned_bph,
                       double measured_bps, int *source)
{
    if (measured_bps > 0) {
        if (source) *source = MARVIN_EST_SRC_MEASURED;
        return measured_bps;
    }
    return marvin_est_default_rate(kind, width, height, is_60hz, learned_bph, source);
}

double marvin_est_seconds_left(uint64_t free_bytes, double bytes_per_s)
{
    return bytes_per_s > 0 ? (double)free_bytes / bytes_per_s : -1.0;
}

double marvin_est_steady_left(double shown, double now)
{
    if (!(shown >= 0) || !(now >= 0))
        return now;
    int lng = now >= 9 * 3600.0;
    double down = lng ? MARVIN_EST_LEFT_DOWN_LONG_S : MARVIN_EST_LEFT_DOWN_S;
    double up = lng ? MARVIN_EST_LEFT_UP_LONG_S : MARVIN_EST_LEFT_UP_S;
    return now <= shown - down || now >= shown + up ? now : shown;
}

#define FFV1_SECTION "core"
#define FFV1_KEY "ffv1_bytes_per_hour"
#define FFV1_MIN_BPH 1.0e9
#define FFV1_MAX_BPH 300.0e9

double marvin_est_load_ffv1(const char *settings_path)
{
    if (!settings_path) return 0;
    marvin_settings_t st;
    marvin_settings_init(&st);
    marvin_settings_load(&st, settings_path);
    double v = marvin_settings_get_double(&st, FFV1_SECTION, FFV1_KEY, 0.0);
    marvin_settings_free(&st);
    return (v >= FFV1_MIN_BPH && v <= FFV1_MAX_BPH) ? v : 0.0;
}

int marvin_est_store_ffv1(const char *settings_path, double bytes_per_hour)
{
    if (!settings_path || bytes_per_hour < FFV1_MIN_BPH || bytes_per_hour > FFV1_MAX_BPH)
        return -1;
    char value[64];
    snprintf(value, sizeof(value), "%.17g", bytes_per_hour);
    const marvin_settings_kv_t kv = { FFV1_SECTION "." FFV1_KEY, value };
    return marvin_settings_update(settings_path, &kv, 1) == 0 ? 0 : -1;
}

void marvin_rate_reset(marvin_rate_window_t *w)
{
    memset(w, 0, sizeof(*w));
}

void marvin_rate_add(marvin_rate_window_t *w, double t, uint64_t total_bytes)
{
    w->latest_t = t;
    w->latest_b = total_bytes;
    w->have_latest = 1;
    if (w->count > 0) {
        int last = (w->head + MARVIN_RATE_SAMPLES - 1) % MARVIN_RATE_SAMPLES;
        if (t - w->t[last] < MARVIN_RATE_SPACING_S)
            return;
    }
    w->t[w->head] = t;
    w->b[w->head] = total_bytes;
    w->head = (w->head + 1) % MARVIN_RATE_SAMPLES;
    if (w->count < MARVIN_RATE_SAMPLES) w->count++;
}

double marvin_rate_bytes_per_s(const marvin_rate_window_t *w, double min_span_s)
{
    return marvin_rate_bytes_per_s_over(w, MARVIN_RATE_WINDOW_S, min_span_s);
}

double marvin_rate_bytes_per_s_over(const marvin_rate_window_t *w, double window_s, double min_span_s)
{
    if (!w->have_latest || w->count == 0)
        return -1;
    /* the oldest stored sample still inside the window */
    int oldest = -1;
    for (int i = 0; i < w->count; i++) {
        int idx = (w->head + MARVIN_RATE_SAMPLES - w->count + i) % MARVIN_RATE_SAMPLES;
        if (w->latest_t - w->t[idx] <= window_s) { oldest = idx; break; }
    }
    if (oldest < 0)
        return -1;
    double span = w->latest_t - w->t[oldest];
    if (span < min_span_s || span <= 0 || w->latest_b < w->b[oldest])
        return -1;
    return (double)(w->latest_b - w->b[oldest]) / span;
}
