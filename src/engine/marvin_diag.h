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
 * Diagnostics for a GUI that stops responding, written to the log (and so to the console and the
 * log file below):
 *
 *   - Slow and stuck calls: the API functions a GUI calls from its UI thread are watched
 *     (marvin_api.c). One that returns after more than MARVIN_DIAG_SLOW_S is logged with its time;
 *     one still running after MARVIN_DIAG_STUCK_S is logged while it runs (again at twice the
 *     time, and so on), so a call that never returns is seen too.
 *   - UI heartbeat: a GUI calls marvin_ui_heartbeat(1) from its UI thread's timer. When it has not
 *     done so for MARVIN_DIAG_UI_S, a watchdog thread logs it with the watched calls running at
 *     that moment, and when the heartbeat comes back, for how long the UI thread was away.
 *   - The log file: every log line (and a GUI's own console lines) also goes to a file in the
 *     system's temporary directory, written by the thread that logs, so it is complete even
 *     while the UI thread hangs. Files of this kind older than MARVIN_DIAG_KEEP_DAYS are deleted
 *     when a new one is started.
 */

#ifndef MARVIN_DIAG_H
#define MARVIN_DIAG_H

#include <stddef.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_DIAG_SLOW_S 0.25
#define MARVIN_DIAG_STUCK_S 2.0
#define MARVIN_DIAG_UI_S 3.0
#define MARVIN_DIAG_KEEP_DAYS 7

typedef struct {
    int slot;       /* -1: not watched (table full) */
    double t0;
} marvin_diag_call_t;

void marvin_diag_call_enter(marvin_diag_call_t *c, const char *name);
void marvin_diag_call_leave(marvin_diag_call_t *c);

/* marvin_ui_heartbeat(): 1 = the UI thread is alive now (starts watching), 0 = stop watching. */
void marvin_diag_heartbeat(int on);

/* Starts the log file in dir (NULL or "": the system's temporary directory) named
 * "<prefix>-YYYYMMDD-HHMMSS-<pid>.log"; deletes "<prefix>-*.log" files there whose date is
 * more than MARVIN_DIAG_KEEP_DAYS days old. Writes the path to path_out. 0 = ok, -1 = failed.
 * A second call closes the first file. */
int marvin_diag_log_file_start(const char *dir, const char *prefix, char *path_out, size_t cap);
void marvin_diag_log_file_stop(void);
/* The started file's path (Windows: with backslashes) into out. 0, or -1 (out "") when no file
 * was started, it was stopped, or cap is too short. */
int marvin_diag_log_file_path(char *out, size_t cap);
/* A core log line (level as marvin_log_level_t, text with or without its newline). */
void marvin_diag_log_file_line(int level, const char *msg);
/* A front end's own line, as it printed it to its console. */
void marvin_diag_log_file_text(const char *line);
/* Lowest level written to the file (default 1 = info). */
void marvin_diag_log_file_level(int level);

/* The system's temporary directory (Windows: GetTempPath, macOS: the per-user one from
 * confstr, else TMPDIR, else /tmp), without a trailing separator. 0 = ok. */
int marvin_diag_temp_dir(char *out, size_t cap);

/* For tests: the times above in seconds (<= 0 keeps the value), and the pruning on its own
 * (returns the number of files deleted; now as for time()). */
void marvin_diag_set_times(double slow_s, double stuck_s, double ui_s);
int marvin_diag_prune(const char *dir, const char *prefix, int keep_days, time_t now);

#ifdef __cplusplus
}
#endif

#endif
