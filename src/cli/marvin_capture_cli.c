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
 * MarvinCaptureCLI -- the command-line front end of marvin-core (docs/cli.md).
 * A thin shell: the argument parser, the step sequencer and the help text all
 * live in the core (pin_script_*); this file opens the device, runs the script,
 * shows steps, log lines and a status line, and turns Ctrl-C into
 * pin_script_cancel(). It links nothing but marvin-core. All human output goes
 * to stderr (stdout is reserved for the stream); only --help prints to stdout.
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
#include <sys/ioctl.h>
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

/* ---- Ctrl-C, terminal loss, termination --------------------------------- */

static volatile sig_atomic_t g_interrupts;   /* nonzero: a clean stop was requested */
static volatile sig_atomic_t g_sigints;      /* Ctrl+C presses so far */
static volatile sig_atomic_t g_quiet;        /* the terminal is gone: print nothing more */
static FILE *g_log;                          /* --log FILE: a copy of everything said */

/* Any stop request. Idempotent: a terminal close can deliver SIGHUP and SIGTERM within
 * milliseconds, and neither may cut the finalising short. */
static void note_stop(void)
{
    g_interrupts = 1;
}

/* Only a repeated Ctrl+C means "quit now" (files left unfinalised), as in ffmpeg. */
static void note_ctrl_c(void)
{
    note_stop();
    if (++g_sigints >= 2)
        _exit(130);
}

#if defined(_WIN32)
static HANDLE g_finalised;   /* set once the files are finalised: the console handler waits for it */

static BOOL WINAPI on_console_ctrl(DWORD type)
{
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        note_ctrl_c();
        return TRUE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        /* Windows ends the process when this handler returns (and after a few seconds at the
         * latest): request the stop, then block until the main thread has finalised the files. */
        g_quiet = 1;
        note_stop();
        if (g_finalised)
            WaitForSingleObject(g_finalised, INFINITE);
        return TRUE;
    }
    return FALSE;
}
static void install_interrupt_handler(void)
{
    g_finalised = CreateEventW(NULL, TRUE, FALSE, NULL);
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
}
static void signal_finalised(void)
{
    if (g_finalised)
        SetEvent(g_finalised);
}
#else
static void on_signal(int sig)
{
    if (sig == SIGHUP)
        g_quiet = 1;   /* the terminal is gone: its writes would fail */
    if (sig == SIGINT)
        note_ctrl_c();
    else
        note_stop();
}
static void install_interrupt_handler(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGQUIT, on_signal);
}
static void signal_finalised(void) {}
#endif

/* ---- output ------------------------------------------------------------- */

static int g_inplace_width;   /* > 0: an in-place status line of this width is on screen */

static int console_width(void)
{
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO ci;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &ci))
        return ci.srWindow.Right - ci.srWindow.Left + 1;
#else
    struct winsize ws;
    if (ioctl(2, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return ws.ws_col;
#endif
    return 80;
}

/* Wipes the in-place status line so the next printed line starts clean. */
static void finish_inplace(void)
{
    if (g_inplace_width > 0 && !g_quiet) {
        fprintf(stderr, "\r%*s\r", g_inplace_width, "");
        g_inplace_width = 0;
    }
}

static int g_core_log;   /* the core's log file runs (pin_log_file_start) */

/* One line to the terminal and --log FILE; to_core_log: also into the core's log file (not for
 * the core's own log lines, which it writes there itself). */
static void say_line(int to_core_log, const char *line)
{
    if (g_log) {
        /* the file gets it even when the terminal is gone */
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

/* --log FILE: opened (overwritten) before the session, UTF-8 path. */
static void open_log(const char *path, int argc, char **argv)
{
    if (!path)
        return;
#if defined(_WIN32)
    int wl = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *w = wl > 0 ? malloc((size_t)wl * sizeof(wchar_t)) : NULL;
    if (w && MultiByteToWideChar(CP_UTF8, 0, path, -1, w, wl) > 0)
        g_log = _wfopen(w, L"w");
    free(w);
#else
    g_log = fopen(path, "w");
#endif
    if (!g_log) {
        fprintf(stderr, "warning: cannot write the log file %s; logging to the terminal only\n", path);
        return;
    }
    /* the command line first, to know what the log is of */
    fputs("MarvinCaptureCLI", g_log);
    for (int i = 1; i < argc; i++)
        fprintf(g_log, strchr(argv[i], ' ') ? " \"%s\"" : " %s", argv[i]);
    fputc('\n', g_log);
    fflush(g_log);
}

static void show_status(pin_session_t *s, int inplace)
{
    pin_status_snapshot_t st;
    if (g_quiet)
        return;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (pin_get_status(s, &st) != PIN_OK)
        return;
    char line[512];
    pin_format_status_line(&st, line, sizeof(line));
    if (!inplace) {
        say("%s", line);
        return;
    }
    int w = console_width() - 1;
    if (w < 20)
        w = 20;
    if (w > (int)sizeof(line) - 1)
        w = (int)sizeof(line) - 1;
    line[w] = '\0';
    int len = (int)strlen(line);
    int pad = g_inplace_width > len ? g_inplace_width : len;
    fprintf(stderr, "\r%-*s", pad, line);
    fflush(stderr);
    g_inplace_width = pad;
}

/* The totals of the capture that just ended, as a line that stays on screen. */
static void print_capture_summary(pin_session_t *s)
{
    pin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (pin_get_capture_end_status(s, &st) != PIN_OK)
        return;
    char line[256];
    pin_format_capture_summary(&st, line, sizeof(line));
    say("%s", line);
}

/* ---- help wrapping ------------------------------------------------------ */

/* Terminal width of stdout in columns, or 0 when it is not a terminal (then nothing is wrapped). */
static int stdout_columns(void)
{
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO ci;
    if (_isatty(_fileno(stdout)) && GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &ci))
        return ci.srWindow.Right - ci.srWindow.Left + 1;
    return 0;
#else
    struct winsize ws;
    if (isatty(1) && ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return ws.ws_col;
    return 0;
#endif
}

/* The help text has one logical line per entry and no line width of its own. Wrap each line at
 * `width` on spaces, continuing under the entry's text: "  --opt   description" hangs under the
 * description, "  - item" under the item text, anything else under its own indent. */
static void print_wrapped(FILE *f, const char *text, int width)
{
    if (width <= 0) {
        fputs(text, f);
        return;
    }
    if (width < 40)
        width = 40;
    width -= 1;   /* never write into the last column: some terminals wrap early there */
    while (*text) {
        const char *eol = strchr(text, '\n');
        size_t len = eol ? (size_t)(eol - text) : strlen(text);
        size_t indent = 0;
        while (indent < len && text[indent] == ' ')
            indent++;
        size_t hang = indent;
        if (indent == 2 && indent < len) {
            if (text[2] == '-' && len > 3 && text[3] == ' ') {
                hang = 4;                              /* bullet */
            } else {
                for (size_t i = 3; i + 1 < len; i++)   /* first gap of 2+ spaces: description column */
                    if (text[i] == ' ' && text[i + 1] == ' ') {
                        size_t j = i;
                        while (j < len && text[j] == ' ')
                            j++;
                        if (j < len)
                            hang = j;
                        break;
                    }
            }
        } else if (indent >= 2 && indent < len && text[indent] == '-' && indent + 1 < len && text[indent + 1] == ' ') {
            hang = indent + 2;
        }
        if ((int)hang > width / 2)
            hang = 0;
        size_t pos = 0;
        int first = 1;
        while (pos < len || first) {
            size_t pad = first ? 0 : hang;
            size_t room = (size_t)width - pad;
            size_t take = len - pos;
            if (take > room) {
                size_t cut = room;
                while (cut > 0 && text[pos + cut] != ' ')
                    cut--;
                /* do not break inside the leading indentation of the first row */
                if (cut <= (first ? indent : 0))
                    cut = room;
                take = cut;
            }
            for (size_t i = 0; i < pad; i++)
                fputc(' ', f);
            fwrite(text + pos, 1, take, f);
            fputc('\n', f);
            pos += take;
            while (pos < len && text[pos] == ' ')
                pos++;
            first = 0;
            if (pos >= len)
                break;
        }
        /* (an empty line, len == 0: the first loop iteration already wrote the newline) */
        text += len + (eol ? 1 : 0);
    }
}

/* ---- device table ------------------------------------------------------- */

/* One "  - " bullet, wrapped under its text like the help. */
static void print_bullet(FILE *f, const char *text)
{
    char line[1400];
    snprintf(line, sizeof(line), "  - %s\n", text);
    print_wrapped(f, line, stdout_columns());
}

/* Everything that costs capture reliability, in one block: USB hubs between the computer and
 * a device, then the computer's own power settings (pin_perf_check). Prints nothing if there
 * is nothing to say. */
static void print_performance_recommendations(FILE *f, int behind_hub)
{
    int host = pin_perf_check();
    if (!behind_hub && !host)
        return;
    fprintf(f, "\nPerformance recommendations:\n");
    if (behind_hub) {
        char text[1024];
        snprintf(text, sizeof(text), "One or more devices are connected via a USB hub. %s",
                 pin_usb_hub_hint());
        print_bullet(f, text);
    }
    for (int kind = 1; kind <= PIN_PERF_POWER_PLAN; kind <<= 1) {
        if (!(host & kind))
            continue;
        print_bullet(f, pin_perf_text(kind));
        const char *fix = pin_perf_fix(kind);
        while (*fix) {
            const char *eol = strchr(fix, '\n');
            int n = eol ? (int)(eol - fix) : (int)strlen(fix);
            fprintf(f, "    %.*s\n", n, fix);
            fix += n + (eol ? 1 : 0);
        }
    }
}

/* "Update available" block (pin_update_refresh: downloads at most once a week, else uses the
 * result of the last check). Prints nothing when this is the newest version or nothing is
 * known (offline, ...). */
static void print_update_notice(FILE *f)
{
    pin_update_info_t u;
    memset(&u, 0, sizeof(u));
    u.size = sizeof(u);
    if (!pin_update_refresh(&u, 3000))
        return;
    char text[256];
    pin_format_update(&u, text, sizeof(text));
    fprintf(f, "Update available:\n");
    print_bullet(f, text);
    const char *notes = u.notes;
    while (*notes) {
        const char *eol = strchr(notes, '\n');
        int n = eol ? (int)(eol - notes) : (int)strlen(notes);
        char line[PIN_UPDATE_NOTES_MAX + 8];
        snprintf(line, sizeof(line), "    %.*s\n", n, notes);
        print_wrapped(f, line, stdout_columns());
        notes += n + (eol ? 1 : 0);
    }
    if (u.download_url[0])
        fprintf(f, "    Download: %s\n", u.download_url);
    fputc('\n', f);
}

/* want: -d ID with --list-devices (only that unit), NULL: every unit. Returns 0, or 1 when want
 * names no unit. */
static int print_device_table(FILE *f, const char *want)
{
    pin_device_info_t devs[16];
    for (int i = 0; i < 16; i++) {
        memset(&devs[i], 0, sizeof(devs[i]));
        devs[i].size = sizeof(devs[i]);
    }
    int n = pin_enumerate(devs, 16);
    if (n <= 0) {
        fprintf(f, "No devices found.\n");
        return want && *want && strcmp(want, "first") != 0;
    }
    int shown = n > 16 ? 16 : n;
    if (want && *want) {
        n = shown = pin_device_filter(devs, shown, want);
        if (n == 0) {
            fprintf(f, "No device %s found.\n", want);
            return 1;
        }
    }
    int no_driver = 0, behind_hub = 0;
    char table[4096];
    pin_device_table_text(devs, n, shown, table, sizeof(table), &no_driver, &behind_hub);
    fputs(table, f);
    for (int i = 0; no_driver && i < shown; i++) {
        char why[256];
        if (devs[i].state == PIN_DEV_NO_DRIVER && pin_device_unavailable_reason(&devs[i], why, sizeof(why))) {
            fprintf(f, "%s: %s.\n", devs[i].id, why);   /* the platform's remedy (pin_api.c) */
            break;
        }
    }
    print_performance_recommendations(f, behind_hub);
    return 0;
}

/* ---- --playout ---------------------------------------------------------- */

static void print_log_events(int debug);

/* --playout: no session; the playout takes the unit itself (pin_playout_*). Status once a second
 * (in place on a terminal), Ctrl+C stops it. Exit 0 at the end (file end / --playout-time), 130
 * after Ctrl+C, 2 when the unit cannot play or the playout failed. */
static int run_playout(const pin_script_t *sc, const pin_playout_opts_t *po, int inplace)
{
    const char *dev = pin_script_device(sc);
    char why[512] = "";
    if (!pin_playout_available(dev, why, sizeof(why))) {
        print_log_events(pin_script_debug(sc));
        say("error: cannot play out: %s", why[0] ? why : "no unit with analog outputs");
        return 2;
    }
    if (po->source == PIN_PLAYOUT_FILE)
        say("Playout of %s%s", po->path, po->seconds > 0 ? " (limited by --playout-time)" : "");
    else
        say("Playout of the A/V sync test clip (%s)", po->ntsc ? "NTSC" : "PAL");
    pin_playout_t *p = NULL;
    pin_status_t st = pin_playout_start(dev, po, &p);
    print_log_events(pin_script_debug(sc));
    if (st != PIN_OK) {
        say("error: cannot start the playout: %s", pin_strerror(st));
        return st == PIN_ERR_ARG ? 1 : 2;
    }
    int cancelled = 0, exit_code;
    double next_status = 0;
    const double period = inplace ? 0.2 : 1.0;
    pin_playout_status_t ps;
    char line[PIN_TEXT_MAX + 256];
    for (;;) {
        print_log_events(pin_script_debug(sc));
        if (g_interrupts > 0 && !cancelled) {
            cancelled = 1;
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
        if (t >= next_status && !g_quiet) {
            pin_format_playout_status(&ps, line, sizeof(line));
            if (inplace) {
                int w = console_width() - 1;
                if (w < 20)
                    w = 20;
                if (w < (int)sizeof(line))
                    line[w] = 0;
                int len = (int)strlen(line);
                int pad = g_inplace_width > len ? g_inplace_width : len;
                fprintf(stderr, "\r%-*s", pad, line);
                fflush(stderr);
                g_inplace_width = pad;
            } else {
                say("%s", line);
            }
            next_status = t + period;
        }
        sleep_ms(50);
    }
    memset(&ps, 0, sizeof(ps));
    ps.size = sizeof(ps);
    pin_playout_get_status(p, &ps);
    pin_playout_stop(p);
    print_log_events(pin_script_debug(sc));
    finish_inplace();
    if (ps.state == PIN_PLAYOUT_FAILED) {
        pin_format_playout_status(&ps, line, sizeof(line));
        say("error: %s", line);
        exit_code = ps.error == PIN_ERR_CODEC ? 1 : 2;
    } else {
        ps.state = PIN_PLAYOUT_ENDED;   /* the totals as of the end or the stop */
        pin_format_playout_status(&ps, line, sizeof(line));
        say("%s%s", line, cancelled ? " (stopped by Ctrl+C)" : "");
        exit_code = cancelled ? 130 : 0;
    }
    return exit_code;
}

/* ---- main --------------------------------------------------------------- */

static const char *log_level_name(int level)
{
    switch (level) {
    case 0: return "debug";
    case 1: return "info";
    case 2: return "warning";
    default: return "error";
    }
}

/* The core's log lines are process-wide events (pin_poll_event(NULL)), not
 * part of the session's queue. Prints them: every level with --debug,
 * else warnings and errors. */
static void print_log_events(int debug)
{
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
            snprintf(line, sizeof(line), "%s: %s", log_level_name(ev.a), ev.text);
            say_line(0, line);   /* the core's log file has it already */
        }
    }
}

#if defined(_WIN32)
#include <shellapi.h>
/* The C runtime hands main() the arguments in the ANSI code page (cp1252 or similar unless the
 * "UTF-8 for worldwide language support" switch is on), so "--capture C:\Café\clip" would
 * reach the core as "CafÃ©" or with '?' for letters outside it. Every path in the core is
 * UTF-8: rebuild argv from the UTF-16 command line. The strings live until the process ends. */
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
            out = NULL;   /* out of memory at startup: keep the runtime's arguments */
            break;
        }
    }
    LocalFree(wargv);
    if (out)
        *argc = n;
    return out;
}

static UINT g_console_cp;
static void restore_console_cp(void)
{
    SetConsoleOutputCP(g_console_cp);
}
#endif

int main(int argc, char **argv)
{
#if defined(_WIN32)
    {
        char **u = utf8_argv(&argc);
        if (u)
            argv = u;
        /* the core's texts and file names are UTF-8 too; the console is shared with the shell
         * that started us, so its code page is put back on the way out */
        g_console_cp = GetConsoleOutputCP();
        if (g_console_cp && SetConsoleOutputCP(CP_UTF8))
            atexit(restore_console_cp);
    }
#endif
    /* Hidden: the help text alone, unwrapped and without the device list; the build copies it into
     * docs/cli.md (scripts/sync-cli-help.sh). */
    if (argc == 2 && strcmp(argv[1], "--help-text") == 0) {
        fputs(pin_script_help(), stdout);
        return 0;
    }
    pin_script_t *sc = NULL;
    char err[256] = "";
    pin_status_t st = pin_script_parse(argc - 1, (const char *const *)(argv + 1), &sc, err, sizeof(err));
    if (st != PIN_OK) {
        fprintf(stderr, "error: %s\nRun MarvinCaptureCLI --help for usage.\n",
                err[0] ? err : pin_strerror(st));
        return 1;
    }
    if (pin_script_help_requested(sc)) {
        print_wrapped(stdout, pin_script_help(), stdout_columns());
        fputc('\n', stdout);
        print_update_notice(stdout);
        print_device_table(stdout, NULL);
        pin_script_free(sc);
        return 0;
    }
    if (pin_script_version_requested(sc)) {
        printf("MarvinCaptureCLI %s (%s)\n", pin_app_version(), pin_version_string());
        pin_script_free(sc);
        return 0;
    }
    if (pin_script_list_devices_requested(sc)) {
        /* --debug and -d apply wherever they stand on the line */
        const int dbg = pin_script_debug(sc);
        pin_set_log_level(dbg ? 0 : 2);
        int rc = print_device_table(stdout, pin_script_device(sc));
        print_log_events(dbg);
        pin_script_free(sc);
        return rc;
    }
    pin_playout_opts_t playout;
    memset(&playout, 0, sizeof(playout));
    if (pin_script_playout_requested(sc, &playout)) {
        const int debug = pin_script_debug(sc);
        pin_set_log_level(debug ? 0 : 2);
        open_log(pin_script_log_path(sc), argc, argv);
        char core_log[PIN_PATH_MAX] = "";
        if (pin_log_file_start(NULL, "MarvinCaptureCLI", core_log, sizeof(core_log)) == PIN_OK) {
            g_core_log = 1;
            pin_log_file_write("MarvinCaptureCLI --playout");
            say("Log: %s", core_log);
        }
        install_interrupt_handler();
        int rc = run_playout(sc, &playout, ISATTY_STDERR() && !debug);
        if (rc != 0 && rc != 130 && core_log[0])
            say("Log: %s", core_log);
        if (g_core_log) {
            char ec[32];
            snprintf(ec, sizeof(ec), "exit code %d", rc);
            pin_log_file_write(ec);
            pin_log_file_stop();
            g_core_log = 0;
        }
        if (g_log) {
            fclose(g_log);
            g_log = NULL;
        }
        signal_finalised();
        pin_script_free(sc);
        return rc;
    }
    if (!pin_script_needs_session(sc)) {
        fprintf(stderr, "error: the command line has settings but no action (such as --capture).\n"
                        "Run MarvinCaptureCLI --help for usage.\n");
        pin_script_free(sc);
        return 1;
    }

#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);   /* --capture -: a reader that exits is an error return, not a kill */
#endif
    const int debug = pin_script_debug(sc);
    const int tty = ISATTY_STDERR() ? 1 : 0;
    const int inplace = tty && !debug;
    pin_set_log_level(debug ? 0 : 2);
    open_log(pin_script_log_path(sc), argc, argv);
    /* A log of every run, where the GUI keeps its own (the system's temporary folder, cleaned
     * after 7 days): the core's info lines too, which the terminal shows only with --debug. */
    char core_log[PIN_PATH_MAX] = "";
    if (pin_log_file_start(NULL, "MarvinCaptureCLI", core_log, sizeof(core_log)) == PIN_OK) {
        g_core_log = 1;
        char cmd[PIN_PATH_MAX + 64];
        size_t cl = (size_t)snprintf(cmd, sizeof(cmd), "MarvinCaptureCLI %s:", pin_app_version());
        for (int i = 1; i < argc && cl < sizeof(cmd); i++)
            cl += (size_t)snprintf(cmd + cl, sizeof(cmd) - cl, strchr(argv[i], ' ') ? " \"%s\"" : " %s", argv[i]);
        pin_log_file_write(cmd);
        say("Log: %s", core_log);
    } else {
        core_log[0] = 0;
    }
    install_interrupt_handler();

    pin_session_t *s = NULL;
    st = pin_open(pin_script_device(sc), &s);
    print_log_events(debug);
    if (st != PIN_OK) {
        say("error: cannot open the device: %s", pin_strerror(st));
        if (g_core_log)
            pin_log_file_stop();
        pin_script_free(sc);
        return 2;
    }
    {
        /* by usb: id only that unit is looked at, no other one is opened */
        pin_device_info_t open_dev;
        memset(&open_dev, 0, sizeof(open_dev));
        open_dev.size = sizeof(open_dev);
        const pin_device_info_t *d = pin_open_device_info(pin_script_device(sc), &open_dev) ? &open_dev : NULL;
        if (d) {
            char sn[PIN_NAME_MAX];
            pin_format_serial(d->serial, sn, sizeof(sn));
            say("Device: %s (%s)%s%s", d->name, d->id, sn[0] ? ", serial " : "", sn);
        }
        print_performance_recommendations(stderr, d && d->hub_depth > 0);
    }

    st = pin_script_run(s, sc);
    if (st != PIN_OK) {
        say("error: cannot run the script: %s", pin_strerror(st));
        pin_close(s);
        pin_script_free(sc);
        return 2;
    }

    char last_error[PIN_PATH_MAX] = "";
    char ended_text[PIN_PATH_MAX] = "";   /* the capture's end as printed: DONE repeats it as the reason */
    int exit_code = 2;
    int done = 0, cancelled = 0;
    double next_status = 0;
    const double period = inplace ? 0.2 : 1.0;
    while (!done) {
        if (g_interrupts > 0 && !cancelled) {
            cancelled = 1;
            say("Stopping, finishing the file(s)... press Ctrl+C again to quit at once");
            pin_script_cancel(s);
        }
        pin_event_t ev;
        int got = 0;
        print_log_events(debug);
        for (;;) {
            memset(&ev, 0, sizeof(ev));
            ev.size = sizeof(ev);
            if (!pin_poll_event(s, &ev))
                break;
            got = 1;
            switch (ev.kind) {
            case PIN_EVT_STEP:
                say("[%d/%d] %s", ev.a + 1, pin_script_step_count(sc), ev.text);
                break;
            case PIN_EVT_MESSAGE:
                say("%s", ev.text);
                break;
            case PIN_EVT_LOG:   /* the session queue carries none today; kept for safety */
                break;
            case PIN_EVT_ERROR:
                say("error: %s", ev.text);
                snprintf(last_error, sizeof(last_error), "%s", ev.text);
                break;
            case PIN_EVT_FILE_OPENED:
                say("Writing %s", ev.text);
                break;
            case PIN_EVT_FILE_CLOSED:
                if (ev.a == PIN_OK)
                    say("Closed %s", ev.text);
                else
                    say("Closed %s with an error: %s", ev.text, pin_strerror((pin_status_t)ev.a));
                break;
            case PIN_EVT_CAPTURE_ENDED:
                say("%s", ev.text);
                snprintf(ended_text, sizeof(ended_text), "%s", ev.text);
                print_capture_summary(s);
                break;
            case PIN_EVT_NO_VIDEO:   /* the same sentence was just printed as the capture's end */
                snprintf(last_error, sizeof(last_error), "%s", ev.text);   /* ... and is the exit-5 reason: not twice */
                break;
            case PIN_EVT_DONE:
                exit_code = ev.a;
                if (ev.a != 0 && ev.text[0] && strcmp(ev.text, last_error) != 0 &&
                    strcmp(ev.text, ended_text) != 0)
                    say(ev.a == 130 ? "%s" : "error: %s", ev.text);
                done = 1;
                break;
            default:
                break;
            }
            if (done)
                break;
        }
        if (done)
            break;
        double t = now_s();
        if (t >= next_status) {
            show_status(s, inplace);
            next_status = t + period;
        }
        if (!got)
            sleep_ms(50);
    }
    finish_inplace();
    pin_close(s);
    print_log_events(debug);
    if (cancelled)
        say("Stopped by Ctrl+C: the file(s) are finished and complete.");
    if (exit_code != 0 && core_log[0])
        say("Log: %s", core_log);   /* again at the end, where it is seen after a failure */
    if (g_core_log) {
        char ec[32];
        snprintf(ec, sizeof(ec), "exit code %d", exit_code);
        pin_log_file_write(ec);
        pin_log_file_stop();
        g_core_log = 0;
    }
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
    signal_finalised();
    pin_script_free(sc);
    return exit_code;
}
