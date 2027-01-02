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

/* marvin_api.h's ready-made texts and enable rules that read a status snapshot or a
 * device entry: the exact strings every GUI shows. Links src/api/marvin_api.c. Also the pure helpers
 * behind them (marvin_ui_text.h): byte / time / count formats, the deck-command and capture-button
 * enable rules, next file number, no-signal and stop texts, device label cleaning. */

#include "../../src/api/marvin_api.h"
#include "../../src/engine/marvin_format_opts.h"
#include "../../src/engine/marvin_ui_text.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)
#define CHECK_STR(a, b, msg)                                                 \
    do {                                                                     \
        if (strcmp((a), (b)) != 0) {                                         \
            printf("FAIL %s:%d: %s (got \"%s\", want \"%s\")\n", __FILE__,   \
                   __LINE__, msg, (a), (b));                                 \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static marvin_status_snapshot_t snap(marvin_state_t state)
{
    marvin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    st.state = state;
    st.idle_stop_remaining_s = st.duration_remaining_s = -1;
    st.est_seconds_left = -1;
    st.progress_percent = -1;
    st.camera_present = -1;
    st.device_buffer_peak = st.device_buffer_avg = -1;
    st.usb_bytes_per_s = -1;
    return st;
}

static void test_state_and_short(void)
{
    char b[512];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_REWINDING);
    marvin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Rewinding to the start", "rewinding");
    st.state = MARVIN_STATE_PREPARING;
    marvin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Preparing\xe2\x80\xa6", "preparing");
    st.state = MARVIN_STATE_STOPPING;
    marvin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Finishing the file\xe2\x80\xa6", "stopping");
    st.state = MARVIN_STATE_CLOSED;
    marvin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Closed", "closed");

    CHECK(!marvin_state_is_capturing(MARVIN_STATE_READY) && marvin_state_is_capturing(MARVIN_STATE_CAPTURING) &&
          marvin_state_is_capturing(MARVIN_STATE_STOPPING) && marvin_state_is_capturing(MARVIN_STATE_REWINDING) &&
          !marvin_state_is_capturing(MARVIN_STATE_ERROR), "capturing states");

    /* status bar line */
    st = snap(MARVIN_STATE_READY);
    CHECK(marvin_format_status_short(&st, 0, b, sizeof(b)) == 0, "no hub");
    CHECK_STR(b, "Ready", "ready");
    CHECK(marvin_format_status_short(&st, 1, b, sizeof(b)) == 1, "hub flagged");
    CHECK_STR(b, "Ready (connection via USB hub detected, see readme)", "ready behind a hub");
    st.state = MARVIN_STATE_PREPARING;
    CHECK(marvin_format_status_short(&st, 1, b, sizeof(b)) == 0, "hub text only when READY");
    CHECK_STR(b, "Preparing\xe2\x80\xa6", "preparing without detail");
    snprintf(st.detail, sizeof(st.detail), "Uploading FPGA firmware (42%%)");
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Preparing: Uploading FPGA firmware (42%)", "preparing detail");

    st = snap(MARVIN_STATE_ERROR);
    st.last_error = MARVIN_ERR_USB;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Error: USB error", "error without text");
    snprintf(st.error_text, sizeof(st.error_text), "firmware rejected");
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Error: firmware rejected", "error text");

    st = snap(MARVIN_STATE_CAPTURING);
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Capturing", "capturing before the first file");
    snprintf(st.current_file, sizeof(st.current_file), "C:\\Videos\\tape-0001.avi");
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "tape-0001.avi", "file name only (backslashes)");
    snprintf(st.current_file, sizeof(st.current_file), "/home/u/tape-0001.dv");
    st.retry_on = 1;
    st.retry_phase = MARVIN_RETRY_PHASE_REREADING;
    st.retry_attempt = 2;
    st.retry_attempts = 3;
    st.retry_section_s = 14.2;
    st.retry_bad = 5;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Retry 2/3: re-reading 14s, 5 bad frames left  \xc2\xb7  tape-0001.dv", "retry and file name");
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 2/3: re-reading 14s, 5 bad frames left", "retry: re-reading");
    st.deck_slow_state = MARVIN_SLOW_STATE_TRYING;
    st.deck_slow_mode = 2;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 2/3: re-reading 14s, trying slow 2, 5 bad frames left", "retry: trying a slow speed");
    st.deck_slow_state = MARVIN_SLOW_STATE_PLAYING;
    st.deck_slow_speed = 1.0 / 3;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 2/3: re-reading 14s at slow 2 (0.33x), 5 bad frames left", "retry: in slow play");
    st.retry_phase = MARVIN_RETRY_PHASE_SEEKING;
    st.deck_slow_state = MARVIN_SLOW_STATE_NEXT;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 2/3: finding the section, then slow 2 (0.33x)", "retry: slow play follows");
    st.retry_phase = MARVIN_RETRY_PHASE_IDLE;
    st.deck_slow_state = MARVIN_SLOW_STATE_PLAYING;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "tape-0001.dv  \xc2\xb7  slow 2 (0.33x)", "a tape played slowly");
    st.deck_slow_state = st.deck_slow_mode = 0;
    st.deck_slow_speed = 0;
    st.retry_phase = MARVIN_RETRY_PHASE_HOLDING;
    st.retry_held_s = 8.4;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Errors found: keeping 8s to re-read, 5 bad frames", "retry: holding");
    st.stream_kind = MARVIN_KIND_HDV;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Errors found: keeping 8s to re-read, 5 bad", "retry: HDV counts GOPs");
    st.stream_kind = MARVIN_KIND_DV;
    st.retry_whole_tape = 1;
    st.retry_held_s = 750;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Errors found: keeping 12m30s to re-read at the end, 5 bad frames", "retry: whole tape");
    st.retry_whole_tape = 0;
    st.retry_phase = MARVIN_RETRY_PHASE_REWINDING;
    st.retry_attempt = 1;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 1/3: rewinding 14s, 5 bad frames", "retry: rewinding");
    st.retry_phase = MARVIN_RETRY_PHASE_FORWARDING;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 1/3: winding forward, 5 bad frames", "retry: winding forward");
    st.retry_bad = 0;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 1/3: winding forward", "retry: winding forward, all mended");
    st.retry_bad = 5;
    st.retry_phase = MARVIN_RETRY_PHASE_IDLE;
    st.retry_attempt = 0;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry: no damage so far", "retry: idle, nothing yet");
    st.retry_sections = 4;
    st.retry_fixed = 3;
    st.retry_partly = 1;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry: 4 sections, 3 mended, 1 partly", "retry: summary");
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "tape-0001.dv", "idle retry: only the file name");
    st.retry_on = 0;
    st.retry_sections = 0;
    st.retry_fixed = st.retry_partly = 0;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "", "retry: off");
    /* retry gave up: said while it captures, the missing frames in the tooltips and the notification */
    st.retry_on = 1;
    st.retry_paused = 1;
    st.retry_missing = 12;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry off for the rest of this capture: the camera did not follow", "retry: paused");
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Retry off for the rest of this capture: the camera did not follow  \xc2\xb7  tape-0001.dv",
              "retry: paused, with the file name");
    st.retry_paused = 2;
    marvin_format_retry_status(&st, b, sizeof(b));
    CHECK(strstr(b, "waiting for new tape") != NULL, "retry: waiting");
    st.retry_paused = 1;
    marvin_format_status_line(&st, b, sizeof(b));
    CHECK(strstr(b, "Retry off for the rest of this capture") != NULL, "retry: paused in the status line");
    {
        char tip[1024];
        marvin_format_retry_tooltip(&st, tip, sizeof(tip));
        CHECK(strstr(tip, "Frames of the tape missing (the camera could not be brought back): 12") != NULL,
              "retry tooltip: missing frames");
        CHECK(strstr(tip, "\nRetry off for the rest of this capture") != NULL, "retry tooltip: paused");
        char det[MARVIN_FRAMES_DETAIL_MAX];
        marvin_format_frames_detail(&st, det, sizeof(det));
        CHECK(strstr(det, "12 frames of the tape missing: the camera could not be brought back") != NULL,
              "frames detail: missing frames");
    }
    st.retry_on = 0;
    st.retry_paused = 0;
    st.retry_missing = 0;
    {
        /* the capture of 2027-01-02: 43 frames in two dropouts, which the file has the picture next to for; then a plain .m2t */
        marvin_status_snapshot_t h = snap(MARVIN_STATE_CAPTURING);
        char det[MARVIN_FRAMES_DETAIL_MAX];
        h.input = MARVIN_INPUT_DV;
        h.stream_kind = MARVIN_KIND_HDV;
        h.frames = 33500;
        h.frames_error = h.frames_error_video = 69;
        h.frames_dropped = h.frames_repeated_lost = 45;
        h.retry_unread = 43;
        marvin_format_frames_detail(&h, det, sizeof(det));
        CHECK(!strstr(det, "could not be brought back") && !strstr(det, "not in the file") && strstr(det, ": some problems\n"),
              "frames in a dropout, filled: counted once");
        h.frames_dropped = h.frames_repeated_lost = 0;
        h.frames_error = h.frames_error_video = 10;
        marvin_format_frames_detail(&h, det, sizeof(det));
        CHECK(strstr(det, ": some problems\n") && strstr(det, "43 frames unreadable on the tape, not in the file"), "frames in a dropout, left out");
    }

    st.state = MARVIN_STATE_STOPPING;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Finishing tape-0001.dv\xe2\x80\xa6", "stopping names the file being finished");
    st.current_file[0] = 0;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Finishing the file\xe2\x80\xa6", "stopping without a file shows the state");
    marvin_format_status_line(&st, b, sizeof(b));
    CHECK_STR(b, "Finishing the file\xe2\x80\xa6", "status line while finishing, no \"(no signal)\"");

    st = snap(MARVIN_STATE_READY);
    snprintf(st.stop_text, sizeof(st.stop_text), "Capture finished: 5s captured. ...");
    st.signal = 1;   /* a picture: no hint after the stop text */
    st.stop_reason = MARVIN_STOP_USER;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Ready", "the user's own stop is not shown");
    snprintf(st.saved_file, sizeof(st.saved_file), "C:\\Video/tape-0001.avi");
    st.capture_files = 1;
    CHECK(marvin_format_status_short(&st, 1, b, sizeof(b)) == 0, "a saved file: no hub text");
    CHECK_STR(b, "Saved tape-0001.avi", "...but the file");
    st.capture_files = 3;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Saved 3 files (last: tape-0001.avi)", "several files");
    st.stop_reason = MARVIN_STOP_NO_SIGNAL;
    st.capture_files = 1;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Capture finished: 5s captured. ... Saved tape-0001.avi", "ended on its own: why, and the file");
    st.saved_file[0] = 0;
    CHECK(marvin_format_saved_file(&st, b, sizeof(b)) == 0 && !b[0], "nothing saved");
    st.stop_reason = MARVIN_STOP_NO_SIGNAL;
    marvin_format_status_short(&st, 1, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "stop text wins over the hub text");
    st.stop_reason = MARVIN_STOP_USER;
    st.stop_no_video = 1;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "no video is shown after a user stop too");
    st.stop_text[0] = 0;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Ready", "no text, no line");

    /* no picture: the stop text says what to do next, by the deck state now */
    st = snap(MARVIN_STATE_READY);
    st.input = MARVIN_INPUT_DV;
    st.camera_present = 1;
    st.deck = MARVIN_DECK_STOPPED;
    st.stop_reason = MARVIN_STOP_END_OF_TAPE;
    snprintf(st.stop_text, sizeof(st.stop_text),
             "No video received; nothing was captured to tape.");
    st.stop_no_video = 1;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "No video received; nothing was captured to tape. Rewind and press Play to see the picture.",
              "no video at the end of the tape: rewind and play");
    st.stop_no_video = 0;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "a capture with video: no advice about the tape");
    st.stop_no_video = 1;
    st.stop_reason = MARVIN_STOP_TIME_LIMIT;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " Press Play to see the picture.") != NULL, "time limit: play");
    st.deck = MARVIN_DECK_REWINDING;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " Rewinding the tape.") != NULL, "the deck winds: says so");
    st.camera_present = 0;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " No camera found.") != NULL, "camera gone");
    st.input = MARVIN_INPUT_COMPOSITE;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " Check the cable") != NULL, "analog: the cable");
    st.signal = 1;
    marvin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "a signal: the stop text alone");
}

static void test_preview_message(void)
{
    char b[MARVIN_TEXT_MAX];
    CHECK(marvin_preview_message(NULL, 0, 0, b, sizeof(b)) == 1 && !b[0], "no session: shown, the GUI's text");

    marvin_status_snapshot_t st = snap(MARVIN_STATE_PREPARING);
    st.input = MARVIN_INPUT_SVIDEO;
    snprintf(st.detail, sizeof(st.detail), "Loading the firmware");
    CHECK(marvin_preview_message(&st, 0, 0, b, sizeof(b)) == 1, "preparing: shown");
    CHECK_STR(b, "Loading the firmware", "preparing: the step");

    /* ready, no picture yet, no signal */
    st = snap(MARVIN_STATE_READY);
    st.input = MARVIN_INPUT_COMPOSITE;
    CHECK(marvin_preview_message(&st, 0, 1, b, sizeof(b)) == 1, "no picture: shown");
    CHECK_STR(b, "No video signal on the composite input.", "no detail: the input's line");
    snprintf(st.detail, sizeof(st.detail), "No video signal on the composite input. Check it.");
    marvin_preview_message(&st, 0, 1, b, sizeof(b));
    CHECK_STR(b, st.detail, "the core's detail");

    /* the decoder free-runs: a picture without a signal */
    st.idle_s = 0.2;
    CHECK(marvin_preview_message(&st, 1, 1, b, sizeof(b)) == 1, "box up stays up (device switch)");
    CHECK_STR(b, st.detail, "...with its text");
    CHECK(marvin_preview_message(&st, 1, 0, b, sizeof(b)) == 0, "dropout under 1 s: not yet");
    st.idle_s = 1.2;
    CHECK(marvin_preview_message(&st, 1, 0, b, sizeof(b)) == 1, "after 1 s: shown");

    /* signal */
    st.signal = 1;
    st.detail[0] = 0;
    CHECK(marvin_preview_message(&st, 1, 1, b, sizeof(b)) == 0, "picture and signal: hidden");
    CHECK(marvin_preview_message(&st, 0, 1, b, sizeof(b)) == 1, "signal, no picture yet: shown");
    CHECK_STR(b, "Waiting for the picture\xe2\x80\xa6", "...waiting");
    /* the GUI cannot draw (graphics device lost) */
    CHECK(marvin_preview_message(&st, -1, 0, b, sizeof(b)) == 1, "drawing fails: shown");
    CHECK_STR(b, "There was an error previewing. Check your graphics driver, free memory, "
                 "and try restarting your computer.", "...the preview error");
    st.state = MARVIN_STATE_CAPTURING;
    marvin_preview_message(&st, -1, 0, b, sizeof(b));
    CHECK_STR(b, "Capturing, but there was an error previewing. Check your graphics driver, free memory, "
                 "and try restarting your computer.", "...while capturing: the capture goes on");
    st.state = MARVIN_STATE_READY;
    st.signal = 0;
    marvin_preview_message(&st, -1, 0, b, sizeof(b));
    CHECK_STR(b, "No video signal on the composite input.", "drawing failed, no signal: the signal's line");

    st = snap(MARVIN_STATE_CAPTURING);
    st.input = MARVIN_INPUT_SVIDEO;
    st.idle_s = 3;
    marvin_preview_message(&st, 1, 0, b, sizeof(b));
    CHECK_STR(b, "No video signal on the S-Video input.", "capturing, no signal");

    /* a retry on its way back: the status bar's line, with and without a signal, before the detail */
    st = snap(MARVIN_STATE_CAPTURING);
    st.input = MARVIN_INPUT_DV;
    st.signal = 1;
    st.retry_on = 1;
    st.retry_attempt = 1;
    st.retry_attempts = 3;
    st.retry_section_s = 14.2;
    st.retry_bad = 5;
    st.retry_phase = MARVIN_RETRY_PHASE_REWINDING;
    CHECK(marvin_preview_message(&st, 0, 0, b, sizeof(b)) == 1, "retry rewinds: shown");
    CHECK_STR(b, "Retry 1/3: rewinding 14s, 5 bad frames", "retry rewinds, signal");
    st.signal = 0;
    snprintf(st.detail, sizeof(st.detail), "Rewinding the tape. No picture while the tape winds.");
    marvin_preview_message(&st, 0, 1, b, sizeof(b));
    CHECK_STR(b, "Retry 1/3: rewinding 14s, 5 bad frames", "retry rewinds, no signal");
    st.retry_phase = MARVIN_RETRY_PHASE_SEEKING;
    marvin_preview_message(&st, 0, 1, b, sizeof(b));
    CHECK_STR(b, "Retry 1/3: finding the section", "retry seeks");
    st.signal = 1;
    CHECK(marvin_preview_message(&st, 1, 1, b, sizeof(b)) == 0, "retry with a picture: hidden");
    st.detail[0] = 0;
    st.retry_phase = MARVIN_RETRY_PHASE_HOLDING;
    marvin_preview_message(&st, 0, 1, b, sizeof(b));
    CHECK_STR(b, "Waiting for the picture\xe2\x80\xa6", "holding: the tape still plays");

    st = snap(MARVIN_STATE_READY);
    st.input = MARVIN_INPUT_DV;
    marvin_preview_message(&st, 0, 0, b, sizeof(b));
    CHECK_STR(b, "No camera or deck signal.", "dv");

    st = snap(MARVIN_STATE_ERROR);
    marvin_preview_message(&st, 0, 0, b, sizeof(b));
    CHECK_STR(b, "Device error", "error without text");

    /* the last capture's counts below the text: after its end, while no video comes in */
    char i[MARVIN_FRAMES_DETAIL_MAX], d[MARVIN_FRAMES_DETAIL_MAX];
    st = snap(MARVIN_STATE_READY);
    st.input = MARVIN_INPUT_DV;
    st.frames = 61800;
    CHECK(marvin_preview_capture_info(&st, i, sizeof(i)) == 0 && !i[0], "no capture yet: nothing");
    st.counters_frozen = 1;
    st.stop_captured_s = 2472;
    CHECK(marvin_preview_capture_info(&st, i, sizeof(i)) == 1, "a capture ended: shown");
    marvin_format_frames_detail(&st, d, sizeof(d));
    CHECK_STR(i, d, "...the tooltip's text");
    st.signal = 1;
    CHECK(marvin_preview_capture_info(&st, i, sizeof(i)) == 0 && !i[0], "video again: gone");
    st.signal = 0;
    st.frames = 0;
    CHECK(marvin_preview_capture_info(&st, i, sizeof(i)) == 0, "nothing captured: nothing");
    CHECK(marvin_preview_capture_info(NULL, i, sizeof(i)) == 0, "no session: nothing");
}

static void test_signal(void)
{
    char b[64];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    st.input = MARVIN_INPUT_DV;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV/HDV", "dv, nothing arriving");
    st.signal = 1;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV/HDV", "no label yet");
    st.stream_kind = MARVIN_KIND_HDV;
    snprintf(st.video_label, sizeof(st.video_label), "1080i25");
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "HDV \xc2\xb7 1080i25", "hdv");
    st.stream_kind = MARVIN_KIND_DV;
    snprintf(st.video_label, sizeof(st.video_label), "PAL");
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV \xc2\xb7 PAL", "dv");
    st.dv_tape_speed = 1;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV \xc2\xb7 SP \xc2\xb7 PAL", "dv, sp");
    st.dv_tape_speed = 2;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV \xc2\xb7 LP \xc2\xb7 PAL", "dv, lp");
    st.dv_tape_speed = 3;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV \xc2\xb7 DVCAM \xc2\xb7 PAL", "dvcam");
    st.signal = 0;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV", "dv, no signal");

    st.input = MARVIN_INPUT_SVIDEO;
    st.signal = 1;
    st.detected_std = MARVIN_STD_NTSC_443;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "S-Video \xc2\xb7 NTSC-4.43", "s-video ntsc 4.43");
    st.input = MARVIN_INPUT_COMPOSITE;
    st.detected_std = MARVIN_STD_SECAM;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "Composite \xc2\xb7 SECAM", "composite secam");
    st.detected_std = MARVIN_STD_AUTO;
    snprintf(st.video_label, sizeof(st.video_label), "NTSC");
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "Composite \xc2\xb7 NTSC", "auto falls back to the label");
    st.signal = 0;
    marvin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "Composite", "analog, no signal");
}

static void test_deck_learned(void)
{
    char b[MARVIN_TEXT_MAX + 80];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    CHECK(marvin_format_deck_learned(&st, b, sizeof(b)) == 0, "nothing known");
    CHECK_STR(b, "", "nothing known: no text");
    snprintf(st.deck_learned, sizeof(st.deck_learned), "Rewind 48.5x, lands within 6.1 s");
    CHECK(marvin_format_deck_learned(&st, b, sizeof(b)) == 0, "known, no reset now");
    CHECK_STR(b, "Deck performance parameters for error retry:\nRewind 48.5x, lands within 6.1 s", "known");
    st.deck_learned_reset = 1;
    CHECK(marvin_format_deck_learned(&st, b, sizeof(b)) == 1, "a click resets");
    CHECK_STR(b, "Deck performance parameters for error retry:\nRewind 48.5x, lands within 6.1 s\nClick to reset", "with the hint");
}

static void test_slow_labels(void)
{
    char b[64];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    marvin_format_slow_speed_label(&st, 1, b, sizeof(b));
    CHECK_STR(b, "Slow play 1 (fastest)", "no deck: the plain name");
    st.camera_present = 1;
    st.deck_slow_speeds[0] = 0.5;
    st.deck_slow_speeds[1] = 1.0 / 3;
    st.deck_speed_missing = UINT32_C(1) << marvin_slow_speed_value(3);
    st.deck_slow_speeds[4] = -1;
    static const char *const want[] = { "Auto", "Slow play 1 (fastest, 0.5x)", "Slow play 2 (0.33x)", "Slow play 3 (not supported)",
                                        "Slow play 4 (unknown)", "Slow play 5 (not supported)", "Slow play 6 (unknown)", "Slow play 7 (slowest, unknown)" };
    for (int i = 0; i < 8; i++) {
        marvin_format_slow_speed_label(&st, i, b, sizeof(b));
        CHECK_STR(b, want[i], "slow play item");
    }
    marvin_format_deck_speed_label(&st, marvin_slow_speed_value(2), b, sizeof(b));
    CHECK_STR(b, "Slow play 2 (0.33x)", "the same in the speed menu");
    marvin_format_deck_speed_label(&st, 1, b, sizeof(b));
    CHECK_STR(b, "Fast forward 1 (slowest)", "the others as they are");
    marvin_format_deck_speed_label(NULL, -1, b, sizeof(b));
    CHECK_STR(b, "", "out of range");
}

static void test_counters(void)
{
    char b[MARVIN_FRAMES_DETAIL_MAX];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    st.counters_reset = 1;
    st.counters_age_s = 12;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strncmp(b, "Since the counters were reset (12s)\n", 36) == 0, "tooltip after a reset");
    st.counters_reset = 0;
    CHECK_STR(marvin_counters_reset_hint(MARVIN_STATE_READY, 0), "Click to reset the counters", "reset: no video");
    CHECK_STR(marvin_counters_reset_hint(MARVIN_STATE_READY, 1), "", "no reset with video coming in");
    CHECK_STR(marvin_counters_reset_hint(MARVIN_STATE_CAPTURING, 0), "", "no reset during a capture");
    marvin_format_frames(&st, b, sizeof(b));
    CHECK_STR(b, "0 \xc2\xb7 0 err \xc2\xb7 0 missed", "zero frames");
    st.frames = 1234;
    st.frames_error = 2;
    st.frames_dropped = 1;
    st.write_dropped = 1500;
    marvin_format_frames(&st, b, sizeof(b));
    CHECK_STR(b, "1.2k \xc2\xb7 2 err \xc2\xb7 1.5k missed", "frames, short counts");

    marvin_format_capture_summary(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234, with errors 2, missed 1,501; nothing written", "capture summary, no file");
    st.lost_blocks = 4321;      /* diagnostic only: never shown */
    st.total_bytes_written = 1610612736ull;
    st.capture_files = 1;
    marvin_format_capture_summary(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234, with errors 2, missed 1,501; 1.5 GB in 1 file", "summary, one file");
    st.capture_files = 3;
    marvin_format_capture_summary(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234, with errors 2, missed 1,501; 1.5 GB in 3 files", "summary, three files");
    CHECK(strstr(b, "lost") == NULL && strstr(b, "block") == NULL, "no lost blocks in the summary");
    st.state = MARVIN_STATE_CAPTURING;
    st.scene = 2;
    st.bytes_written = 10ull << 20;         /* the second file */
    st.clip_bytes_written = 10ull << 20;
    st.total_bytes_written = 110ull << 20;  /* both files */
    marvin_format_status_line(&st, b, sizeof(b));
    CHECK(strstr(b, "  err 2  missed 1501") != NULL, "status line shows err and missed");
    CHECK(strstr(b, "  110.0 MB  ") != NULL, "status line shows the capture's bytes, like its frame totals");
    CHECK(strstr(b, "lost") == NULL && strstr(b, "block") == NULL, "no lost blocks in the status line");
    {
        /* while capturing: how long the signal has been gone */
        marvin_status_snapshot_t ns = st;
        ns.signal = 1;
        ns.idle_s = 0.2;
        marvin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "no signal") == NULL, "signal: no \"no signal\"");
        ns.signal = 0;
        ns.idle_s = 42.7;
        marvin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "  (no signal 42s)  scene 2") != NULL, "capturing without signal: for how long");
        ns.idle_s = 3725;
        marvin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "(no signal 1h02m05s)") != NULL, "an hour without signal");
        ns.retry_on = 1;
        ns.retry_phase = MARVIN_RETRY_PHASE_REWINDING;
        marvin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "no signal") == NULL, "a retry winding back: no \"no signal\"");
        ns.retry_phase = MARVIN_RETRY_PHASE_FORWARDING;
        marvin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "no signal") == NULL && strstr(b, "winding forward"), "a retry winding forward: no \"no signal\"");
    }
    {
        /* analog: frames written while the decoder was unlocked (no signal, tape snow) */
        marvin_status_snapshot_t us = st;
        us.signal = 1;
        us.frames_unlocked = 0;
        marvin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "sync") == NULL, "no frames without sync: nothing said");
        us.frames_unlocked = 480;
        us.video_unlocked = 1;
        marvin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "  (sync lost)  scene 2") != NULL, "a signal, decoder unlocked: sync lost");
        CHECK(strstr(b, "missed 1501  no sync 480") != NULL, "the frames without sync after the drops");
        us.signal = 0;
        us.idle_s = 19.2;
        marvin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "  (no signal 19s)  scene 2") != NULL && strstr(b, "sync lost") == NULL,
              "no signal: says that, not sync lost");
        CHECK(strstr(b, "no sync 480") != NULL, "...and the frames without sync");
        us.video_unlocked = 0;
        us.signal = 1;
        marvin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "(sync lost)") == NULL && strstr(b, "no sync 480") != NULL,
              "locked again: the count stays, the note goes");
        marvin_format_capture_summary(&us, b, sizeof(b));
        CHECK_STR(b, "Frames 1,234, with errors 2, missed 1,501, without sync 480; 110.0 MB in 3 files",
                  "summary with frames without sync");
        /* a caller built before the fields: not read */
        us.size = (uint32_t)offsetof(marvin_status_snapshot_t, frames_unlocked);
        marvin_format_capture_summary(&us, b, sizeof(b));
        CHECK(strstr(b, "sync") == NULL, "an older caller's struct: no frames without sync");
    }
    marvin_format_frames(&st, b, sizeof(b));
    CHECK(strstr(b, "block") == NULL, "no lost blocks in the frames text");
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "block") == NULL, "no lost blocks in the frames tooltip");
    st.lost_blocks = 0;
    st.capture_files = 0;
    st.bytes_written = st.clip_bytes_written = st.total_bytes_written = 0;
    st.state = MARVIN_STATE_READY;

    /* DV / HDV tooltip: no capture yet */
    st.write_dropped = 0;
    st.frames_dropped = 0;
    st.counters_age_s = 185;
    st.window_valid = 1;
    st.window_size = 7500;
    st.window_frames = 1234;
    st.window_frames_error = 2;
    st.frames_error_video = st.window_frames_error_video = 2;
    st.frames_error_audio = 1;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Since the input was selected (3m05s): good\n2 of 1.2k frames have errors (0.2 %)\n\n"
                 "Tape and deck\n  Picture errors: 2 frames \xc2\xb7 Sound errors: 1 frame\n\n"
                 "Computer and USB\n  Nothing missed", "DV tooltip, no capture");
    /* capturing, with a file open and frames the disk refused */
    st.state = MARVIN_STATE_CAPTURING;
    st.counters_age_s = 2472;
    st.frames = 61800;
    st.frames_error = 45;
    st.window_frames = 7500;
    st.window_frames_error = 12;
    st.frames_error_video = 45;
    st.frames_error_audio = 30;
    st.window_frames_error_video = 12;
    st.window_frames_error_audio = 5;
    st.write_dropped = 3;
    st.scene = 3;
    st.clip_frames = 12000;
    st.clip_frames_error = 8;
    st.clip_frames_error_video = 8;
    st.clip_frames_error_audio = 2;
    st.clip_frames_dropped = 3;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Since capture start (41m12s): good\n"
                 "45 of 61.8k frames have errors (0.07 %), 12 in the last 5 min (0.2 %)\n\n"
                 "Tape and deck\n  Picture errors: 45 frames \xc2\xb7 Sound errors: 30 frames\n\n"
                 "Computer and USB\n  3 frames not written: the disk was too slow\n\n"
                 "This file (scene 3)\n  8 of 12.0k frames have errors (0.07 %), 3 missed",
              "DV tooltip, capturing");
    marvin_format_frames(&st, b, sizeof(b));
    CHECK_STR(b, "61.8k \xc2\xb7 45 err \xc2\xb7 3 missed", "DV bar, capturing");
    /* the device buffer (FPGA stream FIFO + FW3226 IR FIFO), last 5 minutes */
    st.device_buffer_peak = 62;
    st.device_buffer_avg = 18;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "too slow\n  Device buffer 62 % peak, 18 % average (last 5 min)\n\nThis file") != NULL,
          "DV tooltip: the device buffer, with the computer's lines");
    snprintf(st.device_name, sizeof(st.device_name), "Pinnacle 500-USB");
    st.usb_bytes_per_s = 3.74e6;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "\n\nComputer and USB (Pinnacle 500-USB)\n  3 frames not written: the disk was too slow\n"
                    "  Device buffer 62 % peak, 18 % average \xc2\xb7 3.7 MB/s (last 5 min)\n\n") != NULL,
          "DV tooltip: the device's name and its data rate");
    /* the bad blocks per drum head, and the warning from 1 percentage point apart */
    {
        marvin_status_snapshot_t h = st;
        h.head_blocks[0][0] = h.head_blocks[0][1] = 1000000;
        h.head_blocks[1][0] = h.head_blocks[1][1] = 100000;
        h.head_bad[0][0] = 30000;
        h.head_bad[0][1] = 1000;
        h.head_bad[1][0] = 1500;
        h.head_bad[1][1] = 500;     /* exactly 1 % apart: no warning */
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "Sound errors: 30 frames\n  Unreadable picture data: head A 3.0 %, head B 0.1 %\n"
                        "  (\xe2\x9a\xa0\xef\xb8\x8e Asymmetry: ") != NULL, "picture heads, asymmetry");
        h.head_bad[0][0] = 170;
        h.head_bad[0][1] = 50;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "\n  Unreadable picture data: head A 0.02 %, head B under 0.01 %\n\n") != NULL &&
              strstr(b, "Asymmetry") == NULL, "heads even: the picture's, no warning");
        h.head_bad[1][0] = 1600;    /* only the sound differs by more than 1 % */
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "\n  Unreadable sound data: head A 1.6 %, head B 0.5 %\n  (\xe2\x9a\xa0\xef\xb8\x8e Asymmetry: ") != NULL,
              "sound heads, asymmetry");
        memset(h.head_bad, 0, sizeof(h.head_bad));
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "head A") == NULL, "both heads read everything: not mentioned");
        /* the whole capture is in this file: no section of its own */
        h.clip_frames = h.frames;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "This file") == NULL, "no scene cut yet: no file section");
        /* missed frames: the hint above 0.01 % */
        h.frames = 100000;
        h.frames_dropped = h.frames_lost_transfer = 10;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "sharing USB bandwidth") == NULL, "0.01 % missed: no hint");
        h.frames_dropped = h.frames_lost_transfer = 11;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "\n  11 frames missed (computer didn't read from USB in time)\n  (\xe2\x9a\xa0\xef\xb8\x8e Check that the "
                        "Pinnacle 500-USB is not sharing USB bandwidth") != NULL, "more: the hint");
        h.window_valid = 0;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "sharing USB bandwidth") != NULL, "a file that counts its own errors: the hint too");
        /* with retry: what a re-read got, and what it could not */
        h.frames_lost_retry = 1;
        h.frames_lost_mended = 42;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "\n  42 frames missed and recovered by retry (computer didn't read from USB in time)\n"
                        "  11 frames missed, not recovered by retry (computer didn't read from USB in time)\n  (") != NULL,
              "missed frames, recovered and not");
        h.frames_dropped = h.frames_lost_transfer = 0;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "\n  42 frames missed and recovered by retry (computer didn't read from USB in time)\n  (") != NULL &&
              !strstr(b, "not recovered") && !strstr(b, "Nothing missed"), "all recovered");
        /* pictures a dropout took are the tape's, not USB's */
        h.frames_lost_mended = 0;
        h.stream_kind = MARVIN_KIND_HDV;
        h.frames_dropped = 45;
        h.frames_repeated_lost = 42;
        marvin_format_frames_detail(&h, b, sizeof(b));
        CHECK(strstr(b, "\n  42 frames without a readable picture, filled with the one next to it\n"
                        "  3 frames unreadable or incomplete, lost\n\nComputer and USB") != NULL && !strstr(b, "in time"),
              "frames repeated for lost pictures: under the tape");
    }
    st.usb_bytes_per_s = -1;
    st.device_buffer_avg = -1;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "\n  Device buffer 62 % peak (last 5 min)") != NULL, "DV tooltip: peak only");
    {
        marvin_status_snapshot_t old = st;
        old.size = (uint32_t)offsetof(marvin_status_snapshot_t, device_buffer_peak);
        marvin_format_frames_detail(&old, b, sizeof(b));
        CHECK(strstr(b, "Device buffer") == NULL, "an older caller's struct: no device buffer");
    }
    st.device_buffer_peak = -1;
    /* HDV MOV: the file counts its own errors, no window */
    st.window_valid = 0;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "\n45 of 61.8k frames have errors (0.07 %)\n") != NULL && strstr(b, "last 5 min") == NULL, "no window");
    /* a window without errors, and one that is all there is */
    {
        marvin_status_snapshot_t ws = st;
        ws.window_valid = 1;
        ws.window_frames_error = 0;
        marvin_format_frames_detail(&ws, b, sizeof(b));
        CHECK(strstr(b, " have errors (0.07 %), none in the last 5 min\n") != NULL, "none lately");
        ws.window_frames = ws.frames;
        marvin_format_frames_detail(&ws, b, sizeof(b));
        CHECK(strstr(b, "last 5 min") == NULL, "the first 5 minutes: not said twice");
    }
    /* the verdict: 0.1 % and 0.25 % of the frames, a tenth of that for missed ones, of at least 7500 frames */
    {
        static const struct { uint64_t frames, err, missed, unwritten; const char *want; } V[] = {
            { 100000, 0, 0, 0, "no problems" },    { 100000, 100, 0, 0, "good" },
            { 100000, 101, 0, 0, "some problems" }, { 100000, 250, 0, 0, "some problems" },
            { 100000, 251, 0, 0, "many problems" }, { 100000, 0, 10, 0, "good" },
            { 100000, 0, 11, 0, "some problems" },  { 100000, 0, 0, 101, "many problems" },
            { 100, 1, 0, 0, "good" },               { 100, 8, 0, 0, "some problems" },
            { 100, 19, 0, 0, "many problems" },     { 0, 0, 1, 0, "some problems" },
        };
        marvin_status_snapshot_t vs = snap(MARVIN_STATE_CAPTURING);
        vs.input = MARVIN_INPUT_DV;
        for (size_t i = 0; i < sizeof(V) / sizeof(V[0]); i++) {
            vs.frames = V[i].frames;
            vs.frames_error = vs.frames_error_video = V[i].err;
            vs.frames_dropped = V[i].missed;
            vs.write_dropped = V[i].unwritten;
            marvin_format_frames_detail(&vs, b, sizeof(b));
            char want[64];
            snprintf(want, sizeof(want), "Since capture start (0s): %s\n", V[i].want);
            CHECK(strncmp(b, want, strlen(want)) == 0, want);
        }
        vs.frames = 100000;
        vs.frames_error = vs.frames_dropped = vs.write_dropped = 0;
        marvin_format_frames_detail(&vs, b, sizeof(b));
        CHECK_STR(b, "Since capture start (0s): no problems\n100k frames, none with errors\n\n"
                     "Tape and deck\n  No errors\n\nComputer and USB\n  Nothing missed", "DV tooltip, a clean capture");
    }
    /* the precision of the percentages, also where rounding would add a digit in front */
    {
        static const struct { uint64_t n, of; const char *want; } P[] = {
            { 1, 100000, "(under 0.01 %)" }, { 10, 100000, "(0.01 %)" }, { 94, 100000, "(0.09 %)" },
            { 96, 100000, "(0.1 %)" }, { 812, 100000, "(0.8 %)" }, { 981, 10000, "(9.8 %)" },
            { 994, 10000, "(9.9 %)" }, { 996, 10000, "(10 %)" }, { 981, 1000, "(98 %)" }, { 7, 7, "(100 %)" },
        };
        marvin_status_snapshot_t ps = st;
        for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
            ps.frames_error = P[i].n;
            ps.frames = P[i].of;
            marvin_format_frames_detail(&ps, b, sizeof(b));
            char want[40];
            snprintf(want, sizeof(want), " errors %s\n", P[i].want);
            CHECK(strstr(b, want) != NULL, want);
        }
    }
    /* the capture ended: frozen, no window, no file */
    st.window_valid = 1;
    st.state = MARVIN_STATE_READY;
    st.counters_frozen = 1;
    st.stop_captured_s = 2472;
    st.capture_files = 3;
    st.capture_end_time = 0;    /* the clock time is the local one: left out here */
    st.write_dropped = 0;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Last capture (41m12s long, 3 files): good\n45 of 61.8k frames have errors (0.07 %)\n\n"
                 "Tape and deck\n  Picture errors: 45 frames \xc2\xb7 Sound errors: 30 frames\n\n"
                 "Computer and USB (Pinnacle 500-USB)\n  Nothing missed", "DV tooltip, frozen");
    st.capture_end_time = 1766000000;
    marvin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strncmp(b, "Last capture (ended ", 20) == 0 && strstr(b, ", 41m12s long, 3 files): good\n"), "frozen: the end time");

    /* analog: the bar and the tooltip by cause */
    {
        marvin_status_snapshot_t a = snap(MARVIN_STATE_CAPTURING);
        a.input = MARVIN_INPUT_COMPOSITE;
        a.counters_age_s = 2472;
        a.frames = 61800;
        a.frames_unlocked = 1225;
        a.frames_unlocked_repeated = 21;
        a.frames_lost_transfer = 12;
        a.frames_damaged = 3;
        a.frames_error = 45;
        a.frames_dropped = 36;
        a.source_speed = 1.0004;
        a.audio_fill_samples = 1344;
        marvin_format_frames(&a, b, sizeof(b));
        CHECK_STR(b, "61.8k \xc2\xb7 36 missed", "analog bar");
        marvin_format_frames_detail(&a, b, sizeof(b));
        CHECK_STR(b, "Since capture start (41m12s): many problems\n1.3k of 61.8k frames have problems (2.1 %)\n\n"
                     "Signal\n  1.2k frames without sync, kept as they came\n  21 frames without sync, frozen instead\n"
                     "  Source speed: 0.040 % fast\n\n"
                     "Incomplete frames\n  3 frames frozen instead (more than half of the lines missing)\n"
                     "  45 frames repaired with lines from the frame before\n\n"
                     "Computer and USB\n"
                     "  12 frames missed, frozen instead (computer didn't read from USB in time)\n"
                     "  (\xe2\x9a\xa0\xef\xb8\x8e Check that the device is not sharing USB bandwidth with another device, "
                     "try plugging it into a different port)\n"
                     "  28 ms of sound lost, gaps concealed", "analog tooltip");
        /* the repeat policy for unlocked video, a slow source, a short and a long silence */
        a.frames_unlocked_repeated = a.frames_unlocked;
        a.source_speed = 0.9998;
        a.audio_fill_samples = 40;
        a.audio_long_gaps = 1;
        marvin_format_frames_detail(&a, b, sizeof(b));
        CHECK(strstr(b, "\n  1.2k frames without sync, frozen instead\n") != NULL &&
              strstr(b, "kept as they came") == NULL, "unlocked: repeated");
        CHECK(strstr(b, "\n  Source speed: 0.020 % slow\n") != NULL && strstr(b, "\n  0.8 ms of sound lost") != NULL, "slow, 0.8 ms");
        CHECK(strstr(b, "\n  1 sound gap longer than 0.68 s, not filled") != NULL, "a long gap");
        a.source_speed = 0;
        a.audio_fill_samples = 48000 * 3 / 2;
        marvin_format_frames_detail(&a, b, sizeof(b));
        CHECK(strstr(b, "Source speed") == NULL && strstr(b, "\n  1.5 s of sound lost") != NULL, "speed unknown, 1.5 s");
        a.audio_fill_samples = 0;
        marvin_format_frames_detail(&a, b, sizeof(b));
        CHECK(strstr(b, "sound lost") == NULL, "no audio lost");
        a.audio_fill_samples = 48000 * 3 / 2;
        a.device_buffer_peak = 87;
        a.device_buffer_avg = 13;
        a.usb_bytes_per_s = 9.04e6;
        char bl[MARVIN_FRAMES_DETAIL_MAX];  /* the GUIs' buffer */
        marvin_format_frames_detail(&a, bl, sizeof(bl));
        {
            const char *want = "\n  Device buffer 87 % peak, 13 % average \xc2\xb7 9.0 MB/s (last 5 min)";
            const char *at = strstr(bl, want);
            CHECK(at && strstr(bl, "sound lost") < at && strlen(at) == strlen(want),
                  "analog tooltip: the device's numbers last");
        }
        /* a clean one */
        a = snap(MARVIN_STATE_CAPTURING);
        a.input = MARVIN_INPUT_COMPOSITE;
        a.frames = 61800;
        a.source_speed = 1.0;
        marvin_format_frames_detail(&a, b, sizeof(b));
        CHECK_STR(b, "Since capture start (0s): no problems\n61.8k frames, none with problems\n\n"
                     "Signal\n  No frames without sync\n  Source speed: normal\n\nIncomplete frames\n  None\n\n"
                     "Computer and USB\n  Nothing missed", "analog tooltip, clean");
    }
    /* short counts */
    {
        static const struct { uint64_t n; const char *s; } k[] = {
            { 0, "0" }, { 999, "999" }, { 1000, "1.0k" }, { 1234, "1.2k" }, { 9949, "9.9k" }, { 9960, "10.0k" },
            { 61800, "61.8k" }, { 99949, "99.9k" }, { 99950, "100k" }, { 999499, "999k" }, { 999500, "1.0M" },
            { 1234567, "1.2M" }, { 45600000, "45.6M" }, { 123456789, "123M" },
        };
        for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            marvin_ui_format_count_short(k[i].n, b, sizeof(b));
            CHECK_STR(b, k[i].s, "short count");
        }
    }

    st = snap(MARVIN_STATE_READY);
    marvin_format_sizes(&st, b, sizeof(b));
    CHECK_STR(b, "0 B", "sizes zero");
    st.total_bytes_written = 1610612736ull;
    st.clip_bytes_written = 300ull << 20;
    marvin_format_sizes(&st, b, sizeof(b));
    CHECK_STR(b, "1.5 GB (300.0 MB this file)", "sizes, several files");
    st.clip_bytes_written = st.total_bytes_written;
    marvin_format_sizes(&st, b, sizeof(b));
    CHECK_STR(b, "1.5 GB", "sizes, one file");

    st = snap(MARVIN_STATE_READY);
    marvin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, "", "no storage info");
    st.disk_free_bytes = 20ull << 30;
    marvin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, "\xc2\xb7 20.0 GB free", "free only");
    st.est_seconds_left = 95 * 60; /* 1 h 35 min */
    marvin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, "\xc2\xb7 20.0 GB free \xc2\xb7 1 h 35 min left", "free and time");
    st.disk_free_bytes = 0;
    marvin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, " \xc2\xb7 1 h 35 min left", "time only keeps its leading space");

    st = snap(MARVIN_STATE_CAPTURING);
    st.total_bytes_written = 2048;
    st.clip_bytes_written = 1024;
    marvin_format_storage_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Written in this capture: 2.0 KB\nWritten in the current file: 1.0 KB", "detail minimal");
    st.disk_free_bytes = 1ull << 30;
    st.est_seconds_left = 7200;
    st.disk_low = 1;
    marvin_format_storage_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Written in this capture: 2.0 KB\nWritten in the current file: 1.0 KB\n"
                 "Free on the output volume: 1.0 GB\n2 h 00 min left at this format\n\n"
                 "Low disk space: less than 1 hour or 50 GB left", "detail full");
}

static void test_plain_texts(void)
{
    char b[512], t[64];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    st.input = MARVIN_INPUT_DV;
    marvin_format_signal_tip(&st, b, sizeof(b));
    CHECK_STR(b, "No signal from the camera or deck", "signal tip: DV, none");
    st.signal = 1;
    st.stream_kind = MARVIN_KIND_DV;
    snprintf(st.video_label, sizeof(st.video_label), "PAL");
    marvin_format_signal_tip(&st, b, sizeof(b));
    CHECK_STR(b, "Receiving DV \xc2\xb7 PAL", "signal tip: DV");
    st.input = MARVIN_INPUT_COMPOSITE;
    st.signal = 0;
    marvin_format_signal_tip(&st, b, sizeof(b));
    CHECK_STR(b, "No signal on the composite input", "signal tip: analog, none");

    /* every status has a sentence of its own, every capture button a tooltip */
    CHECK_STR(marvin_error_text(MARVIN_OK), "", "no error, no text");
    for (int i = MARVIN_ERR_ABI; marvin_strerror((marvin_status_t)i)[0] != '?'; i += MARVIN_ERR_ARG - MARVIN_ERR_ABI) {
        const char *e = marvin_error_text((marvin_status_t)i);
        CHECK(e[0] >= 'A' && e[0] <= 'Z' && e[strlen(e) - 1] == '.' && strcmp(e, "Unknown error.") != 0, e);
    }
    CHECK_STR(marvin_capture_action_help(MARVIN_CAPTURE_STOP_TAPE), "Stops the capture and the tape.", "button help");

    /* the countdowns */
    st = snap(MARVIN_STATE_CAPTURING);
    st.input = MARVIN_INPUT_DV;
    st.signal = 1;
    CHECK(marvin_format_stop_line(&st, b, sizeof(b)) == 0 && !b[0], "no limit, no line");
    st.duration_remaining_s = 750;
    st.idle_stop_remaining_s = 90;
    marvin_format_stop_line(&st, b, sizeof(b));
    CHECK_STR(b, "Stopping in 12m30s", "the time limit while there is a signal");
    CHECK(marvin_format_stop_countdown(&st, b, sizeof(b)) == 0 && !b[0], "a signal: no countdown in the box");
    st.signal = 0;
    st.capture_with_deck = 1;
    marvin_format_stop_line(&st, b, sizeof(b));
    CHECK_STR(b, "Stopping capture and tape in 1m30s, no signal", "no signal, with the deck");
    CHECK(marvin_format_stop_countdown(&st, b, sizeof(b)) == 1, "...and the box counts");
    CHECK_STR(b, "Stopping capture in 1m30s", "box");
    st.input = MARVIN_INPUT_COMPOSITE;
    marvin_format_stop_line(&st, b, sizeof(b));
    CHECK_STR(b, "Stopping in 1m30s, no signal", "analog: no tape to stop");

    /* one question for all the output check found */
    marvin_output_check_t c;
    memset(&c, 0, sizeof(c));
    c.size = sizeof(c);
    c.free_bytes = 20ull << 30;
    c.minutes_left = 95;
    CHECK(marvin_format_output_question(&c, t, sizeof(t), b, sizeof(b)) == 0 && !t[0] && !b[0], "nothing to ask");
    c.low_space = 1;
    CHECK(marvin_format_output_question(&c, t, sizeof(t), b, sizeof(b)) == 1, "low space: asks");
    CHECK_STR(t, "Low disk space", "low space: title");
    CHECK_STR(b, "Only 20.0 GB free: room for about 1 h 35 min at this format.", "low space");
    c.fat32 = 1;
    snprintf(c.message, sizeof(c.message), "A note.");
    marvin_format_output_question(&c, t, sizeof(t), b, sizeof(b));
    CHECK_STR(t, "Check the destination", "note and low space: one question");
    CHECK_STR(b, "A note.\n\nOnly 20.0 GB free: room for about 1 h 35 min at this format.", "...with both");
    c.low_space = c.fat32 = 0;
    c.free_bytes = c.minutes_left = 0;
    snprintf(c.message, sizeof(c.message), "Could not check");
    marvin_format_output_question(&c, t, sizeof(t), b, sizeof(b));
    CHECK_STR(b, "Could not check.", "free space not known: not mentioned");
    c.collision = 1;
    CHECK(marvin_format_output_question(&c, t, sizeof(t), b, sizeof(b)) == 0, "a taken name has its own question");
}

static void test_deck_name(void)
{
    char ds[128];
    marvin_format_deck_tip(MARVIN_DECK_STOPPED, 0, ds, sizeof(ds));
    CHECK(!strcmp(ds, "Deck: Stopped\n "), "deck tip: an empty second line");
    marvin_format_deck_tip(MARVIN_DECK_STOPPED, 1, ds, sizeof(ds));
    CHECK(!strcmp(ds, "Deck: Stopped\nWaiting for the deck to respond"), "deck tip while busy");
    marvin_format_deck_state(MARVIN_DECK_STOPPED, "Sony DCR-TRV900", ds, sizeof(ds));
    CHECK_STR(ds, "Sony DCR-TRV900 \xe2\x80\x94 Stopped", "camera + state");
    marvin_format_deck_state(MARVIN_DECK_UNKNOWN, "Sony DCR-TRV900", ds, sizeof(ds));
    CHECK_STR(ds, "Sony DCR-TRV900", "camera, unknown state");
    marvin_format_deck_state(MARVIN_DECK_UNKNOWN, NULL, ds, sizeof(ds));
    CHECK_STR(ds, "\xe2\x80\x94", "nothing");

    /* Eject: only for a deck that can, enabled like the other deck buttons */
    int en = -1;
    CHECK(marvin_deck_eject_button(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, 1, &en) == 1 && en == 1, "eject shown");
    CHECK(marvin_deck_eject_button(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, 1, &en) == 1 && en == 1,
          "eject while playing (stopped first)");
    CHECK(marvin_deck_eject_button(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, 0, &en) == 0 && en == 0,
          "eject hidden: the deck cannot");
    CHECK(marvin_deck_eject_button(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, -1, &en) == 0, "eject hidden: not known yet");
    CHECK(marvin_deck_eject_button(MARVIN_STATE_CAPTURING, 1, MARVIN_DECK_PLAYING, 1, &en) == 1 && en == 0,
          "eject disabled while capturing");
    CHECK(marvin_deck_eject_button(MARVIN_STATE_READY, 1, MARVIN_DECK_NO_TAPE, 1, &en) == 1 && en == 0,
          "eject disabled without a tape");
    CHECK(marvin_deck_eject_button(MARVIN_STATE_READY, 0, MARVIN_DECK_STOPPED, 1, NULL) == 0, "eject: no deck");
}

static void test_devices(void)
{
    char b[256];
    marvin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    snprintf(d.name, sizeof(d.name), "Pinnacle 500-USB");

    marvin_device_display_name(&d, b, sizeof(b));
    CHECK_STR(b, "Pinnacle 500-USB", "display name");
    d.state = MARVIN_DEV_UNSUPPORTED;
    marvin_device_display_name(&d, b, sizeof(b));
    CHECK_STR(b, "Pinnacle 500-USB", "unsupported: same name");

    const struct { marvin_dev_state_t s; const char *text; } badge[] = {
        { MARVIN_DEV_READY, "Ready" }, { MARVIN_DEV_OPEN_HERE, "Ready" },
        { MARVIN_DEV_PREPARING, "Preparing\xe2\x80\xa6" }, { MARVIN_DEV_IN_USE, "In use" },
        { MARVIN_DEV_NO_DRIVER, "Driver missing" }, { MARVIN_DEV_UNSUPPORTED, "Unsupported" },
        { (marvin_dev_state_t)77, "Unknown" },
    };
    for (size_t i = 0; i < sizeof(badge) / sizeof(badge[0]); i++) {
        d.state = badge[i].s;
        marvin_device_status_text(&d, 0, b, sizeof(b));
        CHECK_STR(b, badge[i].text, "badge");
    }
    d.state = MARVIN_DEV_IN_USE;
    marvin_device_status_text(&d, 1, b, sizeof(b));
    CHECK_STR(b, "Capturing", "capturing here");

    d.state = MARVIN_DEV_READY;
    CHECK(marvin_device_unavailable_reason(&d, b, sizeof(b)) == 0 && !b[0], "ready: usable");
    d.state = MARVIN_DEV_OPEN_HERE;
    CHECK(marvin_device_unavailable_reason(&d, b, sizeof(b)) == 0 && !b[0], "open here: usable");
    CHECK(marvin_device_open_problem(&d, b, sizeof(b)) == 0 && !b[0], "open here: no problem");
    d.state = MARVIN_DEV_IN_USE;
    d.owner_pid = 4321;
    CHECK(marvin_device_unavailable_reason(&d, b, sizeof(b)) == 1, "in use");
    CHECK_STR(b, "In use by another window (pid 4321)", "in use reason");
    CHECK(marvin_device_open_problem(&d, b, sizeof(b)) == 1, "in use problem");
    CHECK_STR(b, "This device is in use by another program (process 4321).", "in use problem text");
    d.owner_pid = 0;
    marvin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "In use by another program", "in use, owner unknown");
    marvin_device_open_problem(&d, b, sizeof(b));
    CHECK_STR(b, "This device is in use by another program.", "in use problem, owner unknown");
    d.state = MARVIN_DEV_PREPARING;
    d.owner_pid = 12;
    marvin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "Being prepared by another window (pid 12)", "preparing reason");
    d.owner_pid = 0;
    marvin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "Being prepared by another program", "preparing reason, owner unknown");
    marvin_device_open_problem(&d, b, sizeof(b));
    CHECK_STR(b, "Another program is preparing this device.", "preparing problem");
    d.state = MARVIN_DEV_UNSUPPORTED;
    marvin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "This model isn't supported yet", "unsupported reason");
    marvin_device_open_problem(&d, b, sizeof(b));
    CHECK_STR(b, "This model is recognised but not supported yet.", "unsupported problem");
    d.state = MARVIN_DEV_NO_DRIVER;
    CHECK(marvin_device_unavailable_reason(&d, b, sizeof(b)) == 1 && b[0], "no driver reason");
    CHECK(marvin_device_open_problem(&d, b, sizeof(b)) == 1 && b[0], "no driver problem");
    CHECK(strstr(b, "Zadig") == NULL, "no Zadig (the Windows setup installs WinUSB)");
#if defined(_WIN32)
    CHECK(strstr(b, "MarvinCapture setup") != NULL, "windows: the setup installs the driver");
#endif
    CHECK(strncmp(marvin_no_devices_hint(), "No devices found.", 17) == 0, "no-devices hint");
    CHECK(strcmp(marvin_devices_list_text(-1), "Looking for devices\u2026") == 0, "list text: not listed yet");
    CHECK(strcmp(marvin_devices_list_text(0), "No device connected") == 0, "list text: none");
    CHECK(strcmp(marvin_devices_list_text(2), "No device open") == 0, "list text: some");
}

/* The name field's and the aspect drop-downs' help texts. */
static void test_format_help(void)
{
    /* scene split: forced for HDV MOV / MKV (checked and disabled in a GUI); the format table and
     * the rule the script and the session use agree */
    marvin_format_info_t sfi;
    for (int f = 0; f < MARVIN_FMT_COUNT; f++) {
        memset(&sfi, 0, sizeof(sfi));
        sfi.size = sizeof(sfi);
        CHECK(marvin_format_info((marvin_format_t)f, &sfi) == MARVIN_OK &&
              sfi.scene_split_forced == marvin_fmt_always_splits((marvin_format_t)f) &&
              (!sfi.scene_split_forced || sfi.supports_scene_split), "scene_split_forced: one rule");
    }
    memset(&sfi, 0, sizeof(sfi));
    sfi.size = sizeof(sfi);
    CHECK(marvin_format_info(MARVIN_FMT_HDV_MKV, &sfi) == MARVIN_OK && sfi.scene_split_forced == 1, "forced: HDV MKV");
    CHECK(marvin_format_info(MARVIN_FMT_DV_AVI, &sfi) == MARVIN_OK && sfi.scene_split_forced == 0, "not forced: DV AVI");
    /* an older caller's struct size (before scene_split_forced) gets that layout */
    memset(&sfi, 0x55, sizeof(sfi));
    sfi.size = (uint32_t)offsetof(marvin_format_info_t, scene_split_forced);
    CHECK(marvin_format_info(MARVIN_FMT_HDV_MOV, &sfi) == MARVIN_OK && sfi.scene_split_forced == 0x55555555 &&
          sfi.supports_aspect == 1, "format info: old struct size");

    /* the format drop-down's note per kind says which containers are not crash safe */
    char kb[1024];
    marvin_format_kind_help(MARVIN_KIND_HDV, kb, sizeof(kb));
    CHECK(strstr(kb, "the MOV file may not open") != NULL && strstr(kb, "MKV and .m2t files stay playable") != NULL,
          "format help: HDV MOV is not crash safe");
    CHECK(strstr(kb, "damaged frames re-encoded") != NULL, "format help: what the repaired .m2t re-encodes");
    marvin_format_kind_help(MARVIN_KIND_DV, kb, sizeof(kb));
    CHECK(strstr(kb, "the AVI or MOV file may not open") != NULL &&
          strstr(kb, "the raw .dv stays playable") != NULL, "format help: DV AVI and MOV are not crash safe");
    marvin_format_kind_help(MARVIN_KIND_ANALOG, kb, sizeof(kb));
    CHECK(strstr(kb, "the AVI file may not open") != NULL && strstr(kb, "MKV stays playable") != NULL &&
          strstr(kb, "MOV") == NULL && strstr(kb, "raw") == NULL, "format help: analog AVI is not crash safe");
}

static void test_text_lengths(void)
{
    char why[200], path[MARVIN_PATH_MAX + 8], title[MARVIN_TEXT_MAX + 8];
    memset(path, 'a', sizeof(path));
    memset(title, 'b', sizeof(title));
    path[MARVIN_PATH_MAX - 1] = 0;
    title[MARVIN_TEXT_MAX - 1] = 0;
    CHECK(marvin_check_text_lengths(path, title, why, sizeof(why)) == 1, "longest fitting path and title");
    path[MARVIN_PATH_MAX] = 0;
    path[MARVIN_PATH_MAX - 1] = 'a';
    why[0] = 0;
    CHECK(marvin_check_text_lengths(path, "x", why, sizeof(why)) == 0 && strstr(why, "output path"),
          "path of 1024 bytes refused with a reason");
    path[10] = 0;
    title[MARVIN_TEXT_MAX] = 0;
    title[MARVIN_TEXT_MAX - 1] = 'b';
    why[0] = 0;
    CHECK(marvin_check_text_lengths(path, title, why, sizeof(why)) == 0 && strstr(why, "file name"),
          "title of 256 bytes refused");
    CHECK(marvin_check_text_lengths(path, NULL, NULL, 0) == 1, "no title, no reason buffer");
    CHECK(marvin_check_text_lengths(NULL, NULL, why, sizeof(why)) == 1, "NULL path is not a length problem");
}

static const char *event_line(marvin_event_kind_t kind, int a, const char *text)
{
    static char b[MARVIN_EVENT_LINE_MAX];
    marvin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    e.kind = kind;
    e.a = a;
    snprintf(e.text, sizeof(e.text), "%s", text);
    return marvin_format_event(&e, b, sizeof(b)) ? b : "(none)";
}

static void test_event_lines(void)
{
    CHECK_STR(event_line(MARVIN_EVT_DECK, MARVIN_DECK_STOPPED, ""), "Deck: Stopped", "deck");
    CHECK_STR(event_line(MARVIN_EVT_DECK, MARVIN_DECK_UNKNOWN, ""), "Deck: Unknown", "deck unknown");
    CHECK_STR(event_line(MARVIN_EVT_STATE, MARVIN_STATE_CAPTURING, ""), "Session: capturing", "state");
    CHECK_STR(event_line(MARVIN_EVT_FILE_OPENED, 0, "a.avi"), "File opened: a.avi", "opened");
    CHECK_STR(event_line(MARVIN_EVT_FILE_CLOSED, MARVIN_OK, "a.avi"), "File closed: a.avi", "closed");
    CHECK_STR(event_line(MARVIN_EVT_FILE_CLOSED, MARVIN_ERR_USB, "a.avi"),
              "File closed with an error (USB error): a.avi", "closed badly");
    CHECK_STR(event_line(MARVIN_EVT_SCENE, 2, ""), "Scene 2 started", "scene");
    CHECK_STR(event_line(MARVIN_EVT_STEP, 0, "rew"), "Script step 1: rew", "step");
    CHECK_STR(event_line(MARVIN_EVT_DONE, 0, ""), "Script finished, exit code 0", "done");
    CHECK_STR(event_line(MARVIN_EVT_ERROR, MARVIN_ERR_USB, ""), "Error: USB error", "error without text");
    CHECK_STR(event_line(MARVIN_EVT_ERROR, MARVIN_ERR_USB, "gone\n"), "Error: gone", "line end trimmed");
    CHECK_STR(event_line(MARVIN_EVT_NO_VIDEO, MARVIN_STOP_NO_SIGNAL, "x"), "(none)", "said already");
}

/* marvin_capture_image_available: the platform rule of the core (desktop: both images; the phone answer
 * is test_marvin_mode_phone's, marvin_hw_mode.c built with MARVIN_FORCE_PHONE) */
static void test_capture_image(void)
{
    char why[256];
    CHECK(marvin_capture_image_available(MARVIN_CAPTURE_IMAGE_ACAP, why, sizeof(why)) == 1 && why[0] == 0, "acap offered");
#if defined(__ANDROID__)
    CHECK(marvin_capture_image_available(MARVIN_CAPTURE_IMAGE_ARAW, why, sizeof(why)) == 0 && strstr(why, "phones"),
          "Android: araw not offered");
#else
    CHECK(marvin_capture_image_available(MARVIN_CAPTURE_IMAGE_ARAW, why, sizeof(why)) == 1, "desktop: araw offered");
#endif
    CHECK(marvin_capture_image_available((marvin_capture_image_t)7, why, sizeof(why)) == 0 && why[0], "unknown image");
    CHECK(marvin_capture_image_available(MARVIN_CAPTURE_IMAGE_ACAP, NULL, 0) == 1, "why may be NULL");
}

/* the analog inputs (the core registers its analog source at library init), the decoder choice
 * offered with araw only, the analog counters' line and the concealment defaults */
static void test_analog_api(void)
{
    char why[256];
    CHECK(marvin_input_available(MARVIN_INPUT_SVIDEO, why, sizeof(why)) == 1 && why[0] == 0, "S-Video available");
    CHECK(marvin_input_available(MARVIN_INPUT_COMPOSITE, why, sizeof(why)) == 1, "composite available");
    CHECK(marvin_input_available((marvin_input_t)9, why, sizeof(why)) == 0 && why[0], "no such input");
    marvin_control_t list[MARVIN_CTL_COUNT];
    int n = marvin_decoder_option_list(0, list, MARVIN_CTL_COUNT), has_choice = 0;
    for (int i = 0; i < n; i++)
        has_choice |= list[i] == MARVIN_CTL_DECODER;
    CHECK(has_choice == marvin_capture_image_available(MARVIN_CAPTURE_IMAGE_ARAW, NULL, 0),
          "the decoder choice is listed exactly where araw is offered");

    /* the standards a GUI offers, and what the software decoder does not do */
    marvin_std_t stds[MARVIN_STD_COUNT];
    CHECK(marvin_std_list(NULL, 0) == MARVIN_STD_COUNT && marvin_std_list(stds, MARVIN_STD_COUNT) == MARVIN_STD_COUNT && stds[0] == MARVIN_STD_AUTO &&
          stds[1] == MARVIN_STD_PAL && stds[2] == MARVIN_STD_NTSC && stds[3] == MARVIN_STD_NTSC_443 &&
          stds[4] == MARVIN_STD_PAL_60, "Auto, PAL, NTSC, NTSC 4.43, PAL-60 first");
    char item[96];
    for (int i = 0; i < 5; i++)
        for (int sw = 0; sw < 2; sw++) {
            CHECK(marvin_format_std_item(stds[i], sw, item, sizeof(item)) == 1, "both decoders do it");
            CHECK_STR(item, marvin_std_name(stds[i]), "no note");
            CHECK(marvin_format_decoder_item(sw, stds[i], item, sizeof(item)) == 1, "either decoder");
            CHECK_STR(item, sw ? "Software" : "Hardware", "no note");
        }
    for (int i = 5; i < MARVIN_STD_COUNT; i++)
        CHECK(marvin_format_std_item(stds[i], 0, item, sizeof(item)) == 1 &&
              marvin_format_std_item(stds[i], 1, item, sizeof(item)) == 0, "then those of the hardware decoder only");
    CHECK(marvin_format_std_item(MARVIN_STD_SECAM, 1, item, sizeof(item)) == 0, "SECAM: greyed out");
    CHECK_STR(item, "SECAM (not supported by s/w decoder)", "and says why");
    CHECK(marvin_format_std_item(MARVIN_STD_SECAM, 0, item, sizeof(item)) == 1, "the hardware decoder does it");
    CHECK_STR(item, "SECAM", "no note");
    CHECK(marvin_format_decoder_item(1, MARVIN_STD_PAL_M, item, sizeof(item)) == 0, "PAL-M chosen: software greyed out");
    CHECK_STR(item, "Software (selected standard not supported)", "and says why");
    CHECK(marvin_format_decoder_item(0, MARVIN_STD_PAL_M, item, sizeof(item)) == 1, "hardware stays");

    /* the unit's buffers (marvin_devbuf, docs/reference/device-buffers.md): the tooltip text */
    marvin_device_buffers_t db;
    memset(&db, 0, sizeof(db));
    db.size = sizeof(db);
    char tip[512] = "x";
    marvin_format_device_buffers(&db, tip, sizeof(tip));
    CHECK_STR(tip, "", "device buffers: no stream: empty");
    CHECK(marvin_get_device_buffers(NULL, &db) == MARVIN_ERR_ARG, "device buffers: no session");
    db.valid = 1;
    db.window_frames = 7500;
    db.frames_in_window = 7500;
    db.fpga_record = (marvin_device_buffer_t){ .known = 1, .peak_lo = 60, .peak_hi = 100, .since_start = 100, .peak = -1, .average = -1 };
    db.fpga_cdc = (marvin_device_buffer_t){ .known = 1, .peak_lo = 0, .peak_hi = 25, .since_start = 25, .peak = -1, .average = -1 };
    marvin_format_device_buffers(&db, tip, sizeof(tip));
    CHECK_STR(tip, "Unit buffers, last 5 minutes:\nFPGA record FIFO: peak at least 60 %\n"
              "FPGA clock-crossing FIFO: peak at most 25 %; highest seen 25 %\nUSB chip (FX2) buffers: not measurable yet",
              "device buffers: analog, an image without the fill in its headers");
    db.fpga_record.peak = 87;
    db.fpga_record.average = 13;
    db.total = db.fpga_record;
    db.total.peak_lo = db.total.peak_hi = -1;
    marvin_format_device_buffers(&db, tip, sizeof(tip));
    CHECK(strstr(tip, "Unit buffers, last 5 minutes:\nDevice buffer: 87 % peak \xc2\xb7 13 % average\n"
                       "FPGA record FIFO: peak at least 60 %; 87 % peak \xc2\xb7 13 % average\n") == tip,
          "device buffers: analog with the fill quartiles");
    memset(&db.total, 0, sizeof(db.total));
    db.fpga_cdc.known = 0;
    db.fpga_record.known = 0;
    db.dv = 1;
    db.frames_in_window = 2997;
    db.window_frames = 8991;
    db.fw3226_ir = (marvin_device_buffer_t){ .known = 1, .peak_lo = 100, .peak_hi = 100, .full = 2, .since_start = 100, .peak = -1, .average = -1 };
    marvin_format_device_buffers(&db, tip, sizeof(tip));
    CHECK_STR(tip, "Unit buffers, last 5 minutes (100 s so far):\nFPGA stream FIFO: not measurable yet\n"
              "FireWire chip (FW3226) receive FIFO: peak 100 %, full 2 times\nUSB chip (FX2) buffers: not measurable yet",
              "device buffers: dv");
    marvin_format_device_buffers(&db, tip, 10);
    CHECK(strlen(tip) == 9, "device buffers: truncated to the buffer");

    marvin_analog_conceal_t c;
    marvin_analog_conceal_defaults(&c);
    CHECK(c.size == sizeof(c) && c.heavy_percent == 50 && c.light == MARVIN_CONCEAL_PATCH &&
          c.heavy == MARVIN_CONCEAL_REPEAT && c.missing == MARVIN_CONCEAL_REPEAT && c.novideo == MARVIN_CONCEAL_BLACK,
          "concealment defaults: the owner's rule");
    CHECK(marvin_set_analog_conceal(NULL, &c) == MARVIN_ERR_ARG, "no session");
}

static void test_formats(void)
{
    char b[64];
    marvin_ui_format_bytes(1023, b, sizeof(b));
    CHECK_STR(b, "1023 B", "bytes");
    marvin_ui_format_bytes(1610612736ull, b, sizeof(b));
    CHECK_STR(b, "1.5 GB", "GB");
    marvin_ui_format_bytes(5000ull << 40, b, sizeof(b));
    CHECK_STR(b, "5000.0 TB", "stays in TB");

    marvin_ui_format_play_time(65.9, 90, b, sizeof(b));
    CHECK_STR(b, "1:05", "play time truncated");
    marvin_ui_format_play_time(-1, 90, b, sizeof(b));
    CHECK_STR(b, "0:00", "play time negative");
    { volatile double zero = 0; marvin_ui_format_play_time(zero / zero, 0, b, sizeof(b)); }
    CHECK_STR(b, "0:00", "play time NaN");
    marvin_ui_format_play_time(65, 3600, b, sizeof(b));
    CHECK_STR(b, "0:01:05", "play time in a file of an hour");

    marvin_ui_format_time_left(59.9, b, sizeof(b));
    CHECK_STR(b, "0 min left", "truncated, not rounded");
    marvin_ui_format_time_left(2 * 3600 + 5 * 60 + 59, b, sizeof(b));
    CHECK_STR(b, "2 h 05 min left", "hours and minutes");
    marvin_ui_format_time_left(10 * 3600 + 59 * 60, b, sizeof(b));
    CHECK_STR(b, "10 h left", "whole hours from 10 h, truncated");

    marvin_ui_format_count(999, b, sizeof(b));
    CHECK_STR(b, "999", "count 999");
    marvin_ui_format_count(18446744073709551615ull, b, sizeof(b));
    CHECK_STR(b, "18,446,744,073,709,551,615", "count max");

    char tiny[5];
    marvin_ui_format_bytes(1610612736ull, tiny, sizeof(tiny));
    CHECK_STR(tiny, "1.5 ", "truncated to the buffer");
}

static void touch(const char *dir, const char *name)
{
    char path[300];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (f)
        fclose(f);
}

static void test_next_file_number(void)
{
    const char *dir = "marvin_ui_api_test_dir";
    const char *exts[] = { "avi", "dv", "ts" };
    MKDIR(dir);
    const char *files[] = { "tape-0001.dv", "tape-0002.avi", "TAPE-0007.TS", "tape-3.mkv",
                            "tape-0004", "tape-0009.tar.gz", "tape-x.dv", "tape2-0050.dv",
                            "other-0100.dv", "tape-0001-pass-2.dv", "tape-99999999999.dv" };
    char path[300];

    snprintf(path, sizeof(path), "%s/tape", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 1, "empty directory");

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        touch(dir, files[i]);

    CHECK(marvin_ui_next_file_number(path, exts, 3) == 8, "highest is TAPE-0007.TS (case-insensitive, any ext)");
    snprintf(path, sizeof(path), "%s/tape.dv", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 8, "known extension stripped");
    snprintf(path, sizeof(path), "%s/Tape.AVI", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 8, "extension match is case-insensitive");
    snprintf(path, sizeof(path), "%s/tape.mkv", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 1, "unknown extension is part of the name");
    snprintf(path, sizeof(path), "%s/tape.mkv", dir);
    {
        const char *with_mkv[] = { "mkv" };
        CHECK(marvin_ui_next_file_number(path, with_mkv, 1) == 8, "mkv known: name is tape");
    }
    snprintf(path, sizeof(path), "%s/other", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 101, "other name");
    snprintf(path, sizeof(path), "%s/nothing", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 1, "no file of that name");
    snprintf(path, sizeof(path), "%s/", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 1, "empty name");
    CHECK(marvin_ui_next_file_number("marvin_ui_api_test_missing_dir/tape", exts, 3) == 1, "missing directory");
    CHECK(marvin_ui_next_file_number("", exts, 3) == 1, "empty path");
    CHECK(marvin_ui_next_file_number(NULL, exts, 3) == 1, "NULL path");
    snprintf(path, sizeof(path), "%s\\tape", dir);
    CHECK(marvin_ui_next_file_number(path, exts, 3) == 8, "backslash separator");

    /* no directory part: the current directory */
    touch(".", "marvin_ui_api_cwd-0003.dv");
    CHECK(marvin_ui_next_file_number("marvin_ui_api_cwd", exts, 3) == 4, "current directory");
    remove("marvin_ui_api_cwd-0003.dv");

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        remove(path);
    }
}

static void test_rules(void)
{
    const marvin_deck_cmd_t cmds[] = { MARVIN_DECK_CMD_PLAY, MARVIN_DECK_CMD_PAUSE, MARVIN_DECK_CMD_STOP,
                                    MARVIN_DECK_CMD_FF, MARVIN_DECK_CMD_REW };

    /* idle, camera there, tape in: each command except the one the deck is already doing */
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_UNKNOWN, MARVIN_DECK_CMD_PLAY), "unknown: play");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, MARVIN_DECK_CMD_PLAY), "stopped: play");
    CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, MARVIN_DECK_CMD_STOP), "stopped: no stop");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, MARVIN_DECK_CMD_FF), "stopped: ff");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, MARVIN_DECK_CMD_REW), "stopped: rew");
    CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, MARVIN_DECK_CMD_PLAY), "playing: no play");
    CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_RECORDING, MARVIN_DECK_CMD_PLAY), "recording: no play");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, MARVIN_DECK_CMD_PAUSE), "playing: pause");
    CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PAUSED, MARVIN_DECK_CMD_PAUSE), "paused: no pause");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PAUSED, MARVIN_DECK_CMD_PLAY), "paused: play");
    CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_FAST_FORWARD, MARVIN_DECK_CMD_FF), "ff: no ff");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_FAST_FORWARD, MARVIN_DECK_CMD_REW), "ff: rew");
    CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_REWINDING, MARVIN_DECK_CMD_REW), "rew: no rew");
    CHECK(marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_REWINDING, MARVIN_DECK_CMD_STOP), "rew: stop");

    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_NO_TAPE, cmds[i]), "no tape: nothing");
        CHECK(!marvin_ui_deck_cmd_allowed(MARVIN_STATE_READY, 0, MARVIN_DECK_STOPPED, cmds[i]), "no camera: nothing");
        for (int st = 0; st <= MARVIN_STATE_ERROR; st++)
            if (st != MARVIN_STATE_READY)
                CHECK(!marvin_ui_deck_cmd_allowed((marvin_state_t)st, 1, MARVIN_DECK_STOPPED, cmds[i]), "only while READY");
    }

    /* the marvin_api.h wrappers */
    CHECK(marvin_deck_cmd_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, MARVIN_DECK_CMD_PLAY) == 1, "wrapper");
    CHECK(marvin_capture_action_allowed(MARVIN_STATE_READY, 0, MARVIN_CAPTURE_START_AUTO) == 0, "wrapper");

    /* capture buttons */
    CHECK(marvin_ui_capture_action_allowed(MARVIN_STATE_READY, 0, MARVIN_CAPTURE_START_MANUAL), "manual needs no camera");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_READY, 0, MARVIN_CAPTURE_START_AUTO), "auto needs a camera");
    CHECK(marvin_ui_capture_action_allowed(MARVIN_STATE_READY, 1, MARVIN_CAPTURE_START_AUTO), "auto with a camera");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_READY, 1, MARVIN_CAPTURE_STOP), "nothing to stop");
    CHECK(marvin_ui_manual_capture_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED, 1), "manual dv with signal, deck stopped");
    CHECK(marvin_ui_manual_capture_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, 1), "manual dv with signal, deck playing");
    CHECK(marvin_ui_manual_capture_allowed(MARVIN_STATE_READY, 0, MARVIN_DECK_UNKNOWN, 1), "manual dv signal, no camera");
    CHECK(!marvin_ui_manual_capture_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, 0), "manual dv needs signal");
    CHECK(!marvin_ui_manual_capture_allowed(MARVIN_STATE_PREPARING, 1, MARVIN_DECK_STOPPED, 1), "manual dv needs READY");
    CHECK(strcmp(marvin_ui_manual_capture_block(1, MARVIN_DECK_PLAYING, 0), "No incoming video signal") == 0, "no signal text");
    CHECK(marvin_ui_manual_capture_block(1, MARVIN_DECK_STOPPED, 1)[0] == '\0', "no block text with signal");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_PREPARING, 1, MARVIN_CAPTURE_START_MANUAL), "not while preparing");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_ERROR, 1, MARVIN_CAPTURE_START_MANUAL), "not in error");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_CAPTURING, 1, MARVIN_CAPTURE_START_MANUAL), "not while capturing");
    CHECK(marvin_ui_capture_action_allowed(MARVIN_STATE_CAPTURING, 0, MARVIN_CAPTURE_STOP), "stop while capturing");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_CAPTURING, 0, MARVIN_CAPTURE_STOP_TAPE), "stop tape needs a camera");
    CHECK(marvin_ui_capture_action_allowed(MARVIN_STATE_CAPTURING, 1, MARVIN_CAPTURE_STOP_TAPE), "stop tape with a camera");
    CHECK(marvin_ui_capture_action_allowed(MARVIN_STATE_REWINDING, 1, MARVIN_CAPTURE_STOP), "stop while rewinding");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_STOPPING, 1, MARVIN_CAPTURE_STOP), "not while finalising");
    CHECK(!marvin_ui_capture_action_allowed(MARVIN_STATE_STOPPING, 1, MARVIN_CAPTURE_STOP_TAPE), "not while finalising (tape)");
}

static void test_dv_no_signal_text(void)
{
    const char *generic = marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, 1, MARVIN_DECK_UNKNOWN);
    CHECK(strstr(generic, "No camera or deck signal") == generic, "generic text");
    CHECK(strstr(marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, 0, MARVIN_DECK_REWINDING),
                 "No camera found") != NULL, "no camera wins over the deck state");
    CHECK(strstr(marvin_ui_dv_no_signal_text(MARVIN_STATE_REWINDING, 1, MARVIN_DECK_STOPPED),
                 "to the start") != NULL, "rewind before a capture");
    CHECK(strstr(marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, 1, MARVIN_DECK_REWINDING),
                 "Rewinding the tape") != NULL, "deck rewinding");
    CHECK(strstr(marvin_ui_dv_no_signal_text(MARVIN_STATE_CAPTURING, -1, MARVIN_DECK_FAST_FORWARD),
                 "Fast-forwarding") != NULL, "deck fast forward, camera not known");
    CHECK(strstr(marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, 1, MARVIN_DECK_NO_TAPE),
                 "No tape") != NULL, "no tape");
    CHECK(strstr(marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED),
                 "Tape stopped") != NULL, "deck stopped");
    CHECK(marvin_ui_dv_no_signal_text(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING) == generic,
          "playing without a picture: generic");
}

static void test_dv_playing_no_signal_text(void)
{
    const char *gap = marvin_ui_dv_playing_no_signal_text(1, 0, 0);
    CHECK(strstr(gap, "No signal yet.") == gap, "after the rewind, no frame yet");
    CHECK(strstr(gap, "countdown") == NULL, "no countdown without the no-signal stop");
    CHECK(strstr(marvin_ui_dv_playing_no_signal_text(1, 0, 1), "countdown") != NULL,
          "countdown with the no-signal stop");
    const char *blank = marvin_ui_dv_playing_no_signal_text(1, 1, 1);
    CHECK(strstr(blank, "Tape playing, no signal.") == blank, "frames came: blank part or end");
    CHECK(marvin_ui_dv_playing_no_signal_text(0, 0, 1) == blank, "no rewind: blank part or end");
    CHECK(strlen(marvin_ui_dv_playing_no_signal_text(1, 0, 1)) < MARVIN_TEXT_MAX, "fits the detail");
}

static void test_stop_hint(void)
{
    CHECK(!marvin_ui_stop_unasked(MARVIN_STOP_NONE, 0), "no capture yet");
    CHECK(!marvin_ui_stop_unasked(MARVIN_STOP_USER, 0), "the user's own stop");
    CHECK(marvin_ui_stop_unasked(MARVIN_STOP_USER, 1), "the user's stop without video");
    CHECK(marvin_ui_stop_unasked(MARVIN_STOP_END_OF_TAPE, 0), "end of tape");

    CHECK_STR(marvin_ui_stop_hint(MARVIN_STOP_END_OF_TAPE, 1, MARVIN_INPUT_DV, 0, 1, MARVIN_DECK_STOPPED),
              "Rewind and press Play to see the picture.", "end of tape, stopped");
    CHECK_STR(marvin_ui_stop_hint(MARVIN_STOP_TIME_LIMIT, 1, MARVIN_INPUT_DV, 0, 1, MARVIN_DECK_STOPPED),
              "Press Play to see the picture.", "time limit, stopped");
    CHECK(strstr(marvin_ui_stop_hint(MARVIN_STOP_END_OF_TAPE, 1, MARVIN_INPUT_DV, 0, 1, MARVIN_DECK_REWINDING),
                 "Rewinding the tape") != NULL, "the camera rewinds");
    CHECK_STR(marvin_ui_stop_hint(MARVIN_STOP_END_OF_TAPE, 1, MARVIN_INPUT_DV, 1, 1, MARVIN_DECK_STOPPED), "",
              "a signal: no hint");
    CHECK_STR(marvin_ui_stop_hint(MARVIN_STOP_END_OF_TAPE, 0, MARVIN_INPUT_DV, 0, 1, MARVIN_DECK_STOPPED), "", "video saved: no hint");
    CHECK_STR(marvin_ui_stop_hint(MARVIN_STOP_NO_SIGNAL, 0, MARVIN_INPUT_COMPOSITE, 0, -1, MARVIN_DECK_UNKNOWN), "",
              "analog, video saved: nothing about the cable");

    char b[MARVIN_TEXT_MAX];
    marvin_ui_stop_status_text("No video received.", MARVIN_STOP_END_OF_TAPE, 1, MARVIN_INPUT_DV,
                               0, 1, MARVIN_DECK_STOPPED, b, sizeof(b));
    CHECK_STR(b, "No video received. Rewind and press Play to see the picture.",
              "stop text + hint");
    marvin_ui_stop_status_text("Capture \xc3\xa9", MARVIN_STOP_END_OF_TAPE, 1, MARVIN_INPUT_DV, 1, 1,
                               MARVIN_DECK_STOPPED, b, 10);
    CHECK_STR(b, "Capture ", "cut on a character boundary");
}

static void test_device_label_clean(void)
{
    char b[256];
    marvin_ui_device_label_clean("  Sony\tDSR-11 \r\n deck  ", 40, b, sizeof(b));
    CHECK_STR(b, "Sony DSR-11 deck", "controls to spaces, collapsed, trimmed");
    marvin_ui_device_label_clean("a\xc2\x85" "b\xe2\x80\xa8" "c\xc2\xa0" "d", 40, b, sizeof(b));
    CHECK_STR(b, "a b c d", "NEL, LINE SEPARATOR, NBSP to spaces");
    marvin_ui_device_label_clean("ok\xff\xc3(\xed\xa0\x80!", 40, b, sizeof(b));
    CHECK_STR(b, "ok(!", "invalid UTF-8 dropped");
    marvin_ui_device_label_clean("Cam\xc3\xa9ra \xe6\x97\xa5\xf0\x9f\x8e\xa5", 40, b, sizeof(b));
    CHECK_STR(b, "Cam\xc3\xa9ra \xe6\x97\xa5\xf0\x9f\x8e\xa5", "UTF-8 kept");
    marvin_ui_device_label_clean("0123456789012345678901234567890123456789XYZ", 40, b, sizeof(b));
    CHECK_STR(b, "0123456789012345678901234567890123456789", "cut to 40 characters");
    marvin_ui_device_label_clean("\xc3\xa9\xc3\xa9\xc3\xa9", 2, b, sizeof(b));
    CHECK_STR(b, "\xc3\xa9\xc3\xa9", "counted in characters, not bytes");
    marvin_ui_device_label_clean("abcd efgh", 5, b, sizeof(b));
    CHECK_STR(b, "abcd", "no trailing space after the cut");
    marvin_ui_device_label_clean("\xc3\xa9\xc3\xa9", 40, b, 4);
    CHECK_STR(b, "\xc3\xa9", "buffer cut on a character boundary");
    marvin_ui_device_label_clean(" \n\t ", 40, b, sizeof(b));
    CHECK_STR(b, "", "only spaces: empty");
    marvin_ui_device_label_clean(NULL, 40, b, sizeof(b));
    CHECK_STR(b, "", "NULL: empty");
}

/* The window title: a unit's name when one is selected, no made-up model when none is. */
static void test_window_title(void)
{
    char b[256];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    marvin_format_window_title(&st, "Pinnacle 700-USB", b, sizeof(b));
    CHECK_STR(b, "Pinnacle 700-USB - MarvinCapture", "title: device");
    marvin_format_window_title(&st, NULL, b, sizeof(b));
    CHECK_STR(b, "MarvinCapture", "title: no device");
    st = snap(MARVIN_STATE_CAPTURING);
    snprintf(st.timecode, sizeof(st.timecode), "00:01:02:03");
    marvin_format_window_title(&st, "Pinnacle 500-USB", b, sizeof(b));
    CHECK_STR(b, "Capturing 00:01:02:03 - Pinnacle 500-USB - MarvinCapture", "title: capturing");
}

/* The error repair settings: modes, speeds, and what they make of the capture options. */
static void test_repair(void)
{
    for (int m = 0; m < MARVIN_REPAIR_COUNT; m++) {
        CHECK(marvin_repair_mode_label(m)[0] && marvin_repair_mode_text(MARVIN_KIND_DV, m)[0], "repair: every mode has its texts");
        CHECK(marvin_repair_mode_allowed(MARVIN_KIND_DV, m, 1) && marvin_repair_mode_allowed(MARVIN_KIND_DV, m, -1),
              "repair: DV has all modes, also while the deck is not known");
        CHECK(marvin_repair_mode_allowed(MARVIN_KIND_DV, m, 0) == (m == MARVIN_REPAIR_RETRY), "repair: a deck without slow play");
        CHECK(marvin_repair_mode_allowed(MARVIN_KIND_HDV, m, 1) == (m == MARVIN_REPAIR_RETRY), "repair: HDV only retries");
        CHECK(marvin_repair_mode_effective(MARVIN_KIND_DV, m, 1) == m &&
              marvin_repair_mode_effective(MARVIN_KIND_DV, m, 0) == MARVIN_REPAIR_RETRY, "repair: the mode in effect");
    }
    CHECK(!marvin_repair_mode_label(-1)[0] && !marvin_repair_mode_text(MARVIN_KIND_DV, MARVIN_REPAIR_COUNT)[0] &&
          !marvin_repair_mode_allowed(MARVIN_KIND_DV, MARVIN_REPAIR_COUNT, 1), "repair: out of range");
    CHECK(!marvin_repair_mode_note(MARVIN_KIND_HDV, -1)[0] && marvin_repair_mode_note(MARVIN_KIND_DV, 0)[0] &&
          !marvin_repair_mode_note(MARVIN_KIND_DV, 1)[0] && !marvin_repair_mode_note(MARVIN_KIND_DV, -1)[0], "repair: the note");

    const int speed = marvin_slow_speed_value(3);
    static const struct { int mode, retry, retry_slow, slow_play, has_speed; } want[] = {
        { MARVIN_REPAIR_RETRY, 1, 0, 0, 0 },
        { MARVIN_REPAIR_RETRY_SLOW, 1, 1, 0, 1 },
        { MARVIN_REPAIR_SLOW, 0, 0, 1, 1 },
        { MARVIN_REPAIR_SLOW_RETRY, 1, 0, 1, 1 },
    };
    for (int i = 0; i < 4; i++) {
        marvin_capture_opts_t o;
        memset(&o, 0, sizeof(o));
        marvin_capture_opts_defaults(&o);
        marvin_repair_apply(&o, MARVIN_KIND_DV, 1, want[i].mode, speed, 1);
        CHECK(o.retry == want[i].retry && o.retry_slow == want[i].retry_slow && o.slow_play == want[i].slow_play &&
              o.slow_play_speed == (want[i].has_speed ? speed : 0), "repair: the capture options of a mode");
        CHECK(!marvin_capture_opts_normalize(&o), "repair: they are consistent");
        marvin_repair_apply(&o, MARVIN_KIND_HDV, 1, want[i].mode, speed, 1);
        CHECK(o.retry && !o.retry_slow && !o.slow_play && !o.slow_play_speed, "repair: HDV retries");
        marvin_repair_apply(&o, MARVIN_KIND_DV, 0, want[i].mode, speed, 1);
        CHECK(!o.retry && !o.retry_slow && !o.slow_play && !o.slow_play_speed, "repair: off");
    }
    marvin_capture_opts_t o;
    memset(&o, 0, sizeof(o));
    marvin_capture_opts_defaults(&o);
    o.retry_slow = 1;
    o.slow_play_speed = 1;      /* fast forward */
    marvin_capture_opts_normalize(&o);
    CHECK(!o.retry_slow && !o.slow_play_speed, "repair: slow re-reads need the retry, the speed a slow one");

    CHECK(marvin_slow_speed_count() == 8 && strcmp(marvin_slow_speed_label(0), "Auto") == 0 &&
          strcmp(marvin_slow_speed_label(1), "Slow play 1 (fastest)") == 0 &&
          strcmp(marvin_slow_speed_label(7), "Slow play 7 (slowest)") == 0 && !marvin_slow_speed_label(8)[0] &&
          !marvin_slow_speed_label(-1)[0], "slow speeds: Auto, then the seven");
    for (int i = 0; i < marvin_slow_speed_count(); i++) {
        CHECK(marvin_slow_speed_item(marvin_slow_speed_value(i)) == i && marvin_slow_speed_text(i)[0], "slow speeds: value and item");
        CHECK(marvin_slow_speed_allowed(i, 0) &&
              marvin_slow_speed_allowed(i, UINT32_C(1) << marvin_slow_speed_value(i)) == (i == 0), "slow speeds: greyed out");
    }
    CHECK(marvin_slow_speed_item(1) == 0 && marvin_slow_speed_item(99) == 0 && !marvin_slow_speed_allowed(8, 0),
          "slow speeds: out of range");
}

static void test_capture_notification(void)
{
    char t[320], b[512];
    marvin_status_snapshot_t st = snap(MARVIN_STATE_READY);
    snprintf(st.capture_title, sizeof(st.capture_title), "Holiday 1998");
    st.stop_reason = MARVIN_STOP_END_OF_TAPE;
    st.stop_captured_s = 2472;
    st.total_bytes_written = 1610612736ull;
    st.capture_files = 1;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK_STR(t, "Capture for Holiday 1998 finished", "notification: title");
    CHECK_STR(b, "41m12s \xc2\xb7 1.5 GB in 1 file \xc2\xb7 no errors\nEnd of the tape", "notification: clean");

    st.frames = 127000;
    st.frames_error = 18;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK_STR(b, "41m12s \xc2\xb7 1.5 GB in 1 file \xc2\xb7 good\nEnd of the tape", "notification: few errors");
    st.frames = 0;

    st.stop_reason = MARVIN_STOP_USER;
    st.capture_files = 2;
    st.frames_error = 1234;
    st.frames_dropped = 2;
    st.write_dropped = 1;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK_STR(b, "41m12s \xc2\xb7 1.5 GB in 2 files \xc2\xb7 1,234 frames with errors, 3 missed\nStopped by you",
              "notification: errors and drops");
    st.frames_error = st.frames_dropped = 0;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK(strstr(b, " 1 frame missed\n") != NULL, "notification: one drop only");
    st.write_dropped = 0;
    st.frames_unlocked = 480;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK(strstr(b, " 480 frames without sync\n") != NULL, "notification: analog without sync");

    st.stop_no_video = 1;
    snprintf(st.stop_text, sizeof(st.stop_text), "the core's sentence");
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK_STR(t, "Capture for Holiday 1998: no video received", "notification: no video");
    CHECK_STR(b, "the core's sentence", "notification: no video, body");
    st.stop_reason = MARVIN_STOP_DISK_FULL;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK_STR(t, "Capture for Holiday 1998 stopped", "notification: abnormal end");
    CHECK_STR(b, "the core's sentence", "notification: abnormal end, body");

    st.capture_title[0] = 0;
    st.stop_no_video = 0;
    st.stop_reason = MARVIN_STOP_TIME_LIMIT;
    marvin_format_capture_notification(&st, t, sizeof(t), b, sizeof(b));
    CHECK_STR(t, "Capture finished", "notification: no name");
}

int main(void)
{
    test_capture_notification();
    test_repair();
    test_formats();
    test_next_file_number();
    test_rules();
    test_dv_no_signal_text();
    test_dv_playing_no_signal_text();
    test_plain_texts();
    test_stop_hint();
    test_device_label_clean();
    test_window_title();
    test_capture_image();
    test_analog_api();
    test_event_lines();
    test_state_and_short();
    test_signal();
    test_preview_message();
    test_deck_learned();
    test_slow_labels();
    test_counters();
    test_deck_name();
    test_devices();
    test_format_help();
    test_text_lengths();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_ui_api: OK\n");
    return 0;
}
