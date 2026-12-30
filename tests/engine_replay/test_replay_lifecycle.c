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
 * ctest: the session's command handling and how a capture ends, on the replay device:
 *   - commands in a row are not lost: a stop right after a start ends that capture (one
 *     CAPTURE_ENDED), a second start while one runs is refused, a deck command while a capture
 *     runs or before an input is up is refused;
 *   - a file a cut cannot open (MARVIN_TEST_OPEN_FAIL inside a FAT32 size cut) ends the capture
 *     with WRITE_ERROR and the session in ERROR, CAPTURE_ENDED before ERROR, no hang;
 *   - a failed close with a long non-ASCII file name: the status' stop_text keeps the whole
 *     "could not be written completely" sentence as valid UTF-8, the event names the whole file;
 *   - a dv image USB dump that ends by itself: END_OF_TAPE, the file has the dump's frames;
 *   - a script cancelled (Ctrl-C) whose capture then fails to close exits 4, not 130;
 *   - a capture stopped while it waits for its first frame (no timeout there): at once READY, stop
 *     reason USER, no video, no file; the no-signal time counts from the capture's start;
 *   - marvin_enumerate() lists the replay device with serial "REPLAY"; marvin_check_output() finds no
 *     collision for a free name (free space known, first path), and one once the file exists;
 *   - the queue overflows as the last file is finished (the units held for a scene cut go out
 *     together, onto a slow drive): the capture ends with DISK_SLOW.
 *
 * Usage: test_replay_lifecycle <dv-pal.dv> <dvusb-pal.bin>
 */

#include "replay_test_util.h"

typedef struct {
    int ended, errors, scenes;
    int ended_before_error;
    int ended_reason;
    char ended_text[MARVIN_PATH_MAX];
} events_t;

static void drain(marvin_session_t *s, events_t *e)
{
    marvin_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.size = sizeof(ev);
    while (marvin_poll_event(s, &ev)) {
        if (ev.kind == MARVIN_EVT_CAPTURE_ENDED) {
            e->ended++;
            e->ended_reason = ev.a;
            snprintf(e->ended_text, sizeof(e->ended_text), "%s", ev.text);
        } else if (ev.kind == MARVIN_EVT_ERROR) {
            if (e->ended && !e->errors)
                e->ended_before_error = 1;
            e->errors++;
        } else if (ev.kind == MARVIN_EVT_SCENE) {
            e->scenes++;
        }
        ev.size = sizeof(ev);
    }
}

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

static int valid_utf8(const char *t)
{
    for (const unsigned char *p = (const unsigned char *)t; *p;) {
        int len = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
        if (!len)
            return 0;
        for (int k = 1; k < len; k++)
            if ((p[k] & 0xC0) != 0x80)
                return 0;
        p += len;
    }
    return 1;
}

/* Waits until the capture has ended on its own (stop_reason set) and the session left it. */
static void wait_end(marvin_session_t *s, marvin_status_snapshot_t *snap, events_t *e)
{
    for (int waited = 0; waited < 15000; waited += 20) {
        drain(s, e);
        marvin_get_status(s, snap);
        if (snap->stop_reason != MARVIN_STOP_NONE && snap->state != MARVIN_STATE_CAPTURING &&
            snap->state != MARVIN_STATE_STOPPING)
            break;
        marvin_test_sleep_ms(20);
    }
    drain(s, e);
}

static void test_commands(const char *dv)
{
    marvin_session_t *s = marvin_test_open_replay(dv);
    /* no input up yet: nothing to send a deck command with */
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_PLAY), MARVIN_ERR_STATE);
    marvin_test_prepare_dv(s);

    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "lc_quick");
    o.format_dv = MARVIN_FMT_DV_RAW;
    events_t e = { 0 };
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };

    /* start, then at once a second start and a stop: the second start is refused, the stop
     * ends the first capture (not lost behind it, not dropping it) */
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_ERR_STATE);
    CHECK_EQ_I(marvin_capture_stop(s), MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, -1, 5000, &snap);
    for (int i = 0; i < 50 && !e.ended; i++) {
        drain(s, &e);
        marvin_test_sleep_ms(20);
    }
    CHECK_EQ_I(e.ended, 1);
    CHECK_EQ_I(snap.state, MARVIN_STATE_READY);

    /* while a capture runs, a deck command other than Stop is refused */
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 3000, &snap);
    CHECK_EQ_I(snap.state, MARVIN_STATE_CAPTURING);
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_FF), MARVIN_ERR_STATE);
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_ERR_STATE);
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_STOP), MARVIN_OK);  /* ends the capture */
    marvin_test_wait_state(s, MARVIN_STATE_READY, -1, 5000, &snap);
    CHECK_EQ_I(snap.state, MARVIN_STATE_READY);
    marvin_close(s);
    remove("lc_quick.dv");
    printf("OK: commands in a row: none lost, a second start and a deck command refused\n");
}

/* A size cut's next file cannot be opened: the capture ends there, the session in ERROR. */
static void test_open_fail(const char *dv)
{
    remove("lc_openfail.dv");
    remove("lc_openfail-0002.dv");
    marvin_test_setenv("MARVIN_TEST_FAT32_LIMIT", "2000000");
    marvin_test_setenv("MARVIN_TEST_OPEN_FAIL", "2");
    marvin_session_t *s = marvin_test_open_replay(dv);
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "lc_openfail");
    o.format_dv = MARVIN_FMT_DV_RAW;
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    events_t e = { 0 };
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    wait_end(s, &snap, &e);
    printf("open fail: state %d, stop %d \"%s\"\n", (int)snap.state, (int)snap.stop_reason, snap.stop_text);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_WRITE_ERROR);
    CHECK_EQ_I(snap.state, MARVIN_STATE_ERROR);
    CHECK_EQ_I(e.ended, 1);
    CHECK(e.ended_before_error);
    CHECK_EQ_I(e.scenes, 0);
    CHECK(file_size("lc_openfail.dv") > 0);
    CHECK(!marvin_test_file_exists("lc_openfail-0002.dv"));
    marvin_close(s);
    marvin_test_setenv("MARVIN_TEST_FAT32_LIMIT", "");
    marvin_test_setenv("MARVIN_TEST_OPEN_FAIL", "");
    remove("lc_openfail.dv");
    printf("OK: a cut that cannot open its file ends the capture (WRITE_ERROR, ERROR)\n");
}

/* A failed close of a file with a long non-ASCII name: the reason stays whole. */
static void test_long_name(const char *dv)
{
    char base[400] = "lc_";
    for (int i = 0; i < 90; i++)
        strcat(base, "\xc3\xa9");          /* 180 bytes of "é" (names stop at 200) */
    char file[420];
    snprintf(file, sizeof(file), "%s.dv", base);
    remove(file);
    marvin_test_setenv("MARVIN_TEST_CLOSE_FAIL", "1");
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");  /* only how the capture ends is looked at */
    marvin_session_t *s = marvin_test_open_replay(dv);
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "%s", base);
    o.format_dv = MARVIN_FMT_DV_RAW;
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    events_t e = { 0 };
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    wait_end(s, &snap, &e);
    printf("long name: %s\n", snap.stop_text);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_WRITE_ERROR);
    CHECK(valid_utf8(snap.stop_text));
    CHECK(strstr(snap.stop_text, " could not be written completely: ") != NULL);
    CHECK(snap.stop_text[strlen(snap.stop_text) - 1] == '.');
    CHECK(strstr(e.ended_text, file) != NULL);      /* the event has the whole name */
    marvin_close(s);
    marvin_test_setenv("MARVIN_TEST_CLOSE_FAIL", "");
    marvin_test_setenv("MARVIN_REPLAY_FAST", "");
    remove(file);
    printf("OK: a long file name keeps the failure sentence whole\n");
}

/* A raw dump, ending by itself: END_OF_TAPE, and a file. */
static void test_end_of_tape(const char *dump)
{
    remove("lc_pass.dv");
    marvin_test_setenv("MARVIN_REPLAY_FAST", "1");  /* no real-time pacing; the rewind takes 0.1 s, not 2 s */
    marvin_session_t *s = marvin_test_open_replay(dump);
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
    CHECK_EQ_I(marvin_deck(s, MARVIN_DECK_CMD_PLAY), MARVIN_OK);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "lc_pass");
    o.format_dv = MARVIN_FMT_DV_RAW;
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    events_t e = { 0 };
    wait_end(s, &snap, &e);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_END_OF_TAPE);
    long a = file_size("lc_pass.dv");
    printf("end of tape: %ld bytes\n", a);
    CHECK(a > 0 && a % 144000 == 0);
    marvin_close(s);
    marvin_test_setenv("MARVIN_REPLAY_FAST", "");
    remove("lc_pass.dv");
    printf("OK: a raw dump ends by itself\n");
}

/* The last units overflow the queue as the file is finished (the units held back for a scene
 * cut go out together, onto a slow drive): the capture ends with DISK_SLOW. */
static void test_disk_slow_at_end(const char *dv)
{
    remove("lc_slow.dv");
    /* a drive that keeps up with one frame at a time, behind a queue of two frames */
    marvin_test_setenv("MARVIN_TEST_SINK_DELAY_MS", "25");
    marvin_test_setenv("MARVIN_TEST_WRITER_QUEUE", "300000");
    marvin_session_t *s = marvin_test_open_replay(dv);
    marvin_test_prepare_dv(s);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "lc_slow");
    o.format_dv = MARVIN_FMT_DV_RAW;
    o.scene_split = 1;
    CHECK_EQ_I(marvin_capture_start(s, &o, 1), MARVIN_OK);
    events_t e = { 0 };
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    wait_end(s, &snap, &e);
    printf("disk slow: stop %d, \"%s\", %s\n", (int)snap.stop_reason, snap.stop_text,
           snap.current_file);
    CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_DISK_SLOW);
    marvin_close(s);
    marvin_test_setenv("MARVIN_TEST_SINK_DELAY_MS", "");
    marvin_test_setenv("MARVIN_TEST_WRITER_QUEUE", "");
    remove("lc_slow-0001.dv");
    printf("OK: an overflow as the last file is finished ends the capture with DISK_SLOW\n");
}

/* Ctrl-C, then the capture's file cannot be closed completely: exit 4, not 130. */
static void test_cancel_then_close_fail(const char *dv)
{
    remove("lc_script.dv");
    marvin_test_setenv("MARVIN_TEST_CLOSE_FAIL", "1");
    marvin_session_t *s = marvin_test_open_replay(dv);
    marvin_test_prepare_dv(s);
    const char *argv[] = { "--capture", "lc_script.dv", "--wait", "wallclock=01:00:00" };
    marvin_script_t *sc = NULL;
    char err[256] = "";
    CHECK_EQ_I(marvin_script_parse(4, argv, &sc, err, sizeof(err)), MARVIN_OK);
    CHECK_EQ_I(marvin_script_run(s, sc), MARVIN_OK);
    marvin_script_free(sc);
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 5000, &snap);
    CHECK_EQ_I(snap.state, MARVIN_STATE_CAPTURING);  /* the cancel comes while it runs */
    CHECK_EQ_I(marvin_script_cancel(s), MARVIN_OK);
    int done = 0, code = -1;
    for (int waited = 0; waited < 30000 && !done; waited += 20) {
        marvin_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.size = sizeof(ev);
        while (marvin_poll_event(s, &ev)) {
            if (ev.kind == MARVIN_EVT_DONE) {
                done = 1;
                code = ev.a;
                printf("script: exit %d (%s)\n", code, ev.text);
            }
            ev.size = sizeof(ev);
        }
        if (!done)
            marvin_test_sleep_ms(20);
    }
    CHECK(done);
    CHECK_EQ_I(code, 4);
    marvin_close(s);
    marvin_test_setenv("MARVIN_TEST_CLOSE_FAIL", "");
    remove("lc_script.dv");
    printf("OK: Ctrl-C and a failed close: exit 4\n");
}

/* Stop while the capture waits for its first frame (the replay holds the first byte back for
 * 60 s): the API shows it as capturing, the stop takes effect at once, no file. The no-signal
 * time counts from the capture's start, not from the session's (the status line once said
 * "no signal 14s" right after PLAY: the bring-up and the wait before the capture). */
static void test_stop_waiting(const char *dv)
{
    marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "60000");
    marvin_session_t *s = marvin_test_open_replay(dv);
    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(1500);  /* the session idles without a signal before the capture starts */
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, "stop_waiting_cap", sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_RAW;
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);

    marvin_status_snapshot_t snap;
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, -1, 3000, &snap);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    marvin_test_sleep_ms(500); /* still waiting for the first frame */
    marvin_get_status(s, &snap);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    CHECK_EQ_I(snap.frames, 0);
    CHECK(!snap.signal);
    printf("waiting: no signal for %.2f s\n", snap.idle_s);
    CHECK(snap.idle_s >= 0.3 && snap.idle_s < 1.2);   /* since the start (~0.5 s), not the open (~2 s) */
    char line[256];
    marvin_format_status_line(&snap, line, sizeof(line));
    printf("status: %s\n", line);
    CHECK(strstr(line, "(no signal 0s)") || strstr(line, "(no signal 1s)"));

    CHECK(marvin_capture_stop(s) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 3000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    CHECK(snap.stop_reason == MARVIN_STOP_USER);
    CHECK(snap.stop_no_video);
    CHECK(snap.stop_text[0] != 0);
    printf("stop text: %s\n", snap.stop_text);
    CHECK(!marvin_test_file_exists("stop_waiting_cap.dv"));
    CHECK(!marvin_test_file_exists("stop_waiting_cap"));

    marvin_close(s);
    marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "");
    printf("OK: stopped while waiting for the first frame\n");
}

/* marvin_enumerate() marks the replay device (serial "REPLAY", unlike a real 1394 GUID);
 * marvin_check_output(): free name, then a collision. */
static void test_check_output(const char *dv)
{
    remove("check_output_test.dv");
    marvin_session_t *s = marvin_test_open_replay(dv);

    marvin_device_info_t devs[16];
    for (int i = 0; i < 16; i++) { memset(&devs[i], 0, sizeof(devs[i])); devs[i].size = sizeof(devs[i]); }
    int n = marvin_enumerate(devs, 16);
    int found_replay = 0;
    for (int i = 0; i < n && i < 16; i++) {
        if (strncmp(devs[i].id, "replay:", 7) == 0) {
            found_replay = 1;
            CHECK(strcmp(devs[i].serial, "REPLAY") == 0);
        }
    }
    CHECK(found_replay);

    marvin_test_prepare_dv(s);
    marvin_test_sleep_ms(200); /* let a frame or two flow so stream_kind settles to DV */
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, "check_output_test", sizeof(opts.path) - 1);
    opts.format_dv = MARVIN_FMT_DV_RAW;

    marvin_output_check_t chk;
    memset(&chk, 0, sizeof(chk));
    chk.size = sizeof(chk);
    CHECK(marvin_check_output(s, &opts, &chk) == MARVIN_OK);
    CHECK(!chk.collision);
    CHECK(chk.free_bytes > 0);
    CHECK(strcmp(chk.first_path, "check_output_test.dv") == 0);

    FILE *f = fopen("check_output_test.dv", "wb");   /* now create that exact file and check again */
    CHECK(f);
    fputc('x', f);
    fclose(f);
    memset(&chk, 0, sizeof(chk));
    chk.size = sizeof(chk);
    CHECK(marvin_check_output(s, &opts, &chk) == MARVIN_OK);
    CHECK(chk.collision);
    CHECK(chk.message[0] != '\0');
    marvin_close(s);
    remove("check_output_test.dv");
    printf("OK: replay device serial, no collision on a free name, a collision on an existing file\n");
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    marvin_test_require_fixture(argv[1]);
    marvin_test_require_fixture(argv[2]);
    test_commands(argv[1]);
    test_stop_waiting(argv[1]);
    test_check_output(argv[1]);
    test_open_fail(argv[1]);
    test_long_name(argv[2]);
    test_end_of_tape(argv[2]);
    test_cancel_then_close_fail(argv[1]);
    test_disk_slow_at_end(argv[2]);
    return 0;
}
