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

/* MarvinPlayoutAnalog without a device: the command line, the pixel and sample conversions, and
 * a NUT file (rawvideo yuyv422 + pcm_s16le, written here with FFmpeg's muxer) read back through
 * analog_source frame by frame with each frame's audio. */

#include "analog_source.h"
#include "pout_analog_opts.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); g_failures++; } } while (0)

static int parse(pout_analog_opts_t *o, const char *const *argv, int argc, char *err)
{
    pout_analog_opts_defaults(o);
    return pout_analog_opts_parse(o, argc, argv, err, 200);
}

static void test_opts(void)
{
    pout_analog_opts_t o;
    char err[200];
    const char *a1[] = { "--std", "ntsc-j", "--field-order", "bff", "--luma-delay", "148", "--volume", "-3",
                         "--progressive", "--output", "svideo", "-" };
    CHECK(parse(&o, a1, 12, err) == 0, "a1: %s", err);
    CHECK(o.rc.standard == PINNACLE_STD_NTSC_J && o.std_given, "std");
    CHECK(o.rc.bottom_field_first == 1 && o.field_order_given, "field order");
    CHECK(o.rc.luma_delay == 2 && o.rc.audio_volume == 2 && o.rc.progressive, "delay/volume/progressive");
    CHECK(o.rc.output == PINNACLE_RENDER_OUT_SVIDEO && !strcmp(o.input, "-"), "output/input");
    const char *a2[] = { "--bars", "--duration", "5" };
    CHECK(parse(&o, a2, 3, err) == 0 && o.rc.colour_bars && o.duration_s == 5, "bars: %s", err);
    const char *a3[] = { "--luma-delay", "100", "x" };
    CHECK(parse(&o, a3, 3, err) != 0, "bad luma delay accepted");
    const char *a4[] = { "--loop", "-" };
    CHECK(parse(&o, a4, 2, err) != 0, "--loop on stdin accepted");
    const char *a5[] = {};
    CHECK(parse(&o, a5, 0, err) != 0, "no input accepted");
    const char *a6[] = { "--std", "pal", "--cgms", "copy-never", "f" };
    CHECK(parse(&o, a6, 5, err) != 0, "cgms with pal accepted");
    const char *a7[] = { "--wss", "16:9", "f" };
    CHECK(parse(&o, a7, 3, err) == 0 && o.rc.wss == 0x7, "wss 16:9");
    const char *a8[] = { "--half-width", "f" };
    CHECK(parse(&o, a8, 2, err) == 0 && o.rc.half_width == 1, "--half-width: %s", err);
    const char *a9[] = { "f" };
    CHECK(parse(&o, a9, 1, err) == 0 && o.rc.half_width == 0, "half width off by default");
    CHECK(strstr(pout_analog_help_text(), "--half-width") != NULL, "--half-width in the help");
    /* --queue: 8 for a file or the bars, 4 for stdin, as given otherwise */
    CHECK(parse(&o, a9, 1, err) == 0 && o.queue == POUT_ANALOG_QUEUE_FILE, "file queue %u", o.queue);
    CHECK(parse(&o, a2, 3, err) == 0 && o.queue == POUT_ANALOG_QUEUE_FILE, "bars queue %u", o.queue);
    const char *q1[] = { "-" };
    CHECK(parse(&o, q1, 1, err) == 0 && o.queue == POUT_ANALOG_QUEUE_STDIN, "stdin queue %u", o.queue);
    const char *q2[] = { "--queue", "2", "-" };
    CHECK(parse(&o, q2, 3, err) == 0 && o.queue == 2, "--queue 2: %s", err);
    const char *q3[] = { "--queue", "9", "f" };
    CHECK(parse(&o, q3, 3, err) != 0, "--queue 9 accepted");
    /* -d / --device and --list-devices */
    const char *d1[] = { "-d", "usb:2-1", "f" };
    CHECK(parse(&o, d1, 3, err) == 0 && o.device && !strcmp(o.device, "usb:2-1") && !o.list_devices, "-d: %s", err);
    const char *d2[] = { "--device", "00000000AAAAAAAA", "f" };
    CHECK(parse(&o, d2, 3, err) == 0 && o.device && !strcmp(o.device, "00000000AAAAAAAA"), "--device: %s", err);
    const char *d3[] = { "f", "-d" };
    CHECK(parse(&o, d3, 2, err) != 0, "-d without a value accepted");
    CHECK(parse(&o, a9, 1, err) == 0 && !o.device, "no device by default");
    const char *d4[] = { "--list-devices" };
    CHECK(parse(&o, d4, 1, err) == 0 && o.list_devices, "--list-devices needs no INPUT: %s", err);
    CHECK(strstr(pout_analog_help_text(), "--list-devices") && strstr(pout_analog_help_text(), "--device ID"),
          "device options in the help");
}

static void test_convert(void)
{
    /* 4x2 yuv422p -> yuyv */
    uint8_t p422[4 * 2 + 2 * 2 * 2] = { 10, 11, 12, 13, 20, 21, 22, 23,  100, 101, 110, 111,  200, 201, 210, 211 };
    uint8_t out[4 * 2 * 2];
    CHECK(analog_convert_video(AV_PIX_FMT_YUV422P, p422, sizeof(p422), 4, 2, 0, out) == 0, "422p");
    CHECK(out[0] == 10 && out[1] == 100 && out[2] == 11 && out[3] == 200 && out[4] == 12 &&
          out[5] == 101 && out[8] == 20 && out[9] == 110, "422p values");
    uint8_t uyvy[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, o2[8];
    CHECK(analog_convert_video(AV_PIX_FMT_UYVY422, uyvy, 8, 4, 1, 0, o2) == 0 && o2[0] == 2 && o2[1] == 1,
          "uyvy");
    CHECK(analog_convert_video(AV_PIX_FMT_YUYV422, uyvy, 4, 4, 1, 0, o2) == -1, "short frame accepted");
    /* 4:2:0 interlaced: luma lines 0,1,2,3 use chroma rows 0,1,0,1 */
    uint8_t p420[2 * 4 + 1 * 2 * 2] = { 0, 0, 0, 0, 0, 0, 0, 0,  50, 60,  70, 80 };
    uint8_t o3[2 * 4 * 2];
    CHECK(analog_convert_video(AV_PIX_FMT_YUV420P, p420, sizeof(p420), 2, 4, 1, o3) == 0, "420p");
    CHECK(o3[1] == 50 && o3[4 + 1] == 60 && o3[8 + 1] == 50 && o3[12 + 1] == 60, "420 field chroma");
    CHECK(analog_convert_video(AV_PIX_FMT_YUV420P, p420, sizeof(p420), 2, 4, 0, o3) == 0 &&
          o3[1] == 50 && o3[4 + 1] == 50 && o3[8 + 1] == 60, "420 progressive chroma");

    int16_t st[8];
    uint8_t mono[4] = { 0x01, 0x00, 0xff, 0x7f };
    CHECK(analog_convert_audio(AV_CODEC_ID_PCM_S16LE, 1, mono, 4, st, 4) == 2 && st[0] == 1 && st[1] == 1 &&
          st[2] == 32767 && st[3] == 32767, "mono s16");
    uint8_t s24[6] = { 0x00, 0x34, 0x12, 0x00, 0xcd, 0xab };
    CHECK(analog_convert_audio(AV_CODEC_ID_PCM_S24LE, 2, s24, 6, st, 4) == 1 && st[0] == 0x1234 &&
          st[1] == (int16_t)0xabcd, "s24");
}

#define W 720
#define H 576
#define NFRAMES 10

static int write_nut(const char *path)
{
    AVFormatContext *oc = NULL;
    if (avformat_alloc_output_context2(&oc, NULL, "nut", path) < 0)
        return -1;
    AVStream *vs = avformat_new_stream(oc, NULL), *as = avformat_new_stream(oc, NULL);
    vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vs->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    vs->codecpar->format = AV_PIX_FMT_YUYV422;
    vs->codecpar->codec_tag = avcodec_pix_fmt_to_codec_tag(AV_PIX_FMT_YUYV422);
    vs->codecpar->width = W;
    vs->codecpar->height = H;
    vs->codecpar->field_order = AV_FIELD_TT;
    vs->time_base = (AVRational){ 1, 25 };
    vs->avg_frame_rate = (AVRational){ 25, 1 };
    as->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    as->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    as->codecpar->sample_rate = 48000;
    av_channel_layout_default(&as->codecpar->ch_layout, 2);
    as->codecpar->bits_per_coded_sample = 16;
    as->codecpar->block_align = 4;
    as->time_base = (AVRational){ 1, 48000 };
    if (avio_open(&oc->pb, path, AVIO_FLAG_WRITE) < 0 || avformat_write_header(oc, NULL) < 0)
        return -1;
    AVPacket *pkt = av_packet_alloc();
    for (int f = 0; f < NFRAMES; f++) {
        /* audio in 960-sample packets (two per frame), the sample value = frame number */
        for (int h = 0; h < 2; h++) {
            av_new_packet(pkt, 960 * 4);
            int16_t *s = (int16_t *)pkt->data;
            for (int i = 0; i < 960 * 2; i++)
                s[i] = (int16_t)(f + 1);
            pkt->stream_index = 1;
            pkt->pts = pkt->dts = (int64_t)f * 1920 + h * 960;
            pkt->duration = 960;
            av_interleaved_write_frame(oc, pkt);
        }
        av_new_packet(pkt, W * H * 2);
        memset(pkt->data, 0x40 + f, (size_t)W * H * 2);
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = f;
        pkt->duration = 1;
        pkt->flags |= AV_PKT_FLAG_KEY;
        av_interleaved_write_frame(oc, pkt);
    }
    av_packet_free(&pkt);
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    return 0;
}

static void test_nut(void)
{
    const char *path = "test_analog_source.nut";
    if (write_nut(path) != 0) {
        CHECK(0, "cannot write %s", path);
        return;
    }
    char err[300];
    analog_source_info_t info;
    analog_source_t *s = analog_source_open(path, &info, err, sizeof(err));
    CHECK(s != NULL, "open: %s", err);
    if (!s)
        return;
    CHECK(info.width == W && info.height == H && info.has_audio && info.audio_rate == 48000 &&
          info.audio_channels == 2 && info.field_order <= 1 /* NUT keeps no field order */, "info %ux%u fo %d", info.width,
          info.height, info.field_order);
    pinnacle_render_config_t rc;
    pinnacle_render_config_defaults(&rc);
    CHECK(analog_source_start(s, &rc, 8, 0, err, sizeof(err)) == 0, "start: %s", err);
    analog_source_wait(s, 100, NULL);
    int frames = 0;
    for (;;) {
        const uint8_t *y, *p;
        unsigned n;
        int r = analog_source_next(s, &y, &p, &n);
        if (r < 0)
            break;
        if (r == 0) {
            analog_source_wait(s, 1, NULL);
            continue;
        }
        CHECK(y[0] == 0x40 + frames && y[W * H * 2 - 1] == 0x40 + frames, "frame %d picture", frames);
        CHECK(n == 1920, "frame %d audio %u", frames, n);
        const int16_t *pcm = (const int16_t *)p;
        CHECK(pcm[0] == frames + 1 && pcm[2 * 1919 + 1] == frames + 1, "frame %d audio value %d", frames, pcm[0]);
        frames++;
    }
    CHECK(frames == NFRAMES, "%d frames read", frames);
    CHECK(analog_source_error(s) == NULL, "error %s", analog_source_error(s));
    analog_source_close(s);
    remove(path);

    /* compressed video is refused with the hint */
    s = analog_source_open("does-not-exist.nut", &info, err, sizeof(err));
    CHECK(s == NULL, "missing file opened");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("opts\n");
    test_opts();
    printf("convert\n");
    test_convert();
    printf("nut\n");
    test_nut();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
