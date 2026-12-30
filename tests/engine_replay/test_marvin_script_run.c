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
 * ctest: the command-line sequencer (marvin_script_parse / marvin_script_run /
 * marvin_script_cancel, docs/cli.md) against the replay device: a capture closed
 * by a duration wait, STEP and DONE events, an existing target without
 * --overwrite, "--capture -" streaming to a redirected stdout (equal to the .dv sink) and a closed pipe (exit 4), an analog script on the
 * replay device failing with exit code 2, and Ctrl-C (cancel) finalising an
 * open capture with exit code 130.
 *
 * Usage: test_marvin_script_run <trace_file>
 */

#include "replay_test_util.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#define PIPE(fds) _pipe(fds, 1 << 16, _O_BINARY)
#define DUP _dup
#define DUP2 _dup2
#define CLOSE _close
#define OPEN_NEW(path) _open(path, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, 0600)
#else
#include <fcntl.h>
#include <unistd.h>
#define PIPE(fds) pipe(fds)
#define DUP dup
#define DUP2 dup2
#define CLOSE close
#define OPEN_NEW(path) open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600)
#endif

typedef struct {
    int done;
    int code;
    char text[MARVIN_PATH_MAX];
    int steps[16];
    int nsteps;
    char step_text[16][MARVIN_PATH_MAX];
    int no_video_events;            /* MARVIN_EVT_NO_VIDEO seen */
    char no_video_text[MARVIN_PATH_MAX];
    int file_events;                /* MARVIN_EVT_FILE_OPENED / _CLOSED seen */
    int ext_warnings;               /* "the file name's extension does not suit ..." log lines */
    char ext_warning[MARVIN_PATH_MAX]; /* the last of them */
} outcome_t;

static marvin_script_t *parse(const char *const *argv, int argc)
{
    marvin_script_t *sc = NULL;
    char err[256] = "";
    marvin_status_t st = marvin_script_parse(argc, argv, &sc, err, sizeof(err));
    if (st != MARVIN_OK) {
        fprintf(stderr, "parse failed: %s\n", err);
        exit(1);
    }
    return sc;
}
#define PARSE(...) parse((const char *const[]){ __VA_ARGS__ }, (int)(sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *)))

/* Drains events until DONE (or timeout_ms). */
static void wait_done(marvin_session_t *s, outcome_t *o, int timeout_ms)
{
    memset(o, 0, sizeof(*o));
    for (int waited = 0; waited < timeout_ms && !o->done; waited += 20) {
        marvin_event_t ev;
        ev.size = sizeof(ev);
        while (marvin_poll_event(s, &ev)) {
            if (ev.kind == MARVIN_EVT_STEP && o->nsteps < 16) {
                o->steps[o->nsteps] = ev.a;
                snprintf(o->step_text[o->nsteps], sizeof(o->step_text[0]), "%s", ev.text);
                o->nsteps++;
            } else if (ev.kind == MARVIN_EVT_NO_VIDEO) {
                o->no_video_events++;
                snprintf(o->no_video_text, sizeof(o->no_video_text), "%s", ev.text);
            } else if (ev.kind == MARVIN_EVT_FILE_OPENED || ev.kind == MARVIN_EVT_FILE_CLOSED) {
                o->file_events++;
            } else if (ev.kind == MARVIN_EVT_DONE) {
                o->done = 1;
                o->code = ev.a;
                snprintf(o->text, sizeof(o->text), "%s", ev.text);
            }
            ev.size = sizeof(ev);
        }
        /* the core's log lines (process-wide queue) */
        ev.size = sizeof(ev);
        while (marvin_poll_event(NULL, &ev)) {
            if (ev.kind == MARVIN_EVT_LOG && strstr(ev.text, "extension does not suit")) {
                o->ext_warnings++;
                snprintf(o->ext_warning, sizeof(o->ext_warning), "%s", ev.text);
            }
            ev.size = sizeof(ev);
        }
        if (!o->done)
            marvin_test_sleep_ms(20);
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

static int files_equal_prefix(const char *a, const char *b, long n)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    if (!fa || !fb) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return 0;
    }
    int same = 1;
    for (long i = 0; i < n && same; i++) {
        int ca = fgetc(fa), cb = fgetc(fb);
        same = ca == cb && ca != EOF;
    }
    fclose(fa);
    fclose(fb);
    return same;
}

/* Replays the trace in a fresh session (a replay plays its file once) with
 * "--capture - --wait wallclock=00:00:02" and fd 1 pointed at `path`; returns the file's size.
 * The capture ends by itself at the end of the file. */
static long stdout_run(const char *trace, const char *path)
{
    marvin_session_t *rs = marvin_test_open_replay(trace);
    int fd = OPEN_NEW(path);
    CHECK(fd >= 0);
    int saved = DUP(1);
    CHECK(saved >= 0);
    fflush(stdout);
    CHECK(DUP2(fd, 1) >= 0);
    CLOSE(fd);
    marvin_script_t *sc = PARSE("--capture", "-", "--wait", "wallclock=00:00:02");
    CHECK(marvin_script_run(rs, sc) == MARVIN_OK);
    marvin_script_free(sc);
    outcome_t o;
    wait_done(rs, &o, 30000);
    fflush(stdout);
    CHECK(DUP2(saved, 1) >= 0);
    CLOSE(saved);
    if (!o.done || o.code != 0)
        fprintf(stderr, "stdout run: done %d code %d: %s\n", o.done, o.code, o.text);
    CHECK(o.done && o.code == 0);
    marvin_close(rs);
    return file_size(path);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *trace = argv[1];
    marvin_test_require_fixture(trace);
    remove("script_a.dv");
    remove("script_b.dv");
    remove("script_c.dv");

    /* a fresh session, never brought up: the runner brings up the DV input itself */
    marvin_session_t *s = marvin_test_open_replay(trace);
    outcome_t o;

    /* 1. capture, closed by the duration wait and by the end of the script */
    marvin_script_t *sc = PARSE("--capture", "script_a.dv", "--wait", "captured=00:00:00:05");
    CHECK(marvin_script_needs_session(sc));
    CHECK_EQ_I(marvin_script_step_count(sc), 2);
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    CHECK(marvin_script_run(s, sc) == MARVIN_ERR_STATE); /* one at a time */
    marvin_script_free(sc);                         /* the running script has its own copy */
    wait_done(s, &o, 30000);
    CHECK(o.done);
    if (o.code != 0)
        fprintf(stderr, "DONE %d: %s\n", o.code, o.text);
    CHECK_EQ_I(o.code, 0);
    CHECK_EQ_I(o.nsteps, 2);
    CHECK_EQ_I(o.steps[0], 0);
    CHECK_EQ_I(o.steps[1], 1);
    CHECK(strcmp(o.step_text[0], "capture script_a.dv") == 0);
    CHECK(strcmp(o.step_text[1], "wait-any captured=00:00:00:05") == 0);
    CHECK(file_size("script_a.dv") >= 0);
    marvin_status_snapshot_t snap = { .size = sizeof(snap) };
    marvin_get_status(s, &snap);
    CHECK_EQ_I(snap.state, MARVIN_STATE_READY); /* the capture was finalised */
    CHECK(snap.stop_reason == MARVIN_STOP_USER || snap.stop_reason == MARVIN_STOP_END_OF_TAPE);
    CHECK_EQ_I(o.ext_warnings, 0);   /* .dv suits DV */
    printf("OK: --capture script_a.dv --wait captured=00:00:00:05 (%ld bytes)\n", file_size("script_a.dv"));

    /* 1b. an extension the arriving kind has no format for warns, naming that kind (DV), once the
     * kind is known: the first frame is held back, so the capture waits for it at first (visible
     * as CAPTURING, the kind still unknown) */
    {
        marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "300");
        marvin_session_t *ws = marvin_test_open_replay(trace);
        remove("script_w.dv");
        sc = PARSE("--capture", "script_w.m2t", "--wait", "captured=00:00:00:05");
        CHECK(marvin_script_run(ws, sc) == MARVIN_OK);
        marvin_script_free(sc);
        wait_done(ws, &o, 30000);
        marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "");
        CHECK(o.done && o.code == 0);
        CHECK_EQ_I(o.ext_warnings, 1);
        CHECK(strstr(o.ext_warning, "does not suit DV video") && strstr(o.ext_warning, "(.dv)"));
        CHECK(file_size("script_w.dv") > 0);
        printf("OK: --capture script_w.m2t of DV: %s", o.ext_warning);
        marvin_close(ws);
        remove("script_w.dv");
    }

    /* 2. the same name again: an error without --overwrite, fine with it */
    sc = PARSE("--capture", "script_a.dv", "--wait", "wallclock=00:00:00:10");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    wait_done(s, &o, 30000);
    CHECK(o.done);
    CHECK_EQ_I(o.code, 1);
    CHECK(strstr(o.text, "script_a.dv") && strstr(o.text, "--overwrite"));
    printf("OK: existing file without --overwrite: exit 1 (%s)\n", o.text);

    /* ... and found before the first step runs, so an earlier step (a tape command on
     * a real deck) is not started for nothing */
    remove("script_pre.dv");
    sc = PARSE("--capture", "script_pre.dv", "--wait", "wallclock=00:00:00:10", "--capture", "script_a.dv",
               "--wait", "wallclock=00:00:00:10");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    wait_done(s, &o, 30000);
    CHECK(o.done);
    CHECK_EQ_I(o.code, 1);
    CHECK_EQ_I(o.nsteps, 0);
    CHECK(file_size("script_pre.dv") < 0);
    printf("OK: existing file is found before any step runs\n");

    /* a replay plays its file once and then sits stopped, so a capture that must see video
     * gets a fresh session (a capture on a stopped tape gets none: see 8.) */
    marvin_close(s);
    s = marvin_test_open_replay(trace);
    sc = PARSE("--overwrite", "--capture", "script_a.dv", "--wait", "captured=00:00:00:05");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    wait_done(s, &o, 30000);
    if (o.code != 0)
        fprintf(stderr, "DONE %d: %s\n", o.code, o.text);
    CHECK(o.done && o.code == 0);
    printf("OK: --overwrite\n");

    /* 3. two captures in a row: the next --capture closes the previous one. The replay has played
     * out by the second, so that one gets no video, leaves no file and makes the exit code 5 */
    marvin_close(s);
    s = marvin_test_open_replay(trace);
    sc = PARSE("--capture", "script_b.dv", "--wait", "wallclock=00:00:01", "--capture", "script_c.dv", "--wait",
               "wallclock=00:00:00:10");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    wait_done(s, &o, 30000);
    CHECK(o.done);
    CHECK_EQ_I(o.code, 5);
    CHECK_EQ_I(o.nsteps, 4);
    CHECK(file_size("script_b.dv") > 0 && file_size("script_c.dv") < 0);
    printf("OK: two captures in one script (the second without video: exit 5, no file)\n");

    /* 4. no-op wait (no deck movement asked for) and signal: the replay has a signal */
    sc = PARSE("--wait", "signal=00:00:00:05");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    wait_done(s, &o, 30000);
    CHECK(o.done && o.code == 0);
    printf("OK: --wait signal\n");

    /* 5. --capture - : the stream goes to the process's stdout (redirected to a file here,
     * with dup2 on fd 1: the core writes to whatever the process's stdout is). Replaying the
     * same trace to a file with the .dv sink gives the same bytes. */
    {
        /* both runs must see the replay's first frame: the replay plays from the moment the
         * session opens, so on a loaded machine a capture asked for a moment later missed frame
         * 0 in one run and not the other. Hold the first byte until the capture is open. */
        marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "300");
        /* the two runs are separate sessions: the file one runs alongside the stdout one */
        marvin_session_t *rs = marvin_test_open_replay(trace);
        remove("script_ref.dv");
        sc = PARSE("--capture", "script_ref.dv", "--wait", "wallclock=00:00:02");
        CHECK(marvin_script_run(rs, sc) == MARVIN_OK);
        marvin_script_free(sc);
        long n1 = stdout_run(trace, "stream1.dv");
        CHECK(n1 > 0);
        CHECK_EQ_I(n1 % (12 * 12000), 0);   /* whole PAL frames */
        wait_done(rs, &o, 30000);
        CHECK(o.done && o.code == 0);
        marvin_close(rs);
        marvin_test_setenv("MARVIN_REPLAY_HOLD_MS", "");
        long nr = file_size("script_ref.dv");
        CHECK_EQ_I(n1, nr);
        CHECK(files_equal_prefix("stream1.dv", "script_ref.dv", nr));
        printf("OK: --capture - : %ld bytes, identical to the .dv sink\n", n1);
        remove("stream1.dv");
        remove("script_ref.dv");
    }

    /* 5b. the reading program exits: the capture ends with exit 4 */
    {
        int fds[2];
        CHECK(PIPE(fds) == 0);
        CLOSE(fds[0]);   /* nobody reads */
        marvin_session_t *rs = marvin_test_open_replay(trace);
        int saved = DUP(1);
        CHECK(saved >= 0);
        fflush(stdout);
        CHECK(DUP2(fds[1], 1) >= 0);
        sc = PARSE("--capture", "-", "--wait", "wallclock=00:00:10");
        CHECK(marvin_script_run(rs, sc) == MARVIN_OK);
        marvin_script_free(sc);
        wait_done(rs, &o, 30000);
        fflush(stdout);
        CHECK(DUP2(saved, 1) >= 0);
        CLOSE(saved);
        CLOSE(fds[1]);
        CHECK(o.done);
        CHECK_EQ_I(o.code, 4);
        CHECK(strstr(o.text, "reading the output"));
        marvin_get_status(rs, &snap);
        CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_PIPE_CLOSED);
        CHECK(marvin_stop_reason_abnormal(snap.stop_reason));
        printf("OK: closed pipe: exit 4 (%s)\n", o.text);
        marvin_close(rs);
    }

    /* 6. Ctrl-C while a script waits (the short fixture ends the replay capture by itself,
     * so what is checked is: cancel is honoured, DONE 130, nothing left open) */
    remove("script_a.dv");
    marvin_close(s);
    s = marvin_test_open_replay(trace);
    sc = PARSE("--capture", "script_a.dv", "--wait", "wallclock=01:00:00");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    marvin_test_sleep_ms(500);
    CHECK(marvin_script_cancel(s) == MARVIN_OK);
    wait_done(s, &o, 30000);
    CHECK(o.done);
    CHECK_EQ_I(o.code, 130);
    marvin_get_status(s, &snap);
    CHECK_EQ_I(snap.state, MARVIN_STATE_READY);
    CHECK(file_size("script_a.dv") >= 0);
    CHECK(marvin_script_cancel(s) == MARVIN_ERR_STATE); /* nothing running any more */
    printf("OK: cancel: exit 130\n");

    /* 7. an analog script on the replay device (DV only) fails with a device error */
    sc = PARSE("-i", "svideo", "--wait", "wallclock=00:00:00:10");
    CHECK(marvin_script_run(s, sc) == MARVIN_OK);
    marvin_script_free(sc);
    wait_done(s, &o, 30000);
    CHECK(o.done);
    CHECK_EQ_I(o.code, 2);
    CHECK(o.text[0]);
    printf("OK: analog input on the replay device: exit 2 (%s)\n", o.text);

    marvin_close(s);
    remove("script_a.dv");
    remove("script_b.dv");
    remove("script_c.dv");

    /* 8. a tape without any video (a replay file of blank data, no frames: a dv image USB dump whose
     * packets are all zero, i.e. bad CRCs, no record): the capture leaves no file, the script runs
     * to its end and exits 5 */
    {
        const char *empty = "blank_tape.bin";
        FILE *ef = fopen(empty, "wb");
        CHECK(ef);
        fwrite("MCDVUSB1", 1, 8, ef);
        for (int i = 0; i < 16; i++) {
            static const char zeros[513 * 32];
            fwrite(zeros, 1, sizeof(zeros), ef);
        }
        fclose(ef);
        remove("nv_a.dv");
        remove("nv_b.dv");
        marvin_session_t *es = marvin_test_open_replay(empty);

        sc = PARSE("--capture", "nv_a.dv", "--wait", "wallclock=00:00:00:05");
        CHECK(marvin_script_run(es, sc) == MARVIN_OK);
        marvin_script_free(sc);
        wait_done(es, &o, 30000);
        CHECK(o.done);
        CHECK_EQ_I(o.code, 5);
        CHECK(strstr(o.text, "No video received; nothing was captured to nv_a."));
        CHECK_EQ_I(o.no_video_events, 1);
        CHECK(strcmp(o.no_video_text, o.text) == 0);
        CHECK_EQ_I(o.file_events, 0);                  /* no file was opened or closed */
        /* no frame, so no kind known: nothing to say about the extension (it once said "does not
         * suit analog video", stream_kind's default) */
        CHECK_EQ_I(o.ext_warnings, 0);
        CHECK(file_size("nv_a.dv") < 0);
        marvin_get_status(es, &snap);
        CHECK_EQ_I(snap.state, MARVIN_STATE_READY);
        CHECK_EQ_I(snap.stop_no_video, 1);
        CHECK_EQ_I(snap.stop_reason, MARVIN_STOP_USER);
        CHECK(strstr(snap.stop_text, "No video received"));
        printf("OK: capture without video: exit 5, no file (%s)\n", o.text);

        /* the later steps still run; a second capture without video is the same exit code */
        sc = PARSE("--capture", "nv_a.dv", "--wait", "wallclock=00:00:00:05", "--capture", "nv_b.dv", "--wait",
                   "wallclock=00:00:00:05");
        CHECK(marvin_script_run(es, sc) == MARVIN_OK);
        marvin_script_free(sc);
        wait_done(es, &o, 30000);
        CHECK(o.done);
        CHECK_EQ_I(o.code, 5);
        CHECK_EQ_I(o.nsteps, 4);                       /* both captures and both waits ran */
        CHECK_EQ_I(o.no_video_events, 2);
        CHECK(file_size("nv_a.dv") < 0 && file_size("nv_b.dv") < 0);
        printf("OK: two captures without video: all steps ran, exit 5\n");

        /* --overwrite does not touch the existing file when no video arrives */
        FILE *kf = fopen("nv_keep.dv", "wb");
        CHECK(kf);
        fwrite("old take", 1, 8, kf);
        fclose(kf);
        sc = PARSE("--overwrite", "--capture", "nv_keep.dv", "--wait", "wallclock=00:00:00:05");
        CHECK(marvin_script_run(es, sc) == MARVIN_OK);
        marvin_script_free(sc);
        wait_done(es, &o, 30000);
        CHECK(o.done);
        CHECK_EQ_I(o.code, 5);
        CHECK_EQ_I(file_size("nv_keep.dv"), 8);
        remove("nv_keep.dv");
        printf("OK: --overwrite leaves the existing file alone without video\n");

        /* a more severe error wins: the existing file without --overwrite is exit 1 */
        FILE *xf = fopen("nv_keep.dv", "wb");
        CHECK(xf);
        fclose(xf);
        sc = PARSE("--capture", "nv_a.dv", "--wait", "wallclock=00:00:00:05", "--capture", "nv_keep.dv",
                   "--wait", "wallclock=00:00:00:05");
        CHECK(marvin_script_run(es, sc) == MARVIN_OK);
        marvin_script_free(sc);
        wait_done(es, &o, 30000);
        CHECK(o.done);
        CHECK_EQ_I(o.code, 1);
        remove("nv_keep.dv");

        /* --capture - : no file, same outcome */
        {
            int fd = OPEN_NEW("nv_stdout.out");
            CHECK(fd >= 0);
            int saved = DUP(1);
            CHECK(saved >= 0);
            fflush(stdout);
            CHECK(DUP2(fd, 1) >= 0);
            CLOSE(fd);
            sc = PARSE("--capture", "-", "--wait", "wallclock=00:00:00:05");
            CHECK(marvin_script_run(es, sc) == MARVIN_OK);
            marvin_script_free(sc);
            wait_done(es, &o, 30000);
            fflush(stdout);
            CHECK(DUP2(saved, 1) >= 0);
            CLOSE(saved);
            CHECK(o.done);
            CHECK_EQ_I(o.code, 5);
            CHECK(strstr(o.text, "nothing was captured to standard output"));
            CHECK_EQ_I(file_size("nv_stdout.out"), 0);
            remove("nv_stdout.out");
            printf("OK: --capture - without video: exit 5 (%s)\n", o.text);
        }
        marvin_close(es);
        remove(empty);
    }
    return 0;
}
