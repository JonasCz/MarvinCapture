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

/* Hardware-free helpers behind the "what every GUI shows and which buttons are
 * enabled" functions of marvin_api.h (marvin_format_bytes(), marvin_deck_cmd_allowed(),
 * marvin_next_file_number(), ...): the API wraps these, so each GUI gets the same
 * texts and rules without duplicating them. The functions that need a status
 * snapshot or device info live in marvin_api.c. */

#ifndef MARVIN_UI_TEXT_H
#define MARVIN_UI_TEXT_H

#include "../api/marvin_api.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "123 B", "1.5 GB": units B KB MB GB TB in 1024 steps, one decimal above bytes. */
void marvin_ui_format_bytes(uint64_t bytes, char *out, size_t cap);

/* "12 h left" (10 h and more: whole hours) / "2 h 05 min left" / "45 min left", truncated,
 * never negative. */
void marvin_ui_format_time_left(double seconds, char *out, size_t cap);

/* "1:05" / "1:02:03": a playback position (see marvin_format_play_time()); whole seconds,
 * truncated, so the position reaches the length only at the very end. h:mm:ss when seconds
 * or total is an hour or more. Negative and NaN are 0. */
void marvin_ui_format_play_time(double seconds, double total, char *out, size_t cap);

/* n with ',' thousands separators: "1,234,567". */
void marvin_ui_format_count(uint64_t n, char *out, size_t cap);

/* n short, for the status bar and its tooltip: "999", "1.2k", "61.8k", "123k", "1.2M", "45.6M"
 * (one decimal below 100 of a unit, rounded to the nearest). */
void marvin_ui_format_count_short(uint64_t n, char *out, size_t cap);

/* One number higher than the highest "<name>-<digits>.<ext>" file in the directory of
 * `path` (see marvin_next_file_number()). exts: the extensions (no dot) a trailing
 * ".ext" of path's name is stripped for; may be NULL with n_exts 0. */
uint32_t marvin_ui_next_file_number(const char *path, const char *const *exts, int n_exts);

/* Rules of marvin_deck_cmd_allowed() / marvin_capture_action_allowed(). */
int marvin_ui_deck_cmd_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                               marvin_deck_cmd_t cmd);
/* The playback speed menu (marvin_deck_speed_button()). */
int marvin_ui_deck_speed_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck);
int marvin_ui_capture_action_allowed(marvin_state_t state, int deck_available,
                                     marvin_capture_action_t action);
/* marvin_reset_counters(): READY and no video coming in. */
int marvin_ui_counters_reset_allowed(marvin_state_t state, int signal);
/* DV/HDV "Manual capture" (see marvin_manual_capture_allowed()). */
const char *marvin_ui_manual_capture_block(int deck_available, marvin_deck_state_t deck, int signal);
int marvin_ui_manual_capture_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                     int signal);

/* Why the DV/HDV preview shows no picture (marvin_status_snapshot_t.detail): no camera, the tape
 * winding (rewind before a capture, rewind, fast forward), no tape, deck stopped, else the
 * generic "no camera or deck signal". camera_present as in the status snapshot. Static,
 * never NULL. */
const char *marvin_ui_dv_no_signal_text(marvin_state_t state, int camera_present, marvin_deck_state_t deck);

/* Why the DV/HDV preview shows no picture while a capture runs and the deck plays: rewound
 * (the capture's rewind-to-start has finished) with no frame yet says a short gap after the
 * rewind is normal (and, idle_stop_on, that the no-signal countdown ends the capture); else
 * "tape playing, no signal" (a blank part or the end of the recording). Static, never NULL. */
const char *marvin_ui_dv_playing_no_signal_text(int rewound, int frames_seen, int idle_stop_on);

/* The error when the unit cannot be opened because something other than MarvinCapture has it
 * open (no MarvinCapture lock on it, the USB open says busy): a program such as the vendor's
 * capture software, or another driver. The device listing cannot see this (it opens no unit), so
 * the unit was listed as ready. Static, never NULL. */
const char *marvin_ui_device_held_elsewhere_text(void);

/* 1 if the last capture ended on its own (a limit, the end of the tape, an error) or got no
 * video, not by the user's stop: the status bar and the preview then say why, until the next
 * capture starts. reason / no_video as marvin_status_snapshot_t.stop_reason / stop_no_video. */
int marvin_ui_stop_unasked(marvin_stop_reason_t reason, int no_video);

/* What to do next to see a picture after a capture that got no video (no_video), by the input and
 * the deck state now: stopped "Rewind and press Play to see the picture." (after the end of
 * the tape or a no-signal stop; else "Press Play ..."), winding / no tape / no camera the
 * marvin_ui_dv_no_signal_text() sentence, analog "Check the cable ...". "" after a capture that got
 * video (the user is done with the tape and wants the file), while a signal arrives and after
 * MARVIN_STOP_DEVICE_LOST. Static, never NULL. */
const char *marvin_ui_stop_hint(marvin_stop_reason_t reason, int no_video, marvin_input_t input, int signal,
                                int camera_present, marvin_deck_state_t deck);

/* stop_text + " " + marvin_ui_stop_hint(): what the preview (marvin_status_snapshot_t.detail) shows after
 * a capture that stopped on its own; the status bar (marvin_format_status_short()) adds the saved
 * file. Cut at a character boundary when it does not fit. */
void marvin_ui_stop_status_text(const char *stop_text, marvin_stop_reason_t reason, int no_video,
                                marvin_input_t input, int signal, int camera_present, marvin_deck_state_t deck,
                                char *out, size_t cap);

/* The brand of a camera / deck by the IEEE company id (OUI) in its configuration ROM, for a
 * ROM without a textual vendor name (Sony's DSR decks, for one): "Sony", "Panasonic", "Canon",
 * "JVC", "Sharp", "Samsung"; NULL for another id. */
const char *marvin_ui_camera_vendor_name(uint32_t vendor_id);

/* A device label (marvin_device_label_set()) as stored and shown: every control character, line
 * break, tab, C1 control and U+2028 / U+2029 becomes a space, invalid UTF-8 is dropped, runs of
 * spaces become one, both ends are trimmed and the result is cut to max_chars characters (then
 * trimmed again). out gets at most cap - 1 bytes, cut at a character boundary. */
void marvin_ui_device_label_clean(const char *in, int max_chars, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_UI_TEXT_H */
