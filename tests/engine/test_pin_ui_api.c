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

/* pin_api.h's ready-made texts and enable rules that read a status snapshot or a
 * device entry: the exact strings every GUI shows. Links src/api/pin_api.c. */

#include "../../src/api/pin_api.h"
#include "../../src/engine/pin_format_opts.h"
#include <stddef.h>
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
#define CHECK_STR(a, b, msg)                                                 \
    do {                                                                     \
        if (strcmp((a), (b)) != 0) {                                         \
            printf("FAIL %s:%d: %s (got \"%s\", want \"%s\")\n", __FILE__,   \
                   __LINE__, msg, (a), (b));                                 \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static pin_status_snapshot_t snap(pin_state_t state)
{
    pin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    st.state = state;
    st.idle_stop_remaining_s = st.duration_remaining_s = -1;
    st.est_seconds_left = -1;
    st.progress_percent = -1;
    st.camera_present = -1;
    return st;
}

static void test_state_and_short(void)
{
    char b[512];
    pin_status_snapshot_t st = snap(PIN_STATE_REWINDING);
    pin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Rewinding to the start", "rewinding");
    st.state = PIN_STATE_PREPARING;
    pin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Preparing\xe2\x80\xa6", "preparing");
    st.state = PIN_STATE_STOPPING;
    pin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Finishing the file\xe2\x80\xa6", "stopping");
    st.state = PIN_STATE_CLOSED;
    pin_format_state(&st, b, sizeof(b));
    CHECK_STR(b, "Closed", "closed");

    CHECK(!pin_state_is_capturing(PIN_STATE_READY) && pin_state_is_capturing(PIN_STATE_CAPTURING) &&
          pin_state_is_capturing(PIN_STATE_STOPPING) && pin_state_is_capturing(PIN_STATE_REWINDING) &&
          !pin_state_is_capturing(PIN_STATE_ERROR), "capturing states");

    /* status bar line */
    st = snap(PIN_STATE_READY);
    CHECK(pin_format_status_short(&st, 0, b, sizeof(b)) == 0, "no hub");
    CHECK_STR(b, "Ready", "ready");
    CHECK(pin_format_status_short(&st, 1, b, sizeof(b)) == 1, "hub flagged");
    CHECK_STR(b, "Ready (connection via USB hub detected, see readme)", "ready behind a hub");
    st.state = PIN_STATE_PREPARING;
    CHECK(pin_format_status_short(&st, 1, b, sizeof(b)) == 0, "hub text only when READY");
    CHECK_STR(b, "Preparing\xe2\x80\xa6", "preparing without detail");
    snprintf(st.detail, sizeof(st.detail), "Uploading FPGA firmware (42%%)");
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Preparing: Uploading FPGA firmware (42%)", "preparing detail");

    st = snap(PIN_STATE_ERROR);
    st.last_error = PIN_ERR_USB;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Error: USB error", "error without text");
    snprintf(st.error_text, sizeof(st.error_text), "firmware rejected");
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Error: firmware rejected", "error text");

    st = snap(PIN_STATE_CAPTURING);
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Capturing", "capturing before the first file");
    snprintf(st.current_file, sizeof(st.current_file), "C:\\Videos\\tape-0001.avi");
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "tape-0001.avi", "file name only (backslashes)");
    snprintf(st.current_file, sizeof(st.current_file), "/home/u/tape-0001.dv");
    st.retry_on = 1;
    st.retry_phase = PIN_RETRY_PHASE_REREADING;
    st.retry_attempt = 2;
    st.retry_attempts = 3;
    st.retry_section_s = 14.2;
    st.retry_bad = 5;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "tape-0001.dv  \xc2\xb7  Retry 2/3: re-reading 14 s (5 bad left)", "file name and retry");
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 2/3: re-reading 14 s (5 bad left)", "retry: re-reading");
    st.retry_phase = PIN_RETRY_PHASE_HOLDING;
    st.retry_held_s = 8.4;
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry: damage, holding 8 s of tape", "retry: holding");
    st.retry_whole_tape = 1;
    st.retry_held_s = 750;
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry: holding 12m30s of tape, re-read at the end of the recording", "retry: whole tape");
    st.retry_whole_tape = 0;
    st.retry_phase = PIN_RETRY_PHASE_REWINDING;
    st.retry_attempt = 1;
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry 1/3: rewinding to a 14 s section", "retry: rewinding");
    st.retry_phase = PIN_RETRY_PHASE_IDLE;
    st.retry_attempt = 0;
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry: no damage so far", "retry: idle, nothing yet");
    st.retry_sections = 4;
    st.retry_fixed = 3;
    st.retry_partly = 1;
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "Retry: 4 sections, 3 mended, 1 partly", "retry: summary");
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "tape-0001.dv", "idle retry: only the file name");
    st.retry_on = 0;
    st.retry_sections = 0;
    st.retry_fixed = st.retry_partly = 0;
    pin_format_retry_status(&st, b, sizeof(b));
    CHECK_STR(b, "", "retry: off");
    st.state = PIN_STATE_STOPPING;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Finishing tape-0001.dv\xe2\x80\xa6", "stopping names the file being finished");
    st.current_file[0] = 0;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Finishing the file\xe2\x80\xa6", "stopping without a file shows the state");
    pin_format_status_line(&st, b, sizeof(b));
    CHECK_STR(b, "Finishing the file\xe2\x80\xa6", "status line while finishing, no \"(no signal)\"");

    st = snap(PIN_STATE_READY);
    snprintf(st.stop_text, sizeof(st.stop_text), "Capture stopped after capturing 5s, because ...");
    st.signal = 1;   /* a picture: no hint after the stop text */
    st.stop_reason = PIN_STOP_USER;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Ready", "the user's own stop is not shown");
    st.stop_reason = PIN_STOP_NO_SIGNAL;
    pin_format_status_short(&st, 1, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "stop text wins over the hub text");
    st.stop_reason = PIN_STOP_USER;
    st.stop_no_video = 1;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "no video is shown after a user stop too");
    st.stop_text[0] = 0;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Ready", "no text, no line");

    /* no picture: the stop text says what to do next, by the deck state now */
    st = snap(PIN_STATE_READY);
    st.input = PIN_INPUT_DV;
    st.camera_present = 1;
    st.deck = PIN_DECK_STOPPED;
    st.stop_reason = PIN_STOP_END_OF_TAPE;
    snprintf(st.stop_text, sizeof(st.stop_text),
             "Capture stopped after capturing 1h02m30s, because the camera stopped at the end of the "
             "recording.");
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, "Capture stopped after capturing 1h02m30s, because the camera stopped at the end of "
                 "the recording. Rewind and press Play to see the picture.", "end of tape: rewind and play");
    st.stop_reason = PIN_STOP_TIME_LIMIT;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " Press Play to see the picture.") != NULL, "time limit: play");
    st.deck = PIN_DECK_REWINDING;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " Rewinding the tape.") != NULL, "the deck winds: says so");
    st.camera_present = 0;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " No camera found.") != NULL, "camera gone");
    st.input = PIN_INPUT_COMPOSITE;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK(strstr(b, " Check the cable") != NULL, "analog: the cable");
    st.signal = 1;
    pin_format_status_short(&st, 0, b, sizeof(b));
    CHECK_STR(b, st.stop_text, "a signal: the stop text alone");
}

static void test_preview_message(void)
{
    char b[PIN_TEXT_MAX];
    CHECK(pin_preview_message(NULL, 0, 0, b, sizeof(b)) == 1 && !b[0], "no session: shown, the GUI's text");

    pin_status_snapshot_t st = snap(PIN_STATE_PREPARING);
    st.input = PIN_INPUT_SVIDEO;
    snprintf(st.detail, sizeof(st.detail), "Loading the firmware");
    CHECK(pin_preview_message(&st, 0, 0, b, sizeof(b)) == 1, "preparing: shown");
    CHECK_STR(b, "Loading the firmware", "preparing: the step");

    /* ready, no picture yet, no signal */
    st = snap(PIN_STATE_READY);
    st.input = PIN_INPUT_COMPOSITE;
    CHECK(pin_preview_message(&st, 0, 1, b, sizeof(b)) == 1, "no picture: shown");
    CHECK_STR(b, "No video signal on the composite input.", "no detail: the input's line");
    snprintf(st.detail, sizeof(st.detail), "No video signal on the composite input. Check it.");
    pin_preview_message(&st, 0, 1, b, sizeof(b));
    CHECK_STR(b, st.detail, "the core's detail");

    /* the decoder free-runs: a picture without a signal */
    st.idle_s = 0.2;
    CHECK(pin_preview_message(&st, 1, 1, b, sizeof(b)) == 1, "box up stays up (device switch)");
    CHECK_STR(b, st.detail, "...with its text");
    CHECK(pin_preview_message(&st, 1, 0, b, sizeof(b)) == 0, "dropout under 1 s: not yet");
    st.idle_s = 1.2;
    CHECK(pin_preview_message(&st, 1, 0, b, sizeof(b)) == 1, "after 1 s: shown");

    /* signal */
    st.signal = 1;
    st.detail[0] = 0;
    CHECK(pin_preview_message(&st, 1, 1, b, sizeof(b)) == 0, "picture and signal: hidden");
    CHECK(pin_preview_message(&st, 0, 1, b, sizeof(b)) == 1, "signal, no picture yet: shown");
    CHECK_STR(b, "Waiting for the picture\xe2\x80\xa6", "...waiting");

    st = snap(PIN_STATE_CAPTURING);
    st.input = PIN_INPUT_SVIDEO;
    st.idle_s = 3;
    pin_preview_message(&st, 1, 0, b, sizeof(b));
    CHECK_STR(b, "No video signal on the S-Video input.", "capturing, no signal");

    st = snap(PIN_STATE_READY);
    st.input = PIN_INPUT_DV;
    pin_preview_message(&st, 0, 0, b, sizeof(b));
    CHECK_STR(b, "No camera or deck signal.", "dv");

    st = snap(PIN_STATE_ERROR);
    pin_preview_message(&st, 0, 0, b, sizeof(b));
    CHECK_STR(b, "Device error", "error without text");
}

static void test_signal(void)
{
    char b[64];
    pin_status_snapshot_t st = snap(PIN_STATE_READY);
    st.input = PIN_INPUT_DV;
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV/HDV", "dv, nothing arriving");
    st.signal = 1;
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV/HDV", "no label yet");
    st.stream_kind = PIN_KIND_HDV;
    snprintf(st.video_label, sizeof(st.video_label), "1080i25");
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "HDV \xc2\xb7 1080i25", "hdv");
    st.stream_kind = PIN_KIND_DV;
    snprintf(st.video_label, sizeof(st.video_label), "PAL");
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV \xc2\xb7 PAL", "dv");
    st.signal = 0;
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "DV", "dv, no signal");

    st.input = PIN_INPUT_SVIDEO;
    st.signal = 1;
    st.detected_std = PIN_STD_NTSC_443;
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "S-Video \xc2\xb7 NTSC-4.43", "s-video ntsc 4.43");
    st.input = PIN_INPUT_COMPOSITE;
    st.detected_std = PIN_STD_SECAM;
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "Composite \xc2\xb7 SECAM", "composite secam");
    st.detected_std = PIN_STD_AUTO;
    snprintf(st.video_label, sizeof(st.video_label), "NTSC");
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "Composite \xc2\xb7 NTSC", "auto falls back to the label");
    st.signal = 0;
    pin_format_signal(&st, b, sizeof(b));
    CHECK_STR(b, "Composite", "analog, no signal");
}

static void test_counters(void)
{
    char b[512];
    pin_status_snapshot_t st = snap(PIN_STATE_READY);
    pin_format_frames(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 0 \xc2\xb7 0 err \xc2\xb7 0 drop", "zero frames");
    st.frames = 1234;
    st.frames_error = 2;
    st.frames_dropped = 1;
    st.write_dropped = 1500;
    pin_format_frames(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234 \xc2\xb7 2 err \xc2\xb7 1,501 drop", "frames");

    pin_format_capture_summary(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234, with errors 2, dropped 1,501; nothing written", "capture summary, no file");
    st.lost_blocks = 4321;      /* diagnostic only: never shown */
    st.total_bytes_written = 1610612736ull;
    st.capture_files = 1;
    pin_format_capture_summary(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234, with errors 2, dropped 1,501; 1.5 GB in 1 file", "summary, one file");
    st.capture_files = 3;
    pin_format_capture_summary(&st, b, sizeof(b));
    CHECK_STR(b, "Frames 1,234, with errors 2, dropped 1,501; 1.5 GB in 3 files", "summary, three files");
    CHECK(strstr(b, "lost") == NULL && strstr(b, "block") == NULL, "no lost blocks in the summary");
    st.state = PIN_STATE_CAPTURING;
    st.scene = 2;
    st.bytes_written = 10ull << 20;         /* the second file */
    st.clip_bytes_written = 10ull << 20;
    st.total_bytes_written = 110ull << 20;  /* both files */
    pin_format_status_line(&st, b, sizeof(b));
    CHECK(strstr(b, "  err 2  drops 1501") != NULL, "status line shows err and drops");
    CHECK(strstr(b, "  110.0 MB  ") != NULL, "status line shows the capture's bytes, like its frame totals");
    CHECK(strstr(b, "lost") == NULL && strstr(b, "block") == NULL, "no lost blocks in the status line");
    {
        /* while capturing: how long the signal has been gone */
        pin_status_snapshot_t ns = st;
        ns.signal = 1;
        ns.idle_s = 0.2;
        pin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "no signal") == NULL, "signal: no \"no signal\"");
        ns.signal = 0;
        ns.idle_s = 42.7;
        pin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "  (no signal 0:42)  scene 2") != NULL, "capturing without signal: for how long");
        ns.idle_s = 3725;
        pin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "(no signal 1:02:05)") != NULL, "an hour without signal");
        ns.retry_on = 1;
        ns.retry_phase = PIN_RETRY_PHASE_REWINDING;
        pin_format_status_line(&ns, b, sizeof(b));
        CHECK(strstr(b, "no signal") == NULL, "a retry winding back: no \"no signal\"");
    }
    {
        /* analog: frames written while the decoder was unlocked (no signal, tape snow) */
        pin_status_snapshot_t us = st;
        us.signal = 1;
        us.frames_unlocked = 0;
        pin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "sync") == NULL, "no frames without sync: nothing said");
        us.frames_unlocked = 480;
        us.video_unlocked = 1;
        pin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "  (sync lost)  scene 2") != NULL, "a signal, decoder unlocked: sync lost");
        CHECK(strstr(b, "drops 1501  no sync 480") != NULL, "the frames without sync after the drops");
        us.signal = 0;
        us.idle_s = 19.2;
        pin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "  (no signal 0:19)  scene 2") != NULL && strstr(b, "sync lost") == NULL,
              "no signal: says that, not sync lost");
        CHECK(strstr(b, "no sync 480") != NULL, "...and the frames without sync");
        us.video_unlocked = 0;
        us.signal = 1;
        pin_format_status_line(&us, b, sizeof(b));
        CHECK(strstr(b, "(sync lost)") == NULL && strstr(b, "no sync 480") != NULL,
              "locked again: the count stays, the note goes");
        pin_format_frames(&us, b, sizeof(b));
        CHECK_STR(b, "Frames 1,234 \xc2\xb7 2 err \xc2\xb7 1,501 drop \xc2\xb7 480 no sync", "frames text");
        pin_format_capture_summary(&us, b, sizeof(b));
        CHECK_STR(b, "Frames 1,234, with errors 2, dropped 1,501, without sync 480; 110.0 MB in 3 files",
                  "summary with frames without sync");
        us.clip_frames_unlocked = 30;
        pin_format_frames_detail(&us, b, sizeof(b));
        CHECK(strstr(b, "Dropped: 1,501\nWithout sync: 480\n") != NULL, "tooltip: total without sync");
        CHECK(strstr(b, "Without sync: 30\n") != NULL, "tooltip: the clip's");
        /* a caller built before the fields: not read */
        us.size = (uint32_t)offsetof(pin_status_snapshot_t, frames_unlocked);
        pin_format_capture_summary(&us, b, sizeof(b));
        CHECK(strstr(b, "sync") == NULL, "an older caller's struct: no frames without sync");
    }
    pin_format_frames(&st, b, sizeof(b));
    CHECK(strstr(b, "block") == NULL, "no lost blocks in the frames text");
    pin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "block") == NULL, "no lost blocks in the frames tooltip");
    st.lost_blocks = 0;
    st.capture_files = 0;
    st.bytes_written = st.clip_bytes_written = st.total_bytes_written = 0;
    st.state = PIN_STATE_READY;

    st.clip_frames = 10;
    st.clip_frames_error = 1;
    st.clip_frames_dropped = 3;
    pin_format_frames_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Total (since the last capture or input switch)\nFrames: 1,234\nWith errors: 2\nDropped: 1,501\n\n"
                 "Current clip\nFrames: 10\nWith errors: 1\nDropped: 3\n\n"
                 "A frame has an error if the camera reports it was damaged,\n"
                 "data was missing, or (HDV) it depends on a damaged picture.", "detail, idle");
    st.state = PIN_STATE_CAPTURING;
    pin_format_frames_detail(&st, b, sizeof(b));
    CHECK(strstr(b, "Total (since capture start)\n") == b, "detail, capturing");

    st = snap(PIN_STATE_READY);
    pin_format_sizes(&st, b, sizeof(b));
    CHECK_STR(b, "0 B / 0 B", "sizes zero");
    st.total_bytes_written = 1610612736ull;
    st.clip_bytes_written = 300ull << 20;
    pin_format_sizes(&st, b, sizeof(b));
    CHECK_STR(b, "1.5 GB / 300.0 MB", "sizes");

    st = snap(PIN_STATE_READY);
    pin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, "", "no storage info");
    st.disk_free_bytes = 20ull << 30;
    pin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, "\xc2\xb7 20.0 GB free", "free only");
    st.est_seconds_left = 95 * 60; /* 1 h 35 min */
    pin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, "\xc2\xb7 20.0 GB free \xc2\xb7 1 h 35 min left", "free and time");
    st.disk_free_bytes = 0;
    pin_format_storage_free(&st, b, sizeof(b));
    CHECK_STR(b, " \xc2\xb7 1 h 35 min left", "time only keeps its leading space");

    st = snap(PIN_STATE_CAPTURING);
    st.total_bytes_written = 2048;
    st.clip_bytes_written = 1024;
    pin_format_storage_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Written in this capture: 2.0 KB\nWritten in the current file: 1.0 KB", "detail minimal");
    st.disk_free_bytes = 1ull << 30;
    st.est_seconds_left = 7200;
    st.disk_low = 1;
    pin_format_storage_detail(&st, b, sizeof(b));
    CHECK_STR(b, "Written in this capture: 2.0 KB\nWritten in the current file: 1.0 KB\n"
                 "Free on the output volume: 1.0 GB\n2 h 00 min left\n\n"
                 "Low disk space: less than 1 hour or 50 GB left", "detail full");
}

static void test_deck_name(void)
{
    CHECK_STR(pin_deck_state_name(PIN_DECK_STOPPED), "Stopped", "stopped");
    CHECK_STR(pin_deck_state_name(PIN_DECK_PLAYING), "Playing", "playing");
    CHECK_STR(pin_deck_state_name(PIN_DECK_PAUSED), "Paused", "paused");
    CHECK_STR(pin_deck_state_name(PIN_DECK_FAST_FORWARD), "Fast forward", "ff");
    CHECK_STR(pin_deck_state_name(PIN_DECK_REWINDING), "Rewinding", "rew");
    CHECK_STR(pin_deck_state_name(PIN_DECK_RECORDING), "Camera recording", "rec");
    CHECK_STR(pin_deck_state_name(PIN_DECK_NO_TAPE), "No tape", "no tape");
    CHECK_STR(pin_deck_state_name(PIN_DECK_UNKNOWN), "\xe2\x80\x94", "unknown");
    CHECK_STR(pin_deck_state_name((pin_deck_state_t)99), "\xe2\x80\x94", "out of range");

    char ds[128];
    pin_format_deck_state(PIN_DECK_STOPPED, "Sony DCR-TRV900", ds, sizeof(ds));
    CHECK_STR(ds, "Sony DCR-TRV900 \xe2\x80\x94 Stopped", "camera + state");
    pin_format_deck_state(PIN_DECK_UNKNOWN, "Sony DCR-TRV900", ds, sizeof(ds));
    CHECK_STR(ds, "Sony DCR-TRV900", "camera, unknown state");
    pin_format_deck_state(PIN_DECK_PLAYING, "", ds, sizeof(ds));
    CHECK_STR(ds, "Playing", "no camera name");
    pin_format_deck_state(PIN_DECK_UNKNOWN, NULL, ds, sizeof(ds));
    CHECK_STR(ds, "\xe2\x80\x94", "nothing");

    char tip[96];
    pin_format_deck_tip(PIN_DECK_PLAYING, 0, tip, sizeof(tip));
    CHECK_STR(tip, "Deck: Playing", "tip idle");
    pin_format_deck_tip(PIN_DECK_PLAYING, 1, tip, sizeof(tip));
    CHECK_STR(tip, "Deck: Playing \xe2\x80\x94 waiting for the deck to respond", "tip busy");

    CHECK(pin_deck_cmd_allowed(PIN_STATE_READY, 1, PIN_DECK_STOPPED, PIN_DECK_CMD_PLAY) == 1, "wrapper");
    CHECK(pin_capture_action_allowed(PIN_STATE_READY, 0, PIN_CAPTURE_START_AUTO) == 0, "wrapper");

    /* Eject: only for a deck that can, enabled like the other deck buttons */
    int en = -1;
    CHECK(pin_deck_eject_button(PIN_STATE_READY, 1, PIN_DECK_STOPPED, 1, &en) == 1 && en == 1, "eject shown");
    CHECK(pin_deck_eject_button(PIN_STATE_READY, 1, PIN_DECK_PLAYING, 1, &en) == 1 && en == 1,
          "eject while playing (stopped first)");
    CHECK(pin_deck_eject_button(PIN_STATE_READY, 1, PIN_DECK_STOPPED, 0, &en) == 0 && en == 0,
          "eject hidden: the deck cannot");
    CHECK(pin_deck_eject_button(PIN_STATE_READY, 1, PIN_DECK_STOPPED, -1, &en) == 0, "eject hidden: not known yet");
    CHECK(pin_deck_eject_button(PIN_STATE_CAPTURING, 1, PIN_DECK_PLAYING, 1, &en) == 1 && en == 0,
          "eject disabled while capturing");
    CHECK(pin_deck_eject_button(PIN_STATE_READY, 1, PIN_DECK_NO_TAPE, 1, &en) == 1 && en == 0,
          "eject disabled without a tape");
    CHECK(pin_deck_eject_button(PIN_STATE_READY, 0, PIN_DECK_STOPPED, 1, NULL) == 0, "eject: no deck");
}

static void test_devices(void)
{
    char b[256];
    pin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    snprintf(d.name, sizeof(d.name), "Pinnacle Studio 500-USB");

    pin_device_display_name(&d, b, sizeof(b));
    CHECK_STR(b, "Pinnacle Studio 500-USB", "display name");
    d.state = PIN_DEV_UNSUPPORTED;
    pin_device_display_name(&d, b, sizeof(b));
    CHECK_STR(b, "Pinnacle Studio 500-USB", "unsupported: same name");

    const struct { pin_dev_state_t s; const char *text; } badge[] = {
        { PIN_DEV_READY, "Ready" }, { PIN_DEV_OPEN_HERE, "Ready" },
        { PIN_DEV_PREPARING, "Preparing\xe2\x80\xa6" }, { PIN_DEV_IN_USE, "In use" },
        { PIN_DEV_NO_DRIVER, "Driver missing" }, { PIN_DEV_UNSUPPORTED, "Unsupported" },
        { (pin_dev_state_t)77, "Unknown" },
    };
    for (size_t i = 0; i < sizeof(badge) / sizeof(badge[0]); i++) {
        d.state = badge[i].s;
        pin_device_status_text(&d, 0, b, sizeof(b));
        CHECK_STR(b, badge[i].text, "badge");
    }
    d.state = PIN_DEV_IN_USE;
    pin_device_status_text(&d, 1, b, sizeof(b));
    CHECK_STR(b, "Capturing", "capturing here");

    d.state = PIN_DEV_READY;
    CHECK(pin_device_unavailable_reason(&d, b, sizeof(b)) == 0 && !b[0], "ready: usable");
    d.state = PIN_DEV_OPEN_HERE;
    CHECK(pin_device_unavailable_reason(&d, b, sizeof(b)) == 0 && !b[0], "open here: usable");
    CHECK(pin_device_open_problem(&d, b, sizeof(b)) == 0 && !b[0], "open here: no problem");
    d.state = PIN_DEV_IN_USE;
    d.owner_pid = 4321;
    CHECK(pin_device_unavailable_reason(&d, b, sizeof(b)) == 1, "in use");
    CHECK_STR(b, "In use by another window (pid 4321)", "in use reason");
    CHECK(pin_device_open_problem(&d, b, sizeof(b)) == 1, "in use problem");
    CHECK_STR(b, "This device is in use by another program (process 4321).", "in use problem text");
    d.owner_pid = 0;
    pin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "In use by another program", "in use, owner unknown");
    pin_device_open_problem(&d, b, sizeof(b));
    CHECK_STR(b, "This device is in use by another program.", "in use problem, owner unknown");
    d.state = PIN_DEV_PREPARING;
    d.owner_pid = 12;
    pin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "Being prepared by another window (pid 12)", "preparing reason");
    d.owner_pid = 0;
    pin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "Being prepared by another program", "preparing reason, owner unknown");
    pin_device_open_problem(&d, b, sizeof(b));
    CHECK_STR(b, "Another program is preparing this device.", "preparing problem");
    d.state = PIN_DEV_UNSUPPORTED;
    pin_device_unavailable_reason(&d, b, sizeof(b));
    CHECK_STR(b, "This model isn't supported yet", "unsupported reason");
    pin_device_open_problem(&d, b, sizeof(b));
    CHECK_STR(b, "This model is recognised but not supported yet.", "unsupported problem");
    d.state = PIN_DEV_NO_DRIVER;
    CHECK(pin_device_unavailable_reason(&d, b, sizeof(b)) == 1 && b[0], "no driver reason");
    CHECK(pin_device_open_problem(&d, b, sizeof(b)) == 1 && b[0], "no driver problem");
    CHECK(strstr(b, "Zadig") == NULL, "no Zadig (the Windows setup installs WinUSB)");
#if defined(_WIN32)
    CHECK(strstr(b, "MarvinCapture setup") != NULL, "windows: the setup installs the driver");
#endif
    CHECK(strncmp(pin_no_devices_hint(), "No devices found.", 17) == 0, "no-devices hint");
    CHECK(strcmp(pin_devices_list_text(-1), "Looking for devices\u2026") == 0, "list text: not listed yet");
    CHECK(strcmp(pin_devices_list_text(0), "No device connected") == 0, "list text: none");
    CHECK(strcmp(pin_devices_list_text(2), "No device open") == 0, "list text: some");
}

/* The name field's and the aspect drop-downs' help texts. */
static void test_format_help(void)
{
    char b[512];
    pin_format_title_help(PIN_INPUT_DV, PIN_FMT_DV_AVI, PIN_FMT_HDV_TS, b, sizeof(b));
    CHECK_STR(b, "Base file name for DV/HDV, a number suffix (name-0001, name-0002...) is "
                 "appended. Also stored as the title in the file metadata (formats other than .dv).", "title: DV / HDV");
    pin_format_title_help(PIN_INPUT_SVIDEO, PIN_FMT_ANALOG_FFV1_MKV, PIN_FMT_COUNT, b, sizeof(b));
    CHECK_STR(b, "Base file name, a number suffix (name-0001, name-0002...) is appended. "
                 "Also stored as the title in the file metadata.", "title: analog");

    pin_format_aspect_help(PIN_FMT_DV_RAW, b, sizeof(b));
    CHECK_STR(b, "Not possible to set the aspect ratio for .dv files.", "aspect: raw DV");
    pin_format_aspect_help(PIN_FMT_HDV_TS, b, sizeof(b));
    CHECK_STR(b, "Not possible to set the aspect ratio for .m2t files.", "aspect: raw HDV");
    pin_format_aspect_help(PIN_FMT_HDV_MKV, b, sizeof(b));
    CHECK_STR(b, "Override aspect ratio in output file.", "aspect: HDV MKV");
    pin_format_aspect_help(PIN_FMT_COUNT, b, sizeof(b));
    CHECK_STR(b, "", "aspect: unknown format");

    /* scene split: forced for HDV MOV / MKV (checked and disabled in a GUI), else what it does */
    pin_format_info_t sfi;
    memset(&sfi, 0, sizeof(sfi));
    sfi.size = sizeof(sfi);
    CHECK(pin_format_info(PIN_FMT_HDV_MOV, &sfi) == PIN_OK && sfi.scene_split_forced == 1 &&
          sfi.supports_scene_split == 1, "scene split forced: HDV MOV");
    CHECK(pin_format_info(PIN_FMT_HDV_MKV, &sfi) == PIN_OK && sfi.scene_split_forced == 1, "forced: HDV MKV");
    CHECK(pin_format_info(PIN_FMT_HDV_TS, &sfi) == PIN_OK && sfi.scene_split_forced == 0, "not forced: raw HDV");
    CHECK(pin_format_info(PIN_FMT_DV_AVI, &sfi) == PIN_OK && sfi.scene_split_forced == 0, "not forced: DV AVI");
    pin_format_scene_split_help(PIN_FMT_HDV_MKV, b, sizeof(b));
    CHECK(strncmp(b, "Required for HDV in MKV. Create a new numbered file", 51) == 0, "scene split help: forced");
    pin_format_scene_split_help(PIN_FMT_DV_RAW, b, sizeof(b));
    CHECK_STR(b, "Create a new numbered file for each recording on the tape, when the timecode or recording "
                 "date jumps.", "scene split help: DV");
    pin_format_scene_split_help(PIN_FMT_ANALOG_AVI, b, sizeof(b));
    CHECK_STR(b, "Analog captures are not split into scenes.", "scene split help: analog");
    pin_format_scene_split_help(PIN_FMT_COUNT, b, sizeof(b));
    CHECK_STR(b, "", "scene split help: unknown format");
    /* the format drop-down's note per kind: HDV says MOV / MKV are not truly lossless */
    char kb[1024];
    pin_format_kind_help(PIN_KIND_HDV, kb, sizeof(kb));
    CHECK(strstr(kb, "Note the MOV and MKV for capturing HDV are not truly lossless") != NULL &&
          strstr(kb, "DaVinci Resolve") != NULL && strstr(kb, ".m2t raw HDV stream") != NULL,
          "format help: HDV");
    CHECK(strncmp(kb, "MOV is not usable", 17) == 0 && strstr(kb, "MKV and the raw .m2t stay readable") != NULL,
          "format help: HDV MOV is not crash safe");
    pin_format_kind_help(PIN_KIND_DV, kb, sizeof(kb));
    CHECK(strncmp(kb, "AVI and MOV are not usable", 26) == 0 &&
          strstr(kb, "The raw .dv stays readable") != NULL, "format help: DV AVI and MOV are not crash safe");
    pin_format_kind_help(PIN_KIND_ANALOG, kb, sizeof(kb));
    CHECK(strncmp(kb, "AVI is not usable", 17) == 0 && strstr(kb, "MKV stays readable") != NULL &&
          strstr(kb, "MOV") == NULL && strstr(kb, "raw") == NULL, "format help: analog AVI is not crash safe");
    pin_format_kind_help((pin_kind_t)99, kb, sizeof(kb));
    CHECK_STR(kb, "", "format help: unknown kind has none");
    pin_format_kind_help(PIN_KIND_HDV, kb, 40);
    CHECK(strlen(kb) == 39, "format help: cut to the buffer");

    /* the format table and the rule the script and the session use agree */
    for (int f = 0; f < PIN_FMT_COUNT; f++) {
        memset(&sfi, 0, sizeof(sfi));
        sfi.size = sizeof(sfi);
        CHECK(pin_format_info((pin_format_t)f, &sfi) == PIN_OK &&
              sfi.scene_split_forced == pin_fmt_always_splits((pin_format_t)f) &&
              (!sfi.scene_split_forced || sfi.supports_scene_split), "scene_split_forced: one rule");
    }
    /* an older caller's struct size (before scene_split_forced) gets that layout */
    memset(&sfi, 0x55, sizeof(sfi));
    sfi.size = (uint32_t)offsetof(pin_format_info_t, scene_split_forced);
    CHECK(pin_format_info(PIN_FMT_HDV_MOV, &sfi) == PIN_OK && sfi.scene_split_forced == 0x55555555 &&
          sfi.supports_aspect == 1, "format info: old struct size");
    pin_format_aspect_help(PIN_FMT_DV_RAW, b, 20);
    CHECK(strlen(b) == 19, "aspect: cut to the buffer");
    pin_format_title_help(PIN_INPUT_DV, PIN_FMT_DV_RAW, PIN_FMT_HDV_TS, b, 30);
    CHECK(strlen(b) == 29, "title: cut to the buffer");
    pin_format_title_help(PIN_INPUT_DV, PIN_FMT_DV_RAW, PIN_FMT_HDV_TS, NULL, 0);   /* no crash */
}

static void test_text_lengths(void)
{
    char why[200], path[PIN_PATH_MAX + 8], title[PIN_TEXT_MAX + 8];
    memset(path, 'a', sizeof(path));
    memset(title, 'b', sizeof(title));
    path[PIN_PATH_MAX - 1] = 0;
    title[PIN_TEXT_MAX - 1] = 0;
    CHECK(pin_check_text_lengths(path, title, why, sizeof(why)) == 1, "longest fitting path and title");
    path[PIN_PATH_MAX] = 0;
    path[PIN_PATH_MAX - 1] = 'a';
    why[0] = 0;
    CHECK(pin_check_text_lengths(path, "x", why, sizeof(why)) == 0 && strstr(why, "output path"),
          "path of 1024 bytes refused with a reason");
    path[10] = 0;
    title[PIN_TEXT_MAX] = 0;
    title[PIN_TEXT_MAX - 1] = 'b';
    why[0] = 0;
    CHECK(pin_check_text_lengths(path, title, why, sizeof(why)) == 0 && strstr(why, "file name"),
          "title of 256 bytes refused");
    CHECK(pin_check_text_lengths(path, NULL, NULL, 0) == 1, "no title, no reason buffer");
    CHECK(pin_check_text_lengths(NULL, NULL, why, sizeof(why)) == 1, "NULL path is not a length problem");
}

/* pin_control_defaults: a control's label and range without a session */
static void test_control_defaults(void)
{
    pin_control_info_t i;
    memset(&i, 0, sizeof(i));
    i.size = sizeof(i);
    CHECK(pin_control_defaults(PIN_CTL_BRIGHTNESS, &i) == PIN_OK, "brightness defaults");
    CHECK_STR(i.label, "Brightness", "brightness label");
    CHECK(i.min == 0 && i.max == 255 && i.value == i.def && i.enabled, "brightness range");
    CHECK(pin_control_defaults(PIN_CTL_COUNT, &i) == PIN_ERR_ARG, "out of range");
    i.size = 4;
    CHECK(pin_control_defaults(PIN_CTL_HUE, &i) == PIN_ERR_ARG, "short struct");
}

static const char *event_line(pin_event_kind_t kind, int a, const char *text)
{
    static char b[PIN_EVENT_LINE_MAX];
    pin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    e.kind = kind;
    e.a = a;
    snprintf(e.text, sizeof(e.text), "%s", text);
    return pin_format_event(&e, b, sizeof(b)) ? b : "(none)";
}

static void test_event_lines(void)
{
    CHECK_STR(event_line(PIN_EVT_DECK, PIN_DECK_STOPPED, ""), "Deck: Stopped", "deck");
    CHECK_STR(event_line(PIN_EVT_DECK, PIN_DECK_UNKNOWN, ""), "Deck: Unknown", "deck unknown");
    CHECK_STR(event_line(PIN_EVT_STATE, PIN_STATE_CAPTURING, ""), "Session: capturing", "state");
    CHECK_STR(event_line(PIN_EVT_FILE_OPENED, 0, "a.avi"), "File opened: a.avi", "opened");
    CHECK_STR(event_line(PIN_EVT_FILE_CLOSED, PIN_OK, "a.avi"), "File closed: a.avi", "closed");
    CHECK_STR(event_line(PIN_EVT_FILE_CLOSED, PIN_ERR_USB, "a.avi"),
              "File closed with an error (USB error): a.avi", "closed badly");
    CHECK_STR(event_line(PIN_EVT_SCENE, 2, ""), "Scene 2 started", "scene");
    CHECK_STR(event_line(PIN_EVT_STEP, 0, "rew"), "Script step 1: rew", "step");
    CHECK_STR(event_line(PIN_EVT_DONE, 0, ""), "Script finished, exit code 0", "done");
    CHECK_STR(event_line(PIN_EVT_ERROR, PIN_ERR_USB, ""), "Error: USB error", "error without text");
    CHECK_STR(event_line(PIN_EVT_ERROR, PIN_ERR_USB, "gone\n"), "Error: gone", "line end trimmed");
    CHECK_STR(event_line(PIN_EVT_NO_VIDEO, PIN_STOP_NO_SIGNAL, "x"), "(none)", "said already");
}

/* pin_capture_image_available: the platform rule of the core (desktop: both images; the phone answer
 * is test_pin_mode_phone's, pinnacle_mode.c built with PIN_FORCE_PHONE) */
static void test_capture_image(void)
{
    char why[256];
    CHECK(pin_capture_image_available(PIN_CAPTURE_IMAGE_ACAP, why, sizeof(why)) == 1 && why[0] == 0, "acap offered");
#if defined(__ANDROID__)
    CHECK(pin_capture_image_available(PIN_CAPTURE_IMAGE_ARAW, why, sizeof(why)) == 0 && strstr(why, "phones"),
          "Android: araw not offered");
#else
    CHECK(pin_capture_image_available(PIN_CAPTURE_IMAGE_ARAW, why, sizeof(why)) == 1, "desktop: araw offered");
#endif
    CHECK(pin_capture_image_available((pin_capture_image_t)7, why, sizeof(why)) == 0 && why[0], "unknown image");
    CHECK(pin_capture_image_available(PIN_CAPTURE_IMAGE_ACAP, NULL, 0) == 1, "why may be NULL");
}

/* the analog inputs (the core registers its analog source at library init), the decoder choice
 * offered with araw only, the analog counters' line and the concealment defaults */
static void test_analog_api(void)
{
    char why[256];
    CHECK(pin_input_available(PIN_INPUT_SVIDEO, why, sizeof(why)) == 1 && why[0] == 0, "S-Video available");
    CHECK(pin_input_available(PIN_INPUT_COMPOSITE, why, sizeof(why)) == 1, "composite available");
    CHECK(pin_input_available((pin_input_t)9, why, sizeof(why)) == 0 && why[0], "no such input");
    pin_control_t list[PIN_CTL_COUNT];
    int n = pin_decoder_option_list(0, list, PIN_CTL_COUNT), has_choice = 0;
    for (int i = 0; i < n; i++)
        has_choice |= list[i] == PIN_CTL_DECODER;
    CHECK(has_choice == pin_capture_image_available(PIN_CAPTURE_IMAGE_ARAW, NULL, 0),
          "the decoder choice is listed exactly where araw is offered");

    pin_analog_stats_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    char line[256] = "x";
    pin_format_analog_stats(&st, line, sizeof(line));
    CHECK_STR(line, "", "no stream: empty");
    st.valid = 1;
    st.image = PIN_CAPTURE_IMAGE_ACAP;
    st.slots = 1500;
    st.slots_patched = 3;
    st.rows_patched = 120;
    st.slots_repeated = 2;
    st.sync_losses = 1;
    pin_format_analog_stats(&st, line, sizeof(line));
    CHECK_STR(line, "acap: 1500 frames, 3 concealed (120 rows patched), 2 repeated, 0 black; 1 sync loss; "
              "0 USB packets lost", "the counters' line");
    st.image = PIN_CAPTURE_IMAGE_ARAW;
    st.audio_fill = 48;
    st.packets_lost = 1;
    pin_format_analog_stats(&st, line, sizeof(line));
    CHECK(strncmp(line, "araw: ", 6) == 0 && strstr(line, "1 USB packet lost") &&
          strstr(line, "48 audio samples filled with silence"), "araw, losses");
    st.audio_spikes_l = 2;
    st.audio_spikes_r = 9;
    st.audio_aclink_errors = 1;
    pin_format_analog_stats(&st, line, sizeof(line));
    CHECK(strstr(line, "; audio damaged: 11 clicks (L 2, R 9), 1 AC-link error") != NULL, "audio clicks reported");
    pin_format_analog_stats(&st, line, 8);
    CHECK(strlen(line) == 7, "truncated to the buffer");

    pin_analog_conceal_t c;
    pin_analog_conceal_defaults(&c);
    CHECK(c.size == sizeof(c) && c.heavy_percent == 50 && c.light == PIN_CONCEAL_PATCH &&
          c.heavy == PIN_CONCEAL_REPEAT && c.missing == PIN_CONCEAL_REPEAT && c.novideo == PIN_CONCEAL_BLACK,
          "concealment defaults: the owner's rule");
    CHECK(pin_set_analog_conceal(NULL, &c) == PIN_ERR_ARG, "no session");
}

/* The window title: a unit's name when one is selected, no made-up model when none is. */
static void test_window_title(void)
{
    char b[256];
    pin_status_snapshot_t st = snap(PIN_STATE_READY);
    pin_format_window_title(&st, "Pinnacle 700-USB", b, sizeof(b));
    CHECK_STR(b, "Pinnacle 700-USB - MarvinCapture", "title: device");
    pin_format_window_title(&st, NULL, b, sizeof(b));
    CHECK_STR(b, "MarvinCapture", "title: no device");
    pin_format_window_title(&st, "", b, sizeof(b));
    CHECK_STR(b, "MarvinCapture", "title: empty name");
    st = snap(PIN_STATE_CAPTURING);
    snprintf(st.timecode, sizeof(st.timecode), "00:01:02:03");
    pin_format_window_title(&st, NULL, b, sizeof(b));
    CHECK_STR(b, "Capturing 00:01:02:03 - MarvinCapture", "title: capturing, no device");
    pin_format_window_title(&st, "Pinnacle 500-USB", b, sizeof(b));
    CHECK_STR(b, "Capturing 00:01:02:03 - Pinnacle 500-USB - MarvinCapture", "title: capturing");
}

int main(void)
{
    test_window_title();
    test_capture_image();
    test_analog_api();
    test_event_lines();
    test_state_and_short();
    test_signal();
    test_preview_message();
    test_counters();
    test_deck_name();
    test_devices();
    test_format_help();
    test_text_lengths();
    test_control_defaults();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_ui_api: OK\n");
    return 0;
}
