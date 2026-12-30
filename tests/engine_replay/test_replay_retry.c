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
 * ctest: a capture with retry (marvin_capture_opts_t.retry) goes through the retry engine
 * (marvin_retry.h) without changing what reaches the file: the replay device has no deck to wind,
 * so with the test seam MARVIN_TEST_RETRY_REPLAY the engine holds frames back, holds a damaged
 * section until it is let go (the window, or the end of the capture) and releases everything in
 * order. The file and the frame counts must be the same as without retry, for
 *   - a dv image USB dump with losses (error frames, a held section),
 *   - an HDV transport stream (GOP slots, the continuity counter fix: one read, no change),
 * and the status must say the capture retries (retry_on) and, after it, how many sections.
 *
 * Usage: test_replay_retry <dvusb-pal.bin> <hdv.ts>
 */

#include "replay_test_util.h"

static long file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static int same_files(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb;
    long at = 0;
    while (same) {
        int ca = fgetc(fa), cb = fgetc(fb);
        if (ca != cb) {
            same = 0;
            printf("first difference at byte %ld (packet %ld, byte %ld): %02x vs %02x\n", at,
                   at / 188, at % 188, ca, cb);
        }
        if (ca == EOF || cb == EOF) break;
        at++;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

/* One capture of the whole replay, from its start to its end (END_OF_TAPE). */
static void capture(const char *src, int kind_hdv, int retry, const char *base,
                    marvin_status_snapshot_t *end, int *saw_retry_on)
{
    marvin_test_setenv("MARVIN_TEST_RETRY_REPLAY", retry ? "1" : "");
    /* unpaced replay (and a 0.1 s rewind) for the run without retry, and for every run's rewind;
     * the retry run is paced again before PLAY: the capture would be over before the poll saw retry_on */
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");
    marvin_session_t *s = marvin_test_open_replay(src);
    marvin_test_prepare_dv(s);
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_REW), MARVIN_OK);
    int stopped = 0;
    for (int i = 0; i < 300 && !stopped; i++) {
        marvin_test_sleep_ms(20);
        marvin_get_status(s, &snap);
        stopped = snap.deck == MARVIN_DECK_STOPPED;
    }
    CHECK(stopped);
    if (retry)
        marvin_test_setenv("MARVIN_REPLAY_FAST", "");
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_PLAY), MARVIN_OK);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "%s", base);
    o.format_dv = MARVIN_FMT_DV_RAW;
    o.format_hdv = MARVIN_FMT_HDV_TS;
    o.retry = retry;
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    *saw_retry_on = 0;
    for (int i = 0; i < 3000; i++) {
        marvin_test_sleep_ms(20);
        marvin_get_status(s, &snap);
        if (snap.retry_on)
            *saw_retry_on = 1;
        if (snap.stop_reason != MARVIN_STOP_NONE && snap.state == MARVIN_STATE_READY)
            break;
    }
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_END_OF_TAPE);
    memset(end, 0, sizeof(*end));
    end->size = sizeof(*end);
    CHECK_EQ_I(marvin_get_capture_end_status(s, end), MARVIN_OK);
    marvin_close(s);
    (void)kind_hdv;
}

static void compare(const char *src, int hdv, const char *ext)
{
    char a[64], b[64];
    snprintf(a, sizeof(a), "rt_off.%s", ext);
    snprintf(b, sizeof(b), "rt_on.%s", ext);
    remove(a);
    remove(b);
    marvin_status_snapshot_t off, on;
    int r_off = 0, r_on = 0;
    capture(src, hdv, 0, "rt_off", &off, &r_off);
    capture(src, hdv, 1, "rt_on", &on, &r_on);
    printf("%s: without retry %ld bytes, %llu frames, %llu with error, %llu dropped\n", ext,
           file_size(a), (unsigned long long)off.frames, (unsigned long long)off.frames_error,
           (unsigned long long)off.frames_dropped);
    printf("%s: with retry    %ld bytes, %llu frames, %llu with error, %llu dropped, %llu sections\n",
           ext, file_size(b), (unsigned long long)on.frames, (unsigned long long)on.frames_error,
           (unsigned long long)on.frames_dropped, (unsigned long long)on.retry_sections);
    CHECK(!r_off);
    CHECK(r_on);
    CHECK(file_size(a) > 0);
    int same = same_files(a, b);
    if (!same) {
        printf("kept %s and %s\n", a, b);
        CHECK(same);
    }
    CHECK_EQ_I(on.frames, off.frames);
    CHECK_EQ_I(on.frames_error, off.frames_error);
    CHECK_EQ_I(on.frames_error_video, off.frames_error_video);
    CHECK_EQ_I(on.frames_error_audio, off.frames_error_audio);
    CHECK_EQ_I(on.frames_dropped, off.frames_dropped);
    CHECK_EQ_I(on.retry_mended, 0);
    remove(a);
    remove(b);
    printf("OK: %s through the retry engine is the same file\n", ext);
}

/* The output file fails while the tape held for a retry goes into it: what is left is saved raw beside it. */
static void rescue(const char *src)
{
    remove("rt_bad-0001.mov");
    remove("rt_bad-0001-rest.m2t");
    marvin_test_setenv("MARVIN_TEST_RETRY_REPLAY", "1");
    marvin_test_setenv("MARVIN_TEST_RETRY_DAMAGE", "0.1-0.2");
    marvin_test_setenv("MARVIN_TEST_WRITE_FAIL_AFTER", "300000");
    marvin_test_setenv("MARVIN_TEST_WRITER_QUEUE", "2000000");  /* or all of it is queued before the file fails */
    marvin_test_setenv("MARVIN_REPLAY_FAST", "");
    marvin_session_t *s = marvin_test_open_replay(src);
    marvin_test_prepare_dv(s);
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_PLAY), MARVIN_OK);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "rt_bad");
    o.format_hdv = MARVIN_FMT_HDV_MOV;
    o.retry = 1;
    o.retry_mode = MARVIN_RETRY_WHOLE_TAPE;
    o.retry_ignore_s = 0;
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    for (int i = 0; i < 3000; i++) {
        marvin_test_sleep_ms(20);
        marvin_get_status(s, &snap);
        if (snap.stop_reason != MARVIN_STOP_NONE && snap.state == MARVIN_STATE_READY)
            break;
    }
    printf("rescue: %s\n", snap.stop_text);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_WRITE_ERROR);
    CHECK(strstr(snap.stop_text, "-rest.m2t") != NULL);
    CHECK(file_size("rt_bad-0001-rest.m2t") > 100000);
    marvin_close(s);
    marvin_test_setenv("MARVIN_TEST_RETRY_DAMAGE", "");
    marvin_test_setenv("MARVIN_TEST_WRITE_FAIL_AFTER", "");
    marvin_test_setenv("MARVIN_TEST_WRITER_QUEUE", "");
    remove("rt_bad-0001.mov");
    remove("rt_bad-0001-rest.m2t");
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    marvin_test_require_fixture(argv[1]);
    marvin_test_require_fixture(argv[2]);
    compare(argv[1], 0, "dv");
    compare(argv[2], 1, "m2t");
    rescue(argv[2]);
    marvin_test_setenv("MARVIN_TEST_RETRY_REPLAY", "");
    marvin_test_setenv("MARVIN_REPLAY_FAST", "");
    return 0;
}
