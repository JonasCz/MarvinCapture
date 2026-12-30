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
 * ctest: DV scene split end to end through marvin_api.h on the replay device (a dv image USB dump
 * built here from the frames of dv-pal.dv / dv-ntsc.dv, with their timecode and recording
 * date/time packs rewritten and a counter in each header block: dvusb_write.h), captured raw from
 * the start of the tape to its end with scene_split on.
 *
 * PAL tape, 92 frames:
 *   A  frames 0-27   timecode 10:00:00:00 on; frames 10 and 11 carry a stray timecode (never splits)
 *   B  frames 28-55  the timecode jumps to 02:00:00:00 (the recording date/time runs on)
 *   C  frames 56-83  the timecode runs on, the recording time jumps an hour (a camera that
 *                    paused and resumed)
 *   D  frames 84-91  the timecode jumps again, but only 8 frames (under a second): no file of its own
 * It must give exactly three files, A, B and C+D, each starting at the right frame, every frame of
 * the tape in them once, byte for byte (the replay drops the frame still being read at the end).
 *
 * NTSC tape, 40 frames: an NTSC drop-frame timecode running through a minute boundary (frames 00
 * and 01 skipped) is one recording: one file with every frame.
 *
 * Usage: test_replay_dv_scene <dv-pal.dv> <dv-ntsc.dv>
 */

#include "replay_test_util.h"
#include "dvusb_write.h"
#include "dv_subcode.h"

typedef struct {
    int h, m, s, f, df;     /* timecode */
    int day, mon, year;     /* recording date */
    int th, tm, ts;         /* recording time */
} meta_t;

static unsigned char bcd(int v) { return (unsigned char)(((v / 10) << 4) | (v % 10)); }

static unsigned char *read_whole_file(const char *path, long *out_len)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc((size_t)n);
    CHECK(buf && fread(buf, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *out_len = n;
    return buf;
}

/* Rewrites every copy of the timecode, recording date and recording time pack in a frame, marks
 * every frame as no REC START, and numbers it (a counter in the header block's reserved bytes). */
static void patch_frame(unsigned char *frame, size_t len, const meta_t *m, int number)
{
    int tc = 0, date = 0, time = 0;
    for (size_t s = 0; s < len / DV_SEQ_SIZE; s++) {
        for (unsigned b = 0; b < DV_SEQ_BLOCKS; b++) {
            unsigned char *blk = frame + s * DV_SEQ_SIZE + (size_t)b * DV_BLOCK_SIZE;
            int section = blk[0] >> 5;
            if (section == 1) {
                for (int i = 0; i < DV_SUBCODE_PACKS_PER_BLOCK; i++) {
                    unsigned char *p = blk + 6 + 8 * i;
                    if (p[0] != DV_PACK_TIMECODE)
                        continue;
                    p[1] = (unsigned char)((m->df ? 0x40 : 0) | bcd(m->f));
                    p[2] = bcd(m->s);
                    p[3] = bcd(m->m);
                    p[4] = bcd(m->h);
                    tc++;
                }
            } else if (section == 2) {
                for (int i = 0; i < DV_VAUX_PACKS_PER_BLOCK; i++) {
                    unsigned char *p = blk + 3 + 5 * i;
                    if (p[0] == DV_PACK_VAUX_REC_DATE) {
                        p[2] = bcd(m->day);
                        p[3] = bcd(m->mon);
                        p[4] = bcd(m->year % 100);
                        date++;
                    } else if (p[0] == DV_PACK_VAUX_REC_TIME) {
                        p[2] = bcd(m->ts);
                        p[3] = bcd(m->tm);
                        p[4] = bcd(m->th);
                        time++;
                    }
                }
            } else if (section == 3 && blk[3] == DV_PACK_AAUX_SOURCE_CTRL) {
                blk[5] |= 0x80;   /* REC ST is active low: not a recording start */
            }
        }
    }
    CHECK(tc > 0 && date > 0 && time > 0);   /* the source frames carry all three */
    frame[40] = (unsigned char)number;
    frame[41] = (unsigned char)(number >> 8);
    dv_frame_info_t info;
    CHECK(dv_subcode_parse_frame(frame, len, &info) == 0);
    CHECK(info.timecode.valid && info.timecode.hour == m->h && info.timecode.frame == m->f);
    CHECK(info.rec_date.valid && info.rec_date.year == m->year && info.rec_time.valid &&
          info.rec_time.hour == m->th);
}

static int frame_number(const unsigned char *frame) { return frame[40] | (frame[41] << 8); }

/* the timecode (PAL, 25 fps) n frames after h:m:s:f, no drop */
static void tc_add(meta_t *m, int n)
{
    long total = (((m->h * 60L + m->m) * 60 + m->s) * 25 + m->f) + n;
    m->f = (int)(total % 25);
    m->s = (int)(total / 25 % 60);
    m->m = (int)(total / 1500 % 60);
    m->h = (int)(total / 90000 % 24);
}

/* One more NTSC drop-frame step: frame numbers 00 and 01 are skipped at the start of every minute
 * but each tenth. */
static void tc_add_df(meta_t *m)
{
    if (++m->f < 30)
        return;
    m->f = 0;
    if (++m->s < 60)
        return;
    m->s = 0;
    if (++m->m >= 60) {
        m->m = 0;
        m->h = (m->h + 1) % 24;
    }
    if (m->m % 10)
        m->f = 2;
}

/* the recording time: base_h:00:00 and `frame` frames later */
static void set_time(meta_t *m, int base_h, int frame, int fps)
{
    long t = base_h * 3600L + frame / fps;
    m->ts = (int)(t % 60);
    m->tm = (int)(t / 60 % 60);
    m->th = (int)(t / 3600 % 24);
}

/* Writes the dump of n frames, looping over the source's, patched by meta[i]. tape gets the patched
 * frames (n * len bytes). */
static void write_tape(const char *dump, const unsigned char *src, long src_frames, size_t len, int n,
                       const meta_t *meta, unsigned char *tape)
{
    marvin_dvsynth_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.xfer_packets = 8;
    FILE *tf = NULL;
    marvin_dvsynth_t *w = dvusb_open(dump, &cfg, &tf);
    CHECK(w);
    for (int i = 0; i < n; i++) {
        unsigned char *fr = tape + (size_t)i * len;
        memcpy(fr, src + (size_t)(i % src_frames) * len, len);
        patch_frame(fr, len, &meta[i], i);
        CHECK(marvin_dvsynth_dv_frame(w, fr, len) == 0);
    }
    CHECK(dvusb_close(w, tf) == 0);
}

/* Captures the tape from its start to its end with the scene split on. */
static marvin_status_snapshot_t capture_tape(const char *dump, const char *name)
{
    marvin_session_t *s = marvin_test_open_replay(dump);
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, name, sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_RAW;
    opts.scene_split = 1;
    marvin_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    CHECK(marvin_deck(s, MARVIN_DECK_CMD_PLAY) == MARVIN_OK);
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 3000, &snap);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 20000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_END_OF_TAPE);
    CHECK(snap.frames_error == 0);
    marvin_close(s);
    return snap;
}

/* The file's frames are the tape's from frame `first` on, each once, byte for byte; returns how
 * many frames it holds. */
static long check_file(const char *path, const unsigned char *tape, size_t len, int first)
{
    long n = 0;
    unsigned char *f = read_whole_file(path, &n);
    CHECK(n > 0 && n % (long)len == 0);
    long frames = n / (long)len;
    for (long k = 0; k < frames; k++) {
        const unsigned char *got = f + (size_t)k * len;
        if (frame_number(got) != first + k || memcmp(got, tape + (size_t)(first + k) * len, len) != 0) {
            fprintf(stderr, "%s: frame %ld is tape frame %d, not %ld\n", path, k, frame_number(got),
                    first + k);
            exit(1);
        }
    }
    free(f);
    return frames;
}

static void test_pal(const unsigned char *src, long src_frames)
{
    enum { N = 92, B = 28, C = 56 };
    const size_t len = 144000;
    meta_t meta[N];
    meta_t m = { 10, 0, 0, 0, 0, 1, 1, 2026, 12, 0, 0 };
    for (int i = 0; i < N; i++) {
        if (i == B) {
            m.h = 2; m.m = 0; m.s = 0; m.f = 0;
        }
        set_time(&m, i < C ? 12 : 13, i, 25);   /* the recording time jumps an hour at C, the timecode runs on */
        if (i == C + 28) {   /* D */
            m.h = 7; m.m = 0; m.s = 0; m.f = 0;
        }
        meta[i] = m;
        if (i == 10 || i == 11) {            /* a stray timecode on two frames */
            meta[i].h = 5; meta[i].f = i - 10;
        }
        tc_add(&m, 1);
    }
    static unsigned char tape[(size_t)N * 144000];
    write_tape("dv_scene_pal.bin", src, src_frames, len, N, meta, tape);

    remove("dv_scene_pal-0001.dv");
    remove("dv_scene_pal-0002.dv");
    remove("dv_scene_pal-0003.dv");
    remove("dv_scene_pal-0004.dv");
    marvin_status_snapshot_t snap = capture_tape("dv_scene_pal.bin", "dv_scene_pal");
    printf("PAL: captured %llu frame(s)\n", (unsigned long long)snap.frames);
    CHECK(marvin_test_file_exists("dv_scene_pal-0001.dv") && marvin_test_file_exists("dv_scene_pal-0002.dv") &&
          marvin_test_file_exists("dv_scene_pal-0003.dv"));
    CHECK(!marvin_test_file_exists("dv_scene_pal-0004.dv"));
    long a = check_file("dv_scene_pal-0001.dv", tape, len, 0);
    long b = check_file("dv_scene_pal-0002.dv", tape, len, B);
    long c = check_file("dv_scene_pal-0003.dv", tape, len, C);
    printf("PAL: files of %ld, %ld and %ld frames\n", a, b, c);
    CHECK_EQ_I(a, B);       /* the cut at the first frame of B, not 5 frames late */
    CHECK_EQ_I(b, C - B);   /* the cut at the first frame of C */
    CHECK(c == N - C || c == N - C - 1);   /* C with D's 8 frames merged in */
    printf("OK: PAL scene split at the timecode jump and the date jump, not at the stray timecode\n");
}

static void test_ntsc_drop_frame(const unsigned char *src, long src_frames)
{
    enum { N = 40 };
    const size_t len = 120000;
    meta_t meta[N];
    meta_t m = { 0, 0, 59, 20, 1, 1, 1, 2026, 12, 0, 0 };   /* 00:00:59;20, through 00:01:00;02 */
    for (int i = 0; i < N; i++) {
        set_time(&m, 12, i, 30);
        meta[i] = m;
        tc_add_df(&m);
    }
    static unsigned char tape[(size_t)N * 120000];
    write_tape("dv_scene_ntsc.bin", src, src_frames, len, N, meta, tape);

    remove("dv_scene_ntsc-0001.dv");
    remove("dv_scene_ntsc-0002.dv");
    marvin_status_snapshot_t snap = capture_tape("dv_scene_ntsc.bin", "dv_scene_ntsc");
    printf("NTSC: captured %llu frame(s)\n", (unsigned long long)snap.frames);
    CHECK(marvin_test_file_exists("dv_scene_ntsc-0001.dv"));
    CHECK(!marvin_test_file_exists("dv_scene_ntsc-0002.dv"));
    long n = check_file("dv_scene_ntsc-0001.dv", tape, len, 0);
    CHECK(n == N || n == N - 1);
    printf("OK: NTSC drop-frame timecode through a minute boundary is one file of %ld frames\n", n);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    marvin_test_require_fixture(argv[1]);
    marvin_test_require_fixture(argv[2]);
    marvin_test_setenv("MARVIN_REPLAY_PLAY_WAITS_CAPTURE", "1");

    long pal_len = 0, ntsc_len = 0;
    unsigned char *pal = read_whole_file(argv[1], &pal_len);
    unsigned char *ntsc = read_whole_file(argv[2], &ntsc_len);
    CHECK(pal_len % 144000 == 0 && (pal[3] & 0x80));
    CHECK(ntsc_len % 120000 == 0 && !(ntsc[3] & 0x80));
    test_pal(pal, pal_len / 144000);
    test_ntsc_drop_frame(ntsc, ntsc_len / 120000);
    free(pal);
    free(ntsc);
    return 0;
}
