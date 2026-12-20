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
/* The DV playout API (pin_dvplay_*, pin_dvplay.c) without a unit: the options into the run's
 * (pin_dvout_opts_t), the run's exit code into the end state, progress into the status, the status
 * line, the exit codes, the MarvinPlayoutDV command line (pin_dvplay_parse_args), and a whole playout against
 * a stand-in run (pin_dvplay_set_run_hook): states, request_stop, a fault, an unplugged unit. */

#include "pin_dvplay.h"
#include "../../src/api/pin_api.h"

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

static void opts(pin_dvplay_opts_t *o, const char *path)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
    snprintf(o->path, sizeof(o->path), "%s", path);
}

static void test_opts(void)
{
    pin_dvplay_opts_t o;
    pin_dvout_opts_t r;
    opts(&o, "a.dv");
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_OK && r.nfiles == 1 && !strcmp(r.files[0], "a.dv") &&
          r.channel == -1 && !r.play && r.secs == 0 && !r.fcp_unbatched && !r.stall_ms, "defaults: wait for a recorder, batched");
    o.channel = 63;
    o.play = 1;
    o.seconds = 12.5;
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_OK && r.channel == 63 && r.play == 1 && r.secs == 12.5, "channel, play, secs");
    o.channel = 64;
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_ERR_ARG, "channel 64 refused");
    o.channel = -1;
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_ERR_ARG, "channel -1 refused");
    opts(&o, "");
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_ERR_ARG, "no path refused");
    opts(&o, "a.dv");
    o.seconds = -1;
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_ERR_ARG, "negative seconds refused");
    opts(&o, "a.dv");
    o.size = 8;
    CHECK(pin_dvplay_opts_to_run(&o, &r) == PIN_ERR_ARG, "short size refused");
    printf("ok options\n");
}

static void test_end(void)
{
    pin_dvplay_state_t s;
    pin_status_t e;
    pin_dvplay_end_of(PIN_DVOUT_EXIT_OK, 0, 0, &s, &e);
    CHECK(s == PIN_DVPLAY_ENDED && e == PIN_OK, "ok: ended");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_NODATA, 0, 0, &s, &e);
    CHECK(s == PIN_DVPLAY_ENDED && e == PIN_OK, "no data: ended");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_CHECK, 0, 0, &s, &e);
    CHECK(s == PIN_DVPLAY_ENDED && e == PIN_OK, "a fault in the stream: ended (error_text says it)");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_USAGE, 0, 0, &s, &e);
    CHECK(s == PIN_DVPLAY_FAILED && e == PIN_ERR_CODEC, "a file it cannot play: failed, codec");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_DEVICE, 0, 0, &s, &e);
    CHECK(s == PIN_DVPLAY_FAILED && e == PIN_ERR_USB, "device: failed, usb");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_DEVICE, 1, 0, &s, &e);
    CHECK(s == PIN_DVPLAY_FAILED && e == PIN_ERR_UNPLUGGED, "unplugged");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_DEVICE, 1, 1, &s, &e);
    CHECK(s == PIN_DVPLAY_FAILED && e == PIN_ERR_UNPLUGGED, "unplugged while stopping: still unplugged");
    pin_dvplay_end_of(PIN_DVOUT_EXIT_DEVICE, 0, 1, &s, &e);
    CHECK(s == PIN_DVPLAY_ENDED && e == PIN_OK, "stopped while preparing: ended");

    pin_dvout_progress_t pr;
    pin_dvplay_status_t st;
    memset(&pr, 0, sizeof(pr));
    memset(&st, 0, sizeof(st));
    pr.state = PIN_DVOUT_ST_SERVING;
    pin_dvplay_progress_to_status(&pr, &st);
    CHECK(st.state == PIN_DVPLAY_WAITING, "serving = waiting");
    pr.state = PIN_DVOUT_ST_TRANSMITTING;
    pr.channel = 63;
    pr.frames_sent = 194;
    pr.bus_resets = 1;
    pr.frames_skipped_resets = 14;
    pr.fcp_commands = 40;
    pr.fcp_max_ms = 71;
    pr.underruns = 3;
    snprintf(pr.deck, sizeof(pr.deck), "PLAY  00:00:07:19");
    pin_dvplay_progress_to_status(&pr, &st);
    CHECK(st.state == PIN_DVPLAY_PLAYING && st.channel == 63 && st.frames_sent == 194 && st.frames_skipped_resets == 14 &&
          st.fcp_max_ms == 71 && st.underruns == 3 && !strcmp(st.deck, "PLAY  00:00:07:19"), "transmitting = playing, counters");
    pr.state = PIN_DVOUT_ST_ENDED;
    pin_dvplay_progress_to_status(&pr, &st);
    CHECK(st.state == PIN_DVPLAY_PLAYING, "ended: the exit code decides, not the progress");

    char line[512];
    pin_format_dvplay_status(&st, line, sizeof(line));
    CHECK(!strcmp(line, "Playing on channel 63: PLAY  00:00:07:19; AV/C answers max 71 ms; bus resets 1 (14 frames not "
                        "sent meanwhile)"), "the playing line");
    st.state = PIN_DVPLAY_WAITING;
    pin_format_dvplay_status(&st, line, sizeof(line));
    CHECK(strstr(line, "after a FireWire bus reset") != NULL, "waiting again after a reset");
    st.state = PIN_DVPLAY_ENDED;
    st.underruns_frames = 88;
    snprintf(st.error_text, sizeof(st.error_text), "underruns without --stall-ms");
    pin_format_dvplay_status(&st, line, sizeof(line));
    CHECK(strstr(line, "Ended: 194 frames sent; the stream had a fault: underruns") == line &&
          strstr(line, "88 cycles late while frames were queued"), "the end line with a fault");
    CHECK(pin_dvplay_exit_code(&st, 0) == 4, "a fault: 4");
    st.error_text[0] = 0;
    CHECK(pin_dvplay_exit_code(&st, 0) == 0, "played: 0");
    CHECK(pin_dvplay_exit_code(&st, 1) == 130, "cancelled: 130");
    st.frames_sent = 0;
    CHECK(pin_dvplay_exit_code(&st, 0) == 5, "nothing sent: 5");
    st.state = PIN_DVPLAY_FAILED;
    st.error = PIN_ERR_CODEC;
    CHECK(pin_dvplay_exit_code(&st, 1) == 1, "a file it cannot play: 1 (also after Ctrl+C)");
    st.error = PIN_ERR_UNPLUGGED;
    CHECK(pin_dvplay_exit_code(&st, 0) == 2, "unplugged: 2");
    printf("ok end states, status line, exit codes\n");
}

static pin_status_t parse(int argc, const char *const *argv, pin_dvplay_cmdline_t *c, char *err)
{
    memset(c, 0, sizeof(*c));
    c->size = sizeof(*c);
    return pin_dvplay_parse_args(argc, argv, c, err, 256);
}

static void test_cli(void)
{
    pin_dvplay_cmdline_t c;
    char err[256];
    const char *a1[] = { "-d", "usb:1-2", "--play", "--channel", "63", "--for", "1m30s", "--debug", "tape.dv" };
    CHECK(parse(9, a1, &c, err) == PIN_OK, "parse");
    CHECK(!strcmp(c.opts.path, "tape.dv") && c.opts.play == 1 && c.opts.channel == 63 && c.opts.seconds == 90 &&
          c.opts.size == sizeof(c.opts) && !strcmp(c.device, "usb:1-2") && c.debug && !c.help, "the options");
    const char *a2[] = { "tape.dv", "--log=x.log" };
    CHECK(parse(2, a2, &c, err) == PIN_OK && !strcmp(c.opts.path, "tape.dv") && c.opts.channel == 0 && !c.opts.play &&
          c.opts.seconds == 0 && !c.device[0] && !strcmp(c.log_path, "x.log"), "defaults, --log=FILE");
    const char *a3[] = { "tape.dv", "--capture", "x.avi" };
    CHECK(parse(3, a3, &c, err) == PIN_ERR_ARG && strstr(err, "--capture"), "an unknown option");
    const char *a4[] = { "--channel", "0", "tape.dv" };
    CHECK(parse(3, a4, &c, err) == PIN_ERR_ARG && strstr(err, "1 to 63"), "channel 0 refused");
    const char *a5[] = { "--play" };
    CHECK(parse(1, a5, &c, err) == PIN_ERR_ARG && strstr(err, "no file"), "no file");
    const char *a6[] = { "a.dv", "b.dv" };
    CHECK(parse(2, a6, &c, err) == PIN_ERR_ARG && strstr(err, "one file"), "two files");
    const char *a7[] = { "tape.dv", "--help" };
    CHECK(parse(2, a7, &c, err) == PIN_OK && c.help, "help");
    CHECK(parse(0, NULL, &c, err) == PIN_OK && c.help, "no arguments: help");
    const char *a8[] = { "--version" };
    CHECK(parse(1, a8, &c, err) == PIN_OK && c.version, "version");
    CHECK(strstr(pin_dvplay_help(), "Usage: MarvinPlayoutDV") != NULL, "the help");
    printf("ok the MarvinPlayoutDV command line\n");
}

/* the stand-in run */
static int g_mode;           /* 0 play until stopped, 1 a fault (CHECK), 2 unplugged, 3 a file it cannot read */
static volatile int g_saw_stop;

static int fake_run(const pin_dvout_host_t *h, const pin_dvout_opts_t *o, char *why, size_t cap)
{
    pin_dvout_progress_t p;
    memset(&p, 0, sizeof(p));
    if (g_mode == 3) {
        h->print(h->user, 0, "fw-dv-out: not a DV file\n");
        return PIN_DVOUT_EXIT_USAGE;
    }
    p.state = PIN_DVOUT_ST_SERVING;
    p.controller = -1;
    h->progress(h->user, &p);
    msleep(100);
    p.state = PIN_DVOUT_ST_TRANSMITTING;
    p.channel = o->channel < 0 ? 63 : (unsigned)o->channel;
    p.controller = 1;
    for (int i = 0; i < 200 && !*h->stop; i++) {
        p.frames_sent += 5;
        h->progress(h->user, &p);
        h->print(h->user, 1, "fw-dv-out: IT data ...\n");
        msleep(10);
        if (g_mode == 1 && i == 10) {
            snprintf(why, cap, "underruns without --stall-ms");
            return PIN_DVOUT_EXIT_CHECK;
        }
        if (g_mode == 2 && i == 10) {
            p.unplugged = 1;
            h->progress(h->user, &p);
            return PIN_DVOUT_EXIT_DEVICE;
        }
    }
    g_saw_stop = *h->stop;
    p.state = PIN_DVOUT_ST_ENDED;
    h->progress(h->user, &p);
    return PIN_DVOUT_EXIT_OK;
}

static pin_dvplay_status_t wait_end(pin_dvplay_t *p)
{
    pin_dvplay_status_t st;
    for (int i = 0; i < 500; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        pin_dvplay_get_status(p, &st);
        if (st.state == PIN_DVPLAY_ENDED || st.state == PIN_DVPLAY_FAILED)
            break;
        msleep(10);
    }
    return st;
}

static void test_run(void)
{
    const char *path = "test_pin_dvplay.dv";
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "the stand-in file");
    if (f) {
        fputs("not really DV: the run is a stand-in", f);
        fclose(f);
    }
    pin_dvplay_set_run_hook(fake_run);
    pin_dvplay_opts_t o;
    opts(&o, "no-such-file.dv");
    pin_dvplay_t *p = NULL;
    CHECK(pin_dvplay_start(NULL, &o, &p) == PIN_ERR_IO && !p, "a missing file: io error at the start");

    /* played, then stopped */
    g_mode = 0;
    opts(&o, path);
    CHECK(pin_dvplay_start(NULL, &o, &p) == PIN_OK && p, "start");
    pin_dvplay_status_t st;
    int seen_wait = 0, seen_play = 0;
    for (int i = 0; i < 300 && !seen_play; i++) {
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        pin_dvplay_get_status(p, &st);
        seen_wait |= st.state == PIN_DVPLAY_WAITING;
        seen_play |= st.state == PIN_DVPLAY_PLAYING;
        msleep(5);
    }
    CHECK(seen_wait && seen_play, "waiting, then playing");
    pin_dvplay_request_stop(p);
    st = wait_end(p);
    CHECK(st.state == PIN_DVPLAY_ENDED && st.error == PIN_OK && !st.error_text[0] && st.frames_sent > 0 && g_saw_stop,
          "request_stop: ended, the counters kept");
    CHECK(pin_dvplay_exit_code(&st, 1) == 130, "exit 130");
    pin_dvplay_stop(p);

    /* a fault in the stream */
    g_mode = 1;
    CHECK(pin_dvplay_start(NULL, &o, &p) == PIN_OK, "start 2");
    st = wait_end(p);
    CHECK(st.state == PIN_DVPLAY_ENDED && !strcmp(st.error_text, "underruns without --stall-ms") &&
          pin_dvplay_exit_code(&st, 0) == 4, "a fault: ended with the reason, exit 4");
    pin_dvplay_stop(p);

    /* unplugged */
    g_mode = 2;
    CHECK(pin_dvplay_start(NULL, &o, &p) == PIN_OK, "start 3");
    st = wait_end(p);
    CHECK(st.state == PIN_DVPLAY_FAILED && st.error == PIN_ERR_UNPLUGGED, "unplugged: failed, PIN_ERR_UNPLUGGED");
    pin_dvplay_stop(p);

    /* not a DV file */
    g_mode = 3;
    CHECK(pin_dvplay_start(NULL, &o, &p) == PIN_OK, "start 4");
    st = wait_end(p);
    CHECK(st.state == PIN_DVPLAY_FAILED && st.error == PIN_ERR_CODEC && pin_dvplay_exit_code(&st, 0) == 1,
          "a file it cannot play: failed, codec, exit 1");
    pin_dvplay_stop(p);
    pin_dvplay_stop(NULL);
    pin_dvplay_request_stop(NULL);
    pin_dvplay_set_run_hook(NULL);
    remove(path);
    printf("ok a playout against a stand-in run: states, stop, a fault, unplugged, a file it cannot play\n");
}

int main(void)
{
    test_opts();
    test_end();
    test_cli();
    test_run();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
