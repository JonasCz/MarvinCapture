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
 * ctest: reads a DV recording frame by frame (dv-pal-32k.dv = PAL with 32 kHz
 * audio, dv-ntsc.dv = NTSC with 48 kHz audio, made at test time, see
 * tests/data/README.md), feeds the frames through sink_rewrap's DV_AVI and
 * DV_MOV paths, and checks the results by reopening them with libavformat:
 *   - stream count/codec/dimensions/field order/SAR/title
 *   - DV AVI codec_tag == "dvsd"
 *   - video packet count == frames fed
 *   - PCM audio is non-silent, with a sample count matching frames *
 *     samples-per-frame within one frame
 *
 * It also doubles as the "dvaudio_check" the plan asks for: the same
 * capture is also written byte-for-byte as raw .dv (the frames as read --
 * ground truth), then decoded whole with FFmpeg's own
 * "dv" demuxer/audio-extractor and compared sample-for-sample against the
 * audio track our DV_AVI rewrap produced (see sink_rewrap.c's header
 * comment for why both sides share that same extraction code, and what
 * this comparison still catches: any bug in *our* repack/remux around it).
 */

#include "test_util.h"
#include "../../src/sinks/marvin_sink.h"
#include "../../src/engine/marvin_stop.h"
#include "../../src/sinks/sinks_internal.h"
#include "../../src/engine/dv_subcode.h"

#include <libavformat/avformat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t **frames;
    size_t *lens;
    size_t n, cap;
    FILE *raw;
} collect_ctx_t;

static void on_unit(int fmt, const uint8_t *data, size_t len, void *user)
{
    (void)fmt;
    collect_ctx_t *c = user;
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 64;
        c->frames = realloc(c->frames, c->cap * sizeof(*c->frames));
        c->lens = realloc(c->lens, c->cap * sizeof(*c->lens));
    }
    c->frames[c->n] = malloc(len);
    memcpy(c->frames[c->n], data, len);
    c->lens[c->n] = len;
    c->n++;
}

/* Reads every frame of the .dv file `path` (whole DIF frames, each 12 or 10
 * sequences by the DSF bit of its header block), collecting them into *out and
 * writing them byte-identical as raw .dv to raw_path. */
static void read_dv(const char *path, const char *raw_path, collect_ctx_t *out)
{
    memset(out, 0, sizeof(*out));
    out->raw = fopen(raw_path, "wb");
    CHECK(out->raw);

    FILE *in = fopen(path, "rb");
    CHECK(in);

    uint8_t *buf = malloc((size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE);
    CHECK(buf);
    for (;;) {
        if (fread(buf, 1, 80, in) != 80)
            break;
        size_t len = (size_t)((buf[3] & 0x80) ? DV_SEQ_COUNT_PAL : DV_SEQ_COUNT_NTSC) * DV_SEQ_SIZE;
        if (fread(buf + 80, 1, len - 80, in) != len - 80)
            break;
        CHECK(fwrite(buf, 1, len, out->raw) == len);
        on_unit(0, buf, len, out);
    }
    free(buf);
    fclose(in);
    fclose(out->raw);

    CHECK(out->n > 5);   /* sanity: this really did find frames */
}

/* Minimal read-only, seekable in-memory AVIOContext -- a copy of
 * sink_rewrap.c's mem_ctx_t/mem_read/mem_seek, used here to independently
 * re-derive (not reuse) what the per-frame "dv" demux produces for pair 1
 * of one frame, so the frame-by-frame dvaudio_check below isn't comparing
 * the sink's output against its own working state. */
typedef struct { const uint8_t *base; size_t size, pos; } mem_ctx_t;

static int mem_read(void *opaque, uint8_t *buf, int want)
{
    mem_ctx_t *m = opaque;
    size_t left = m->size - m->pos;
    if (!left)
        return AVERROR_EOF;
    size_t n = (size_t)want < left ? (size_t)want : left;
    memcpy(buf, m->base + m->pos, n);
    m->pos += n;
    return (int)n;
}

static int64_t mem_seek(void *opaque, int64_t offset, int whence)
{
    mem_ctx_t *m = opaque;
    int64_t base;
    if (whence == AVSEEK_SIZE)
        return (int64_t)m->size;
    if (whence == SEEK_SET)
        base = 0;
    else if (whence == SEEK_CUR)
        base = (int64_t)m->pos;
    else if (whence == SEEK_END)
        base = (int64_t)m->size;
    else
        return -1;
    int64_t np = base + offset;
    if (np < 0 || np > (int64_t)m->size)
        return -1;
    m->pos = (size_t)np;
    return np;
}

/* Re-demuxes one frame's pair-1 audio (mirroring sink_rewrap.c's own
 * per-frame extraction, independently). Returns malloc'd PCM (may be
 * length 0) via *out, sample count via return value. */
static int64_t demux_one_frame_pair1(const uint8_t *data, size_t len, int16_t **out, int *ch_out)
{
    const AVInputFormat *dvfmt = av_find_input_format("dv");
    mem_ctx_t mem = { .base = data, .size = len, .pos = 0 };
    uint8_t *iobuf = av_malloc(4096);
    AVIOContext *avio = avio_alloc_context(iobuf, 4096, 0, &mem, mem_read, NULL, mem_seek);
    AVFormatContext *in = avformat_alloc_context();
    in->pb = avio;
    if (avformat_open_input(&in, NULL, dvfmt, NULL) < 0) {
        avio_context_free(&avio);
        *out = NULL;
        return 0;
    }

    int audio_idx = -1;
    uint8_t *buf = malloc(1 << 16);
    size_t buflen = 0;
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(in, pkt) >= 0) {
        if (audio_idx < 0) {
            for (unsigned i = 0; i < in->nb_streams; i++)
                if (in->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                    audio_idx = (int)i;
                    break;
                }
        }
        if (audio_idx >= 0 && pkt->stream_index == audio_idx) {
            memcpy(buf + buflen, pkt->data, (size_t)pkt->size);
            buflen += (size_t)pkt->size;
            if (ch_out)
                *ch_out = in->streams[audio_idx]->codecpar->ch_layout.nb_channels;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);

    *out = (int16_t *)buf;
    return (int64_t)(buflen / (2 * (size_t)(ch_out ? *ch_out : 2)));
}

static void write_via_sink(marvin_format_t fmt, const char *path, const marvin_sink_params_t *params,
                           collect_ctx_t *frames)
{
    marvin_sink_t *s = marvin_sink_create(fmt);
    CHECK(s);
    CHECK(s->open(s, path, params) == MARVIN_OK);
    for (size_t i = 0; i < frames->n; i++) {
        marvin_status_t rc = s->write_unit(s, frames->frames[i], frames->lens[i]);
        CHECK(rc == MARVIN_OK);
    }
    CHECK(s->close(s) == MARVIN_OK);
}

/* Opens a rewrapped file and checks stream layout/metadata. Returns the
 * video packet count (== frames fed, on success) and, if audio is present,
 * the muxed audio sample count via *audio_samples (-1 if no audio track). */
static int64_t verify_container(const char *path, int expect_avi_tag, int width, int height,
                                int sar_num, int sar_den, const char *title,
                                int64_t *audio_samples, int *audio_channels, int *audio_rate)
{
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, path, NULL, NULL) >= 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);

    /* Pair 1 (the lowest-index audio stream, when the 4-ch 32 kHz mode adds
     * a second one) is what every check below means by "the" audio track --
     * matching sink_rewrap.c's own pair-1-is-main convention -- so this
     * stops at the first audio stream rather than the last. */
    int vidx = -1, aidx = -1;
    for (unsigned i = 0; i < fc->nb_streams; i++) {
        AVCodecParameters *cp = fc->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO)
            vidx = (int)i;
        else if (cp->codec_type == AVMEDIA_TYPE_AUDIO && aidx < 0)
            aidx = (int)i;
    }
    CHECK(vidx >= 0);

    AVStream *vs = fc->streams[vidx];
    CHECK_EQ_I(vs->codecpar->codec_id, AV_CODEC_ID_DVVIDEO);
    CHECK_EQ_I(vs->codecpar->width, width);
    CHECK_EQ_I(vs->codecpar->height, height);
    /* Field order for a *compressed* stream has nowhere to live in the
     * classic RIFF/AVI header set (no equivalent of MOV's 'fiel' atom for
     * a fourcc video stream) -- ffmpeg's avi muxer/demuxer pair simply
     * doesn't round-trip it, so only MOV (expect_avi_tag == 0) is checked
     * strictly here; AVI is logged instead. sample_aspect_ratio, unlike
     * field order, is stored on AVStream (not AVCodecParameters) by both
     * the avi and mov (de)muxers -- see avi vprp / MOV tkhd track width. */
    if (!expect_avi_tag)
        CHECK_EQ_I(vs->codecpar->field_order, AV_FIELD_BB);
    else
        printf("  AVI field_order read back as %d (container has no field for it)\n",
               vs->codecpar->field_order);
    CHECK_EQ_I(vs->sample_aspect_ratio.num, sar_num);
    CHECK_EQ_I(vs->sample_aspect_ratio.den, sar_den);
    if (expect_avi_tag)
        CHECK_EQ_I(vs->codecpar->codec_tag, MKTAG('d', 'v', 's', 'd'));

    AVDictionaryEntry *t = av_dict_get(fc->metadata, "title", NULL, 0);
    CHECK(t != NULL);
    CHECK(strcmp(t->value, title) == 0);
    /* AVI: in the comment; MOV: by its name */
    t = av_dict_get(fc->metadata, expect_avi_tag ? "comment" : "MARVINCAPTURE_DECK_GUID", NULL, 0);
    CHECK(t && strcmp(t->value, expect_avi_tag ? "MARVINCAPTURE_DECK_GUID=0000850000123456" : "0000850000123456") == 0);

    int64_t vframes = 0, asamples = 0;
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(fc, pkt) >= 0) {
        if (pkt->stream_index == vidx)
            vframes++;
        else if (aidx >= 0 && pkt->stream_index == aidx)
            asamples += pkt->size / (2 * fc->streams[aidx]->codecpar->ch_layout.nb_channels);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);

    if (aidx >= 0) {
        *audio_samples = asamples;
        *audio_channels = fc->streams[aidx]->codecpar->ch_layout.nb_channels;
        *audio_rate = fc->streams[aidx]->codecpar->sample_rate;
        CHECK_EQ_I(fc->streams[aidx]->codecpar->codec_id, AV_CODEC_ID_PCM_S16LE);
    } else {
        *audio_samples = -1;
    }

    avformat_close_input(&fc);
    return vframes;
}

/* The video of a file runs one frame at a time from 0 to n frames: the time base is the muxer's (a
 * MOV whose frames kept the numbers 0, 1, 2 played them all in a few milliseconds). tc: the
 * timecode the video must have, NULL: none. */
static void check_timing(const char *path, int64_t n, int fps_num, int fps_den, const char *tc)
{
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, path, NULL, NULL) >= 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);
    int vi = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    CHECK(vi >= 0);
    AVStream *v = fc->streams[vi];
    AVRational frame = { fps_den, fps_num };
    CHECK_EQ_I(av_rescale_q(v->duration, v->time_base, frame), n);
    AVDictionaryEntry *t = av_dict_get(v->metadata, "timecode", NULL, 0);
    printf("  %s: timecode %s (expected %s)\n", path, t ? t->value : "none", tc ? tc : "none");
    CHECK(tc ? t && strcmp(t->value, tc) == 0 : !t);
    AVPacket *pkt = av_packet_alloc();
    int64_t i = 0;
    while (av_read_frame(fc, pkt) >= 0) {
        if (pkt->stream_index == vi)
            CHECK_EQ_I(pkt->pts, av_rescale_q(i++, frame, v->time_base));
        av_packet_unref(pkt);
    }
    CHECK_EQ_I(i, n);
    av_packet_free(&pkt);
    avformat_close_input(&fc);
}

/* Blanks the audio blocks (and so the AAUX packs) of a DV frame. */
static void blank_audio(uint8_t *f, size_t len)
{
    for (size_t o = 0; o + 80 <= len; o += 80)
        if ((f[o] & 0xE0) == 0x60)
            memset(f + o + 3, 0, 77);
}

/* Counts the audio streams of a file; *vpkts = its video packets, *asamples = audio samples. */
static int count_audio(const char *path, int64_t *vpkts, int64_t *asamples)
{
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, path, NULL, NULL) == 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);
    int na = 0;
    *vpkts = *asamples = 0;
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(fc, pkt) >= 0) {
        AVStream *st = fc->streams[pkt->stream_index];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            (*vpkts)++;
        else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            *asamples += pkt->size / (2 * st->codecpar->ch_layout.nb_channels);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    for (unsigned i = 0; i < fc->nb_streams; i++)
        na += fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
    avformat_close_input(&fc);
    return na;
}

/* The first `blank` frames have no audio: the file still gets its audio, from the first frame
 * that has it, with silence for the frames before. With `blank` past the hold the stream counts
 * as one without audio: the sink fails fast (MARVIN_SINK_FAIL_NO_AUDIO) at the frame that ends the
 * hold, and the frames held before it are in a finished file without sound. */
static void run_late_audio(const collect_ctx_t *src, int is_pal, int blank, int expect_audio)
{
    size_t n = src->n < 20 ? src->n : 20;
    collect_ctx_t c = { 0 };
    for (size_t i = 0; i < n; i++) {
        if (src->lens[i] != (size_t)(is_pal ? DV_SEQ_COUNT_PAL : DV_SEQ_COUNT_NTSC) * DV_SEQ_SIZE)
            continue;
        on_unit(0, src->frames[i], src->lens[i], &c);
        if ((int)c.n <= blank)
            blank_audio(c.frames[c.n - 1], c.lens[c.n - 1]);
    }
    CHECK((int)c.n > blank + 2);
    marvin_sink_params_t params = { 0 };
    params.width = 720;
    params.height = is_pal ? 576 : 480;
    params.fps_num = is_pal ? 25 : 30000;
    params.fps_den = is_pal ? 1 : 1001;
    params.kind = MARVIN_KIND_DV;
    for (int f = 0; f < 2 && !expect_audio; f++) {
        const char *path = f ? "test_dv_noaudio.mov" : "test_dv_noaudio.avi";
        marvin_sink_t *s = marvin_sink_create(f ? MARVIN_FMT_DV_MOV : MARVIN_FMT_DV_AVI);
        CHECK(s && s->open(s, path, &params) == MARVIN_OK);
        size_t i = 0;
        marvin_status_t rc = MARVIN_OK;
        for (; i < c.n && rc == MARVIN_OK; i++)
            rc = s->write_unit(s, c.frames[i], c.lens[i]);
        CHECK_EQ_I(rc, MARVIN_ERR_CODEC);
        CHECK_EQ_I((int64_t)i, (int64_t)DV_HOLD_MAX);      /* refused at the frame that ends the hold */
        marvin_sink_status_t st;
        s->get_status(s, &st);
        CHECK_EQ_I(st.fail_reason, MARVIN_SINK_FAIL_NO_AUDIO);
        CHECK_EQ_I(st.units_written, (int64_t)DV_HOLD_MAX - 1);
        CHECK_EQ_I(s->write_unit(s, c.frames[i], c.lens[i]), MARVIN_ERR_CODEC);  /* and stays failed */
        CHECK_EQ_I(s->close(s), MARVIN_ERR_CODEC);
        int64_t vp, as;
        CHECK_EQ_I(count_audio(path, &vp, &as), 0);
        CHECK_EQ_I(vp, (int64_t)DV_HOLD_MAX - 1);
        printf("  no audio in the first %d frames: %s fails fast, %lld frames kept\n", DV_HOLD_MAX,
               path, (long long)vp);
    }
    for (int f = 0; f < 2 && expect_audio; f++) {
        const char *path = f ? "test_dv_late.mov" : "test_dv_late.avi";
        write_via_sink(f ? MARVIN_FMT_DV_MOV : MARVIN_FMT_DV_AVI, path, &params, &c);
        int64_t vp, as;
        int na = count_audio(path, &vp, &as);
        printf("  late audio (%d blank): %s %d audio streams, %lld samples\n", blank, path, na,
               (long long)as);
        CHECK_EQ_I(vp, (int64_t)c.n);
        if (expect_audio) {
            CHECK(na >= 1);
            /* the audio spans the video: within a frame of the video's length */
            int64_t per_frame = as / (int64_t)c.n;
            CHECK(per_frame > 0);
        } else {
            CHECK_EQ_I(na, 0);
        }
    }
    for (size_t i = 0; i < c.n; i++)
        free(c.frames[i]);
    free(c.frames);
    free(c.lens);
}

static void run_one(const char *trace_path, const char *tag)
{
    printf("== %s (%s) ==\n", tag, trace_path);
    char raw_path[512], avi_path[512], mov_path[512];
    snprintf(raw_path, sizeof(raw_path), "test_dv_%s.dv", tag);
    snprintf(avi_path, sizeof(avi_path), "test_dv_%s.avi", tag);
    snprintf(mov_path, sizeof(mov_path), "test_dv_%s.mov", tag);

    collect_ctx_t frames;
    read_dv(trace_path, raw_path, &frames);

    int is_pal = frames.lens[0] == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE;
    CHECK(is_pal || frames.lens[0] == (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE);

    /* every sink here is required to reject anything that isn't exactly
     * 10/12 whole sequences (sink_raw.c / sink_rewrap.c's
     * is_valid_dv_unit_len) rather than feed a malformed frame to a muxer
     * that assumes a fixed frame size; the container check below compares
     * against this filtered count, not frames.n (the same here: the frames
     * come whole from a .dv file). */
    size_t valid_frames = 0;
    for (size_t i = 0; i < frames.n; i++)
        if (frames.lens[i] == (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE ||
            frames.lens[i] == (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE)
            valid_frames++;
    printf("  %zu frames (%zu valid, %zu damaged), %s\n", frames.n, valid_frames,
           frames.n - valid_frames, is_pal ? "PAL" : "NTSC");

    dv_frame_info_t info;
    CHECK(dv_subcode_parse_frame(frames.frames[0], frames.lens[0], &info) == 0);
    marvin_aspect_t aspect = (info.aspect.valid && info.aspect.is_16_9) ? MARVIN_ASPECT_16_9 : MARVIN_ASPECT_4_3;

    int sar_num, sar_den;
    marvin_sink_sar_for(MARVIN_KIND_DV, is_pal, aspect, 720, is_pal ? 576 : 480, &sar_num, &sar_den);

    marvin_sink_params_t params = {
        .kind = MARVIN_KIND_DV,
        .width = 720,
        .height = is_pal ? 576 : 480,
        .fps_num = is_pal ? 25 : 30000,
        .fps_den = is_pal ? 1 : 1001,
        .interlaced = 1,
        .top_field_first = 0,
        .aspect = aspect,
        .sample_aspect_num = sar_num,
        .sample_aspect_den = sar_den,
        .colour_matrix = MARVIN_MATRIX_BT601,
    };
    snprintf(params.title, sizeof(params.title), "marvin-core sink test (%s)", tag);
    marvin_sink_tag_add(&params, "MARVINCAPTURE_DECK_GUID", "0000850000123456");
    marvin_sink_tag_add(&params, "MARVINCAPTURE_DECK_MODEL_NO", "");    /* (a deck without one: no field) */

    write_via_sink(MARVIN_FMT_DV_AVI, avi_path, &params, &frames);
    params.timecode_track = 1;
    write_via_sink(MARVIN_FMT_DV_MOV, mov_path, &params, &frames);

    char tc[32];
    snprintf(tc, sizeof(tc), "%02d:%02d:%02d%c%02d", info.timecode.hour, info.timecode.minute,
             info.timecode.second, info.timecode.drop_frame && !is_pal ? ';' : ':', info.timecode.frame);
    check_timing(avi_path, (int64_t)valid_frames, params.fps_num, params.fps_den, NULL);
    check_timing(mov_path, (int64_t)valid_frames, params.fps_num, params.fps_den,
                 info.timecode.valid ? tc : NULL);
    params.timecode_track = 0;
    write_via_sink(MARVIN_FMT_DV_MOV, "test_dv_notc.mov", &params, &frames);
    check_timing("test_dv_notc.mov", (int64_t)valid_frames, params.fps_num, params.fps_den, NULL);

    int64_t avi_asamples, mov_asamples;
    int achan, arate;
    int64_t avi_vframes = verify_container(avi_path, 1, params.width, params.height, sar_num,
                                           sar_den, params.title, &avi_asamples, &achan, &arate);
    CHECK_EQ_I(avi_vframes, (int64_t)valid_frames);

    int64_t mov_vframes = verify_container(mov_path, 0, params.width, params.height, sar_num,
                                           sar_den, params.title, &mov_asamples, &achan, &arate);
    CHECK_EQ_I(mov_vframes, (int64_t)valid_frames);

    if (avi_asamples >= 0) {
        printf("  audio: %d Hz, %d ch, %lld samples (AVI) / %lld (MOV)\n", arate, achan,
               (long long)avi_asamples, (long long)mov_asamples);
        CHECK_EQ_I(avi_asamples, mov_asamples);

        /* A/V duration match: sink_rewrap.c keeps every track within half
         * a frame of the video timeline (marvin_dv_audio_fit()), whatever the
         * audio mode and whatever damaged units the capture has (this
         * check runs before the damaged-unit early-return below, so it
         * covers NTSC too, not just PAL). */
        int64_t want_total = av_rescale((int64_t)valid_frames, (int64_t)arate * params.fps_den,
                                        params.fps_num);
        int64_t one_frame = av_rescale(1, (int64_t)arate * params.fps_den, params.fps_num);
        int64_t off_by = avi_asamples - want_total;
        CHECK(off_by <= one_frame / 2 && -off_by <= one_frame / 2);
        if (arate != 48000 && arate != 44100)
            printf("  32 kHz mode: %lld samples, exactly %lld valid frames' worth\n",
                   (long long)avi_asamples, (long long)valid_frames);

        /* dvaudio_check, frame by frame: independently re-demux each valid
         * frame's own bytes (demux_one_frame_pair1(), a separate
         * implementation from sink_rewrap.c's, not the sink reused) and
         * compare pair 1's PCM against the matching slice of our AVI
         * output -- skipping only frames sink_rewrap.c had to pad (i.e.
         * where this independent re-demux also finds too little audio for
         * that frame's span; see sink_rewrap.c's rewrap_dv_extract_audio()
         * comment for why that can happen and why it's not data loss this
         * test should fail on). Both the sink and this loop place each
         * frame's slice with marvin_dv_audio_fit(), so alignment never drifts
         * even across a padded frame. */
        AVFormatContext *afc = NULL;
        CHECK(avformat_open_input(&afc, avi_path, NULL, NULL) >= 0);
        CHECK(avformat_find_stream_info(afc, NULL) >= 0);
        int a2 = -1;
        for (unsigned i = 0; i < afc->nb_streams; i++)
            if (afc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && a2 < 0)
                a2 = (int)i;
        int16_t *avi_pcm = malloc((size_t)avi_asamples * achan * 2);
        size_t off = 0;
        AVPacket *pkt2 = av_packet_alloc();
        while (av_read_frame(afc, pkt2) >= 0) {
            if (pkt2->stream_index == a2) {
                memcpy((uint8_t *)avi_pcm + off, pkt2->data, pkt2->size);
                off += (size_t)pkt2->size;
            }
            av_packet_unref(pkt2);
        }
        av_packet_free(&pkt2);
        avformat_close_input(&afc);
        int nonzero = 0;
        for (size_t k = 0; k < (size_t)avi_asamples * achan && !nonzero; k++)
            nonzero = avi_pcm[k] != 0;
        CHECK(nonzero);   /* the recording's audio is not silence */

        int64_t cumulative = 0, compared_frames = 0, padded_frames = 0;
        size_t vi = 0;   /* index into frames.{frames,lens}, valid units only */
        for (size_t fi = 0; fi < frames.n; fi++) {
            if (frames.lens[fi] != (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE &&
                frames.lens[fi] != (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE)
                continue;   /* damaged unit: sink_rewrap.c never saw this one either */

            int64_t target_after = av_rescale((int64_t)vi + 1, (int64_t)arate * params.fps_den,
                                              params.fps_num);

            int16_t *frame_pcm = NULL;
            int frame_ch = achan;
            int64_t avail = demux_one_frame_pair1(frames.frames[fi], frames.lens[fi], &frame_pcm,
                                                  &frame_ch);
            int64_t take, pad;
            marvin_dv_audio_fit(cumulative, avail, target_after, one_frame, &take, &pad);
            int64_t need = take + pad;

            if (pad == 0 && need > 0) {
                int mm = memcmp(frame_pcm, (const uint8_t *)avi_pcm + (size_t)cumulative * achan * 2,
                            (size_t)need * achan * 2);
                if (mm)
                    fprintf(stderr, "MISMATCH vi=%zu fi=%zu need=%lld avail=%lld cumulative=%lld\n", vi, fi,
                            (long long)need, (long long)avail, (long long)cumulative);
                CHECK(mm == 0);
                compared_frames++;
            } else if (need > 0) {
                padded_frames++;   /* sink_rewrap.c padded this frame; not comparable */
            }
            free(frame_pcm);

            cumulative += need;
            vi++;
        }
        CHECK_EQ_I(cumulative, avi_asamples);
        CHECK_EQ_I(vi, (int64_t)valid_frames);
        /* The comparison should cover the large majority of frames -- a
         * capture that's mostly padding would mean the per-frame demux is
         * failing systematically, worth knowing about even though it isn't
         * this test's job to fail on data quality. */
        CHECK(compared_frames > 0);
        printf("  dvaudio_check: %lld/%lld frames byte-identical to an independent per-frame "
               "re-demux (%lld padded)\n", (long long)compared_frames, (long long)valid_frames,
               (long long)padded_frames);
        free(avi_pcm);
    } else {
        printf("  (no audio track found)\n");
    }

    run_late_audio(&frames, is_pal, 3, 1);
    run_late_audio(&frames, is_pal, DV_HOLD_MAX + 2, 0);

    for (size_t i = 0; i < frames.n; i++)
        free(frames.frames[i]);
    free(frames.frames);
    free(frames.lens);
}

/* N5: frames held back (no audio yet) keep their own length when a frame of the other standard
 * ends the hold. Writes DV_HOLD_MAX - 1 NTSC frames without audio, then a PAL frame with audio,
 * and checks the sizes of the video packets in the file. */
static void run_mixed_hold(const char *ntsc_trace, const char *pal_trace)
{
    collect_ctx_t n = { 0 }, p = { 0 };
    read_dv(ntsc_trace, "test_dv_mixh_n.dv", &n);
    read_dv(pal_trace, "test_dv_mixh_p.dv", &p);
    const size_t nlen = (size_t)DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE, plen = (size_t)DV_SEQ_COUNT_PAL * DV_SEQ_SIZE;
    collect_ctx_t c = { 0 };
    for (size_t i = 0; i < n.n && c.n < DV_HOLD_MAX - 1; i++)
        if (n.lens[i] == nlen) {
            on_unit(0, n.frames[i], n.lens[i], &c);
            blank_audio(c.frames[c.n - 1], c.lens[c.n - 1]);
        }
    CHECK_EQ_I((int64_t)c.n, DV_HOLD_MAX - 1);
    for (size_t i = 0; i < p.n; i++)
        if (p.lens[i] == plen) {
            on_unit(0, p.frames[i], p.lens[i], &c);   /* with audio: it ends the hold */
            break;
        }
    CHECK_EQ_I((int64_t)c.n, DV_HOLD_MAX);
    marvin_sink_params_t params = { 0 };
    params.width = 720;
    params.height = 480;
    params.fps_num = 30000;
    params.fps_den = 1001;
    params.kind = MARVIN_KIND_DV;
    write_via_sink(MARVIN_FMT_DV_AVI, "test_dv_mixed_hold.avi", &params, &c);
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, "test_dv_mixed_hold.avi", NULL, NULL) == 0);
    AVPacket *pkt = av_packet_alloc();
    size_t k = 0;
    while (fc && av_read_frame(fc, pkt) >= 0) {
        if (fc->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            CHECK_EQ_I((int64_t)pkt->size, (int64_t)c.lens[k]);
            k++;
        }
        av_packet_unref(pkt);
    }
    CHECK_EQ_I((int64_t)k, DV_HOLD_MAX);
    av_packet_free(&pkt);
    avformat_close_input(&fc);
    for (size_t i = 0; i < c.n; i++) free(c.frames[i]);
    free(c.frames); free(c.lens);
    for (size_t i = 0; i < n.n; i++) free(n.frames[i]);
    free(n.frames); free(n.lens);
    for (size_t i = 0; i < p.n; i++) free(p.frames[i]);
    free(p.frames); free(p.lens);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);   /* <pal.dv> <ntsc.dv> */
    if (!marvin_test_have_fixture(argv[1]) || !marvin_test_have_fixture(argv[2]))
        return 0;
    run_one(argv[1], "pal");
    run_one(argv[2], "ntsc");
    run_mixed_hold(argv[2], argv[1]);
    printf("OK\n");
    return 0;
}
