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
 * The format settings (marvin_capture_opts_t's deinterlace, video_quality,
 * ffv1_compression, pcm_audio, timecode_track): which apply to which format, their ranges and defaults,
 * and the ready-made texts the GUIs show for them (marvin_format_options(),
 * marvin_format_quality_hint(), the H.264 / HEVC part of marvin_format_warning()).
 * Pure; tested by tests/engine/test_marvin_format_opts.c.
 */

#ifndef MARVIN_FORMAT_OPTS_H
#define MARVIN_FORMAT_OPTS_H

#include "../api/marvin_api.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_QUALITY_MIN 0
#define MARVIN_QUALITY_MAX 51
#define MARVIN_QUALITY_DEFAULT 18
#define MARVIN_DEINTERLACE_DEFAULT MARVIN_DEINTERLACE_DOUBLE_RATE
#define MARVIN_FFV1_DEFAULT MARVIN_FFV1_SMALLEST  /* always: the setting is gone from the GUIs and the CLI */

/* 1 for the four H.264 / HEVC formats. */
int marvin_fmt_is_hwenc(marvin_format_t f);
/* 1 for the two HEVC ones. */
int marvin_fmt_is_hevc(marvin_format_t f);
/* 1 for the formats that always split into scenes (marvin_format_info_t.scene_split_forced): HDV MOV
 * and MKV, written with timing of their own that must not run across another recording. */
int marvin_fmt_always_splits(marvin_format_t f);
/* 1 for the HDV formats whose damaged GOPs are encoded again (sink_hdvmux.c): MOV, MKV and the
 * repaired transport stream. Their sink counts the frames with error itself. */
int marvin_fmt_hdv_repairs(marvin_format_t f);
/* 1 for the HDV transport streams, raw and repaired (.m2t / .ts). */
int marvin_fmt_is_hdv_ts(marvin_format_t f);

/* marvin_format_options() without the size check: fills every field but size. MARVIN_ERR_ARG for
 * an unknown format. */
marvin_status_t marvin_fmt_options(marvin_format_t f, marvin_format_options_t *out);

/* marvin_format_quality_hint(). */
void marvin_fmt_quality_hint(marvin_format_t f, int video_quality, int deinterlace, int is_60hz,
                             char *out, size_t cap);

/* The H.264 / HEVC warning of marvin_format_warning() (lossy; DV re-encoded), "" for any other
 * format. */
void marvin_fmt_hwenc_warning(marvin_format_t f, char *out, size_t cap);

/* The sentence for a capture refused because format f needs an encoder this machine lacks. */
void marvin_fmt_unavailable_text(marvin_format_t f, char *out, size_t cap);

/* Values out of range back into it: quality to 0..51, deinterlace and ffv1_compression to
 * their enums (anything else becomes the default). */
int marvin_fmt_clamp_quality(int q);
int marvin_fmt_clamp_deinterlace(int d);
int marvin_fmt_clamp_ffv1(int c);
/* marvin_capture_opts_t.pcm_audio for format f as 0 or 1: a negative value is the format's default. */
int marvin_fmt_pcm_audio(marvin_format_t f, int v);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_FORMAT_OPTS_H */
