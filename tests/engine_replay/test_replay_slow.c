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
 * ctest: a tape played at half speed (every DV frame twice, dv_slow.h) captured with
 * marvin_capture_opts_t.slow_play: the file has every frame once with its video unchanged, with and without
 * the retry engine; without the option it has them all twice; and a tape played at normal speed is
 * captured as without the option.
 *
 * Usage: test_replay_slow <dv-pal.dv>
 */

#include "replay_test_util.h"
#include <stdlib.h>
#include <string.h>

#define FRAME 144000

static uint8_t *read_all(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)*n + 1);
    CHECK(b && fread(b, 1, (size_t)*n, f) == (size_t)*n);
    fclose(f);
    return b;
}

static int same_video(const uint8_t *a, const uint8_t *b)
{
    for (int o = 0; o < FRAME; o += 80) {
        int k = o / 80 % 150;
        if (k >= 6 && (k - 6) % 16 && memcmp(a + o, b + o, 80) != 0)
            return 0;
    }
    return 1;
}

static void capture(const char *src, int dbl, int retry, const char *base, marvin_status_snapshot_t *end)
{
    marvin_test_setenv("MARVIN_TEST_RETRY_REPLAY", retry ? "1" : "");
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");
    marvin_test_setenv("MARVIN_REPLAY_PLAY_WAITS_CAPTURE", "1");
    marvin_session_t *s = marvin_test_open_replay(src);
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "%s", base);
    o.format_dv = MARVIN_FMT_DV_RAW;
    o.slow_play = dbl;
    o.retry = retry;
    marvin_status_snapshot_t st = { .size = sizeof(st) };
    marvin_status_t rc = MARVIN_ERR_STATE;
    for (int i = 0; i < 200 && (rc = marvin_capture_start(s, &o, 1)) != MARVIN_OK; i++)
        marvin_test_sleep_ms(20);
    CHECK_EQ_I(rc, MARVIN_OK);
    for (int i = 0; i < 3000; i++) {
        marvin_test_sleep_ms(10);
        marvin_get_status(s, &st);
        if (st.stop_reason != MARVIN_STOP_NONE && st.state == MARVIN_STATE_READY)
            break;
    }
    CHECK_EQ_I(st.stop_reason, MARVIN_STOP_END_OF_TAPE);
    memset(end, 0, sizeof(*end));
    end->size = sizeof(*end);
    CHECK_EQ_I(marvin_get_capture_end_status(s, end), MARVIN_OK);
    marvin_close(s);
}

/* The file has the tape's n frames, each `times` times. */
static void check_file(const char *path, const uint8_t *tape, long n, int times)
{
    long len;
    uint8_t *b = read_all(path, &len);
    printf("%s: %ld frames of %ld\n", path, len / FRAME, n * times);
    CHECK_EQ_I(len, n * times * FRAME);
    for (long i = 0; i < n * times; i++)
        CHECK(same_video(b + i * FRAME, tape + i / times * FRAME));
    free(b);
    remove(path);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 1;
    FILE *probe = fopen(argv[1], "rb");
    if (!probe) {
        printf("SKIP: no %s\n", argv[1]);
        return 0;
    }
    fclose(probe);
    long len;
    uint8_t *tape = read_all(argv[1], &len);
    long n = len / FRAME;
    FILE *f = fopen("half_in.dv", "wb");
    CHECK(f != NULL);
    for (long i = 0; i < n; i++) {
        fwrite(tape + i * FRAME, FRAME, 1, f);
        fwrite(tape + i * FRAME, FRAME, 1, f);
    }
    fclose(f);

    marvin_status_snapshot_t e;
    capture("half_in.dv", 1, 0, "half_a", &e);
    CHECK_EQ_I(e.frames, n);
    CHECK_EQ_I(e.frames_error, 0);
    CHECK_EQ_I(e.frames_dropped, 0);
    CHECK(e.stop_captured_s > n / 25.0 - 0.05 && e.stop_captured_s < n / 25.0 + 0.05);
    check_file("half_a.dv", tape, n, 1);
    capture("half_in.dv", 1, 1, "half_b", &e);
    CHECK_EQ_I(e.frames_error, 0);
    check_file("half_b.dv", tape, n, 1);
    capture("half_in.dv", 0, 0, "half_c", &e);
    check_file("half_c.dv", tape, n, 2);
    capture(argv[1], 1, 0, "half_d", &e);
    CHECK_EQ_I(e.frames_error, 0);
    check_file("half_d.dv", tape, n, 1);
    remove("half_in.dv");
    free(tape);
    printf("half speed: all passed\n");
    return 0;
}
