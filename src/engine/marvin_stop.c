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

#include "marvin_stop.h"
#include "marvin_format_opts.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

uint64_t marvin_stop_disk_reserve(uint64_t margin, uint64_t writer_backlog)
{
    return (margin ? margin : MARVIN_STOP_DISK_MARGIN) + writer_backlog;
}

uint64_t marvin_stop_file_cap(uint64_t limit)
{
    return limit - limit / 64;
}

uint64_t marvin_stop_file_cap_queued(uint64_t limit, uint64_t queue_max)
{
    if (!limit)
        return 0;
    uint64_t extra = queue_max ? queue_max + MARVIN_STOP_TRAILER_RESERVE : 0;
    if (limit != MARVIN_FAT32_FILE_MAX)
        extra = (uint64_t)((double)extra * (double)limit / (double)MARVIN_FAT32_FILE_MAX);
    uint64_t margin = limit / 64 + extra;
    if (margin > limit / 2)
        margin = limit / 2;
    return limit - margin;
}

/* "4 GB" (what a user knows FAT32's 4 GiB as), or a test's limit in MB */
static void limit_size(uint64_t limit, char *out, size_t cap)
{
    if (limit == MARVIN_FAT32_FILE_MAX)
        snprintf(out, cap, "4 GB");
    else
        snprintf(out, cap, "%.1f MB", (double)limit / 1e6);
}

void marvin_stop_file_limit_text(uint64_t limit, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    char size[32];
    limit_size(limit, size, sizeof(size));
    snprintf(out, cap, "the file reached the %s size limit of the FAT32 drive", size);
}

void marvin_stop_file_limit_note(uint64_t limit, int analog, double minutes, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    char size[32], when[80];
    limit_size(limit, size, sizeof(size));
    long m = minutes > 0 ? (long)minutes : 0;
    if (analog && m < 1)
        snprintf(when, sizeof(when), "stop in less than a minute");
    else if (analog)
        snprintf(when, sizeof(when), "stop after about %ld minute%s", m, m == 1 ? "" : "s");
    else if (m < 1)
        snprintf(when, sizeof(when), "go on in a new file more than once a minute");
    else if (m == 1)
        snprintf(when, sizeof(when), "go on in a new file about every minute");
    else
        snprintf(when, sizeof(when), "go on in a new file about every %ld minutes", m);
    snprintf(out, cap, "This is a FAT32 drive: files on it cannot be larger than %s, so the capture will %s.",
             size, when);
}

int marvin_stop_abnormal(marvin_stop_reason_t reason)
{
    switch (reason) {
    case MARVIN_STOP_DEVICE_LOST:
    case MARVIN_STOP_CAMERA_LOST:
    case MARVIN_STOP_DISK_FULL:
    case MARVIN_STOP_WRITE_ERROR:
    case MARVIN_STOP_ERROR:
    case MARVIN_STOP_PIPE_SLOW:
    case MARVIN_STOP_PIPE_CLOSED:
    case MARVIN_STOP_DISK_SLOW:
    case MARVIN_STOP_DECODE_SLOW:
        return 1;
    default:
        return 0;
    }
}

void marvin_stop_format_duration(double seconds, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    long n = seconds > 0 ? (long)seconds : 0;
    if (n >= 3600)
        snprintf(out, cap, "%ldh%02ldm%02lds", n / 3600, (n / 60) % 60, n % 60);
    else if (n >= 60)
        snprintf(out, cap, "%ldm%02lds", n / 60, n % 60);
    else
        snprintf(out, cap, "%lds", n);
}

static const char *default_detail(marvin_stop_reason_t reason)
{
    switch (reason) {
    case MARVIN_STOP_NO_SIGNAL:  return "there was no signal for too long";
    case MARVIN_STOP_TIME_LIMIT: return "the time limit was reached";
    case MARVIN_STOP_END_OF_TAPE: return "the end of the tape was reached";
    case MARVIN_STOP_DEVICE_LOST: return "the capture device was disconnected";
    case MARVIN_STOP_CAMERA_LOST: return "the FireWire connection to the camera was interrupted";
    case MARVIN_STOP_DISK_FULL:  return "the output drive is almost full";
    case MARVIN_STOP_WRITE_ERROR: return "writing the file failed";
    case MARVIN_STOP_ERROR:     return "of an error";
    case MARVIN_STOP_PIPE_SLOW: return "the program reading the output can't keep up";
    case MARVIN_STOP_PIPE_CLOSED: return "the program reading the output exited";
    case MARVIN_STOP_DISK_SLOW:  return "the output drive could not keep up";
    case MARVIN_STOP_DECODE_SLOW: return "this computer could not keep up with the analog stream";
    default:                   return NULL;
    }
}

void marvin_stop_decode_slow_text(int software, const char *why, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    const char *w = why && why[0] ? why : NULL;
    if (software)
        snprintf(out, cap, "this computer could not run the software decoder fast enough%s%s%s; set Decoder to "
                 "Hardware, or close other programs",
                 w ? " (" : "", w ? w : "", w ? ")" : "");
    else
        snprintf(out, cap, "this computer could not keep up with the analog stream%s%s%s; close other programs",
                 w ? " (" : "", w ? w : "", w ? ")" : "");
    marvin_utf8_trim_end(out);
}

void marvin_stop_message_no_video(marvin_stop_reason_t reason, const char *path, const char *detail,
                                  char *out, size_t cap)
{
    if (!out || !cap)
        return;
    int n;
    if (!path || !path[0] || (path[0] == '-' && !path[1]))
        n = snprintf(out, cap, "No video received; nothing was captured to standard output.");
    else   /* a script hands over "name." (extension stripped: it is not known yet) */
        n = snprintf(out, cap, "No video received; nothing was captured to %.*s.",
                     (int)(strlen(path) - (path[strlen(path) - 1] == '.' ? 1 : 0)), path);
    if (!detail || !detail[0])
        detail = default_detail(reason);
    if (reason != MARVIN_STOP_USER && detail && n > 0 && (size_t)n < cap)
        snprintf(out + n, cap - (size_t)n, " The capture stopped because %s.", detail);
    marvin_utf8_trim_end(out);  /* a long path cut at the buffer's end */
}

void marvin_stop_message(marvin_stop_reason_t reason, double captured_s, const char *detail,
                         char *out, size_t cap)
{
    if (!out || !cap)
        return;
    char dur[32];
    marvin_stop_format_duration(captured_s, dur, sizeof(dur));
    if (!detail || !detail[0])
        detail = default_detail(reason);
    if (marvin_stop_abnormal(reason)) {
        snprintf(out, cap, "Capture stopped with %s captured, because %s.", dur, detail ? detail : "of an error");
    } else {
        /* the user's own stop has no reason to give */
        int n = snprintf(out, cap, "Capture finished: %s captured.", dur);
        if (reason != MARVIN_STOP_USER && detail && n > 0 && (size_t)n < cap)
            snprintf(out + n, cap - (size_t)n, " %c%s.", toupper((unsigned char)detail[0]), detail + 1);
    }
    marvin_utf8_trim_end(out);
}

void marvin_stop_append_missing(char *out, size_t cap, uint64_t frames)
{
    if (!out || !cap || !frames)
        return;
    size_t n = strlen(out);
    if (n >= cap)
        return;
    snprintf(out + n, cap - n, " %llu frame%s of the tape %s missing: the camera could not be brought back to %s.",
             (unsigned long long)frames, frames == 1 ? "" : "s", frames == 1 ? "is" : "are",
             frames == 1 ? "it" : "them");
    marvin_utf8_trim_end(out);
}

marvin_stop_reason_t marvin_stop_writer_failure(marvin_format_t fmt, marvin_status_t last_error,
                                                int sink_fail, char *detail, size_t cap)
{
    if (!detail || !cap)
        return MARVIN_STOP_WRITE_ERROR;
    detail[0] = 0;
    int hdv = marvin_fmt_hdv_repairs(fmt);
    const char *raw = hdv ? "the raw transport stream (.m2t)" : "raw DV (.dv)";
    switch (sink_fail) {
    case MARVIN_SINK_FAIL_NO_AUDIO:
        snprintf(detail, cap, "the %s stream carries no audio; capture to %s to keep the video "
                 "without sound", hdv ? "HDV" : "DV", raw);
        return MARVIN_STOP_ERROR;
    case MARVIN_SINK_FAIL_AUDIO_LATE:
        snprintf(detail, cap, "a second audio track (the second stereo pair of 32 kHz DV audio) "
                 "began after the file was started and cannot be added to it; capture to %s to "
                 "keep it", raw);
        return MARVIN_STOP_ERROR;
    case MARVIN_SINK_FAIL_AUDIO_ENCODER:
        snprintf(detail, cap, "this build has no MP2 audio encoder to fill gaps in the HDV audio; "
                 "capture to %s instead", raw);
        return MARVIN_STOP_ERROR;
    }
    if (last_error == MARVIN_ERR_CODEC) {
        if (marvin_fmt_is_hwenc(fmt) || fmt == MARVIN_FMT_ANALOG_FFV1_MKV) {
            snprintf(detail, cap, "the video encoder failed");
            return MARVIN_STOP_ERROR;
        }
        if (sink_fail == MARVIN_SINK_FAIL_REENCODE_BEHIND) {
            snprintf(detail, cap, "checking and repairing the HDV stream could not keep "
                     "up with the capture (too slow a computer, or too much damage); capture to the "
                     "format \"Raw transport stream\" (.m2t) instead");
            return MARVIN_STOP_ERROR;
        }
        if (hdv) {
            snprintf(detail, cap, "repairing a damaged part of the HDV stream failed");
            return MARVIN_STOP_ERROR;
        }
    }
    return MARVIN_STOP_WRITE_ERROR;
}

#define MARVIN_ELLIPSIS "\xe2\x80\xa6"  /* U+2026, 3 bytes */

void marvin_utf8_trim_end(char *s)
{
    if (!s)
        return;
    size_t n = strlen(s), i = n, cont = 0;
    while (i > 0 && cont < 4 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) {
        i--;
        cont++;
    }
    if (cont == 0) {
        if (n && ((unsigned char)s[n - 1] & 0xC0) == 0xC0)
            s[n - 1] = 0;       /* a lead byte without its continuation bytes */
        return;
    }
    if (i == 0) {
        s[0] = 0;               /* nothing but continuation bytes */
        return;
    }
    unsigned char lead = (unsigned char)s[i - 1];
    size_t need = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 0;
    if (need == 0)
        s[i] = 0;               /* stray continuation bytes */
    else if (cont + 1 < need)
        s[i - 1] = 0;           /* the last character is incomplete */
}

void marvin_utf8_copy(char *out, size_t cap, const char *src)
{
    if (!out || !cap)
        return;
    snprintf(out, cap, "%s", src ? src : "");
    if (src && strlen(src) >= cap)
        marvin_utf8_trim_end(out);
}

/* The first bytes of s, at most max, ending on a character boundary. */
static size_t utf8_head(const char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max)
        return n;
    while (max > 0 && ((unsigned char)s[max] & 0xC0) == 0x80)
        max--;
    return max;
}

/* name, or its start and end around an ellipsis when it is longer than max bytes. */
static void shorten_middle(const char *name, size_t max, char *out, size_t cap)
{
    size_t n = strlen(name);
    if (n <= max || max < 8) {
        marvin_utf8_copy(out, cap, name);
        return;
    }
    size_t keep = max - 3, head = utf8_head(name, keep / 2);
    size_t tail_from = n - (keep - keep / 2);
    while (tail_from < n && ((unsigned char)name[tail_from] & 0xC0) == 0x80)
        tail_from++;
    snprintf(out, cap, "%.*s" MARVIN_ELLIPSIS "%s", (int)head, name, name + tail_from);
}

void marvin_stop_append_close_failure(char *out, size_t cap, const char *name, int more, const char *error)
{
    if (!out || !cap)
        return;
    if (!name)
        name = "";
    if (!error)
        error = "";
    const char *also = more ? " (and other files)" : "";
    char tail[MARVIN_PATH_MAX + 160];
    snprintf(tail, sizeof(tail), " But %s%s could not be written completely: %s.", name, also, error);
    size_t len = strlen(out);
    if (len + strlen(tail) < cap) {
        memcpy(out + len, tail, strlen(tail) + 1);
        return;
    }
    /* the name gets at most a third of the room, the rest of the sentence keeps its words */
    char short_name[MARVIN_PATH_MAX];
    shorten_middle(name, cap / 3, short_name, sizeof(short_name));
    snprintf(tail, sizeof(tail), " But %s%s could not be written completely: %s.", short_name, also,
             error);
    size_t tl = strlen(tail);
    if (tl + 1 > cap) {             /* a tiny buffer: as much of the sentence as fits */
        marvin_utf8_copy(out, cap, tail + 1);
        return;
    }
    if (len + tl >= cap) {
        /* the text before it is cut to make room: "..." where it was cut */
        size_t room = cap - 1 - tl;
        size_t keep = room >= 3 ? utf8_head(out, room - 3) : 0;
        if (room >= 3) {
            memcpy(out + keep, MARVIN_ELLIPSIS, 3);
            keep += 3;
        }
        out[keep] = 0;
        len = keep;
    }
    memcpy(out + len, tail, tl + 1);
}
