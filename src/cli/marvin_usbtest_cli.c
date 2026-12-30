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

/* MarvinUSBtest: developer tool, a USB stress test of a unit with our usbtest FPGA image
 * (src/engine/marvin_usbtest*.h). */

#include "marvin_usbtest_run.h"

#include "../core/marvin_fs.h"
#include "../core/marvin_log.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

#define EXIT_USAGE_     1
#define EXIT_DEVICE_    2
#define EXIT_CANCELLED_ 130

static const char USAGE[] =
    "Usage: MarvinUSBtest [options]\n"
    "USB stress test: the unit generates a checkable video and audio stream at rising rates, the\n"
    "program verifies every byte. Loads this build's firmware and usbtest image (nothing is stored in\n"
    "the unit). Default: 9 steps of 5 s, 9 to 42 MB/s and flat out.\n"
    "  --rate MB[,MB...]     rates on the wire in MB/s (up to 48); max = flat out\n"
    "  --time T              length of a step (default 5s); s, m or h\n"
    "  --soak T              one rate (default 23) for T, a line per minute\n"
    "  --burst               each rate as bursts of 1.5 x and 0.5 x\n"
    "  --pattern P           prbs (default), switch (00 FF), count, zero\n"
    "  --route R             audio route: auto (default), cpu (through the FX2), direct\n"
    "  --no-audio            video only\n"
    "  --audio-rate HZ       audio samples per second (default 48000)\n"
    "  --stall MS[/EVERY]    force a host stall of MS every EVERY ms (default 1000)\n"
    "  --queue-ms MS         depth of the queued reads (default: as an analog capture)\n"
    "  --transfer-bytes N    size of a read, a multiple of 512 (default: as an analog capture)\n"
    "  --i2c-load            register reads all the time during a step\n"
    "  --json FILE|-         the result as JSON (- = standard output, the text then on standard error)\n"
    "  --save-bad FILE       faulty records / audio packets / USB packets: per entry u8 kind (1 record,\n"
    "                        2 audio, 3 packet), 3 zero bytes, u32 LE length, the data\n"
    "  --stop-on-error       end at the first fault\n"
    "  -d ID                 device id or serial (default: the first free unit)\n"
    "  --debug               the core's log\n"
    "  -h, --help\n"
    "The image usbtest.rbf and its .lint are looked for in firmware/ next to the program, in ./firmware and\n"
    "in fpga/usbtest/out of the source tree it was built from.\n"
    "Exit: 0 pass, 1 usage, 2 device, 4 fail, 5 no data or incomplete, 6 marginal, 130 Ctrl-C.\n";

static volatile int g_stop;
static int g_debug;

static void on_signal(int sig)
{
    if (g_stop)
        _exit(EXIT_CANCELLED_);     /* the second one: at once */
    g_stop = 1;
    signal(sig, on_signal);
}

static void log_sink(marvin_log_level_t level, const char *msg, void *user)
{
    (void)user;
    if (level >= MARVIN_LOG_WARN || g_debug)
        fputs(msg, stderr);
}

typedef struct {
    FILE *out;
    int tty;            /* stderr is one: the live line */
    int live_len;
    int soak;
    unsigned minute;    /* soak: minutes printed */
    char last_what[96];
} ui_t;

static void live_clear(ui_t *u)
{
    if (u->live_len) {
        fprintf(stderr, "\r%*s\r", u->live_len, "");
        u->live_len = 0;
    }
}

static void on_progress(void *user, const char *what, int percent)
{
    ui_t *u = user;
    (void)percent;
    if (strcmp(u->last_what, what)) {
        snprintf(u->last_what, sizeof(u->last_what), "%s", what);
        fprintf(stderr, "%s...\n", what);
    }
}

static void live_text(const marvin_usbtest_live_t *l, char *buf, size_t cap)
{
    char ring[24] = "";
    if (l->audio_ring_pct >= 0)
        snprintf(ring, sizeof(ring), " ring %d%%", l->audio_ring_pct);
    snprintf(buf, cap, "%u/%u s %.2f MB/s lost %llu cut %llu bad %llu audio %llu/%llu fifo %u%s",
             (l->elapsed_ms + 500) / 1000, l->duration_ms / 1000, l->last_mbs, (unsigned long long)l->video_missing,
             (unsigned long long)l->video_cut, (unsigned long long)l->video_corrupt,
             (unsigned long long)l->audio_missing, (unsigned long long)l->audio_corrupt, l->fifo_high_water, ring);
}

static void on_live(void *user, const marvin_usbtest_live_t *l)
{
    ui_t *u = user;
    char line[200];
    live_text(l, line, sizeof(line));
    if (u->soak && l->elapsed_ms / 60000u > u->minute) {
        u->minute = l->elapsed_ms / 60000u;
        live_clear(u);
        fprintf(u->out, "%4u min  avg %.2f MB/s  lost %llu cut %llu bad %llu  audio lost %llu bad %llu  CRC %llu  "
                        "fifo %u  ring %d %%\n", u->minute, l->avg_mbs, (unsigned long long)l->video_missing,
                (unsigned long long)l->video_cut, (unsigned long long)l->video_corrupt,
                (unsigned long long)l->audio_missing, (unsigned long long)l->audio_corrupt,
                (unsigned long long)l->crc_errors, l->fifo_high_water, l->audio_ring_pct);
        fflush(u->out);
    }
    if (u->tty) {
        int n = (int)strlen(line);
        fprintf(stderr, "\r%s%*s", line, u->live_len > n ? u->live_len - n : 0, "");
        u->live_len = n;
        fflush(stderr);
    }
}

static void print_header(FILE *out, const marvin_usbtest_info_t *i)
{
    fprintf(out, "MarvinUSBtest %s\n", i->version);
    fprintf(out, "Unit:       %s, %s, hub depth %d, %d other device(s) on the bus\n", i->unit, i->speed,
            i->hub_depth, i->other_devices);
    fprintf(out, "Firmware:   %s\n", i->firmware);
    fprintf(out, "Image:      %s\n", i->image);
    fprintf(out, "Host:       %s, libusb %s%s%s\n", i->os, i->libusb, i->power_plan ? ", " : "",
            i->power_plan ? i->power_plan : "");
    fprintf(out, "Controller: %s\n", i->controller);
}

static int write_json(FILE *f, const marvin_usbtest_info_t *info, const marvin_usbtest_result_t *r, size_t n,
                      const marvin_usbtest_verdict_t *v)
{
    size_t len = marvin_usbtest_json(info, r, n, v, NULL, 0);
    char *buf = malloc(len + 1);
    if (!buf)
        return -1;
    marvin_usbtest_json(info, r, n, v, buf, len + 1);
    int ok = fwrite(buf, 1, len, f) == len && fputc('\n', f) != EOF;
    ok = fflush(f) == 0 && ok;
    free(buf);
    return ok ? 0 : -1;
}

static int run(const marvin_usbtest_opts_t *o)
{
    static marvin_usbtest_plan_t plan[MARVIN_USBTEST_MAX_STEPS];
    static marvin_usbtest_result_t res[MARVIN_USBTEST_MAX_STEPS];
    size_t nplan = marvin_usbtest_plan(o, plan);
    ui_t ui = { 0 };
    ui.out = o->json && !strcmp(o->json, "-") ? stderr : stdout;
    ui.tty = isatty(fileno(stderr));
    ui.soak = o->soak_ms != 0;

    /* the JSON file first: not after a run of an hour */
    FILE *json = NULL;
    int json_std = o->json && !strcmp(o->json, "-");
    if (o->json && !(json = json_std ? stdout : marvin_fs_fopen(o->json, "wb"))) {
        fprintf(stderr, "error: cannot create %s\n", o->json);
        return EXIT_USAGE_;
    }
    marvin_usbtest_run_cfg_t cfg = { o, &g_stop, on_progress, on_live, &ui };
    marvin_usbtest_run_t *h = NULL;
    char why[600];
    int rc = marvin_usbtest_run_open(&h, &cfg, why, sizeof(why));
    if (rc != MARVIN_USBTEST_RUN_OK) {
        if (json && !json_std) {        /* nothing ran: no empty file left */
            fclose(json);
            marvin_fs_remove(o->json);
        }
        if (rc == MARVIN_USBTEST_RUN_CANCELLED || g_stop)
            return EXIT_CANCELLED_;
        fprintf(stderr, "error: %s\n", why);
        return rc == MARVIN_USBTEST_RUN_USAGE ? EXIT_USAGE_ : EXIT_DEVICE_;
    }
    char text[8192];
    print_header(ui.out, marvin_usbtest_run_info(h));
    marvin_usbtest_run_queue_text(h, text, sizeof(text));
    fprintf(ui.out, "Queue:      %s\n\n", text);

    size_t done = 0;
    int failed = 0;
    for (size_t i = 0; i < nplan && !g_stop && !failed; i++) {
        char rate[32] = "flat out";
        if (plan[i].wire_mbs > 0)
            snprintf(rate, sizeof(rate), "%g MB/s", plan[i].wire_mbs);
        fprintf(ui.out, "Step %zu/%zu: %s%s%s%s, %g s\n", i + 1, nplan, rate, plan[i].stands_for[0] ? " (" : "",
                plan[i].stands_for, plan[i].stands_for[0] ? ")" : "", plan[i].duration_ms / 1000.0);
        if (o->stall_ms) {
            marvin_usbtest_stall_text(o->stall_ms, marvin_usbtest_run_cover_ms(h, plan[i].wire_mbs), text, sizeof(text));
            fprintf(ui.out, "  %s\n", text);
        }
        fflush(ui.out);
        ui.minute = 0;
        rc = marvin_usbtest_run_step(h, &plan[i], &res[done]);
        live_clear(&ui);
        marvin_usbtest_report_step(&res[done], text, sizeof(text));
        fputs(text, ui.out);
        fflush(ui.out);
        done++;
        failed = rc == MARVIN_USBTEST_RUN_DEVICE;
        if (rc == MARVIN_USBTEST_RUN_ENDED)
            break;
    }

    marvin_usbtest_verdict_t v;
    marvin_usbtest_verdict(res, done, &v);
    /* steps that did not run, or not to their end, pass nothing */
    if ((done < nplan || g_stop) && v.verdict != MARVIN_USBTEST_FAIL) {
        v.verdict = MARVIN_USBTEST_INCOMPLETE;
        if (done < nplan)
            snprintf(v.reason, sizeof(v.reason), "stopped after %zu of %zu steps", done, nplan);
        else
            snprintf(v.reason, sizeof(v.reason), "stopped before the step's end");
        v.exit_code = marvin_usbtest_exit_code(v.verdict);
    }
    if (failed) {
        fprintf(stderr, "error: the run ended on a device error\n");
        v.exit_code = EXIT_DEVICE_;
    }
    if (g_stop)
        v.exit_code = EXIT_CANCELLED_;
    if (marvin_usbtest_run_save_check(h) != 0) {
        fprintf(stderr, "error: writing %s failed\n", o->save_bad);
        if (!v.exit_code)
            v.exit_code = EXIT_USAGE_;
    }
    const marvin_usbtest_info_t *info = marvin_usbtest_run_info(h);
    {
        static char summary[16384];
        marvin_usbtest_report_summary(res, done, &v, summary, sizeof(summary));
        fprintf(ui.out, "\n%s", summary);
        if (info->thread_boost)
            fprintf(ui.out, "USB thread: %s\n", info->thread_boost);
    }
    int code = v.exit_code;
    int written = !json || write_json(json, info, res, done, &v) == 0;
    if (json && !json_std && fclose(json) != 0)
        written = 0;
    if (!written) {
        fprintf(stderr, "error: cannot write %s\n", o->json);
        if (!code)              /* a failed run stays failed */
            code = EXIT_USAGE_;
    }
    fflush(ui.out);
    marvin_usbtest_run_close(h);
    return code;
}

#if defined(_WIN32)
/* argv as UTF-8, as MarvinCaptureCLI does it: every path in the core is UTF-8 */
static char **utf8_argv(int *argc)
{
    int n = 0;
    wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!wargv)
        return NULL;
    char **out = calloc((size_t)n + 1, sizeof(char *));
    for (int i = 0; out && i < n; i++) {
        int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
        out[i] = len > 0 ? malloc((size_t)len) : NULL;
        if (!out[i] || WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, out[i], len, NULL, NULL) <= 0) {
            out = NULL;
            break;
        }
    }
    LocalFree(wargv);
    if (out)
        *argc = n;
    return out;
}
#endif

int main(int argc, char **argv)
{
#if defined(_WIN32)
    char **u = utf8_argv(&argc);
    if (u)
        argv = u;
#endif
    marvin_usbtest_opts_t o;
    char err[256];
    if (marvin_usbtest_opts_parse(argc, argv, &o, err, sizeof(err)) != 0) {
        fprintf(stderr, "error: %s (--help)\n", err);
        return EXIT_USAGE_;
    }
    if (o.help) {
        fputs(USAGE, stdout);
        return 0;
    }
    g_debug = o.debug;
    marvin_log_set_sink(log_sink, NULL);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#if defined(SIGBREAK)
    signal(SIGBREAK, on_signal);
#endif
    return run(&o);
}
