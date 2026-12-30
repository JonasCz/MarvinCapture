/* Pinnacle Studio 500-USB open driver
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
/* The DV playout API (marvin_dvplay_*, marvin_dvplay.c) without a unit: the MarvinPlayoutDV command line
 * (marvin_dvplay_parse_args), and a whole playout against a stand-in run (marvin_dvplay_set_run_hook): states,
 * request_stop, a fault, an unplugged unit, the options and exit code it ends with. */

#include "marvin_dvplay.h"
#include "../../src/api/marvin_api.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
static void msleep(unsigned ms) { Sleep(ms); }
#else
#include <unistd.h>
static void msleep(unsigned ms) { usleep(ms * 1000u); }
#endif

static int failures;
#define CHECK(c, msg)                                                               \
    do {                                                                            \
        if (!(c)) {                                                                 \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #c);           \
            failures++;                                                             \
        }                                                                           \
    } while (0)

static void opts(marvin_dvplay_opts_t *o, const char *path)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
    snprintf(o->path, sizeof(o->path), "%s", path);
}

static marvin_status_t parse(int argc, const char *const *argv, marvin_dvplay_cmdline_t *c, char *err)
{
    memset(c, 0, sizeof(*c));
    c->size = sizeof(*c);
    return marvin_dvplay_parse_args(argc, argv, c, err, 256);
}

static void test_cli(void)
{
    marvin_dvplay_cmdline_t c;
    char err[256];
    const char *a1[] = { "-d", "usb:1-2", "--play", "--channel", "63", "--for", "1m30s", "--debug", "tape.dv" };
    CHECK(parse(9, a1, &c, err) == MARVIN_OK, "parse");
    CHECK(!strcmp(c.opts.path, "tape.dv") && c.opts.play == 1 && c.opts.channel == 63 && c.opts.seconds == 90 &&
          c.opts.size == sizeof(c.opts) && !strcmp(c.device, "usb:1-2") && c.debug && !c.help, "the options");
    const char *a2[] = { "tape.dv", "--log=x.log" };
    CHECK(parse(2, a2, &c, err) == MARVIN_OK && !strcmp(c.opts.path, "tape.dv") && c.opts.channel == 0 && !c.opts.play &&
          c.opts.seconds == 0 && !c.device[0] && !strcmp(c.log_path, "x.log"), "defaults, --log=FILE");
    const char *a3[] = { "tape.dv", "--capture", "x.avi" };
    CHECK(parse(3, a3, &c, err) == MARVIN_ERR_ARG && strstr(err, "--capture"), "an unknown option");
    const char *a4[] = { "--channel", "0", "tape.dv" };
    CHECK(parse(3, a4, &c, err) == MARVIN_ERR_ARG && strstr(err, "1 to 63"), "channel 0 refused");
    const char *a5[] = { "--play" };
    CHECK(parse(1, a5, &c, err) == MARVIN_ERR_ARG && strstr(err, "no file"), "no file");
    const char *a6[] = { "a.dv", "b.dv" };
    CHECK(parse(2, a6, &c, err) == MARVIN_ERR_ARG && strstr(err, "one file"), "two files");
    const char *a7[] = { "tape.dv", "--help" };
    CHECK(parse(2, a7, &c, err) == MARVIN_OK && c.help, "help");
    CHECK(parse(0, NULL, &c, err) == MARVIN_OK && c.help, "no arguments: help");
    const char *a8[] = { "--version" };
    CHECK(parse(1, a8, &c, err) == MARVIN_OK && c.version, "version");
    CHECK(strstr(marvin_dvplay_help(), "Usage: MarvinPlayoutDV") != NULL, "the help");
    printf("ok the MarvinPlayoutDV command line\n");
}

/* the stand-in run */
static int g_mode;           /* 0 play until stopped, 1 a fault (CHECK), 2 unplugged, 3 a file it cannot read */
static volatile int g_saw_stop;

static int fake_run(const marvin_dvout_host_t *h, const marvin_dvout_opts_t *o, char *why, size_t cap)
{
    marvin_dvout_progress_t p;
    memset(&p, 0, sizeof(p));
    if (g_mode == 3) {
        h->print(h->user, 0, "fw-dv-out: not a DV file\n");
        return MARVIN_DVOUT_EXIT_USAGE;
    }
    p.state = MARVIN_DVOUT_ST_SERVING;
    p.controller = -1;
    h->progress(h->user, &p);
    msleep(100);
    p.state = MARVIN_DVOUT_ST_TRANSMITTING;
    p.channel = o->channel < 0 ? 63 : (unsigned)o->channel;
    p.controller = 1;
    for (int i = 0; i < 200 && !*h->stop; i++) {
        p.frames_sent += 5;
        h->progress(h->user, &p);
        h->print(h->user, 1, "fw-dv-out: IT data ...\n");
        msleep(10);
        if (g_mode == 1 && i == 10) {
            snprintf(why, cap, "underruns without --stall-ms");
            return MARVIN_DVOUT_EXIT_CHECK;
        }
        if (g_mode == 2 && i == 10) {
            p.unplugged = 1;
            h->progress(h->user, &p);
            return MARVIN_DVOUT_EXIT_DEVICE;
        }
    }
    g_saw_stop = *h->stop;
    p.state = MARVIN_DVOUT_ST_ENDED;
    h->progress(h->user, &p);
    return MARVIN_DVOUT_EXIT_OK;
}

static marvin_dvplay_status_t wait_end(marvin_dvplay_t *p)
{
    marvin_dvplay_status_t st;
    for (int i = 0; i < 500; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        marvin_dvplay_get_status(p, &st);
        if (st.state == MARVIN_DVPLAY_ENDED || st.state == MARVIN_DVPLAY_FAILED)
            break;
        msleep(10);
    }
    return st;
}

static void test_run(void)
{
    const char *path = "test_marvin_dvplay.dv";
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "the stand-in file");
    if (f) {
        fputs("not really DV: the run is a stand-in", f);
        fclose(f);
    }
    marvin_dvplay_set_run_hook(fake_run);
    marvin_dvplay_opts_t o;
    opts(&o, "no-such-file.dv");
    marvin_dvplay_t *p = NULL;
    CHECK(marvin_dvplay_start(NULL, &o, &p) == MARVIN_ERR_IO && !p, "a missing file: io error at the start");

    /* played, then stopped */
    g_mode = 0;
    opts(&o, path);
    CHECK(marvin_dvplay_start(NULL, &o, &p) == MARVIN_OK && p, "start");
    marvin_dvplay_status_t st;
    int seen_wait = 0, seen_play = 0;
    for (int i = 0; i < 300 && !seen_play; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        marvin_dvplay_get_status(p, &st);
        seen_wait |= st.state == MARVIN_DVPLAY_WAITING;
        seen_play |= st.state == MARVIN_DVPLAY_PLAYING;
        msleep(5);
    }
    CHECK(seen_wait && seen_play, "waiting, then playing");
    marvin_dvplay_request_stop(p);
    st = wait_end(p);
    CHECK(st.state == MARVIN_DVPLAY_ENDED && st.error == MARVIN_OK && !st.error_text[0] && st.frames_sent > 0 && g_saw_stop,
          "request_stop: ended, the counters kept");
    CHECK(marvin_dvplay_exit_code(&st, 1) == 130, "exit 130");
    marvin_dvplay_stop(p);

    /* a fault in the stream */
    g_mode = 1;
    CHECK(marvin_dvplay_start(NULL, &o, &p) == MARVIN_OK, "start 2");
    st = wait_end(p);
    CHECK(st.state == MARVIN_DVPLAY_ENDED && !strcmp(st.error_text, "underruns without --stall-ms") &&
          marvin_dvplay_exit_code(&st, 0) == 4, "a fault: ended with the reason, exit 4");
    marvin_dvplay_stop(p);

    /* unplugged */
    g_mode = 2;
    CHECK(marvin_dvplay_start(NULL, &o, &p) == MARVIN_OK, "start 3");
    st = wait_end(p);
    CHECK(st.state == MARVIN_DVPLAY_FAILED && st.error == MARVIN_ERR_UNPLUGGED, "unplugged: failed, MARVIN_ERR_UNPLUGGED");
    marvin_dvplay_stop(p);

    /* not a DV file */
    g_mode = 3;
    CHECK(marvin_dvplay_start(NULL, &o, &p) == MARVIN_OK, "start 4");
    st = wait_end(p);
    CHECK(st.state == MARVIN_DVPLAY_FAILED && st.error == MARVIN_ERR_CODEC && marvin_dvplay_exit_code(&st, 0) == 1,
          "a file it cannot play: failed, codec, exit 1");
    marvin_dvplay_stop(p);
    marvin_dvplay_stop(NULL);
    marvin_dvplay_request_stop(NULL);
    marvin_dvplay_set_run_hook(NULL);
    remove(path);
    printf("ok a playout against a stand-in run: states, stop, a fault, unplugged, a file it cannot play\n");
}

int main(void)
{
    test_cli();
    test_run();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
