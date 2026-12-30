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
 * ctest: a DV tape whose format changes, captured end to end through marvin_api.h on the
 * replay device (dv image USB dumps of fixtures back to back, tests/make_fixtures.cmake),
 * from the tape's start to its end, no scene split:
 *   - PAL then NTSC as raw .dv: two files, "name.dv" with every PAL frame and
 *     "name-0002.dv" with the NTSC frames from the first one (the replay drops the frame
 *     still being read at the end of the file), each byte for byte the fixture's, no
 *     frame padded or counted with an error;
 *   - 48 kHz then 32 kHz audio as DV AVI: two AVIs, the second's audio track at 32 kHz
 *     (libavformat reads both, with every frame);
 *   - a short PAL dump as DV AVI and as DV MOV: libavformat opens both, DV video and the
 *     requested title, frames demux; a DV stream without audio into DV AVI fails fast with
 *     "carries no audio" instead of a file without sound.
 *
 * Usage: test_replay_mixed_dv <data dir>
 */

#include "replay_test_util.h"

#include <libavformat/avformat.h>

typedef struct {
    unsigned char *data;
    long len;
} file_t;

static file_t read_file(const char *path)
{
    file_t b = { NULL, 0 };
    FILE *f = fopen(path, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    b.len = ftell(f);
    fseek(f, 0, SEEK_SET);
    b.data = malloc((size_t)b.len + 1);
    CHECK(b.data);
    CHECK(fread(b.data, 1, (size_t)b.len, f) == (size_t)b.len);
    fclose(f);
    return b;
}

/* Plays the tape from its start (the replay winds back in 2 s, then PLAY and the capture start;
 * MARVIN_REPLAY_PLAY_WAITS_CAPTURE holds the tape after PLAY until the capture is asked for, so it gets
 * the first frame however late this thread posts the start) and captures it to its end; returns the
 * final status. */
static marvin_status_snapshot_t capture_tape(const char *dump, const marvin_capture_opts_t *opts)
{
    marvin_session_t *s = marvin_test_open_replay(dump);
    marvin_test_prepare_dv(s);
    marvin_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    CHECK(marvin_deck(s, MARVIN_DECK_CMD_REW) == MARVIN_OK);
    int stopped = 0;
    for (int i = 0; i < 300 && !stopped; i++) {
        marvin_test_sleep_ms(20);
        marvin_get_status(s, &snap);
        stopped = snap.deck == MARVIN_DECK_STOPPED;
    }
    CHECK(stopped);
    CHECK(marvin_deck(s, MARVIN_DECK_CMD_PLAY) == MARVIN_OK);
    CHECK(marvin_capture_start(s, opts, 1) == MARVIN_OK);
    marvin_test_wait_capture_end(s, 20000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_END_OF_TAPE);
    printf("captured %llu frame(s), %llu with errors; last file %s\n", (unsigned long long)snap.frames,
           (unsigned long long)snap.frames_error, snap.current_file);
    marvin_close(s);
    return snap;
}

/* video frames and the audio sample rate of an AVI, read with libavformat */
static void probe(const char *path, int *frames, int *rate, int *height)
{
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, path, NULL, NULL) >= 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);
    int v = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    int a = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    CHECK(v >= 0 && a >= 0);
    *rate = fc->streams[a]->codecpar->sample_rate;
    *height = fc->streams[v]->codecpar->height;
    AVPacket *pkt = av_packet_alloc();
    *frames = 0;
    while (av_read_frame(fc, pkt) >= 0) {
        if (pkt->stream_index == v)
            (*frames)++;
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fc);
}

static void capture_container(const char *trace_path, marvin_format_t fmt, const char *out_path,
                         const char *title)
{
    marvin_session_t *s = marvin_test_open_replay(trace_path);
    marvin_test_prepare_dv(s);

    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, out_path, sizeof(opts.path) - 1);
    strncpy(opts.title, title, sizeof(opts.title) - 1);
    opts.format_dv = fmt;
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);

    marvin_status_snapshot_t snap;
    /* the dump ends by itself within a second; stop it if it does not */
    if (marvin_test_wait_capture_end(s, 3000, &snap) != MARVIN_STATE_READY) {
        CHECK(marvin_capture_stop(s) == MARVIN_OK);
        marvin_test_wait_state(s, MARVIN_STATE_READY, -1, 3000, &snap);
    }
    CHECK(snap.state == MARVIN_STATE_READY);
    marvin_close(s);
}

static void check_container(const char *path, const char *expect_title)
{
    AVFormatContext *fc = NULL;
    CHECK(avformat_open_input(&fc, path, NULL, NULL) >= 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);

    int vidx = -1, aidx = -1;
    for (unsigned i = 0; i < fc->nb_streams; i++) {
        AVCodecParameters *cp = fc->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO) vidx = (int)i;
        else if (cp->codec_type == AVMEDIA_TYPE_AUDIO) aidx = (int)i;
    }
    CHECK(vidx >= 0);
    CHECK_EQ_I(fc->streams[vidx]->codecpar->codec_id, AV_CODEC_ID_DVVIDEO);
    printf("%s: %u stream(s), video idx %d, audio idx %d\n", path, fc->nb_streams, vidx, aidx);

    AVDictionaryEntry *t = av_dict_get(fc->metadata, "title", NULL, 0);
    CHECK(t && strcmp(t->value, expect_title) == 0);

    /* At least one video frame actually demuxes. */
    AVPacket *pkt = av_packet_alloc();
    int64_t vframes = 0;
    while (av_read_frame(fc, pkt) >= 0) {
        if (pkt->stream_index == vidx) vframes++;
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fc);
    CHECK(vframes > 0);
    printf("OK: %s (%lld video frame(s), title \"%s\")\n", path, (long long)vframes, expect_title);
}

/* A DV stream without audio (every audio DIF block blanked) into DV AVI: the capture fails fast
 * with an error that says so, instead of writing a file without sound. */
static void capture_without_audio(const char *dv_path)
{
    FILE *in = fopen(dv_path, "rb");
    FILE *out = fopen("mixed_noaudio_src.dv", "wb");
    CHECK(in && out);
    uint8_t blk[80];
    while (fread(blk, 1, sizeof(blk), in) == sizeof(blk)) {
        if ((blk[0] & 0xE0) == 0x60)
            memset(blk + 3, 0xFF, 77);   /* no AAUX packs: the demuxer finds no audio */
        fwrite(blk, 1, sizeof(blk), out);
    }
    fclose(in);
    fclose(out);

    /* the audio check needs the tape to go on while the capture runs: real-time pacing here */
    marvin_test_setenv("MARVIN_REPLAY_FAST", "0");
    marvin_session_t *s = marvin_test_open_replay("mixed_noaudio_src.dv");
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, "mixed_noaudio", sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_AVI;
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);
    marvin_status_snapshot_t snap;
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 3000, &snap);
    marvin_test_sleep_ms(300);
    marvin_test_wait_state(s, MARVIN_STATE_READY, -1, 5000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    CHECK(marvin_get_capture_end_status(s, &snap) == MARVIN_OK);
    printf("no audio: stop reason %d: %s\n", (int)snap.stop_reason, snap.stop_text);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_ERROR);
    CHECK(marvin_stop_reason_abnormal(snap.stop_reason));
    CHECK(strstr(snap.stop_text, "carries no audio") != NULL);
    /* the kept frames are a finished file: no "written completely" sentence */
    CHECK(strstr(snap.stop_text, "could not be written") == NULL);
    marvin_close(s);
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");
}

int main(int argc, char **argv)
{
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1"); /* no real-time pacing: nothing here looks at it */
    CHECK(argc == 2);
    char pal_ntsc[4096], audio[4096], pal_path[4096], ntsc_path[4096];
    snprintf(pal_ntsc, sizeof(pal_ntsc), "%s/dvusb-pal-ntsc.bin", argv[1]);
    snprintf(audio, sizeof(audio), "%s/dvusb-pal-48k-32k.bin", argv[1]);
    snprintf(pal_path, sizeof(pal_path), "%s/dv-pal.dv", argv[1]);
    snprintf(ntsc_path, sizeof(ntsc_path), "%s/dv-ntsc.dv", argv[1]);
    marvin_test_require_fixture(pal_ntsc);
    marvin_test_require_fixture(audio);

    /* 0. a short PAL dump to DV AVI and DV MOV, and a DV stream without audio */
    char pal_dump[4096];
    snprintf(pal_dump, sizeof(pal_dump), "%s/dvusb-pal.bin", argv[1]);
    marvin_test_require_fixture(pal_dump);
    marvin_test_require_fixture(pal_path);
    capture_without_audio(pal_path);
    capture_container(pal_dump, MARVIN_FMT_DV_AVI, "dv_fmt_test_avi", "marvin-core replay AVI test");
    check_container("dv_fmt_test_avi.avi", "marvin-core replay AVI test");
    capture_container(pal_dump, MARVIN_FMT_DV_MOV, "dv_fmt_test_mov", "marvin-core replay MOV test");
    check_container("dv_fmt_test_mov.mov", "marvin-core replay MOV test");
    printf("OK: DV AVI and DV MOV open with libavformat, title kept; no audio fails fast\n");

    marvin_test_setenv("MARVIN_REPLAY_PLAY_WAITS_CAPTURE", "1");

    /* 1. PAL -> NTSC, raw DV: a new file at the first NTSC frame */
    remove("mixed_std.dv");
    remove("mixed_std-0002.dv");
    remove("mixed_std-0003.dv");
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, "mixed_std", sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_RAW;
    marvin_status_snapshot_t snap = capture_tape(pal_ntsc, &opts);
    CHECK(snap.frames_error == 0);                       /* no frame padded to the wrong size */
    CHECK(strcmp(snap.current_file, "mixed_std-0002.dv") == 0);
    CHECK(!marvin_test_file_exists("mixed_std-0003.dv"));
    file_t pal = read_file(pal_path), ntsc = read_file(ntsc_path);
    file_t f1 = read_file("mixed_std.dv"), f2 = read_file("mixed_std-0002.dv");
    printf("files: %ld PAL frame(s), %ld NTSC frame(s)\n", f1.len / 144000, f2.len / 120000);
    CHECK(f1.len == pal.len && !memcmp(f1.data, pal.data, (size_t)pal.len));     /* every PAL frame */
    /* every NTSC frame, the tape's last one too (it ends with the dump) */
    CHECK(f2.len == ntsc.len && !memcmp(f2.data, ntsc.data, (size_t)f2.len));
    printf("OK: PAL -> NTSC gives two raw DV files, each frame at its own size\n");

    /* 2. 48 kHz -> 32 kHz, DV AVI: the audio track is fixed at open, so a new file */
    remove("mixed_audio.avi");
    remove("mixed_audio-0002.avi");
    remove("mixed_audio-0003.avi");
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, "mixed_audio", sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_AVI;
    snap = capture_tape(audio, &opts);
    CHECK(snap.frames_error == 0);
    CHECK(marvin_test_file_exists("mixed_audio.avi") && marvin_test_file_exists("mixed_audio-0002.avi"));
    CHECK(!marvin_test_file_exists("mixed_audio-0003.avi"));
    int n1, r1, h1, n2, r2, h2;
    probe("mixed_audio.avi", &n1, &r1, &h1);
    probe("mixed_audio-0002.avi", &n2, &r2, &h2);
    printf("AVIs: %d frames at %d Hz, %d frames at %d Hz\n", n1, r1, n2, r2);
    CHECK(n1 == 50 && r1 == 48000 && h1 == 576);
    CHECK(n2 == 14 && r2 == 32000 && h2 == 576);   /* with the tape's last frame */
    printf("OK: 48 -> 32 kHz gives two DV AVIs with their own audio rate\n");

    free(pal.data);
    free(ntsc.data);
    free(f1.data);
    free(f2.data);
    return 0;
}
