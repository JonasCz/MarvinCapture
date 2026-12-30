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
 * The operating system's H.264 / HEVC encoder, through FFmpeg's wrappers:
 * which one each platform has, how the quality setting maps onto it, the
 * fallbacks to try when it refuses a configuration, and the once-per-process
 * probe behind marvin_encoders_probe() / marvin_formats(). Used by sink_hwenc.c.
 *
 *   Android  h264_mediacodec / hevc_mediacodec, through the NDK (ndk_codec=1:
 *            FFmpeg dlopens libmediandk.so, no JVM needed). VBR at the bit rate
 *            of marvin_est_video_bitrate(): the constant-quality mode is rare on
 *            phone encoders and the NDK cannot ask whether it is there.
 *            Fallbacks: NV12 or YUV420P input (an encoder must take one of
 *            them, which one is up to the device), with or without the High /
 *            Main profile.
 *   macOS    h264_videotoolbox / hevc_videotoolbox, hardware only (allow_sw 0).
 *            Apple Silicon: constant quality (AV_CODEC_FLAG_QSCALE +
 *            global_quality, marvin_hwenc_vt_quality()), falling back to the bit
 *            rate; Intel: the bit rate.
 *   Windows  h264_mf / hevc_mf: the hardware MFT (hw_encoding=1), else
 *            Microsoft's software one. Constant QP: rate_control=quality with
 *            global_quality = the quality value as the QP
 *            (CODECAPI_AVEncVideoEncodeQP, which applies in the quality
 *            rate-control mode); the bit rate is set too, for an MFT that
 *            ignores the QP. scenario=camera_record keeps the frame rate
 *            constant (the MFT drops frames in its default VFR mode).
 *   Linux    none (no LGPL-safe encoder of its own): nothing is offered.
 *
 * Every platform: keyframe every second, no B-frames (MediaCodec gives no
 * DTS; FFmpeg's pts_as_dts then uses the PTS, which is only right without
 * reordering), H.264 High / HEVC Main, BT.601 limited range, progressive.
 *
 * Tests only: the environment variable MARVIN_HWENC_ENCODER names an encoder to
 * use for both codecs instead (e.g. "ffv1", so the whole sink runs on Linux,
 * which has no H.264 encoder). Not for users: the file then holds that codec.
 * MARVIN_HWENC_FAIL_AFTER=<pictures> makes sink_hwenc's encoder fail after that
 * many pictures, as a hardware encoder that dies mid-capture would (it still
 * delivers those pictures, so the file holds exactly that many on every
 * encoder, whatever its delay). MARVIN_HWENC_OPEN_DELAY_MS=<ms> makes marvin_hwenc_open() take that
 * much longer, as a hardware encoder that is slow to open (NVIDIA's MFT: ~0.6 s).
 *
 * Where the open runs during a capture: not on the session worker, which also reads the USB
 * stream. The engine wraps every file sink in marvin_sink_lazy, so sink_hwenc's open (and with it
 * this function) runs on the file's writer thread at the first video unit; the units that
 * arrive meanwhile wait in the writer queue (64 MB for DV / HDV, 512 MB analog: a 0.6 s open
 * holds ~2 MB of DV). test_replay_hwenc checks it.
 */

#ifndef MARVIN_HWENC_H
#define MARVIN_HWENC_H

#include <libavcodec/avcodec.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MARVIN_HWENC_H264 = 0,
    MARVIN_HWENC_HEVC,
    MARVIN_HWENC_CODEC_COUNT
} marvin_hwenc_codec_t;

/* What the encoder is opened with (sink_hwenc.c fills it from marvin_sink_params_t). */
typedef struct {
    int width, height;
    int fps_num, fps_den;       /* of the encoded stream: twice the source's when deinterlacing */
    int doubled;                /* the frame rate was doubled by deinterlacing (bit rate mapping) */
    int quality;                /* 0..51, lower = better (marvin_estimate.h) */
    int sar_num, sar_den;
    int is_625;                 /* 625 lines / 50 Hz: BT.470 B/G colour; else SMPTE 170M (525) */
    int global_header;          /* the muxer wants the parameter sets as extradata (Matroska) */
} marvin_hwenc_config_t;

/* The encoder this platform uses for codec (MARVIN_HWENC_ENCODER, if set, for both), or NULL. */
const char *marvin_hwenc_encoder_name(marvin_hwenc_codec_t c);

/* Opens codec's encoder for cfg, trying the platform's fallbacks (the one the probe found
 * first). NULL if none opens. The context's pix_fmt is the input format it takes (NV12 or
 * YUV420P). Open, use and free it on one thread: Media Foundation initialises COM on the
 * thread that opens it and uninitialises it on the one that frees it. */
AVCodecContext *marvin_hwenc_open(marvin_hwenc_codec_t c, const marvin_hwenc_config_t *cfg);

/* The probe (marvin_api.h marvin_encoders_probe()): opens each codec's encoder once at 720 x 576,
 * 25 fps, on a thread of its own, and caches the result for the process (a different
 * MARVIN_HWENC_ENCODER makes it probe again: tests). Returns a bitmask of 1 << marvin_hwenc_codec_t.
 * Blocking; thread-safe (a second caller waits for the first one's result). */
int marvin_hwenc_probe(void);

/* 1 if codec's encoder opened in the probe (running it first if needed). */
int marvin_hwenc_available(marvin_hwenc_codec_t c);

/* 1 if a probe already ran and codec's encoder opened in it; never probes and never waits for a
 * probe that is running (for texts a GUI may ask for on its UI thread before the probe is done:
 * 0 then). */
int marvin_hwenc_known_available(marvin_hwenc_codec_t c);

/* VideoToolbox's constant quality (0..100, higher = better) for a quality value (0..51,
 * lower = better): 100 - 1.9 q, at least 1. 18 -> 65.8, 23 -> 56.3, 51 -> 3.1. Picked so the
 * default lands where VideoToolbox's output looks like the source and its size is near the
 * bit rate mapping's; Apple does not document the scale. */
double marvin_hwenc_vt_quality(int q);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HWENC_H */
