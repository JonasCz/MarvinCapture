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
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

int main(void)
{
    char b[256];
    marvin_stop_format_duration(750.9, b, sizeof(b));
    CHECK(strcmp(b, "12m30s") == 0, "minutes, rounded down");
    marvin_stop_format_duration(3725, b, sizeof(b));
    CHECK(strcmp(b, "1h02m05s") == 0, "hours");
    marvin_stop_format_duration(-1, b, sizeof(b));
    CHECK(strcmp(b, "0s") == 0, "negative is 0s");

    marvin_stop_message(MARVIN_STOP_USER, 45, NULL, b, sizeof(b));
    CHECK(strcmp(b, "Capture finished: 45s captured.") == 0, "user stop has no reason");
    marvin_stop_message(MARVIN_STOP_NO_SIGNAL, 3024, "there was no camera or deck signal for 5 minutes", b, sizeof(b));
    CHECK(strcmp(b, "Capture finished: 50m24s captured. There was no camera or deck signal for 5 minutes.") == 0,
          "a normal end is no failure");
    marvin_stop_message(MARVIN_STOP_TIME_LIMIT, 60, NULL, b, sizeof(b));
    CHECK(strcmp(b, "Capture finished: 1m00s captured. The time limit was reached.") == 0, "normal, default wording");
    marvin_stop_message(MARVIN_STOP_CAMERA_LOST, 750, NULL, b, sizeof(b));
    CHECK(strcmp(b, "Capture stopped with 12m30s captured, because the FireWire connection "
                    "to the camera was interrupted.") == 0, "default wording");
    marvin_stop_message(MARVIN_STOP_DISK_FULL, 60, "the output drive is almost full (60 MB left)", b, sizeof(b));
    CHECK(strcmp(b, "Capture stopped with 1m00s captured, because the output drive is almost "
                    "full (60 MB left).") == 0, "caller's detail");
    marvin_stop_message(MARVIN_STOP_ERROR, 1, "", b, sizeof(b));
    CHECK(strcmp(b, "Capture stopped with 1s captured, because of an error.") == 0, "empty detail");

    {
        char d[200];
        marvin_stop_decode_slow_text(1, "it fell 2.7 s behind", d, sizeof(d));
        marvin_stop_message(MARVIN_STOP_DECODE_SLOW, 30, d, b, sizeof(b));
        CHECK(strcmp(b, "Capture stopped with 30s captured, because this computer could not run the software "
                        "decoder fast enough (it fell 2.7 s behind); set Decoder to Hardware, "
                        "or close other programs.") == 0, "decode slow wording (software)");
        marvin_stop_decode_slow_text(0, NULL, d, sizeof(d));
        CHECK(strcmp(d, "this computer could not keep up with the analog stream; close other programs") == 0,
              "decode slow wording (hardware decoder)");
        marvin_stop_message(MARVIN_STOP_DECODE_SLOW, 30, NULL, b, sizeof(b));
        CHECK(strstr(b, "could not keep up with the analog stream") != NULL, "decode slow default wording");
    }
    marvin_stop_message(MARVIN_STOP_USER, 45, NULL, b, sizeof(b));
    marvin_stop_append_missing(b, sizeof(b), 0);
    CHECK(strcmp(b, "Capture finished: 45s captured.") == 0, "nothing missing, nothing said");
    marvin_stop_append_missing(b, sizeof(b), 1);
    CHECK(strcmp(b, "Capture finished: 45s captured. 1 frame of the tape is missing: the camera could not be "
                    "brought back to it.") == 0, "one missing frame");
    marvin_stop_message(MARVIN_STOP_USER, 45, NULL, b, sizeof(b));
    marvin_stop_append_missing(b, sizeof(b), 250);
    CHECK(strcmp(b, "Capture finished: 45s captured. 250 frames of the tape are missing: the camera could not be "
                    "brought back to them.") == 0, "missing frames");

    marvin_stop_message(MARVIN_STOP_PIPE_SLOW, 30, NULL, b, sizeof(b));
    CHECK(strcmp(b, "Capture stopped with 30s captured, because the program reading the output "
                    "can't keep up.") == 0, "pipe slow wording");
    marvin_stop_message(MARVIN_STOP_PIPE_CLOSED, 30, NULL, b, sizeof(b));
    CHECK(strcmp(b, "Capture stopped with 30s captured, because the program reading the output "
                    "exited.") == 0, "pipe closed wording");
    marvin_stop_message_no_video(MARVIN_STOP_USER, "tape.dv", NULL, b, sizeof(b));
    CHECK(strcmp(b, "No video received; nothing was captured to tape.dv.") == 0, "no video, user stop");
    marvin_stop_message_no_video(MARVIN_STOP_USER, "tape.", NULL, b, sizeof(b));
    CHECK(strcmp(b, "No video received; nothing was captured to tape.") == 0, "trailing dot dropped");
    marvin_stop_message_no_video(MARVIN_STOP_NO_SIGNAL, "clips/tape", "there was no video signal for 2 minutes",
                                 b, sizeof(b));
    CHECK(strcmp(b, "No video received; nothing was captured to clips/tape. The capture stopped "
                    "because there was no video signal for 2 minutes.") == 0, "no video, caller's detail");
    marvin_stop_message_no_video(MARVIN_STOP_END_OF_TAPE, "-", NULL, b, sizeof(b));
    CHECK(strcmp(b, "No video received; nothing was captured to standard output. The capture stopped "
                    "because the end of the tape was reached.") == 0, "no video, stdout, default detail");
    marvin_stop_message_no_video(MARVIN_STOP_USER, NULL, NULL, b, sizeof(b));
    CHECK(strstr(b, "standard output") != NULL, "no video, no path");
    CHECK(marvin_stop_disk_reserve(0, 0) == MARVIN_STOP_DISK_MARGIN, "default margin");
    CHECK(marvin_stop_disk_reserve(10, 20) == 30, "margin + backlog");
    CHECK(marvin_stop_file_cap(MARVIN_FAT32_FILE_MAX) == MARVIN_FAT32_FILE_MAX - (64ull << 20) + 1,
          "FAT32: files grow to 4 GiB less 64 MiB");
    CHECK(marvin_stop_file_cap(0) == 0, "no limit");
    /* HDV MOV / MKV: their queues and the trailer are under the limit too */
    CHECK(marvin_stop_file_cap_queued(MARVIN_FAT32_FILE_MAX, 0) == marvin_stop_file_cap(MARVIN_FAT32_FILE_MAX),
          "no queue: the plain cap");
    CHECK(marvin_stop_file_cap_queued(MARVIN_FAT32_FILE_MAX, 224ull << 20) ==
              MARVIN_FAT32_FILE_MAX - (64ull << 20) + 1 - (224ull << 20) - MARVIN_STOP_TRAILER_RESERVE,
          "FAT32 cap less the queues and the trailer reserve");
    CHECK(marvin_stop_file_cap_queued(MARVIN_FAT32_FILE_MAX, 224ull << 20) + (224ull << 20) +
              MARVIN_STOP_TRAILER_RESERVE < MARVIN_FAT32_FILE_MAX, "a full queue and a trailer still fit");
    CHECK(marvin_stop_file_cap_queued(2000000, 224ull << 20) < marvin_stop_file_cap(2000000) &&
              marvin_stop_file_cap_queued(2000000, 224ull << 20) >= 1000000,
          "a test's limit gets the same share, never more than half");
    CHECK(marvin_stop_file_cap_queued(0, 224ull << 20) == 0, "no limit, no cap");
    marvin_stop_file_limit_text(MARVIN_FAT32_FILE_MAX, b, sizeof(b));
    CHECK(strcmp(b, "the file reached the 4 GB size limit of the FAT32 drive") == 0, "FAT32 text");
    marvin_stop_file_limit_text(2000000, b, sizeof(b));
    CHECK(strcmp(b, "the file reached the 2.0 MB size limit of the FAT32 drive") == 0, "test limit text");
    marvin_stop_file_limit_note(MARVIN_FAT32_FILE_MAX, 0, 19.6, b, sizeof(b));
    CHECK(strcmp(b, "This is a FAT32 drive: files on it cannot be larger than 4 GB, so the capture will go on "
                    "in a new file about every 19 minutes.") == 0, "FAT32 note, DV");
    marvin_stop_file_limit_note(MARVIN_FAT32_FILE_MAX, 1, 3.4, b, sizeof(b));
    CHECK(strcmp(b, "This is a FAT32 drive: files on it cannot be larger than 4 GB, so the capture will stop "
                    "after about 3 minutes.") == 0, "FAT32 note, analog");
    marvin_stop_file_limit_note(2000000, 0, 0.01, b, sizeof(b));
    CHECK(strcmp(b, "This is a FAT32 drive: files on it cannot be larger than 2.0 MB, so the capture will go on "
                    "in a new file more than once a minute.") == 0, "FAT32 note, test limit");

    /* a failed writer: the encoder's codec error is an encoder failure for FFV1 too */
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_ANALOG_FFV1_MKV, MARVIN_ERR_CODEC, 0, b, sizeof(b)) == MARVIN_STOP_ERROR &&
              strcmp(b, "the video encoder failed") == 0, "FFV1 codec error");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_ANALOG_FFV1_MKV, MARVIN_ERR_IO, 0, b, sizeof(b)) == MARVIN_STOP_WRITE_ERROR &&
              b[0] == 0, "FFV1 I/O error is a write error");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_HDV_MKV, MARVIN_ERR_CODEC, 1, b, sizeof(b)) == MARVIN_STOP_ERROR &&
              strstr(b, "could not keep up") != NULL, "HDV repair behind");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_HDV_MOV, MARVIN_ERR_CODEC, 0, b, sizeof(b)) == MARVIN_STOP_ERROR &&
              strstr(b, "repairing a damaged part") != NULL, "HDV repair failed");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_DV_AVI, MARVIN_ERR_CODEC, 0, b, sizeof(b)) == MARVIN_STOP_WRITE_ERROR,
          "a codec error of a sink that does not encode");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_DV_AVI, MARVIN_ERR_IO, 0, b, sizeof(b)) == MARVIN_STOP_WRITE_ERROR,
          "plain write error");
    /* a sink that failed on purpose: an error with its own sentence, whatever the format */
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_DV_AVI, MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_NO_AUDIO, b, sizeof(b)) ==
              MARVIN_STOP_ERROR && strstr(b, "DV stream carries no audio") && strstr(b, "raw DV (.dv)"),
          "DV without audio");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_HDV_MOV, MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_NO_AUDIO, b, sizeof(b)) ==
              MARVIN_STOP_ERROR && strstr(b, "HDV stream carries no audio") && strstr(b, ".m2t"),
          "HDV without audio");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_DV_MOV, MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_AUDIO_LATE, b, sizeof(b)) ==
              MARVIN_STOP_ERROR && strstr(b, "second stereo pair"), "audio pair after the header");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_HDV_MKV, MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_AUDIO_ENCODER, b, sizeof(b)) ==
              MARVIN_STOP_ERROR && strstr(b, "MP2"), "no MP2 encoder");
    CHECK(marvin_stop_writer_failure(MARVIN_FMT_HDV_MKV, MARVIN_ERR_CODEC, MARVIN_SINK_FAIL_REENCODE_BEHIND, b, sizeof(b)) ==
              MARVIN_STOP_ERROR && strstr(b, "could not keep up"), "repair behind by its name");

    /* UTF-8: a cut never splits a character */
    {
        char u[16];
        snprintf(u, sizeof(u), "ab\xc3\xa9");             /* "abé": whole */
        marvin_utf8_trim_end(u);
        CHECK(strcmp(u, "ab\xc3\xa9") == 0, "whole 2-byte character kept");
        snprintf(u, sizeof(u), "ab\xc3");                  /* lead byte alone */
        marvin_utf8_trim_end(u);
        CHECK(strcmp(u, "ab") == 0, "lone lead byte cut");
        snprintf(u, sizeof(u), "ab\xe2\x80");              /* 2 of 3 bytes */
        marvin_utf8_trim_end(u);
        CHECK(strcmp(u, "ab") == 0, "incomplete 3-byte character cut");
        snprintf(u, sizeof(u), "a\xf0\x9f\x8e\xa5");       /* a whole 4-byte character */
        marvin_utf8_trim_end(u);
        CHECK(strcmp(u, "a\xf0\x9f\x8e\xa5") == 0, "whole 4-byte character kept");
        marvin_utf8_copy(u, 4, "ab\xc3\xa9");                /* room for "ab" + half of é */
        CHECK(strcmp(u, "ab") == 0, "copy cuts before the character");
        marvin_utf8_copy(u, sizeof(u), "ab\xc3\xa9");
        CHECK(strcmp(u, "ab\xc3\xa9") == 0, "copy that fits");
    }

    /* the sentence about a file not written completely always stays whole */
    {
        char t[256];
        snprintf(t, sizeof(t), "Capture stopped after capturing 5s.");
        marvin_stop_append_close_failure(t, sizeof(t), "clip.dv", 0, "I/O error");
        CHECK(strcmp(t, "Capture stopped after capturing 5s. But clip.dv could not be written "
                        "completely: I/O error.") == 0, "fits as is");
        snprintf(t, sizeof(t), "x");
        marvin_stop_append_close_failure(t, sizeof(t), "a.dv", 1, "I/O error");
        CHECK(strstr(t, "a.dv (and other files) could not") != NULL, "more files");

        /* a long name of 2-byte characters and a long text before it, into 256 bytes */
        char name[400] = "", before[256];
        for (int i = 0; i < 120; i++)
            strcat(name, "\xc3\xa9");                    /* 240 bytes of "é" */
        strcat(name, "-end.dv");
        memset(before, 'w', 250);
        before[250] = 0;
        snprintf(t, sizeof(t), "%s", before);
        marvin_stop_append_close_failure(t, sizeof(t), name, 0, "I/O error");
        CHECK(strlen(t) < sizeof(t), "fits");
        const char *tail = " could not be written completely: I/O error.";
        CHECK(strlen(t) > strlen(tail) && strcmp(t + strlen(t) - strlen(tail), tail) == 0,
              "the sentence ends whole");
        CHECK(strstr(t, " But \xc3\xa9") != NULL && strstr(t, "-end.dv could not") != NULL,
              "the name keeps its start and end");
        CHECK(strstr(t, "\xe2\x80\xa6") != NULL, "an ellipsis where it was shortened");
        /* every multi-byte sequence whole */
        int valid = 1;
        for (const unsigned char *p = (const unsigned char *)t; *p;) {
            int len = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
            if (!len) { valid = 0; break; }
            for (int k = 1; k < len; k++)
                if ((p[k] & 0xC0) != 0x80) valid = 0;
            p += len;
        }
        CHECK(valid, "valid UTF-8");
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_stop: OK\n");
    return 0;
}
