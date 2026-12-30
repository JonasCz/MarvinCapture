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
 * The format settings (marvin_format_opts.c): which apply to which format, their ranges and
 * defaults, the ready-made texts, the size hint and the clamping.
 */

#include "marvin_format_opts.h"
#include "marvin_estimate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void get(marvin_format_t f, marvin_format_options_t *o)
{
    memset(o, 0x55, sizeof(*o));
    o->size = sizeof(*o);
    CHECK(marvin_fmt_options(f, o) == MARVIN_OK, "options");
    CHECK(o->size == sizeof(*o), "size kept");
}

int main(void)
{
    marvin_format_options_t o;

    /* which settings apply where */
    for (int f = 0; f < MARVIN_FMT_COUNT; f++) {
        get((marvin_format_t)f, &o);
        int hw = f == MARVIN_FMT_ANALOG_H264_MKV || f == MARVIN_FMT_ANALOG_HEVC_MKV ||
                 f == MARVIN_FMT_DV_H264_MKV || f == MARVIN_FMT_DV_HEVC_MKV;
        CHECK(o.has_quality == hw && o.has_deinterlace == hw, "quality / deinterlace: H.264 and HEVC only");
        CHECK(!o.has_ffv1_compression, "FFV1 compression: never offered (always smallest)");
        int hdv = f == MARVIN_FMT_HDV_TS || f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV;
        CHECK((o.note[0] != 0) == (hw || hdv), "note: the lossy formats, and what HDV formats do with damage");
        CHECK(!hdv || (strstr(o.note, "re-encoded") != NULL) == (f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV),
              "note: which HDV formats re-encode (the repaired .m2t has no note, the kind help says it)");
        CHECK(o.has_pcm_audio == (f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV) &&
              o.pcm_audio_default == (f == MARVIN_FMT_HDV_MOV), "PCM audio: HDV MOV (on) and MKV (off)");
        CHECK(marvin_fmt_pcm_audio((marvin_format_t)f, -1) == o.pcm_audio_default &&
              marvin_fmt_pcm_audio((marvin_format_t)f, 0) == 0 && marvin_fmt_pcm_audio((marvin_format_t)f, 1) == 1,
              "PCM audio: the default, off, on");
        CHECK(o.has_timecode_track == (f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_DV_MOV || f == MARVIN_FMT_HDV_MKV) &&
              o.timecode_track_default == 1, "timecode: the MOV formats and HDV MKV, on");
        CHECK(o.pcm_audio_label[0] && o.pcm_audio_help[0] && o.timecode_track_label[0] &&
              o.timecode_track_help[0], "MOV labels");
        CHECK(marvin_fmt_is_hwenc((marvin_format_t)f) == hw, "is_hwenc");
        /* texts are filled for every format, so a GUI can lay out the panel once */
        CHECK(o.quality_label[0] && o.deinterlace_keep_label[0] && o.ffv1_smallest_label[0], "labels");
    }
    marvin_format_options_t bad = { .size = sizeof(bad) };
    CHECK(marvin_fmt_options(MARVIN_FMT_COUNT, &bad) == MARVIN_ERR_ARG, "unknown format");
    CHECK(marvin_fmt_options(MARVIN_FMT_DV_RAW, NULL) == MARVIN_ERR_ARG, "NULL");

    get(MARVIN_FMT_ANALOG_H264_MKV, &o);
    CHECK(o.quality_min == 0 && o.quality_max == 51 && o.quality_default == 18 &&
          o.quality_lower_is_better == 1, "quality range");
    CHECK(o.deinterlace_default == MARVIN_DEINTERLACE_DOUBLE_RATE, "deinterlaced by default");
    get(MARVIN_FMT_ANALOG_FFV1_MKV, &o);
    CHECK(o.ffv1_default == MARVIN_FFV1_SMALLEST, "FFV1 default: smallest");
    CHECK(strlen(o.quality_help) < MARVIN_OPT_HELP_MAX - 1 && strlen(o.deinterlace_keep_help) < MARVIN_OPT_HELP_MAX - 1 &&
          strlen(o.deinterlace_double_help) < MARVIN_OPT_HELP_MAX - 1 && strlen(o.ffv1_help) < MARVIN_OPT_HELP_MAX - 1,
          "help texts fit");

    /* the size hint */
    char h[128];
    marvin_fmt_quality_hint(MARVIN_FMT_ANALOG_H264_MKV, 18, MARVIN_DEINTERLACE_KEEP_FIELDS, 0, h, sizeof(h));
    char want[64];
    double bps = marvin_est_hwenc_rate(0, 0, 0, 0, 0, 18);
    snprintf(want, sizeof(want), "About %.1f GB per hour", bps * 3600 / 1e9);
    CHECK(strncmp(h, want, strlen(want)) == 0 && strstr(h, "Mbit/s") != NULL, "hint for H.264 18");
    printf("  hint: %s\n", h);
    marvin_fmt_quality_hint(MARVIN_FMT_ANALOG_FFV1_MKV, 18, 0, 0, h, sizeof(h));
    CHECK(h[0] == 0, "no hint for FFV1");
    char h2[128];
    marvin_fmt_quality_hint(MARVIN_FMT_DV_H264_MKV, 99, 7, 0, h, sizeof(h));
    marvin_fmt_quality_hint(MARVIN_FMT_DV_H264_MKV, 51, MARVIN_DEINTERLACE_DOUBLE_RATE, 0, h2, sizeof(h2));
    CHECK(strcmp(h, h2) == 0, "out-of-range values clamped / defaulted");
    marvin_fmt_quality_hint(MARVIN_FMT_DV_H264_MKV, 18, 0, 0, NULL, 0);  /* no crash */

    /* warnings */
    char w[512];
    marvin_fmt_hwenc_warning(MARVIN_FMT_ANALOG_HEVC_MKV, w, sizeof(w));
    CHECK(strstr(w, "HEVC is lossy") != NULL, "analog warning");
    marvin_fmt_hwenc_warning(MARVIN_FMT_DV_H264_MKV, w, sizeof(w));
    CHECK(strstr(w, "DV video to H.264") != NULL, "DV warning");
    marvin_fmt_hwenc_warning(MARVIN_FMT_DV_RAW, w, sizeof(w));
    CHECK(w[0] == 0, "no warning for DV");
    marvin_fmt_unavailable_text(MARVIN_FMT_ANALOG_HEVC_MKV, w, sizeof(w));
    CHECK(strstr(w, "HEVC encoder") != NULL, "unavailable text");

    /* clamping */
    CHECK(marvin_fmt_clamp_quality(-1) == 0 && marvin_fmt_clamp_quality(52) == 51 && marvin_fmt_clamp_quality(30) == 30,
          "quality");
    CHECK(marvin_fmt_clamp_deinterlace(0) == 0 && marvin_fmt_clamp_deinterlace(1) == 1 &&
          marvin_fmt_clamp_deinterlace(2) == MARVIN_DEINTERLACE_DEFAULT, "deinterlace");
    CHECK(marvin_fmt_clamp_ffv1(2) == 2 && marvin_fmt_clamp_ffv1(3) == MARVIN_FFV1_SMALLEST && marvin_fmt_clamp_ffv1(-1) == MARVIN_FFV1_SMALLEST,
          "ffv1");

    if (g_failures == 0)
        printf("test_marvin_format_opts: ok\n");
    return g_failures;
}
