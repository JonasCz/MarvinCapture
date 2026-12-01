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
 * ctest: a hardware encoder that is slow to open (NVIDIA's Media Foundation transform takes
 * ~0.6 s) does not hold up the capture. The session worker, which on hardware also reads the
 * USB stream, must not wait for the open: the engine's lazy file sink opens the encoder on the
 * writer thread at the first video unit, and the units that arrive meanwhile wait in the writer
 * queue. PIN_HWENC_OPEN_DELAY_MS (pin_hwenc.h) makes the open take OPEN_DELAY_MS longer; the test
 * checks that
 *   - the capture reaches CAPTURING without waiting for the open,
 *   - frames keep arriving while nothing is written yet (the open is still running),
 *   - no frame is lost: the file holds every frame the capture counted, none dropped.
 * FFV1 stands in for the encoder where the probe finds none (PIN_HWENC_ENCODER, tests only).
 *
 * Argument: the PAL DV recording to replay (dv-pal.dv, 50 frames, made at test time).
 */

#include "replay_test_util.h"

#include <libavformat/avformat.h>

#if !defined(_WIN32)
#include <time.h>
#endif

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

static pin_status_snapshot_t status(pin_session_t *s)
{
    pin_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    CHECK(pin_get_status(s, &snap) == PIN_OK);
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

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *trace = argv[1];
    pin_test_require_fixture(trace);
    int m = pin_encoders_probe();
    const char *standin = NULL;
    if (!(m & PIN_ENC_H264)) {
        standin = "ffv1";
        pin_test_setenv("PIN_HWENC_ENCODER", standin);
        m = pin_encoders_probe();
    }
    CHECK(m & PIN_ENC_H264);
    char delay[16];
    snprintf(delay, sizeof(delay), "%d", OPEN_DELAY_MS);
    pin_test_setenv("PIN_HWENC_OPEN_DELAY_MS", delay);
    printf("replaying %s, encoder %s, opening %d ms slower\n", trace,
           standin ? "ffv1 (standing in)" : "the system's", OPEN_DELAY_MS);

    pin_session_t *s = pin_test_open_replay(trace);
    pin_test_prepare_dv(s);
    pin_test_sleep_ms(200);     /* a few frames, so the session knows it is DV */

    pin_capture_opts_t o;
    pin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "replay_hwenc_open");
    o.format_dv = PIN_FMT_DV_H264_MKV;
    o.deinterlace = PIN_DEINTERLACE_KEEP_FIELDS;    /* one picture per DV frame */
    remove("replay_hwenc_open.mkv");

    const double t0 = now_ms();
    CHECK(pin_capture_start(s, &o, 1) == PIN_OK);
    pin_status_snapshot_t snap;
    pin_test_wait_state(s, PIN_STATE_CAPTURING, PIN_STATE_ERROR, 5000, &snap);
    const double to_capturing = now_ms() - t0;
    printf("  CAPTURING after %.0f ms\n", to_capturing);
    CHECK(snap.state == PIN_STATE_CAPTURING);
    /* the open (OPEN_DELAY_MS and more) is not in the way */
    CHECK(to_capturing < OPEN_DELAY_MS / 2);

    /* While the encoder opens, the worker goes on taking frames; the file has nothing yet. */
    uint64_t frames_during_open = 0;
    while (now_ms() - t0 < OPEN_DELAY_MS * 3 / 4) {
        snap = status(s);
        if (snap.state != PIN_STATE_CAPTURING)
            break;
        if (snap.total_bytes_written == 0 && snap.frames > frames_during_open)
            frames_during_open = snap.frames;
        pin_test_sleep_ms(20);
    }
    printf("  %llu frames taken while the encoder was still opening\n",
           (unsigned long long)frames_during_open);
    CHECK(frames_during_open >= 5);     /* 25 per second for most of OPEN_DELAY_MS */

    /* to the end of the recording; every frame counted reaches the file */
    pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 15000, &snap);
    CHECK(snap.state == PIN_STATE_READY);
    printf("  ended: reason %d, %llu frames, %llu dropped, %llu write-dropped\n", (int)snap.stop_reason,
           (unsigned long long)snap.frames, (unsigned long long)snap.frames_dropped,
           (unsigned long long)snap.write_dropped);
    CHECK(snap.stop_reason == PIN_STOP_END_OF_TAPE);
    CHECK(snap.frames_dropped == 0 && snap.write_dropped == 0);
    CHECK(snap.frames > frames_during_open);
    const int64_t pictures = video_packets("replay_hwenc_open.mkv");
    printf("  replay_hwenc_open.mkv: %lld pictures\n", (long long)pictures);
    CHECK(pictures == (int64_t)snap.frames);

    pin_close(s);
    remove("replay_hwenc_open.mkv");
    printf("PASS\n");
    return 0;
}
