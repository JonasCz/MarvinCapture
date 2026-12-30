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

/* Why a capture ended, as one sentence every GUI shows the same way, and the
 * disk space a capture keeps free so its file can still be finished. */

#ifndef MARVIN_STOP_H
#define MARVIN_STOP_H

#include "../api/marvin_api.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Space kept free on the output drive beyond the writer's queue: room for the
 * container's index / trailer when the file is closed (an AVI idx1 or a MOV
 * moov is ~16-32 bytes per frame, a few MB per hour). */
#define MARVIN_STOP_DISK_MARGIN (64ull << 20)

/* Bytes that must stay free for the open file to be finished: the margin and
 * what the writer has queued but not written yet. margin 0 = MARVIN_STOP_DISK_MARGIN. */
uint64_t marvin_stop_disk_reserve(uint64_t margin, uint64_t writer_backlog);

/* The largest file FAT32 takes: 4 GiB less a byte. Larger writes fail (EFBIG). */
#define MARVIN_FAT32_FILE_MAX 0xFFFFFFFFull

/* How big a file may grow on a drive whose files cannot pass `limit` bytes (FAT32), counting what
 * the capture writes into it: limit less 1/64 (64 MiB of FAT32's 4 GiB), which leaves room for
 * what a container adds when it is closed (an AVI index, a MOV's moov: a few MB) and for the
 * units on their way while a cut waits for a place a file may start. 0 for no limit. */
uint64_t marvin_stop_file_cap(uint64_t limit);

/* What a container may still add at close beyond the file's data (a MOV moov, MKV cues). */
#define MARVIN_STOP_TRAILER_RESERVE (16ull << 20)

/* marvin_stop_file_cap() for a sink that holds up to queue_max bytes of its own before they reach
 * the file (HDV MOV / MKV: its decode queue and the pictures waiting behind a repair) and adds an
 * index at close: the cap is lower by queue_max and MARVIN_STOP_TRAILER_RESERVE as well, so a file
 * cut at the cap still fits under the limit when the sink empties its queues into it while it
 * is closed. A limit other than FAT32's (a test's) gets the same share of it; the margin is never
 * more than half the limit. */
uint64_t marvin_stop_file_cap_queued(uint64_t limit, uint64_t queue_max);

/* "the file reached the 4 GB size limit of the FAT32 drive" (a limit other than FAT32's own,
 * from a test, in MB): the detail of a capture that had to stop there (analog; DV and HDV go on
 * in a new file). */
void marvin_stop_file_limit_text(uint64_t limit, char *out, size_t cap);

/* The output check's note for a FAT32 drive (marvin_output_check_t.message): "This is a FAT32 drive:
 * files on it cannot be larger than 4 GB, so the capture will go on in a new file about every 19 minutes."
 * (DV and HDV), or for analog "... so the capture will stop after about 3 minutes.". minutes:
 * how long a file lasts at the format's rate. */
void marvin_stop_file_limit_note(uint64_t limit, int analog, double minutes, char *out, size_t cap);

/* marvin_stop_reason_abnormal(): device / camera gone, disk full, write or other error. */
int marvin_stop_abnormal(marvin_stop_reason_t reason);

/* "12m30s" / "1h02m05s" / "45s", rounded down (what was captured). */
void marvin_stop_format_duration(double seconds, char *out, size_t cap);

/* A normal end: "Capture finished: 12m30s captured. <Detail>."; an abnormal one (marvin_stop_abnormal()):
 * "Capture stopped with 12m30s captured, because <detail>." detail (no capital, no full stop) may be
 * NULL / "" for the reason's default wording; MARVIN_STOP_USER has none. */
void marvin_stop_message(marvin_stop_reason_t reason, double captured_s, const char *detail,
                         char *out, size_t cap);

/* MARVIN_STOP_DECODE_SLOW's detail (for marvin_stop_message): "this computer could not run the software
 * decoder fast enough (<why>); set Decoder to Hardware, or
 * close other programs" (software: araw), else that it could not keep up with the analog stream.
 * why: marvin_keepup_why()'s text, may be NULL / "". */
void marvin_stop_decode_slow_text(int software, const char *why, char *out, size_t cap);

/* Appends " 12 frames of the tape are missing: the camera could not be brought back to them." (frames a
 * retry gave up on, marvin_retry_stats_t.missing); nothing for 0. */
void marvin_stop_append_missing(char *out, size_t cap, uint64_t frames);

/* "No video received; nothing was captured to PATH." for a capture that ended
 * without a single frame (path "-" or NULL: "... to standard output"), then, unless
 * reason is MARVIN_STOP_USER, " The capture stopped because <detail>." (detail as for
 * marvin_stop_message()). */
void marvin_stop_message_no_video(marvin_stop_reason_t reason, const char *path, const char *detail,
                                  char *out, size_t cap);

/* Why a sink ended the capture on purpose (marvin_sink_status_t.fail_reason): something the file
 * must have is missing or cannot be written correctly, so the capture fails rather than leave a
 * file that looks fine but is not. */
enum {
    MARVIN_SINK_FAIL_NONE = 0,
    MARVIN_SINK_FAIL_REENCODE_BEHIND = 1, /* HDV MOV / MKV: checking or repairing cannot keep up */
    MARVIN_SINK_FAIL_NO_AUDIO,            /* the DV / HDV stream carries no audio */
    MARVIN_SINK_FAIL_AUDIO_LATE,          /* an audio track began after the file's header was out */
    MARVIN_SINK_FAIL_AUDIO_ENCODER,       /* HDV: no MP2 encoder for the silence that fills a gap */
};

/* The reason and wording for a capture whose writer failed (the file's sink reported
 * last_error and, if it failed on purpose, sink_fail, a MARVIN_SINK_FAIL_*). A sink_fail, or a
 * codec error of a sink that encodes (H.264 / HEVC, FFV1) or of the HDV repair, is
 * MARVIN_STOP_ERROR with its own sentence in detail; anything else is MARVIN_STOP_WRITE_ERROR with
 * an empty detail. */
marvin_stop_reason_t marvin_stop_writer_failure(marvin_format_t fmt, marvin_status_t last_error,
                                                int sink_fail, char *detail, size_t cap);

/* Cuts a string that ends in the middle of a UTF-8 character (snprintf() cut it at a byte
 * count) back to the last whole character. */
void marvin_utf8_trim_end(char *s);

/* Copies src into out (cap bytes); a src that does not fit is cut at a character boundary. */
void marvin_utf8_copy(char *out, size_t cap, const char *src);

/* Appends " But NAME could not be written completely: ERROR." (" (and other files)" after
 * NAME when more; ERROR is the error's text, marvin_strerror()) to the sentence in out (cap bytes). That sentence always stays whole: when it
 * does not fit, a long NAME is shortened in the middle and the text before it is cut, on
 * character boundaries, with an ellipsis. */
void marvin_stop_append_close_failure(char *out, size_t cap, const char *name, int more, const char *error);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_STOP_H */
