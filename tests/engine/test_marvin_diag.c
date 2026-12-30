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

/* Diagnostics for a GUI that stops responding (marvin_diag.h): the log file in a directory, the
 * deletion of old ones, slow and stuck calls and the UI heartbeat, as they end up in the file. */

#include "marvin_api.h"
#include "marvin_diag.h"
#include "../core/marvin_fs.h"
#include "../core/marvin_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h> /* getpid (MinGW has it too) */
#if defined(_WIN32)
#include <windows.h>
#endif

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static void sleep_ms(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static char *read_all(const char *path)
{
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f)
        return NULL;
    static char buf[65536];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    fclose(f);
    return buf;
}

static void touch(const char *path)
{
    FILE *f = marvin_fs_fopen(path, "w");
    if (f)
        fclose(f);
}

int main(void)
{
    char dir[1100], tmp[1024];
    CHECK(marvin_diag_temp_dir(tmp, sizeof(tmp)) == 0 && tmp[0], "a temporary directory");
    snprintf(dir, sizeof(dir), "%s/marvin_diag_test_%d", tmp, (int)getpid());
    marvin_fs_mkdir(dir, 0700);

    /* pruning: only "<prefix>-YYYYMMDD-..." files whose date is old enough */
    char old_log[1200], new_log[1200], other[1200];
    snprintf(old_log, sizeof(old_log), "%s/T-20200101-120000-1.log", dir);
    time_t now = time(NULL);
    struct tm tm = *localtime(&now);
    snprintf(new_log, sizeof(new_log), "%s/T-%04d%02d%02d-000000-1.log", dir, tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday);
    snprintf(other, sizeof(other), "%s/Other-20200101-120000-1.log", dir);
    touch(old_log);
    touch(new_log);
    touch(other);

    char path[2048];
    CHECK(marvin_log_file_start(dir, "T", path, sizeof(path)) == MARVIN_OK, "log file started");
    CHECK(!marvin_fs_exists(old_log), "an old log deleted");
    CHECK(marvin_fs_exists(new_log), "today's log kept");
    CHECK(marvin_fs_exists(other), "another program's file kept");
    CHECK(strstr(path, "/T-") != NULL && strstr(path, ".log") != NULL, "the file's name");
    {
        char cur[2048], tiny[8];
        CHECK(marvin_log_file_path(cur, sizeof(cur)) == MARVIN_OK, "the open file's path");
#ifdef _WIN32
        CHECK(strchr(cur, '/') == NULL && strstr(cur, "\\T-") != NULL, "native separators");
#else
        CHECK(strcmp(cur, path) == 0, "the same path");
#endif
        CHECK(marvin_log_file_path(tiny, sizeof(tiny)) == MARVIN_ERR_ARG && tiny[0] == 0, "short buffer");
        CHECK(marvin_log_file_path(NULL, 0) == MARVIN_ERR_ARG, "no buffer");
    }

    marvin_set_log_level(1);
    marvin_logf(MARVIN_LOG_INFO, "hello from the core\n");
    marvin_logf(MARVIN_LOG_DEBUG, "a debug line\n");
    marvin_log_file_write("event state a=2");

    /* calls: slow when they return, stuck while they run */
    marvin_diag_set_times(0.05, 0.2, 0.3);
    marvin_diag_call_t c;
    marvin_diag_call_enter(&c, "marvin_slow_call");
    sleep_ms(120);
    marvin_diag_call_leave(&c);
    marvin_diag_call_enter(&c, "marvin_stuck_call");
    sleep_ms(700);
    marvin_diag_call_leave(&c);

    /* the heartbeat goes quiet while the "UI thread" is in a call, then comes back */
    marvin_ui_heartbeat(1);
    marvin_diag_call_enter(&c, "marvin_hanging_call");
    sleep_ms(800);
    marvin_diag_call_leave(&c);
    marvin_ui_heartbeat(1);
    marvin_ui_heartbeat(0);
    marvin_log_file_stop();
    marvin_log_file_write("after the stop");
    {
        char cur[64];
        CHECK(marvin_log_file_path(cur, sizeof(cur)) == MARVIN_ERR_STATE && cur[0] == 0, "no file after the stop");
    }

    char *text = read_all(path);
    CHECK(text != NULL, "log file readable");
    if (text) {
        CHECK(strstr(text, "] info: hello from the core\n") != NULL, "a core line with its level");
        CHECK(strstr(text, "a debug line") == NULL, "no debug line at info level");
        CHECK(strstr(text, "] event state a=2\n") != NULL, "a front end's line");
        CHECK(strstr(text, "diag: marvin_slow_call took") != NULL, "a slow call");
        CHECK(strstr(text, "diag: marvin_stuck_call has been running for") != NULL, "a stuck call while it runs");
        CHECK(strstr(text, "diag: marvin_stuck_call returned after") != NULL, "and when it returns");
        CHECK(strstr(text, "diag: the UI thread has not been back for") != NULL, "the UI thread silent");
        CHECK(strstr(text, "its call into the core now: marvin_hanging_call") != NULL, "with its call");
        CHECK(strstr(text, "diag: the UI thread is back after") != NULL, "and back");
        CHECK(strstr(text, "after the stop") == NULL, "nothing after the stop");
        if (g_failures)
            printf("--- log file ---\n%s--- end ---\n", text);
    }

    marvin_fs_remove(path);
    marvin_fs_remove(new_log);
    marvin_fs_remove(other);
#if defined(_WIN32)
    RemoveDirectoryA(dir);
#else
    rmdir(dir);
#endif
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
