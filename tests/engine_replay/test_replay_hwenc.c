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
 * ctest: the H.264 / HEVC formats through the whole engine on the replay device: listed by
 * marvin_formats() once the encoder probe finds an encoder, captured from DV (deinterlaced, and
 * with a caller that passes the marvin_capture_opts_t of before the format settings), refused
 * with MARVIN_ERR_CODEC and a message when the encoder is missing, and the time-left estimate
 * following the quality setting, an encoder that fails, writes that fail, and an encoder that is
 * slow to open (the capture reaches CAPTURING at once, frames keep arriving while nothing is
 * written yet, none is lost). Linux has no H.264 encoder, so FFV1 stands in for it
 * (MARVIN_HWENC_ENCODER, tests only) wherever the probe finds none.
 *
 * Argument: the PAL DV recording to replay (dv-pal.dv, made at test time, see
 * tests/data/README.md).
 */

#include "replay_test_util.h"

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>

#include <math.h>
#include <stddef.h>

#if !defined(_WIN32)
#include <time.h>
#endif

static int listed(marvin_kind_t kind, marvin_format_t f)
{
    marvin_format_info_t l[MARVIN_FMT_COUNT];
    for (int i = 0; i < MARVIN_FMT_COUNT; i++) {
        memset(&l[i], 0, sizeof(l[i]));
        l[i].size = sizeof(l[i]);
    }
    int n = marvin_formats(kind, l, MARVIN_FMT_COUNT);
    for (int i = 0; i < n; i++)
        if (l[i].format == f)
            return 1;
    return 0;
}

/* Captures to the end of the recording; returns once the session is READY again. */
/* Captures whose status was read while they ran: the replay device keeps the capture time and
 * the bytes on disk up to date, like the hardware loops. */
static int live_checks;
/* Set where a capture's status while it runs is not looked at: the replay then runs unpaced
 * (MARVIN_REPLAY_FAST) and the capture may be over before the first poll. */
static int unpaced;

static void capture(marvin_session_t *s, const marvin_capture_opts_t *o)
{
    CHECK(marvin_capture_start(s, o, 1) == MARVIN_OK);
    marvin_status_snapshot_t snap;
    if (unpaced) {
        marvin_test_wait_capture_end(s, 15000, &snap);
        CHECK(snap.state == MARVIN_STATE_READY);
        CHECK(snap.stop_reason == MARVIN_STOP_END_OF_TAPE);
        return;
    }
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 5000, &snap);
    if (snap.state != MARVIN_STATE_CAPTURING)
        printf("  not capturing: state %d, stop reason %d: %s\n", (int)snap.state, (int)snap.stop_reason, snap.stop_text);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    marvin_test_sleep_ms(700);
    /* A hardware encoder takes its time to open (the NVENC Media Foundation transform: ~0.6 s on
     * the development machine, and the capture clock is already running), and nothing reaches the
     * file before it has. The bytes are checked once they come, within a bound, not after a fixed
     * time. */
    for (int waited = 0;; waited += 20) {
        memset(&snap, 0, sizeof(snap));
        snap.size = sizeof(snap);
        CHECK(marvin_get_status(s, &snap) == MARVIN_OK);
        if (snap.state != MARVIN_STATE_CAPTURING || snap.bytes_written > 0 || waited >= 4000)
            break;
        marvin_test_sleep_ms(20);
    }
    if (snap.state == MARVIN_STATE_CAPTURING) {  /* not yet at the end of the recording */
        printf("  while capturing: %.2f s, %llu bytes\n", snap.elapsed_s, (unsigned long long)snap.bytes_written);
        CHECK(snap.elapsed_s >= 0.3 && snap.elapsed_s < 5);
        CHECK(snap.bytes_written > 0 && snap.total_bytes_written >= snap.bytes_written);
        live_checks++;
    }
    /* Let the recording play to its end: stopping before it leaves the replay deck playing its
     * last frames, which the next capture then starts on (a fast encoder gets here early). */
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    CHECK(marvin_capture_stop(s) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    CHECK(snap.stop_reason == MARVIN_STOP_USER || snap.stop_reason == MARVIN_STOP_END_OF_TAPE);
}

/* The file: pictures 1/50 s apart (deinterlaced PAL), FLAC as long as the video, the title.
 * The capture runs to the end of the recording at most, wherever the replay was. */
static void check_file(const char *path, const char *title, int64_t min_pictures)
{
    AVFormatContext *in = NULL;
    CHECK(avformat_open_input(&in, path, NULL, NULL) == 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    int vi = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    int ai = av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    CHECK(vi >= 0 && ai >= 0);
    CHECK(in->streams[ai]->codecpar->codec_id == AV_CODEC_ID_FLAC);
    CHECK(in->streams[vi]->codecpar->field_order == AV_FIELD_PROGRESSIVE);
    AVDictionaryEntry *t = av_dict_get(in->metadata, "title", NULL, 0);
    CHECK(t && strcmp(t->value, title) == 0);
    const AVCodec *c = avcodec_find_decoder(AV_CODEC_ID_FLAC);
    AVCodecContext *dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(dec, in->streams[ai]->codecpar);
    CHECK(avcodec_open2(dec, c, NULL) == 0);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    int64_t pictures = 0, samples = 0, last = 0;
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == vi) {
            pictures++;
            if (pkt->pts > last)
                last = pkt->pts;
        } else if (pkt->stream_index == ai) {
            CHECK(avcodec_send_packet(dec, pkt) == 0);
            while (avcodec_receive_frame(dec, fr) == 0) {
                samples += fr->nb_samples;
                av_frame_unref(fr);
            }
        }
        av_packet_unref(pkt);
    }
    double video_s = (last * av_q2d(in->streams[vi]->time_base)) + 0.02;
    double audio_s = (double)samples / in->streams[ai]->codecpar->sample_rate;
    printf("  %s: %lld pictures, %.3f s of video, %.3f s of audio\n", path, (long long)pictures, video_s, audio_s);
    CHECK(pictures >= min_pictures && pictures % 2 == 0);   /* two per DV frame */
    CHECK(fabs(video_s - pictures * 0.02) < 0.03);          /* 50 per second */
    CHECK(fabs(audio_s - video_s) <= 0.04 + 1e-6);          /* within a DV frame */
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&in);
}

static double est_bph(marvin_session_t *s, marvin_capture_opts_t *o)
{
    CHECK(marvin_set_output_hint(s, o) == MARVIN_OK);
    marvin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    CHECK(marvin_get_status(s, &st) == MARVIN_OK);
    return st.est_bytes_per_hour;
}

#define OPEN_DELAY_MS 800

static double now_ms(void)
{
#if defined(_WIN32)
    return (double)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
#endif
}

static marvin_status_snapshot_t status_of(marvin_session_t *s)
{
    marvin_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    CHECK(marvin_get_status(s, &snap) == MARVIN_OK);
    return snap;
}

static int64_t video_packets(const char *path)
{
    AVFormatContext *in = NULL;
    CHECK(avformat_open_input(&in, path, NULL, NULL) == 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    int vi = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    CHECK(vi >= 0);
    AVPacket *pkt = av_packet_alloc();
    int64_t n = 0;
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == vi)
            n++;
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
    return n;
}

/* A hardware encoder that is slow to open (NVIDIA's Media Foundation transform takes ~0.6 s) does
 * not hold up the capture: the engine's lazy file sink opens it on the writer thread at the first
 * video unit, the units that arrive meanwhile wait in the writer queue. MARVIN_HWENC_OPEN_DELAY_MS
 * makes the open take OPEN_DELAY_MS longer. */
static void test_open_delay(const char *trace)
{
    char delay[16];
    snprintf(delay, sizeof(delay), "%d", OPEN_DELAY_MS);
    marvin_test_setenv("MARVIN_HWENC_OPEN_DELAY_MS", delay);

    marvin_session_t *s = marvin_test_open_replay(trace);
    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(200);  /* a few frames, so the session knows it is DV */

    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "replay_hwenc_open");
    o.format_dv = MARVIN_FMT_DV_H264_MKV;
    o.deinterlace = MARVIN_DEINTERLACE_KEEP_FIELDS;  /* one picture per DV frame */
    remove("replay_hwenc_open.mkv");

    const double t0 = now_ms();
    CHECK(marvin_capture_start(s, &o, 1) == MARVIN_OK);
    marvin_status_snapshot_t snap;
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 5000, &snap);
    const double to_capturing = now_ms() - t0;
    printf("  CAPTURING after %.0f ms\n", to_capturing);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    /* the open (OPEN_DELAY_MS and more) is not in the way */
    CHECK(to_capturing < OPEN_DELAY_MS / 2);

    /* While the encoder opens, the worker goes on taking frames; the file has nothing yet. */
    uint64_t frames_during_open = 0;
    while (now_ms() - t0 < OPEN_DELAY_MS * 3 / 4) {
        snap = status_of(s);
        if (snap.state != MARVIN_STATE_CAPTURING)
            break;
        if (snap.total_bytes_written == 0 && snap.frames > frames_during_open)
            frames_during_open = snap.frames;
        marvin_test_sleep_ms(20);
    }
    printf("  %llu frames taken while the encoder was still opening\n",
           (unsigned long long)frames_during_open);
    CHECK(frames_during_open >= 5);     /* 25 per second for most of OPEN_DELAY_MS */

    /* to the end of the recording; every frame counted reaches the file */
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 15000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    printf("  ended: reason %d, %llu frames, %llu dropped, %llu write-dropped\n", (int)snap.stop_reason,
           (unsigned long long)snap.frames, (unsigned long long)snap.frames_dropped,
           (unsigned long long)snap.write_dropped);
    CHECK(snap.stop_reason == MARVIN_STOP_END_OF_TAPE);
    CHECK(snap.frames_dropped == 0 && snap.write_dropped == 0);
    CHECK(snap.frames > frames_during_open);
    const int64_t pictures = video_packets("replay_hwenc_open.mkv");
    printf("  replay_hwenc_open.mkv: %lld pictures\n", (long long)pictures);
    CHECK(pictures == (int64_t)snap.frames);

    marvin_close(s);
    marvin_test_setenv("MARVIN_HWENC_OPEN_DELAY_MS", "");
    remove("replay_hwenc_open.mkv");
    printf("  OK: a slow encoder open holds up neither the capture start nor the frames\n");
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *trace = argv[1];
    marvin_test_require_fixture(trace);
    int m = marvin_encoders_probe();
    const char *standin = NULL;
    if (!(m & MARVIN_ENC_H264)) {
        standin = "ffv1";
        marvin_test_setenv("MARVIN_HWENC_ENCODER", standin);
        m = marvin_encoders_probe();
    }
    CHECK(m & MARVIN_ENC_H264);
    CHECK(listed(MARVIN_KIND_DV, MARVIN_FMT_DV_H264_MKV));
    printf("replaying %s, encoder %s\n", trace, standin ? "ffv1 (standing in)" : "the system's");

    marvin_session_t *s = marvin_test_open_replay(trace);
    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(300);  /* a frame or two, so the session knows it is DV */

    /* deinterlaced, quality 23 */
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "replay_hwenc");
    snprintf(o.title, sizeof(o.title), "replay to H.264");
    o.format_dv = MARVIN_FMT_DV_H264_MKV;
    o.deinterlace = MARVIN_DEINTERLACE_DOUBLE_RATE;
    o.video_quality = 23;
    marvin_output_check_t chk;
    memset(&chk, 0, sizeof(chk));
    chk.size = sizeof(chk);
    CHECK(marvin_check_output(s, &o, &chk) == MARVIN_OK);
    CHECK(strstr(chk.first_path, "replay_hwenc.mkv") != NULL);
    capture(s, &o);
    check_file("replay_hwenc.mkv", "replay to H.264", 10);

    /* the time left follows the format settings */
    o.video_quality = 18;
    double q18 = est_bph(s, &o);
    o.video_quality = 30;
    double q30 = est_bph(s, &o);
    o.deinterlace = MARVIN_DEINTERLACE_KEEP_FIELDS;
    double q30f = est_bph(s, &o);
    printf("  estimates: %.2f GB/h at 18, %.2f at 30, %.2f at 30 keeping the fields\n", q18 / 1e9, q30 / 1e9,
           q30f / 1e9);
    CHECK(q18 > 2e9 && q18 < 8e9 && q30 < q18 && q30f < q30);
    o.format_dv = MARVIN_FMT_DV_RAW;
    CHECK(fabs(est_bph(s, &o) - 13e9) < 1e6);

    /* a caller built before the format settings: its old-size struct gets their defaults
     * (deinterlaced, 18) */
    unsigned char buf[sizeof(marvin_capture_opts_t) + 16];
    memset(buf, 0xAA, sizeof(buf));
    marvin_close(s);  /* a new session: the first capture ran the replay to the end of the recording */
    s = marvin_test_open_replay(trace);
    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(300);
    marvin_capture_opts_t *old = (marvin_capture_opts_t *)buf;
    old->size = (uint32_t)offsetof(marvin_capture_opts_t, deinterlace);
    marvin_capture_opts_defaults(old);
    snprintf(old->path, sizeof(old->path), "replay_hwenc_old");
    snprintf(old->title, sizeof(old->title), "old caller");
    old->format_dv = MARVIN_FMT_DV_HEVC_MKV;
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");  /* only the file is looked at */
    unpaced = 1;
    capture(s, old);
    unpaced = 0;
    marvin_test_setenv("MARVIN_REPLAY_FAST", "");
    check_file("replay_hwenc_old.mkv", "old caller", 2);

    marvin_close(s);
    test_open_delay(trace);

    /* an encoder that fails during the capture ends it with an error (MARVIN_HWENC_FAIL_AFTER is
     * read when the file is opened). A new session: the replay stopped at the end of the
     * recording. */
    s = marvin_test_open_replay(trace);
    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(300);
    marvin_test_setenv("MARVIN_HWENC_FAIL_AFTER", "4");
    o.format_dv = MARVIN_FMT_DV_H264_MKV;
    snprintf(o.path, sizeof(o.path), "replay_hwenc_fail");
    CHECK(marvin_capture_start(s, &o, 1) == MARVIN_OK);
    marvin_status_snapshot_t fs;
    marvin_test_wait_capture_end(s, 15000, &fs);
    marvin_test_setenv("MARVIN_HWENC_FAIL_AFTER", "");
    printf("  encoder failing: %s\n", fs.stop_text);
    CHECK(fs.state == MARVIN_STATE_READY);
    CHECK(fs.stop_reason == MARVIN_STOP_ERROR && marvin_stop_reason_abnormal(fs.stop_reason));
    CHECK(strstr(fs.stop_text, "video encoder failed") != NULL);

    /* writes that fail (a full or pulled drive, MARVIN_TEST_WRITE_FAIL_AFTER) end the capture with
     * WRITE_ERROR while it runs, not as a normal end */
    marvin_close(s);
    s = marvin_test_open_replay(trace);
    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(300);
    marvin_test_setenv("MARVIN_TEST_WRITE_FAIL_AFTER", "100000");
    snprintf(o.path, sizeof(o.path), "replay_hwenc_wfail");
    CHECK(marvin_capture_start(s, &o, 1) == MARVIN_OK);
    marvin_test_wait_capture_end(s, 15000, &fs);
    marvin_test_setenv("MARVIN_TEST_WRITE_FAIL_AFTER", "");
    printf("  writes failing: %s\n", fs.stop_text);
    CHECK(fs.state == MARVIN_STATE_READY);
    CHECK(fs.stop_reason == MARVIN_STOP_WRITE_ERROR);

    /* no encoder: refused up front, with the reason */
    marvin_test_setenv("MARVIN_HWENC_ENCODER", "no-such-encoder");
    CHECK(marvin_encoders_probe() == 0);
    CHECK(!listed(MARVIN_KIND_DV, MARVIN_FMT_DV_H264_MKV));
    o.format_dv = MARVIN_FMT_DV_H264_MKV;
    memset(&chk, 0, sizeof(chk));
    chk.size = sizeof(chk);
    CHECK(marvin_check_output(s, &o, &chk) == MARVIN_ERR_CODEC);
    CHECK(strstr(chk.message, "H.264") != NULL);
    CHECK(marvin_capture_start(s, &o, 1) == MARVIN_ERR_CODEC);
    marvin_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    marvin_get_status(s, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    printf("  refused without an encoder: %s\n", chk.message);

    marvin_close(s);
    CHECK(live_checks > 0);
    marvin_test_setenv("MARVIN_HWENC_ENCODER", standin ? standin : "");
    printf("test_replay_hwenc: ok\n");
    return 0;
}
