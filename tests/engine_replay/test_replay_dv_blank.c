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
 * ctest: DV frames with a black picture and no sound count as no signal (dv_blank.h),
 * captured end to end through pin_api.h on the replay device:
 *   - PAL, 2 s of black and silence, PAL (dvusb-pal-black-pal.bin) as raw .dv: the files
 *     hold the 28 content frames and no black one; while the black runs the status says
 *     no signal and shows no timecode;
 *   - only black and silence (dvusb-black.bin): no file is written.
 *
 * Usage: test_replay_dv_blank <data dir>
 */

#include "replay_test_util.h"

#include "../../src/engine/dv_blank.h"

#define PAL_FRAME 144000

/* Plays the tape from its start and captures it to its end; after wait_ms it is stopped (a
 * capture still waiting for its first frame). *nosig_seen: the status said "capturing, no
 * signal, no timecode" at some point after content had arrived; *stopped_by_test: it had to be
 * stopped. */
static pin_status_snapshot_t capture_tape(const char *dump, const pin_capture_opts_t *opts,
                                          int wait_ms, int *nosig_seen, int *stopped_by_test)
{
    pin_session_t *s = pin_test_open_replay(dump);
    pin_test_prepare_dv(s);
    pin_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.size = sizeof(snap);
    CHECK(pin_deck(s, PIN_DECK_CMD_REW) == PIN_OK);
    int stopped = 0;
    for (int i = 0; i < 300 && !stopped; i++) {
        pin_test_sleep_ms(20);
        pin_get_status(s, &snap);
        stopped = snap.deck == PIN_DECK_STOPPED;
    }
    CHECK(stopped);
    CHECK(pin_deck(s, PIN_DECK_CMD_PLAY) == PIN_OK);
    CHECK(pin_capture_start(s, opts, 1) == PIN_OK);
    *nosig_seen = 0;
    *stopped_by_test = 0;
    int content_seen = 0;
    /* (the API shows a capture that waits for its first frame as capturing) */
    pin_test_wait_state(s, PIN_STATE_CAPTURING, PIN_STATE_ERROR, 3000, &snap);
    CHECK(snap.state == PIN_STATE_CAPTURING);
    for (int waited = 0; waited < wait_ms; waited += 10) {
        pin_get_status(s, &snap);
        if (snap.state == PIN_STATE_CAPTURING && snap.signal && snap.frames > 0)
            content_seen = 1;
        if (content_seen && snap.state == PIN_STATE_CAPTURING && !snap.signal && !snap.timecode[0])
            *nosig_seen = 1;
        if (snap.state == PIN_STATE_READY || snap.state == PIN_STATE_ERROR)
            break;
        pin_test_sleep_ms(10);
    }
    if (snap.state == PIN_STATE_CAPTURING) {
        *stopped_by_test = 1;
        CHECK(snap.frames == 0 && snap.bytes_written == 0);
        CHECK(!snap.signal && !snap.timecode[0]);
        pin_capture_stop(s);
        pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 3000, &snap);
    }
    printf("state %d, captured %llu frame(s), stop reason %d, no video %d, last file '%s'\n",
           (int)snap.state, (unsigned long long)snap.frames, (int)snap.stop_reason, snap.stop_no_video,
           snap.current_file);
    CHECK(snap.state == PIN_STATE_READY);
    pin_close(s);
    return snap;
}

/* The raw DV frames of name, name-0002, ... : how many, and how many black+silent. */
static void count_files(const char *base, long *frames, long *blank)
{
    *frames = 0;
    *blank = 0;
    unsigned char *buf = malloc(PAL_FRAME);
    CHECK(buf);
    for (int i = 1; i < 10; i++) {
        char path[256];
        if (i == 1)
            snprintf(path, sizeof(path), "%s.dv", base);
        else
            snprintf(path, sizeof(path), "%s-%04d.dv", base, i);
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;
        long n = 0;
        while (fread(buf, 1, PAL_FRAME, f) == PAL_FRAME) {
            n++;
            *blank += dv_blank_check(buf, PAL_FRAME, NULL);
        }
        fclose(f);
        printf("  %s: %ld frame(s)\n", path, n);
        *frames += n;
    }
    free(buf);
}

static void remove_files(const char *base)
{
    for (int i = 1; i < 10; i++) {
        char path[256];
        if (i == 1)
            snprintf(path, sizeof(path), "%s.dv", base);
        else
            snprintf(path, sizeof(path), "%s-%04d.dv", base, i);
        remove(path);
    }
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    char mid[4096], black[4096];
    snprintf(mid, sizeof(mid), "%s/dvusb-pal-black-pal.bin", argv[1]);
    snprintf(black, sizeof(black), "%s/dvusb-black.bin", argv[1]);
    pin_test_require_fixture(mid);
    pin_test_require_fixture(black);

    /* 1. content, black, content: only the content is written */
    remove_files("blank_mid");
    pin_capture_opts_t opts;
    pin_capture_opts_defaults(&opts);
    strncpy(opts.path, "blank_mid", sizeof(opts.path) - 1);
    opts.format_dv = PIN_FMT_DV_RAW;
    int nosig = 0, stopped = 0;
    pin_status_snapshot_t snap = capture_tape(mid, &opts, 20000, &nosig, &stopped);
    CHECK(!stopped);
    CHECK_EQ_I(snap.stop_reason, PIN_STOP_END_OF_TAPE);
    long frames, blank;
    count_files("blank_mid", &frames, &blank);
    printf("files: %ld frame(s), %ld black\n", frames, blank);
    CHECK(blank == 0);
    CHECK(frames == 28);
    CHECK(nosig);
    printf("OK: black and silence in the middle is not written, the status says no signal\n");

    /* 2. only black and silence: no file */
    remove_files("blank_all");
    pin_capture_opts_defaults(&opts);
    strncpy(opts.path, "blank_all", sizeof(opts.path) - 1);
    opts.format_dv = PIN_FMT_DV_RAW;
    /* the replay ends after 2 s; the capture waits for its first frame, which never comes
     * (with a deck it started itself it gives up after the no-signal timeout, dv_tick(): the
     * replay has neither) */
    snap = capture_tape(black, &opts, 4000, &nosig, &stopped);
    CHECK(stopped);
    CHECK(snap.stop_no_video);
    count_files("blank_all", &frames, &blank);
    CHECK(frames == 0);
    CHECK(!pin_test_file_exists("blank_all.dv"));
    CHECK(snap.frames == 0);
    printf("OK: a tape of black and silence writes no file\n");
    return 0;
}
