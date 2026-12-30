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
 * Core-wide logging. Replaces the fprintf(stderr, ...) calls that used to be
 * scattered through src/core so a future GUI (which has nowhere sane to send
 * stderr) can install its own sink -- queue lines as events, show them in a
 * log pane, whatever -- without the core caring who is listening.
 *
 * The default sink writes the lines to stderr. marvin-core installs its own
 * (marvin_api.c): the lines become MARVIN_EVT_LOG events for the front end, filtered
 * by marvin_set_log_level(); MarvinCaptureCLI --debug lowers it to debug.
 */

#ifndef MARVIN_LOG_H
#define MARVIN_LOG_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MARVIN_LOG_DEBUG = 0, /* high-rate / diagnostic-only detail (per-transfer timing, hex dumps) */
    MARVIN_LOG_INFO,   /* normal progress ("device opened", "streaming started") */
    MARVIN_LOG_WARN,   /* recovered from, but worth a human's attention */
    MARVIN_LOG_ERROR,  /* the operation failed */
} marvin_log_level_t;

/* Called once per marvin_logf(), with the fully-formatted line (newline included
 * if the format string had one, exactly as fprintf would have produced).
 * May be called from any thread that calls into the core; the message is
 * already formatted into a caller-local buffer, so the sink itself only
 * needs to be safe to call concurrently with itself (the default one just
 * does an fwrite, which is). */
typedef void (*marvin_log_sink_fn)(marvin_log_level_t level, const char *msg, void *user);

/* Installs a new sink. Pass fn == NULL to restore the default (stderr) sink.
 * Not itself thread-safe to call concurrently with marvin_logf() or with
 * another marvin_log_set_sink() -- set it once at startup before other threads
 * are logging. */
void marvin_log_set_sink(marvin_log_sink_fn fn, void *user);

/* Formats and dispatches one log line to the current sink. printf-format
 * checked by GCC/Clang so a bad format string is still caught at compile
 * time as before. gnu_printf (not the bare "printf" archetype) is used
 * deliberately: on MinGW targets, "printf" resolves to the ms_printf
 * archetype, which doesn't know %zu/%lld and would warn on the size_t/long
 * formats this codebase uses throughout. gnu_printf is available and
 * correct on every GCC target this project builds on. Clang outside Windows
 * (Apple's, the Android NDK's) doesn't know gnu_printf (it would drop the
 * check with a warning), so it gets "printf", which there is the C99 one that
 * does know %zu/%lld. */
#if defined(__clang__) && (defined(__APPLE__) || defined(__ANDROID__))
__attribute__((format(printf, 2, 3)))
#elif defined(__GNUC__)
__attribute__((format(gnu_printf, 2, 3)))
#endif
void marvin_logf(marvin_log_level_t level, const char *fmt, ...);

void marvin_vlogf(marvin_log_level_t level, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_LOG_H */
