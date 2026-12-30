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

/* The format settings and their texts; see marvin_format_opts.h. */

#include "marvin_format_opts.h"
#include "marvin_estimate.h"

#include <stdio.h>
#include <string.h>

int marvin_fmt_is_hwenc(marvin_format_t f)
{
    return f == MARVIN_FMT_ANALOG_H264_MKV || f == MARVIN_FMT_ANALOG_HEVC_MKV ||
           f == MARVIN_FMT_DV_H264_MKV || f == MARVIN_FMT_DV_HEVC_MKV;
}

int marvin_fmt_is_hevc(marvin_format_t f)
{
    return f == MARVIN_FMT_ANALOG_HEVC_MKV || f == MARVIN_FMT_DV_HEVC_MKV;
}

int marvin_fmt_always_splits(marvin_format_t f)
{
    return f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV;
}

int marvin_fmt_hdv_repairs(marvin_format_t f)
{
    return f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV || f == MARVIN_FMT_HDV_TS_REPAIR;
}

int marvin_fmt_is_hdv_ts(marvin_format_t f)
{
    return f == MARVIN_FMT_HDV_TS || f == MARVIN_FMT_HDV_TS_REPAIR;
}

static int is_dv(marvin_format_t f)
{
    return f == MARVIN_FMT_DV_H264_MKV || f == MARVIN_FMT_DV_HEVC_MKV;
}

int marvin_fmt_clamp_quality(int q)
{
    return q < MARVIN_QUALITY_MIN ? MARVIN_QUALITY_MIN : q > MARVIN_QUALITY_MAX ? MARVIN_QUALITY_MAX : q;
}

int marvin_fmt_clamp_deinterlace(int d)
{
    return d == MARVIN_DEINTERLACE_KEEP_FIELDS || d == MARVIN_DEINTERLACE_DOUBLE_RATE ? d
                                                                               : MARVIN_DEINTERLACE_DEFAULT;
}

int marvin_fmt_pcm_audio(marvin_format_t f, int v)
{
    return v < 0 ? f == MARVIN_FMT_HDV_MOV : v != 0;
}

int marvin_fmt_clamp_ffv1(int c)
{
    return c >= 0 && c < MARVIN_FFV1_LEVEL_COUNT ? c : MARVIN_FFV1_DEFAULT;
}

#define COPY(dst, text) snprintf((dst), sizeof(dst), "%s", (text))

/* GB per hour at the default settings, PAL (the warning and the note quote it) */
static double default_gb_per_hour(int hevc)
{
    return marvin_est_hwenc_rate(hevc, 0, 0, 0, MARVIN_DEINTERLACE_DEFAULT, MARVIN_QUALITY_DEFAULT) * 3600.0 / 1e9;
}

marvin_status_t marvin_fmt_options(marvin_format_t f, marvin_format_options_t *out)
{
    if ((unsigned)f >= MARVIN_FMT_COUNT || !out)
        return MARVIN_ERR_ARG;
    uint32_t size = out->size;
    memset(out, 0, sizeof(*out));
    out->size = size;

    out->has_quality = out->has_deinterlace = marvin_fmt_is_hwenc(f);
    out->has_ffv1_compression = 0;   /* FFV1 is always written at MARVIN_FFV1_SMALLEST */

    out->quality_min = MARVIN_QUALITY_MIN;
    out->quality_max = MARVIN_QUALITY_MAX;
    out->quality_default = MARVIN_QUALITY_DEFAULT;
    out->quality_lower_is_better = 1;
    COPY(out->quality_label, "Quality");
    COPY(out->quality_low_label, "Best");
    COPY(out->quality_high_label, "Smallest");
    COPY(out->quality_help,
         "Lower numbers keep more detail and make bigger files; 6 steps up halve the size, 6 down "
         "double it. 18, the default, is hard to tell from the source; 23 is about half the size "
         "and still good.");

    out->deinterlace_default = MARVIN_DEINTERLACE_DEFAULT;
    COPY(out->deinterlace_label, "Interlaced video");
    COPY(out->deinterlace_keep_label, "Leave as it is (25 or 30 fps)");
    COPY(out->deinterlace_double_label, "Deinterlace (50 or 60 fps)");
    COPY(out->deinterlace_keep_help,
         "Each interlaced frame is stored as one progressive picture, nothing converted. The "
         "encoder cannot code the two fields apart, so it compresses them as one picture: "
         "interlaced video loses quality this way (moving edges turn soft or blocky), and players "
         "show combing on motion unless they deinterlace it themselves.");
    COPY(out->deinterlace_double_help,
         "Every field becomes a full frame (the bwdif deinterlacer): 25 interlaced frames per "
         "second become 50 progressive ones, 29.97 become 59.94. Motion stays smooth and the file "
         "plays well everywhere, phones and TVs included; it is about 1.5 times the size.");

    out->ffv1_default = MARVIN_FFV1_DEFAULT;
    COPY(out->ffv1_label, "Compression");
    COPY(out->ffv1_fast_label, "Fast");
    COPY(out->ffv1_smaller_label, "Smaller");
    COPY(out->ffv1_smallest_label, "Smallest");
    COPY(out->ffv1_help,
         "All three are lossless and give back exactly the same picture. Smaller uses FFV1's range "
         "coder and Smallest also its large context model: usually a few percent smaller files, "
         "how much depends on the tape, for more CPU time (a computer that cannot keep up ends "
         "the capture). Not offered any more: FFV1 is always written at Smallest.");

    out->has_pcm_audio = f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV;
    out->pcm_audio_default = marvin_fmt_pcm_audio(f, -1);
    COPY(out->pcm_audio_label, "Convert audio to PCM");
    COPY(out->pcm_audio_help,
         "MP2 audio (the HDV on-tape format) is smaller, but not compatible with all players. "
         "Convert it to PCM (lossless) for bigger files and better compatibility.");

    out->has_timecode_track = f == MARVIN_FMT_DV_MOV || f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV;
    out->timecode_track_default = 1;
    if (f == MARVIN_FMT_HDV_MKV) {
        COPY(out->timecode_track_label, "Add timecode");
        COPY(out->timecode_track_help,
             "Stores the tape's timecode at the start of the file as a tag. MKV has no timecode track, so "
             "many programs ignore it; use MOV if your editing program should show the timecode.");
    } else {
        COPY(out->timecode_track_label, "Add timecode track");
        COPY(out->timecode_track_help,
             "Editing programs then show the tape's timecode instead of starting every clip at 00:00:00:00.");
    }

    if (f == MARVIN_FMT_HDV_TS)
        COPY(out->note, "An exact copy of the tape, including any errors.");
    else if (f == MARVIN_FMT_HDV_MOV || f == MARVIN_FMT_HDV_MKV)
        COPY(out->note, "Damaged frames are re-encoded, all others are copied unchanged. Works better in editing "
                        "programs, but is not lossless and hides where the damage was.");

    if (marvin_fmt_is_hwenc(f)) {
        if (is_dv(f))
            snprintf(out->note, sizeof(out->note),
                     "Lossy, by the hardware video encoder: about %.0f GB per hour at the default "
                     "settings instead of 13 GB for DV, but some quality is lost against the DV "
                     "recording.", default_gb_per_hour(marvin_fmt_is_hevc(f)));
        else
            snprintf(out->note, sizeof(out->note),
                     "Lossy, by the hardware video encoder: about %.0f GB per hour at the default "
                     "settings instead of 30 GB for lossless FFV1, but not an archive copy.",
                     default_gb_per_hour(marvin_fmt_is_hevc(f)));
    }
    return MARVIN_OK;
}

void marvin_fmt_quality_hint(marvin_format_t f, int video_quality, int deinterlace, int is_60hz,
                             char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!marvin_fmt_is_hwenc(f))
        return;
    int deint = marvin_fmt_clamp_deinterlace(deinterlace) == MARVIN_DEINTERLACE_DOUBLE_RATE;
    double bps = marvin_est_hwenc_rate(marvin_fmt_is_hevc(f), 0, 0, is_60hz != 0, deint,
                                       marvin_fmt_clamp_quality(video_quality));
    snprintf(out, cap, "About %.1f GB per hour (%.1f Mbit/s)", bps * 3600.0 / 1e9, bps * 8.0 / 1e6);
}

void marvin_fmt_hwenc_warning(marvin_format_t f, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!marvin_fmt_is_hwenc(f))
        return;
    const char *codec = marvin_fmt_is_hevc(f) ? "HEVC" : "H.264";
    if (is_dv(f))
        snprintf(out, cap,
                 "This converts the DV video to %s, which is lossy: the file is much smaller (about "
                 "%.0f GB per hour at the default settings, DV needs 13 GB), but DV is already "
                 "compressed and some quality is lost against the recording. For an archive copy, "
                 "keep the DV itself (raw DV, AVI or MOV).", codec, default_gb_per_hour(marvin_fmt_is_hevc(f)));
    else
        snprintf(out, cap,
                 "%s is lossy: the file is small (about %.0f GB per hour at the default settings, "
                 "FFV1 needs about 30 GB), but some detail is lost for good. For an archive copy, "
                 "capture to FFV1, which is lossless.", codec, default_gb_per_hour(marvin_fmt_is_hevc(f)));
}

void marvin_fmt_unavailable_text(marvin_format_t f, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
#ifdef __ANDROID__
    const char *here = "phone or tablet";   /* "device" is the capture unit everywhere else */
#else
    const char *here = "computer";
#endif
    snprintf(out, cap, "This %s has no %s encoder that MarvinCapture can use. Choose another "
             "output format.", here, marvin_fmt_is_hevc(f) ? "HEVC" : "H.264");
}
