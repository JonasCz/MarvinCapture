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
 * MarvinPlayoutAnalog -- analog playout out of S-Video, composite and the audio out of a MovieBox
 * Deluxe, 700-USB or 710-USB, on our aplay image (docs/reference/playout.md, fpga-aplay.md). A thin
 * shell like MarvinPlayoutDV: the command line, the help text, the status line and the exit codes
 * live in the core (pin_playout_*); this file runs the playout, prints its state and turns Ctrl+C
 * into pin_playout_stop(). It links nothing but marvin-core. Human output goes to stderr; only --help
 * and --version print to stdout (stdin may carry the input: "-").
 */

#include "pin_api.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#define ISATTY_STDERR() _isatty(_fileno(stderr))
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
static double now_s(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}
#else
#include <unistd.h>
#define ISATTY_STDERR() isatty(2)
static void sleep_ms(int ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
#endif

/* ---- Ctrl+C: the first ends the playout cleanly, the second quits at once ---- */

static volatile sig_atomic_t g_interrupts, g_sigints, g_quiet;
static FILE *g_log;
static int g_core_log;

static void note_ctrl_c(void)
{
    g_interrupts = 1;
    if (++g_sigints >= 2)
        _exit(130);
}

#if defined(_WIN32)
static BOOL WINAPI on_console_ctrl(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        note_ctrl_c();
        return TRUE;
    }
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        g_quiet = 1;
        g_interrupts = 1;
        return TRUE;
    }
    return FALSE;
}
static void install_interrupt_handler(void) { SetConsoleCtrlHandler(on_console_ctrl, TRUE); }
#else
static void on_signal(int sig)
{
    if (sig == SIGHUP)
        g_quiet = 1;
    if (sig == SIGINT)
        note_ctrl_c();
    else
        g_interrupts = 1;
}
static void install_interrupt_handler(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
}
#endif

/* ---- output ---- */

static int g_inplace_width;

static void finish_inplace(void)
{
    if (g_inplace_width > 0 && !g_quiet) {
        fprintf(stderr, "\r%*s\r", g_inplace_width, "");
        g_inplace_width = 0;
    }
}

static void say_line(int to_core_log, const char *line)
{
    if (g_log) {
        fputs(line, g_log);
        fputc('\n', g_log);
        fflush(g_log);
    }
    if (to_core_log && g_core_log)
        pin_log_file_write(line);
    if (g_quiet)
        return;
    finish_inplace();
    fputs(line, stderr);
    fputc('\n', stderr);
    fflush(stderr);
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    char line[PIN_PATH_MAX + 256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    say_line(1, line);
}

static void show(const pin_playout_status_t *st, int inplace)
{
    char line[PIN_TEXT_MAX + 256];
    pin_format_playout_status(st, line, sizeof(line));
    if (!inplace || g_quiet) {
        say("%s", line);
        return;
    }
    if (g_log) {
        fputs(line, g_log);
        fputc('\n', g_log);
    }
    int w = 119;
    line[w] = '\0';
    int len = (int)strlen(line);
    int pad = g_inplace_width > len ? g_inplace_width : len;
    fprintf(stderr, "\r%-*s", pad, line);
    fflush(stderr);
    g_inplace_width = pad;
}

/* the core's log lines: every level with --debug, else warnings and errors */
static void print_log_events(int debug)
{
    static const char *const names[] = { "debug", "info", "warning", "error" };
    pin_event_t ev;
    for (;;) {
        memset(&ev, 0, sizeof(ev));
        ev.size = sizeof(ev);
        if (!pin_poll_event(NULL, &ev))
            break;
        if (ev.kind != PIN_EVT_LOG || !(debug || ev.a >= 2))
            continue;
        size_t n = strlen(ev.text);
        while (n > 0 && (ev.text[n - 1] == '\n' || ev.text[n - 1] == '\r'))
            ev.text[--n] = '\0';
        if (n > 0) {
            char line[sizeof(ev.text) + 16];
            snprintf(line, sizeof(line), "%s: %s", names[ev.a < 0 ? 0 : ev.a > 3 ? 3 : ev.a], ev.text);
            say_line(0, line);
        }
    }
}

#if defined(_WIN32)
/* the arguments as UTF-8 (the C runtime's are in the ANSI code page) */
static char **utf8_argv(int *argc)
{
    int n = 0;
    wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w)
        return NULL;
    char **out = calloc((size_t)n + 1, sizeof(char *));
    for (int i = 0; out && i < n; i++) {
        int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
        out[i] = len > 0 ? malloc((size_t)len) : NULL;
        if (!out[i] || WideCharToMultiByte(CP_UTF8, 0, w[i], -1, out[i], len, NULL, NULL) <= 0) {
            out = NULL;
            break;
        }
    }
    LocalFree(w);
    if (out)
        *argc = n;
    return out;
}
static UINT g_console_cp;
static void restore_console_cp(void) { SetConsoleOutputCP(g_console_cp); }
#endif

int main(int argc, char **argv)
{
#if defined(_WIN32)
    {
        char **u = utf8_argv(&argc);
        if (u)
            argv = u;
        g_console_cp = GetConsoleOutputCP();
        if (g_console_cp && SetConsoleOutputCP(CP_UTF8))
            atexit(restore_console_cp);
    }
#endif
    pin_playout_cmdline_t c;
    memset(&c, 0, sizeof(c));
    c.size = sizeof(c);
    char err[256] = "";
    if (pin_playout_parse_args(argc - 1, (const char *const *)(argv + 1), &c, err, sizeof(err)) != PIN_OK) {
        fprintf(stderr, "error: %s\n", err[0] ? err : "bad arguments");
        return 1;
    }
    if (c.help) {
        fputs(pin_playout_help(), stdout);
        return 0;
    }
    if (c.version) {
        printf("MarvinPlayoutAnalog %s (%s)\n", pin_app_version(), pin_version_string());
        return 0;
    }
    /* --quiet: the status line only at the end (and warnings, errors) */
    const int inplace = ISATTY_STDERR() && !c.debug && !c.quiet;
    pin_set_log_level(c.debug ? 0 : 2);
    if (c.log_path[0] && !(g_log = fopen(c.log_path, "w")))
        fprintf(stderr, "warning: cannot write the log file %s\n", c.log_path);
    char core_log[PIN_PATH_MAX] = "";
    if (pin_log_file_start(NULL, "MarvinPlayoutAnalog", core_log, sizeof(core_log)) == PIN_OK) {
        g_core_log = 1;
        if (!c.quiet)
            say("Log: %s", core_log);
    }
    install_interrupt_handler();

    int rc;
    const char *dev = c.device[0] ? c.device : NULL;
    char why[512] = "";
    pin_playout_t *p = NULL;
    pin_status_t st = PIN_ERR_NOT_FOUND;
    if (!pin_playout_available(dev, why, sizeof(why))) {
        print_log_events(c.debug);
        say("error: cannot play out: %s", why[0] ? why : "no unit with analog outputs (MovieBox Deluxe, 700-USB, 710-USB)");
        rc = 2;
    } else if ((st = pin_playout_start(dev, &c.opts, &p)) != PIN_OK) {
        print_log_events(c.debug);
        say("error: cannot start the playout: %s", pin_strerror(st));
        rc = st == PIN_ERR_ARG ? 1 : 2;
    } else {
        print_log_events(c.debug);
        if (!c.quiet) {
            if (c.opts.source == PIN_PLAYOUT_BARS)
                say("Playing the colour bars out of S-Video and composite (Ctrl+C ends it)");
            else
                say("Playing %s out of S-Video, composite and the audio out (Ctrl+C ends it)",
                    strcmp(c.opts.path, "-") ? c.opts.path : "stdin");
        }
        pin_playout_status_t ps;
        int last_state = -1, last_hold = 0, cancelled = 0;
        double next = 0;
        const double period = inplace ? 0.2 : 1.0;
        for (;;) {
            print_log_events(c.debug);
            if (g_interrupts && !cancelled) {
                cancelled = 1;
                if (!c.quiet)
                    say("Stopping the playout...");
                break;
            }
            memset(&ps, 0, sizeof(ps));
            ps.size = sizeof(ps);
            if (pin_playout_get_status(p, &ps) != PIN_OK)
                break;
            if (ps.state == PIN_PLAYOUT_ENDED || ps.state == PIN_PLAYOUT_FAILED)
                break;
            double t = now_s();
            if (!c.quiet && ((int)ps.state != last_state || ps.holding != last_hold)) {
                last_state = (int)ps.state;
                last_hold = ps.holding;
                finish_inplace();
                show(&ps, 0);
                next = t + period;
            } else if (!c.quiet && t >= next) {
                show(&ps, inplace);
                next = t + period;
            }
            sleep_ms(50);
        }
        memset(&ps, 0, sizeof(ps));
        ps.size = sizeof(ps);
        pin_playout_get_status(p, &ps);
        pin_playout_stop(p);   /* the outputs go dark, the unit is let go */
        print_log_events(c.debug);
        finish_inplace();
        char line[PIN_TEXT_MAX + 256];
        if (ps.state == PIN_PLAYOUT_FAILED) {
            pin_format_playout_status(&ps, line, sizeof(line));
            say("error: %s", line);
        } else {
            ps.state = PIN_PLAYOUT_ENDED;   /* the totals as of the end or the stop */
            pin_format_playout_status(&ps, line, sizeof(line));
            say("%s%s", line, cancelled ? " (stopped by Ctrl+C)" : "");
        }
        rc = pin_playout_exit_code(&ps, cancelled);
    }
    if (rc != 0 && rc != 130 && core_log[0])
        say("Log: %s", core_log);
    if (g_core_log) {
        char ec[32];
        snprintf(ec, sizeof(ec), "exit code %d", rc);
        pin_log_file_write(ec);
        pin_log_file_stop();
    }
    if (g_log)
        fclose(g_log);
    return rc;
}
