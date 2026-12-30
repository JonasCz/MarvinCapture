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
 * FFmpeg writes its own messages ("Concealing bitstream errors", "Detected
 * timecode is invalid", "MediaCodec configure failed", ...) straight to
 * stderr, which clutters a command line and is invisible in a GUI. This
 * routes them into the core log instead: errors as warnings, everything else
 * at debug level (the log level decides what shows). Installed by the
 * preview (marvin_preview.c) and by the encoder probe (marvin_hwenc.c), whichever
 * runs first.
 */

#include "marvin_sink.h"
#include "../core/marvin_foldlog.h"
#include "../core/marvin_log.h"

#include <libavutil/log.h>
#include <libavutil/time.h>

#include <pthread.h>
#include <stdarg.h>
#include <string.h>

/* marvin_sink_av_log_quiet(): an encoder probe expects some attempts to fail */
static __thread int t_quiet;

static void sink_av_log(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_INFO)
        return;
    /* what the HDV decoder says when it is handed the middle of a picture before the first
     * sequence header: harmless, the preview just waits for the next GOP */
    if (fmt && strstr(fmt, "Invalid frame dimensions"))
        level = AV_LOG_DEBUG + 1;
    /* libavformat's dv demuxer (the per-frame audio demux in sink_rewrap.c and sink_hwenc.c)
     * logs this at error level whenever the first subcode pack of a frame is not a timecode
     * pack (blank 0xFF subcode, as in tests/data/dv-ntsc.dv). It only feeds a metadata tag we
     * never use; the capture's own timecode comes from dv_subcode.c */
    if (fmt && strstr(fmt, "timecode is invalid"))
        return;     /* once per frame: not even for the debug log */
    /* the preview's DV decoder, for every damaged block of a frame (hundreds per frame): the
     * capture's own error counters (dv_error.c) say the same, per frame; this only floods the
     * log until lines are dropped */
    if (fmt && (strstr(fmt, "Concealing bitstream errors") || strstr(fmt, "AC EOB marker is absent")))
        return;
    if (t_quiet)
        level = AV_LOG_DEBUG + 1;
    /* anything else a decoder says about every damaged block or picture: once a minute, with how often */
    unsigned more = 0;
    if (level <= AV_LOG_ERROR) {
        static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
        static marvin_fold_msgs_t said;
        pthread_mutex_lock(&mtx);
        int say = marvin_fold_msg(&said, (unsigned long long)(av_gettime_relative() / 1000), fmt, &more);
        pthread_mutex_unlock(&mtx);
        if (!say)
            return;
    }
    static __thread int in_line_prefix;
    char line[512];
    int prefix = in_line_prefix;
    av_log_format_line(avcl, level, fmt, vl, line, (int)sizeof(line), &prefix);
    in_line_prefix = prefix;
    if (more) {
        line[strcspn(line, "\r\n")] = 0;
        marvin_logf(MARVIN_LOG_WARN, "ffmpeg: %s (and %u more like it since the last such line)\n", line, more);
        return;
    }
    marvin_logf(level <= AV_LOG_ERROR ? MARVIN_LOG_WARN : MARVIN_LOG_DEBUG, "ffmpeg: %s", line);
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void install(void) { av_log_set_callback(sink_av_log); }

void marvin_sink_av_log_install(void)
{
    pthread_once(&g_once, install);
}

void marvin_sink_av_log_quiet(int quiet)
{
    t_quiet = quiet != 0;
}
