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
 * ctest: feeds an HDV capture (hdv.ts, HDV-like TS made with ffmpeg at test
 * time, see tests/data/README.md) through the HDV MOV / MKV sink (sink_hdvmux.c,
 * written live) and checks the result with libavformat: stream codecs,
 * dimensions, field order, SAR (anamorphic 1440x1080, square 720p), title: 1080i into MOV
 * (whose open GOPs' I pictures must be random access points, mov_rap.c) and
 * 720p (hdv-720p.ts, progressive, the second argument) into MKV. Also a stream without audio
 * packets (the sink fails fast) and one that is video-only by its PMT (written without audio).
 * Bit-exact pass-through, clean decoding and the MOV / MKV sample description are test_hdv_repair's.
 * The pushes are fixed, 188-byte-aligned chunks, not pictures: the sink demuxes
 * the stream itself, so where the units are cut must not matter (test_hdv_repair
 * pushes runs of random length, and damages the stream).
 *
 * Skips (prints a message, exits 0) if the capture file isn't present (no
 * ffmpeg to make it), except when CI is set: then it fails.
 */

#include "test_util.h"
#include "../../src/sinks/marvin_sink.h"
#include "../../src/sinks/sinks_internal.h"

#include <libavformat/avformat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TS_PACKET 188
#define CHUNK_PACKETS 200                 /* ~37.6 KB per write_unit push */
#define MAX_BYTES (48u * 1024 * 1024)     /* first ~48 MB is plenty for a smoke test */

static uint32_t rb32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* The idx-th atom of this type in b[from, to), its offset, or -1. Checks the sizes on the way. */
static long atom(const uint8_t *b, long from, long to, const char *type, int idx)
{
    while (from < to) {
        CHECK(from + 8 <= to);
        uint32_t n = rb32(b + from);
        CHECK(n >= 8 && n <= (uint32_t)(to - from));
        if (memcmp(b + from + 4, type, 4) == 0 && idx-- == 0)
            return from;
        from += (long)n;
    }
    return -1;
}

/* A MOV of open GOPs (mov_rap.c): every I picture is a random access point for a player that does
 * not know 'stps' (VLC): in 'stss' or the 'rap ' sample group. key[i]: picture i is one, n pictures. */
static void check_mov_rap(const char *path, const uint8_t *key, int n)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)size);
    CHECK(b && fread(b, 1, (size_t)size, f) == (size_t)size);
    fclose(f);

    long moov = atom(b, 0, size, "moov", 0), stbl = -1;
    CHECK(moov > 0 && atom(b, 0, size, "moov", 1) < 0);    /* the old one is gone */
    for (int t = 0; stbl < 0; t++) {
        long p = atom(b, moov + 8, moov + (long)rb32(b + moov), "trak", t);
        CHECK(p > 0);
        static const char *const down[] = { "mdia", "minf", "stbl" };
        for (int i = 0; i < 3; i++) {
            p = atom(b, p + 8, p + (long)rb32(b + p), down[i], 0);
            CHECK(p > 0);
        }
        if (atom(b, p + 8, p + (long)rb32(b + p), "stps", 0) > 0)
            stbl = p;       /* the video track */
    }
    long end = stbl + (long)rb32(b + stbl);
    long stss = atom(b, stbl + 8, end, "stss", 0), stps = atom(b, stbl + 8, end, "stps", 0);
    long sgpd = atom(b, stbl + 8, end, "sgpd", 0), sbgp = atom(b, stbl + 8, end, "sbgp", 0);
    CHECK(stss > 0 && stps > 0 && sgpd > 0 && sbgp > 0);
    CHECK(memcmp(b + sgpd + 12, "rap ", 4) == 0 && memcmp(b + sbgp + 12, "rap ", 4) == 0);

    uint8_t *sync = calloc((size_t)n, 1), *partial = calloc((size_t)n, 1), *rap = calloc((size_t)n, 1);
    CHECK(sync && partial && rap);
    for (uint32_t i = 0; i < rb32(b + stss + 12); i++) {
        uint32_t s = rb32(b + stss + 16 + i * 4);
        CHECK(s >= 1 && s <= (uint32_t)n);
        sync[s - 1] = 1;
    }
    for (uint32_t i = 0; i < rb32(b + stps + 12); i++) {
        uint32_t s = rb32(b + stps + 16 + i * 4);
        CHECK(s >= 1 && s <= (uint32_t)n);
        partial[s - 1] = 1;
    }
    uint32_t runs = rb32(b + sbgp + 16), at = 0;
    CHECK_EQ_I(rb32(b + sbgp), 20 + runs * 8);
    for (uint32_t i = 0; i < runs; i++) {
        uint32_t count = rb32(b + sbgp + 20 + i * 8), group = rb32(b + sbgp + 24 + i * 8);
        CHECK(count >= 1 && count <= (uint32_t)n - at && group <= 1);
        memset(rap + at, (int)group, count);
        at += count;
    }
    CHECK_EQ_I(at, n);          /* the runs cover every picture */
    int nrap = 0;
    for (int i = 0; i < n; i++) {
        CHECK_EQ_I(rap[i], partial[i]);
        CHECK_EQ_I(sync[i] || rap[i], key[i]);
        nrap += rap[i];
    }
    CHECK(sync[0] && nrap > 0);
    printf("OK: %s: %d open-GOP I pictures are random access points\n", path, nrap);
    free(sync);
    free(partial);
    free(rap);
    free(b);
}

/* Rewraps the capture into one container and checks it. w, h, fps and interlaced are the
 * capture's format, handed over as the engine would (what the stream says). pcm: the audio
 * converted to PCM; tc: the timecode asked for and expected, NULL: neither. */
static void run(const char *cap_path, marvin_format_t fmt, const char *out_path, int w, int h,
                int fps_num, int fps_den, int interlaced, int pcm, const char *tc)
{
    FILE *in = fopen(cap_path, "rb");
    CHECK(in);

    marvin_sink_params_t params;
    memset(&params, 0, sizeof(params));
    params.kind = MARVIN_KIND_HDV;
    params.width = w;
    params.height = h;
    params.fps_num = fps_num;
    params.fps_den = fps_den;
    params.interlaced = interlaced;
    params.top_field_first = interlaced;
    params.aspect = MARVIN_ASPECT_16_9;
    params.colour_matrix = MARVIN_MATRIX_BT709;
    params.pcm_audio = pcm;
    params.timecode_track = tc != NULL;
    snprintf(params.title, sizeof(params.title), "marvin-core HDV rewrap test");
    marvin_sink_tag_add(&params, "MARVINCAPTURE_DECK_GUID", "0000850000123456");

    marvin_sink_t *s = marvin_sink_create(fmt);
    CHECK(s);
    CHECK(s->open(s, out_path, &params) == MARVIN_OK);

    uint8_t buf[TS_PACKET * CHUNK_PACKETS];
    size_t total = 0;
    size_t n;
    int units = 0;
    while (total < MAX_BYTES && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
        /* every push a whole number of 188-byte TS packets, as the reassembler's units are */
        size_t whole = (n / TS_PACKET) * TS_PACKET;
        if (whole == 0)
            break;
        CHECK(s->write_unit(s, buf, whole) == MARVIN_OK);
        total += whole;
        units++;
    }
    fclose(in);
    printf("pushed %d unit(s), %zu bytes of TS\n", units, total);
    CHECK(units > 0);

    /* the size the sink reports at close is the file's, trailer (MOV moov, MKV cues) included */
    marvin_sink_status_t fst;
    memset(&fst, 0, sizeof(fst));
    s->final_status = &fst;
    CHECK(s->close(s) == MARVIN_OK);
    {
        FILE *f = fopen(out_path, "rb");
        CHECK(f);
        fseek(f, 0, SEEK_END);
        long fsize = ftell(f);
        fclose(f);
        CHECK_EQ_I((int64_t)fst.bytes_written, (int64_t)fsize);
    }

    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, out_path, NULL, NULL) >= 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);

    int vidx = -1, aidx = -1;
    for (unsigned i = 0; i < fc->nb_streams; i++) {
        AVCodecParameters *cp = fc->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO)
            vidx = (int)i;
        else if (cp->codec_type == AVMEDIA_TYPE_AUDIO)
            aidx = (int)i;
    }
    CHECK(vidx >= 0);
    /* the capture's own clock starts at ~834 s (as a camera's did; the generated file's
     * does too); the rewrapped file starts at 0 (a B-frame lead-in or an audio/video
     * offset of a fraction of a second is fine) */
    printf("%s: start_time %.3f s, duration %.3f s\n", out_path, (double)fc->start_time / AV_TIME_BASE,
           (double)fc->duration / AV_TIME_BASE);
    CHECK(fc->start_time != AV_NOPTS_VALUE && fc->start_time > -AV_TIME_BASE && fc->start_time < AV_TIME_BASE);
    CHECK(fc->duration > 0 && fc->duration < 3 * AV_TIME_BASE);
    AVStream *vs = fc->streams[vidx];
    CHECK_EQ_I(vs->codecpar->codec_id, AV_CODEC_ID_MPEG2VIDEO);
    CHECK_EQ_I(vs->codecpar->width, w);
    CHECK_EQ_I(vs->codecpar->height, h);
    /* the field order follows the params: 1080i top field first, 720p progressive */
    CHECK_EQ_I(vs->codecpar->field_order, interlaced ? AV_FIELD_TT : AV_FIELD_PROGRESSIVE);
    CHECK_EQ_I(vs->codecpar->color_primaries, AVCOL_PRI_BT709);
    /* 16:9 on either raster: SAR 4:3 at 1440x1080, 1:1 at 1280x720 */
    AVRational sar = av_guess_sample_aspect_ratio(fc, vs, NULL);
    printf("%s: SAR %d:%d\n", out_path, sar.num, sar.den);
    CHECK(sar.num * w * 9 == sar.den * h * 16);   /* DAR = SAR * w / h = 16:9 */

    if (pcm)
        CHECK(aidx >= 0);
    if (aidx >= 0)
        CHECK_EQ_I(fc->streams[aidx]->codecpar->codec_id, pcm ? AV_CODEC_ID_PCM_S16LE : AV_CODEC_ID_MP2);
    /* the MOV's timecode track or the MKV's tag; the look-up does not care about case */
    AVDictionaryEntry *got = av_dict_get(vs->metadata, "timecode", NULL, 0);
    printf("%s: timecode %s\n", out_path, got ? got->value : "none");
    CHECK(tc ? got && strcmp(got->value, tc) == 0 : !got);
    int64_t samples = 0, loud = 0;

    AVDictionaryEntry *t = av_dict_get(fc->metadata, "title", NULL, 0);
    CHECK(t && strcmp(t->value, params.title) == 0);
    t = av_dict_get(fc->metadata, "MARVINCAPTURE_DECK_GUID", NULL, 0);
    CHECK(t && strcmp(t->value, "0000850000123456") == 0);

    int64_t vframes = 0;
    static uint8_t key[4096];       /* picture i (in file order) is an I picture, by its own header */
    memset(key, 0, sizeof(key));
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(fc, pkt) >= 0) {
        if (pkt->stream_index == vidx) {
            CHECK(vframes < (int64_t)sizeof(key));
            for (int i = 0; i + 5 < pkt->size; i++)
                if (pkt->data[i] == 0 && pkt->data[i + 1] == 0 && pkt->data[i + 2] == 1 &&
                    pkt->data[i + 3] == 0) {
                    key[vframes] = ((pkt->data[i + 5] >> 3) & 7) == 1;
                    break;
                }
            vframes++;
        } else if (pcm && pkt->stream_index == aidx) {
            int n = pkt->size / 2;
            for (int i = 0; i < n; i++) {
                int16_t v = (int16_t)(pkt->data[i * 2] | pkt->data[i * 2 + 1] << 8);
                loud += v > 1000 || v < -1000;
            }
            samples += n / fc->streams[aidx]->codecpar->ch_layout.nb_channels;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fc);

    printf("OK: %lld MPEG-2 pictures, %s, %dx%d %s, BT.709%s\n", (long long)vframes,
           "codec-copy", w, h, interlaced ? "TT" : "progressive",
           aidx >= 0 ? pcm ? " + PCM audio" : " + MP2 audio" : " (no audio in this slice)");
    CHECK(vframes > 0);
    if (pcm) {
        /* the PCM is as long as the video (to an MP2 frame) and holds the capture's tone */
        int64_t want = av_rescale(vframes, 48000LL * fps_den, fps_num);
        CHECK(llabs(samples - want) <= 1152);
        CHECK(loud > samples / 2);
    }
    if (fmt == MARVIN_FMT_HDV_MOV)
        check_mov_rap(out_path, key, (int)vframes);
}

#include "../../src/engine/marvin_stop.h"
#include <time.h>

static int ts_payload(const uint8_t *pkt)
{
    int off = 4;
    if (pkt[3] & 0x20)
        off += 1 + pkt[4];
    return off < TS_PACKET ? off : -1;
}

/* A stream without its audio packets. video_only: its PMT says so too (the audio entry's stream
 * type changed to private data, which the demuxer ignores). The sink fails fast unless the
 * stream is video-only by its PMT. cap_path must hold more than 2 s. */
static void run_no_audio(const char *cap_path, int video_only)
{
    FILE *in = fopen(cap_path, "rb");
    CHECK(in);
    fseek(in, 0, SEEK_END);
    long size = ftell(in);
    fseek(in, 0, SEEK_SET);
    uint8_t *ts = malloc((size_t)size);
    CHECK(ts && fread(ts, 1, (size_t)size, in) == (size_t)size);
    fclose(in);
    size_t n = (size_t)size / TS_PACKET, kept = 0;
    int apid = -1, pmt_pid = -1;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = ts + i * TS_PACKET;
        int pid = ((p[1] & 0x1F) << 8) | p[2], off = ts_payload(p);
        if ((p[1] & 0x40) && off > 0 && off + 4 <= TS_PACKET && p[off] == 0 && p[off + 1] == 0 &&
            p[off + 2] == 1 && p[off + 3] >= 0xC0 && p[off + 3] <= 0xDF)
            apid = pid;
        if (pid == 0 && off > 0 && pmt_pid < 0)
            pmt_pid = ((p[off + 1 + 10] & 0x1F) << 8) | p[off + 1 + 11];
    }
    CHECK(apid > 0 && pmt_pid > 0);
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = ts + i * TS_PACKET;
        int pid = ((p[1] & 0x1F) << 8) | p[2];
        if (pid == apid)
            continue;
        if (video_only && pid == pmt_pid) {
            int off = ts_payload(p) + 1;   /* past the pointer field */
            const uint8_t *sec = p + off;
            int slen = ((sec[1] & 0x0F) << 8) | sec[2], pil = ((sec[10] & 0x0F) << 8) | sec[11];
            for (int e = off + 12 + pil; e + 5 <= off + 3 + slen - 4 && e + 5 <= TS_PACKET;) {
                if (p[e] == 0x03 || p[e] == 0x04)
                    p[e] = 0x06;
                e += 5 + (((p[e + 3] & 0x0F) << 8) | p[e + 4]);
            }
        }
        memmove(ts + kept * TS_PACKET, p, TS_PACKET);
        kept++;
    }

    marvin_sink_params_t params;
    memset(&params, 0, sizeof(params));
    params.kind = MARVIN_KIND_HDV;
    params.width = 1440;
    params.height = 1080;
    params.fps_num = 25;
    params.fps_den = 1;
    params.interlaced = params.top_field_first = 1;
    params.aspect = MARVIN_ASPECT_16_9;
    params.colour_matrix = MARVIN_MATRIX_BT709;
    const char *out = video_only ? "test_hdv_videoonly.mkv" : "test_hdv_noaudio.mkv";
    remove(out);
    marvin_sink_t *s = marvin_sink_create(MARVIN_FMT_HDV_MKV);
    CHECK(s && s->open(s, out, &params) == MARVIN_OK);
    marvin_status_t rc = MARVIN_OK;
    for (size_t i = 0; i < kept && rc == MARVIN_OK; i += CHUNK_PACKETS) {
        size_t k = kept - i < CHUNK_PACKETS ? kept - i : CHUNK_PACKETS;
        rc = s->write_unit(s, ts + i * TS_PACKET, k * TS_PACKET);
    }
    /* the decision is made by the sink's decode thread once 2 s of pictures are in */
    marvin_sink_status_t st;
    for (int waited = 0; waited < 10000; waited += 20) {
        s->get_status(s, &st);
        if (st.last_error != MARVIN_OK || video_only)
            break;
        struct timespec ts20 = { 0, 20 * 1000000L };
        nanosleep(&ts20, NULL);
    }
    if (video_only) {
        CHECK_EQ_I(rc, MARVIN_OK);
        CHECK_EQ_I(s->close(s), MARVIN_OK);
        AVFormatContext *fc = NULL;
        CHECK(avformat_open_input(&fc, out, NULL, NULL) >= 0);
        CHECK(avformat_find_stream_info(fc, NULL) >= 0);
        int na = 0, nv = 0;
        for (unsigned i = 0; i < fc->nb_streams; i++) {
            na += fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
            nv += fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        }
        avformat_close_input(&fc);
        CHECK(nv == 1 && na == 0);
        printf("OK: a stream that is video-only by its PMT is written without audio\n");
    } else {
        CHECK_EQ_I(st.last_error, MARVIN_ERR_CODEC);
        CHECK_EQ_I(st.fail_reason, MARVIN_SINK_FAIL_NO_AUDIO);
        CHECK_EQ_I(s->close(s), MARVIN_ERR_CODEC);
        FILE *f = fopen(out, "rb");
        CHECK(f == NULL);   /* nothing was written: no file is left */
        if (f)
            fclose(f);
        printf("OK: a stream whose audio is missing fails fast\n");
    }
    free(ts);
}

int main(int argc, char **argv)
{
    CHECK(argc >= 2 && argc <= 4);

    if (!marvin_test_have_fixture(argv[1]))
        return 0;
    /* hdv.ts starts at this GOP timecode, and its first GOP has no leading B pictures */
    run(argv[1], MARVIN_FMT_HDV_MOV, "test_hdv.mov", 1440, 1080, 25, 1, 1, 1, "00:10:00:00");
    run(argv[1], MARVIN_FMT_HDV_MOV, "test_hdv_mp2.mov", 1440, 1080, 25, 1, 1, 0, NULL);
    run(argv[1], MARVIN_FMT_HDV_MKV, "test_hdv_pcm.mkv", 1440, 1080, 25, 1, 1, 1, "00:10:00:00");
    /* 720p59.94: progressive, square samples */
    if (argc == 3 && marvin_test_have_fixture(argv[2]))
        run(argv[2], MARVIN_FMT_HDV_MKV, "test_hdv_720p.mkv", 1280, 720, 60000, 1001, 0, 0, NULL);
    if (argc == 4 && marvin_test_have_fixture(argv[3])) {
        run_no_audio(argv[3], 0);
        run_no_audio(argv[3], 1);
    }
    return 0;
}
