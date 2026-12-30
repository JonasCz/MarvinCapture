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

#include "marvin_diag.h"
#include "../core/marvin_cond.h"
#include "../core/marvin_fs.h"
#include "../core/marvin_log.h"
#include "../core/marvin_thread_boost.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h> /* getpid (MinGW has it too) */

#if defined(_WIN32)
#include <windows.h>
#endif

/* ---- clock ------------------------------------------------------------------------------- */

static double now_s(void) { return (double)marvin_cond_mono_ns() / 1e9; }

/* ---- watched calls and the UI heartbeat --------------------------------------------------- */

#define SLOTS 32
#define REPORT_MAX 8

typedef struct {
    const char *name;   /* NULL: free */
    double t0;
    double report_after;   /* seconds of running at which it is logged next */
    pthread_t thread;
} slot_t;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static slot_t g_slots[SLOTS];
static int g_watchdog;          /* the watchdog thread runs */
static double g_slow_s = MARVIN_DIAG_SLOW_S, g_stuck_s = MARVIN_DIAG_STUCK_S, g_ui_s = MARVIN_DIAG_UI_S;
static int g_hb_on;
static double g_hb_last;        /* last heartbeat */
static double g_hb_reported;    /* > 0: the silence was logged, at this many seconds */
static pthread_t g_hb_thread;   /* the thread that calls marvin_ui_heartbeat() */

static void init_once(void) { marvin_cond_init_timed(&g_cond); }

static void lock(void)
{
    pthread_once(&g_once, init_once);
    pthread_mutex_lock(&g_mtx);
}

/* "marvin_close 2.9 s, marvin_get_status 2.1 s" of the calls running now on the UI thread (ui 1) or
 * on other threads (ui 0). Lock held. */
static void running_calls(double t, int ui, char *out, size_t cap)
{
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < SLOTS && len + 1 < cap; i++) {
        if (!g_slots[i].name || (pthread_equal(g_slots[i].thread, g_hb_thread) != 0) != ui)
            continue;
        int n = snprintf(out + len, cap - len, "%s%s %.1f s", len ? ", " : "", g_slots[i].name,
                         t - g_slots[i].t0);
        if (n < 0)
            break;
        len += (size_t)n;
    }
    if (!out[0])
        snprintf(out, cap, "none");
}

static void *watchdog_main(void *arg)
{
    (void)arg;
    double last_loop = now_s();
    lock();
    for (;;) {
        marvin_cond_timedwait_ms(&g_cond, &g_mtx, 200);
        double t = now_s();
        /* The loop itself was away for long: the computer slept (or this process was
         * stopped). Nobody was stuck; start counting again. */
        int slept = t - last_loop > 5.0;
        last_loop = t;
        char lines[REPORT_MAX][512];
        int nlines = 0;
        for (int i = 0; i < SLOTS; i++) {
            slot_t *sl = &g_slots[i];
            if (!sl->name)
                continue;
            if (slept) {
                sl->report_after = (t - sl->t0) + g_stuck_s;
                continue;
            }
            double ran = t - sl->t0;
            if (ran >= sl->report_after) {
                while (sl->report_after <= ran)
                    sl->report_after *= 2;
                if (nlines < REPORT_MAX)
                    snprintf(lines[nlines++], sizeof(lines[0]),
                             "diag: %s has been running for %.1f s\n", sl->name, ran);
            }
        }
        if (g_hb_on) {
            if (slept) {
                g_hb_last = t;
                g_hb_reported = 0;
            } else {
                double away = t - g_hb_last;
                double next = g_hb_reported > 0 ? g_hb_reported * 2 : g_ui_s;
                if (away >= next && nlines < REPORT_MAX) {
                    g_hb_reported = away;
                    char mine[200], others[200];
                    running_calls(t, 1, mine, sizeof(mine));
                    running_calls(t, 0, others, sizeof(others));
                    snprintf(lines[nlines++], sizeof(lines[0]),
                             "diag: the UI thread has not been back for %.1f s; its call into the "
                             "core now: %s; other calls into the core now: %s\n", away, mine, others);
                }
            }
        }
        if (nlines) {
            pthread_mutex_unlock(&g_mtx);
            for (int i = 0; i < nlines; i++)
                marvin_logf(MARVIN_LOG_WARN, "%s", lines[i]);
            lock();
        }
    }
    return NULL;
}

/* Lock held. */
static void ensure_watchdog(void)
{
    if (g_watchdog)
        return;
    pthread_t th;
    if (marvin_thread_create_masked(&th, watchdog_main, NULL) == 0) {
        pthread_detach(th);
        g_watchdog = 1;
    }
}

void marvin_diag_call_enter(marvin_diag_call_t *c, const char *name)
{
    c->slot = -1;
    c->t0 = now_s();
    lock();
    ensure_watchdog();
    for (int i = 0; i < SLOTS; i++) {
        if (!g_slots[i].name) {
            g_slots[i].name = name;
            g_slots[i].t0 = c->t0;
            g_slots[i].report_after = g_stuck_s;
            g_slots[i].thread = pthread_self();
            c->slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_mtx);
}

void marvin_diag_call_leave(marvin_diag_call_t *c)
{
    double took = now_s() - c->t0;
    const char *name = "?";
    int was_reported = 0;
    lock();
    if (c->slot >= 0) {
        slot_t *sl = &g_slots[c->slot];
        name = sl->name;
        was_reported = sl->report_after > g_stuck_s;
        sl->name = NULL;
    }
    double slow = g_slow_s;
    pthread_mutex_unlock(&g_mtx);
    if (took >= slow && c->slot >= 0)
        marvin_logf(took >= 1.0 ? MARVIN_LOG_WARN : MARVIN_LOG_INFO, "diag: %s %s %.0f ms\n", name,
                    was_reported ? "returned after" : "took", took * 1000.0);
}

void marvin_diag_heartbeat(int on)
{
    double t = now_s();
    double away = 0;
    lock();
    if (on) {
        ensure_watchdog();
        if (g_hb_on && g_hb_reported > 0)
            away = t - g_hb_last;
        g_hb_on = 1;
        g_hb_thread = pthread_self();
        g_hb_last = t;
        g_hb_reported = 0;
    } else {
        g_hb_on = 0;
        g_hb_reported = 0;
    }
    pthread_mutex_unlock(&g_mtx);
    if (away > 0)
        marvin_logf(MARVIN_LOG_WARN, "diag: the UI thread is back after %.1f s\n", away);
}

void marvin_diag_set_times(double slow_s, double stuck_s, double ui_s)
{
    lock();
    if (slow_s > 0) g_slow_s = slow_s;
    if (stuck_s > 0) g_stuck_s = stuck_s;
    if (ui_s > 0) g_ui_s = ui_s;
    pthread_mutex_unlock(&g_mtx);
}

/* ---- the log file -------------------------------------------------------------------------- */

static pthread_mutex_t g_file_mtx = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_file;
static char g_file_path[2048];  /* the file marvin_diag_log_file_start() made, "" none (g_file_mtx) */
static int g_file_level = MARVIN_LOG_INFO;

/* Local time now: year, month, day, hour, minute, second, millisecond. */
static void local_now(int p[7])
{
#if defined(_WIN32)
    SYSTEMTIME st;
    GetLocalTime(&st);
    p[0] = st.wYear; p[1] = st.wMonth; p[2] = st.wDay;
    p[3] = st.wHour; p[4] = st.wMinute; p[5] = st.wSecond; p[6] = st.wMilliseconds;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    p[0] = tm.tm_year + 1900; p[1] = tm.tm_mon + 1; p[2] = tm.tm_mday;
    p[3] = tm.tm_hour; p[4] = tm.tm_min; p[5] = tm.tm_sec; p[6] = (int)(ts.tv_nsec / 1000000);
#endif
}

static void stamp(char *out, size_t cap)
{
    int p[7];
    local_now(p);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d", p[0], p[1], p[2], p[3], p[4], p[5], p[6]);
}

static void file_write(const char *tag, const char *text)
{
    pthread_mutex_lock(&g_file_mtx);
    if (g_file) {
        char ts[48];   /* 7 fields of up to 5 digits (a WORD) with their separators, and the NUL */
        stamp(ts, sizeof(ts));
        size_t n = strlen(text);
        while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r'))
            n--;
        if (fprintf(g_file, "[%s] %s%.*s\n", ts, tag, (int)n, text) < 0 || fflush(g_file) != 0) {
            /* the disk went away or is full: stop rather than fail on every line */
            fclose(g_file);
            g_file = NULL;
        }
    }
    pthread_mutex_unlock(&g_file_mtx);
}

void marvin_diag_log_file_line(int level, const char *msg)
{
    if (!msg || level < g_file_level)
        return;
    static const char *const tags[] = { "debug: ", "info: ", "warning: ", "error: " };
    file_write(level >= 0 && level <= 3 ? tags[level] : "", msg);
}

void marvin_diag_log_file_text(const char *line)
{
    if (line)
        file_write("", line);
}

void marvin_diag_log_file_level(int level) { g_file_level = level; }

int marvin_diag_temp_dir(char *out, size_t cap)
{
    if (!out || cap < 2)
        return -1;
    out[0] = 0;
#if defined(_WIN32)
    wchar_t w[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, w);
    if (n == 0 || n > MAX_PATH)
        return -1;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) <= 0)
        return -1;
#else
#if defined(__APPLE__)
    size_t got = confstr(_CS_DARWIN_USER_TEMP_DIR, out, cap);
    if (got == 0 || got > cap)
        out[0] = 0;
#endif
    if (!out[0]) {
        const char *t = getenv("TMPDIR");
        snprintf(out, cap, "%s", t && t[0] ? t : "/tmp");
    }
#endif
    size_t len = strlen(out);
    while (len > 1 && (out[len - 1] == '/' || out[len - 1] == '\\'))
        out[--len] = 0;
    return out[0] ? 0 : -1;
}

int marvin_diag_prune(const char *dir, const char *prefix, int keep_days, time_t now)
{
    marvin_fs_dir_t *d = marvin_fs_opendir(dir);
    if (!d)
        return 0;
    size_t plen = strlen(prefix);
    int removed = 0;
    const char *name;
    while ((name = marvin_fs_readdir(d)) != NULL) {
        /* <prefix>-YYYYMMDD-HHMMSS-<pid>.log */
        size_t len = strlen(name);
        if (len < plen + 1 + 8 + 1 + 6 + 1 + 1 + 4 || strncmp(name, prefix, plen) != 0 ||
            name[plen] != '-' || strcmp(name + len - 4, ".log") != 0)
            continue;
        int y, mo, da;
        if (sscanf(name + plen + 1, "%4d%2d%2d-", &y, &mo, &da) != 3 || y < 2000 || mo < 1 ||
            mo > 12 || da < 1 || da > 31)
            continue;
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = y - 1900;
        tm.tm_mon = mo - 1;
        tm.tm_mday = da;
        tm.tm_hour = 12;
        tm.tm_isdst = -1;
        time_t day = mktime(&tm);
        if (day == (time_t)-1 || difftime(now, day) <= (double)keep_days * 86400.0)
            continue;
        char path[2048];
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        if (marvin_fs_remove(path) == 0)
            removed++;
    }
    marvin_fs_closedir(d);
    return removed;
}

int marvin_diag_log_file_start(const char *dir, const char *prefix, char *path_out, size_t cap)
{
    char tmp[1024];
    if (!dir || !dir[0]) {
        if (marvin_diag_temp_dir(tmp, sizeof(tmp)) != 0)
            return -1;
        dir = tmp;
    }
    if (!prefix || !prefix[0])
        prefix = "MarvinCapture";
    marvin_diag_prune(dir, prefix, MARVIN_DIAG_KEEP_DAYS, time(NULL));

    int p[7];
    local_now(p);
    char path[2048];
    snprintf(path, sizeof(path), "%s/%s-%04d%02d%02d-%02d%02d%02d-%d.log", dir, prefix,
             p[0], p[1], p[2], p[3], p[4], p[5], (int)getpid());
    FILE *f = marvin_fs_fopen(path, "wb");
    if (!f)
        return -1;
    pthread_mutex_lock(&g_file_mtx);
    FILE *old = g_file;
    g_file = f;
    snprintf(g_file_path, sizeof(g_file_path), "%s", path);
    pthread_mutex_unlock(&g_file_mtx);
    if (old)
        fclose(old);
    if (path_out && cap)
        snprintf(path_out, cap, "%s", path);
    return 0;
}

void marvin_diag_log_file_stop(void)
{
    pthread_mutex_lock(&g_file_mtx);
    FILE *f = g_file;
    g_file = NULL;
    g_file_path[0] = 0;
    pthread_mutex_unlock(&g_file_mtx);
    if (f)
        fclose(f);
}

int marvin_diag_log_file_path(char *out, size_t cap)
{
    if (!out || cap == 0)
        return -1;
    pthread_mutex_lock(&g_file_mtx);
    size_t n = strlen(g_file_path);
    int ok = n > 0 && n < cap;
    if (ok)
        memcpy(out, g_file_path, n + 1);
    pthread_mutex_unlock(&g_file_mtx);
    if (!ok) {
        out[0] = 0;
        return -1;
    }
#if defined(_WIN32)
    /* the file was made as "<dir>/<name>": Explorer's /select wants backslashes */
    for (char *p = out; *p; p++)
        if (*p == '/')
            *p = '\\';
#endif
    return 0;
}
