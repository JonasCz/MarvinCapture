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
 * Session engine: one worker thread + command queue per open device, the
 * state machine (PREPARING/READY/CAPTURING/STOPPING/REWINDING/ERROR), the
 * capture pipeline (marvin_dvunits / the analog sources feeding a
 * marvin_writer_t -> marvin_sink_t), deck control and the scene-split debounce
 * FIFO. src/api/marvin_api.c is a thin wrapper around exactly these functions
 * (same names/signatures as marvin_api.h, "marvin_" -> "marvin_session_"), so this
 * header is the real contract; marvin_api.h is its frozen public mirror.
 *
 * Threading and locking: see marvin_session_priv.h. Every function here may be
 * called from any thread; all of them take s->mtx for a short section and
 * (for anything that touches hardware) post to the worker's command
 * mailbox rather than doing the work inline.
 */

#ifndef MARVIN_SESSION_H
#define MARVIN_SESSION_H

#include "../api/marvin_api.h"
#include "../core/marvin_hw_model.h"
#include "../core/marvin_hw_mode.h"
#include "marvin_asrc.h"

#ifdef __cplusplus
extern "C" {
#endif

marvin_status_t marvin_session_open(const char *device_id, marvin_session_t **out);
void marvin_session_close(marvin_session_t *s);
/* marvin_close_async() / marvin_close_wait() (marvin_api.h): the close runs on a thread of its own; a
 * marvin_session_open() of the same unit meanwhile waits for it on its worker (marvin_handover.h). */
void marvin_session_close_async(marvin_session_t *s);
int marvin_session_close_wait(int timeout_ms);

marvin_status_t marvin_session_set_input(marvin_session_t *s, marvin_input_t input);
marvin_status_t marvin_session_set_standard(marvin_session_t *s, marvin_std_t std);
marvin_status_t marvin_session_get_control(marvin_session_t *s, marvin_control_t c, marvin_control_info_t *out);
/* marvin_control_live_text() (marvin_api.h). */
void marvin_session_control_live_text(marvin_session_t *s, marvin_control_t c, char *out, size_t cap);
marvin_status_t marvin_session_set_control(marvin_session_t *s, marvin_control_t c, int32_t value);
marvin_status_t marvin_session_set_sync_mode(marvin_session_t *s, marvin_sync_mode_t mode);
marvin_status_t marvin_session_get_analog_conceal(marvin_session_t *s, marvin_analog_conceal_t *out);
marvin_status_t marvin_session_set_analog_conceal(marvin_session_t *s, const marvin_analog_conceal_t *in);
marvin_status_t marvin_session_get_analog_stats(marvin_session_t *s, marvin_analog_stats_t *out);
marvin_status_t marvin_session_get_device_buffers(marvin_session_t *s, marvin_device_buffers_t *out);
/* The mode's image on the unit (marvin_hw_bringup_ensure: kept when it runs already, checked by its
 * registers 00-03, else loaded by marvin_hw_bringup_load from the session's image directories: the
 * firmware dir, the settings' Paths/firmware_dir, firmware/ next to the library and the program, a
 * development build's source tree). For the analog playout, which holds the unit itself. */
marvin_hw_status_t marvin_session_load_image(marvin_hw_bringup_t *bu, marvin_hw_mode_t mode);
/* marvin_hw_bringup_init plus the settings' bring-up options: [USB] deluxe_i2c_khz (the MovieBox
 * Deluxe's I2C fallback, marvin_settings_deluxe_i2c_khz). Every engine open of a unit uses it. */
void marvin_session_bringup_init(marvin_hw_bringup_t *bu, marvin_hw_device_t *dev, marvin_hw_lock_t *lock);
/* The USB stream queue of a mode: the core's table (marvin_hw_mode_usbq) with the settings' [USB]
 * <mode>_transfer_bytes / <mode>_queued_ms overrides; logged. */
void marvin_session_usbq(marvin_hw_mode_t mode, marvin_hw_usbq_t *q);

marvin_status_t marvin_session_deck(marvin_session_t *s, marvin_deck_cmd_t cmd);
/* A transport command (00 20 c3|c4 xx) or a SPECIFIC INQUIRY (02 20 ...) as AV/C bytes (len <= 8),
 * accepted when marvin_session_deck() would take PLAY; retries = its NOT_IMPLEMENTED retry limit
 * (0 = the defaults, marvin_deck.h). *ticket (may be NULL) identifies it for marvin_session_deck_bytes_result(). */
marvin_status_t marvin_session_deck_bytes(marvin_session_t *s, const uint8_t *cmd, unsigned len, int retries,
                                          unsigned *ticket);
/* 1 once the command of ticket was answered or given up (resp: the answer's first bytes,
 * *resp_len < 1 none), 0 while it is not, -1 if a later one took its place. */
int marvin_session_deck_bytes_result(marvin_session_t *s, unsigned ticket, uint8_t *resp, int resp_max,
                                     int *resp_len);

marvin_status_t marvin_session_check_output(marvin_session_t *s, const marvin_capture_opts_t *o,
                                       marvin_output_check_t *out);
marvin_status_t marvin_session_set_output_hint(marvin_session_t *s, const marvin_capture_opts_t *o);
marvin_status_t marvin_session_reset_counters(marvin_session_t *s);
marvin_status_t marvin_session_reset_deck_learned(marvin_session_t *s);
marvin_status_t marvin_session_capture_start(marvin_session_t *s, const marvin_capture_opts_t *o,
                                        int overwrite);
marvin_status_t marvin_session_capture_stop(marvin_session_t *s, marvin_stop_deck_t stop_deck);

marvin_status_t marvin_session_get_status(marvin_session_t *s, marvin_status_snapshot_t *out);
marvin_status_t marvin_session_get_capture_end_status(marvin_session_t *s, marvin_status_snapshot_t *out);
int marvin_session_poll_event(marvin_session_t *s, marvin_event_t *out);

/* Command-line script runner (marvin_script_run.c); wrapped by marvin_api.c. */
struct marvin_script;
marvin_status_t marvin_session_script_run(marvin_session_t *s, const struct marvin_script *sc);
marvin_status_t marvin_session_script_cancel(marvin_session_t *s);
/* Stops and joins a running script thread (marvin_session_close). */
void marvin_session_script_shutdown(marvin_session_t *s);
/* 1 while a capture is running, waiting to start, rewinding for one, or being
 * finalised, or a capture command is still queued. */
int marvin_session_capture_busy(marvin_session_t *s);

void marvin_session_set_aspect(marvin_session_t *s, marvin_aspect_t aspect);
void marvin_session_set_slow_play(marvin_session_t *s, int on);

/* Raw samples (developer option, MarvinCaptureCLI --write-raw-samples BASE): with the software
 * decoder (araw), the bytes the decoder gets are also written, one byte per sample at the
 * line-locked 13.5 MHz: BASE.pal.y.u8 + BASE.pal.c.u8 (S-Video) or BASE.pal.cvbs.u8 (composite);
 * "ntsc" in place of "pal" for NTSC. ycdec (decode/ycdecode) decodes them offline. Takes effect
 * when the analog input is next opened; with the hardware decoder nothing is written (the log says
 * so). Files that are there already are never written over. base NULL / "" turns it off.
 * MARVIN_ERR_STATE once the files are open (until marvin_close). */
marvin_status_t marvin_session_set_raw_samples(marvin_session_t *s, const char *base);

void marvin_session_monitor_enable(marvin_session_t *s, int enabled);
int marvin_session_monitor_read(marvin_session_t *s, int16_t *out, int max_frames);
int marvin_session_monitor_available(marvin_session_t *s);

/* Global: the analog source sessions use (marvin_asrc.h); NULL (the default) = no analog input. Set
 * before sessions are opened. */
void marvin_session_set_analog_source(const marvin_asrc_ops_t *ops);
int marvin_session_analog_available(void);
/* Why the analog inputs are not available (for marvin_input_available()). */
const char *marvin_session_analog_unavailable_text(void);

/* Global (not per-session): firmware directory override, see marvin_api.h's
 * marvin_set_firmware_dir(). Where our FPGA images (dv.rbf, acap.rbf, ...) are looked for first. */
marvin_status_t marvin_session_set_firmware_dir(const char *utf8_dir);
/* marvin_set_app_dirs(): settings, lock files and a temp file (none used at present). */
marvin_status_t marvin_session_set_app_dirs(const char *config_dir, const char *runtime_dir,
                                            const char *temp_dir);
/* The software decoder library (marvin_swdec.h), looked for next to the core library; NULL if it
 * cannot be loaded (why says so). */
struct marvin_swdec;
const struct marvin_swdec *marvin_session_swdec(char *why, size_t why_cap);

/* Global (not per-session): the replay (virtual device) source file, see
 * marvin_api.h's marvin_set_replay_file(). NULL/"" clears it. The getter returns
 * 0 and fills out[] if a file is set (by this call or MARVIN_REPLAY, which
 * still wins if both are set, for ctest compatibility), else -1. */
void marvin_session_set_replay_file(const char *path);
int marvin_session_get_replay_file(char *out, size_t out_size);

/* Process-wide device-change wait, see marvin_api.h's marvin_devices_wait() /
 * marvin_devices_wake(). Platform-specific implementation in
 * marvin_devices_wait_win.c / marvin_devices_wait_unix.c. */
int marvin_session_devices_wait(int timeout_ms);
void marvin_session_devices_wake(void);
/* marvin_devices_list(): the watcher thread lists the devices with fn (marvin_api.c's
 * marvin_enumerate()) and keeps the last list; marvin_session_devices_list() copies it (plain
 * sizeof(marvin_device_info_t) entries, up to max) and returns the total, or -1 before the first
 * list is made. */
typedef int (*marvin_session_lister_fn)(marvin_device_info_t *out, int max);
void marvin_session_devices_set_lister(marvin_session_lister_fn fn);
int marvin_session_devices_list(marvin_device_info_t *out, int max);
/* The lister called right now on this thread (no watcher thread, no cached list): the total, or
 * -1 when no lister was set (marvin_api.c sets it before a script runs). */
int marvin_session_devices_enumerate(marvin_device_info_t *out, int max);

/* Format/option-rules table (marvin_api.h's marvin_formats()/marvin_format_info()):
 * lives here, not in marvin_api.c, since marvin_session.c itself needs it (e.g.
 * to resolve an output extension) and marvin_api.c is a thin wrapper over this
 * layer, never the other way around. */
int marvin_session_formats(marvin_kind_t kind, marvin_format_info_t *out, int max);
marvin_status_t marvin_session_format_info(marvin_format_t f, marvin_format_info_t *out);
/* marvin_format_warning(): the platform's warning for choosing f, "" if none. */
void marvin_session_format_warning(marvin_format_t f, char *out, size_t cap);
/* marvin_format_title_help() / marvin_format_aspect_help(): which formats store the title / an
 * aspect, for the GUI's name field and aspect drop-downs. Never probe the encoders. */
void marvin_session_format_title_help(marvin_input_t input, marvin_format_t format, marvin_format_t format_hdv,
                                      char *out, size_t cap);
void marvin_session_format_aspect_help(marvin_format_t f, char *out, size_t cap);
void marvin_session_format_scene_split_help(marvin_format_t f, char *out, size_t cap);
void marvin_session_format_kind_help(marvin_kind_t kind, char *out, size_t cap);
/* 1 if this machine can write format f: every format but the H.264 / HEVC ones, which need
 * their encoder (marvin_hwenc_available(), probing on the first call). */
int marvin_session_format_available(marvin_format_t f);
/* The format a capture with these options writes for input kind (DV input: the DV or HDV one,
 * whichever the stream turns out to be; HDV only when the session knows it is HDV). */
marvin_format_t marvin_session_format_for(const marvin_session_t *s, const marvin_capture_opts_t *o);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SESSION_H */
