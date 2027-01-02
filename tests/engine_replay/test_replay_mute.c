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
 * ctest: muted sound (src/engine/marvin_mute.h) in the status of a capture. Frames of dv-pal.dv, and MP2 frames of an HDV
 * stream, are silenced in the middle: they count as frames with an audio error, and only they; the files as they are have none.
 *
 * Usage: test_replay_mute <dv-pal.dv> <hdv-repair.ts>
 */

#include "replay_test_util.h"

#define TS 188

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

static void write_file(const char *path, const unsigned char *d, long n)
{
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(d, 1, (size_t)n, f) == (size_t)n);
    CHECK(fclose(f) == 0);
}

static marvin_status_snapshot_t capture(const char *src, const char *base)
{
    marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "400");
    marvin_session_t *s = marvin_test_open_replay(src);
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, base, sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_RAW;
    opts.format_hdv = MARVIN_FMT_HDV_TS;
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);
    marvin_status_snapshot_t snap;
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 3000, &snap);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 20000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    marvin_status_snapshot_t end;
    memset(&end, 0, sizeof(end));
    end.size = sizeof(end);
    CHECK(marvin_get_capture_end_status(s, &end) == MARVIN_OK);
    marvin_close(s);
    printf("%s: %llu frames, %llu with errors: %llu video, %llu audio; clip %llu\n", src, (unsigned long long)end.frames,
           (unsigned long long)end.frames_error, (unsigned long long)end.frames_error_video,
           (unsigned long long)end.frames_error_audio, (unsigned long long)end.clip_frames_error);
    return end;
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    marvin_test_require_fixture(argv[1]);
    marvin_test_require_fixture(argv[2]);
    long n = 0;

    unsigned char *d = read_whole_file(argv[1], &n);
    marvin_status_snapshot_t e = capture(argv[1], "mute_dv_clean");
    CHECK(e.frames_error == 0);
    for (long k = 15; k < 30; k++)
        for (int s = 0; s < 12; s++)
            for (int j = 0; j < 9; j++)
                memset(d + k * 144000 + s * 12000 + (6 + j * 16) * 80 + 8, 0, 72);
    write_file("mute_dv_src.dv", d, n);
    e = capture("mute_dv_src.dv", "mute_dv");
    CHECK(e.frames_error == 15 && e.frames_error_audio == 15 && e.frames_error_video == 0 && e.clip_frames_error == 15);
    free(d);

    d = read_whole_file(argv[2], &n);
    e = capture(argv[2], "mute_hdv_clean");
    CHECK(e.frames_error == 0);
    /* MP2 frames 100 to 149 (24 ms each, 1.2 s: 30 pictures at 25 fps): nothing allocated in them, that is silence */
    long frame = -1, left = 0;
    for (long i = 0; i + TS <= n; i += TS) {
        unsigned char *p = d + i;
        if ((((p[1] & 0x1F) << 8) | p[2]) != 0x814 || !(p[3] & 0x10))
            continue;
        long o = (p[3] & 0x20) ? 5 + p[4] : 4;
        if (p[1] & 0x40)
            o += 9 + p[o + 8];
        for (; o < TS; o++) {
            static int head;
            static const int br[16] = { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0 };
            if (!left) {
                CHECK(p[o] == 0xFF);
                frame++;
                left = 4;
                head = 1;
            }
            if (head && left == 2) {
                left = 144 * br[p[o] >> 4] / 48 - 2;
                head = 0;
            } else if (!head && frame >= 100 && frame < 150) {
                static long at, of = -1;
                at = of == frame ? at + 1 : 0;
                of = frame;
                if (at >= 1)    /* (byte 3 is of the header) */
                    p[o] = 0;
            }
            left--;
        }
    }
    CHECK(frame > 200);
    write_file("mute_hdv_src.ts", d, n);
    e = capture("mute_hdv_src.ts", "mute_hdv");
    CHECK(e.frames_error >= 29 && e.frames_error <= 33 && e.frames_error_audio == e.frames_error && e.frames_error_video == 0);
    free(d);
    printf("test_replay_mute passed\n");
    return 0;
}
