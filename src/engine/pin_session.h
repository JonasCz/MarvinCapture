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
 * capture pipeline (pin_dvunits / the analog sources feeding a
 * pin_writer_t -> pin_sink_t), deck control and the scene-split debounce
 * FIFO. src/api/pin_api.c is a thin wrapper around exactly these functions
 * (same names/signatures as pin_api.h, "pin_" -> "pin_session_"), so this
 * header is the real contract; pin_api.h is its frozen public mirror.
 *
 * Threading and locking: see pin_session_priv.h. Every function here may be
 * called from any thread; all of them take s->mtx for a short section and
 * (for anything that touches hardware) post to the worker's command
 * mailbox rather than doing the work inline.
 */

#ifndef PIN_SESSION_H
#define PIN_SESSION_H

#include "../api/pin_api.h"
#include "../core/pinnacle_model.h"
#include "../core/pinnacle_mode.h"
#include "pin_asrc.h"

#ifdef __cplusplus
extern "C" {
#endif

pin_status_t pin_session_open(const char *device_id, pin_session_t **out);
void pin_session_close(pin_session_t *s);
/* pin_close_async() / pin_close_wait() (pin_api.h): the close runs on a thread of its own; a
 * pin_session_open() of the same unit meanwhile waits for it on its worker (pin_handover.h). */
void pin_session_close_async(pin_session_t *s);
int pin_session_close_wait(int timeout_ms);

pin_status_t pin_session_set_input(pin_session_t *s, pin_input_t input);
pin_status_t pin_session_set_standard(pin_session_t *s, pin_std_t std);
pin_status_t pin_session_get_control(pin_session_t *s, pin_control_t c, pin_control_info_t *out);
/* pin_control_live_text() (pin_api.h). */
void pin_session_control_live_text(pin_session_t *s, pin_control_t c, char *out, size_t cap);
pin_status_t pin_session_set_control(pin_session_t *s, pin_control_t c, int32_t value);
pin_status_t pin_session_set_sync_mode(pin_session_t *s, pin_sync_mode_t mode);
pin_status_t pin_session_get_analog_conceal(pin_session_t *s, pin_analog_conceal_t *out);
pin_status_t pin_session_set_analog_conceal(pin_session_t *s, const pin_analog_conceal_t *in);
pin_status_t pin_session_get_analog_stats(pin_session_t *s, pin_analog_stats_t *out);
pin_status_t pin_session_get_device_buffers(pin_session_t *s, pin_device_buffers_t *out);
/* The mode's image on the unit (pinnacle_bringup_ensure: kept when it runs already, checked by its
 * registers 00-03, else loaded by pinnacle_bringup_load from the session's image directories: the
 * firmware dir, the settings' Paths/firmware_dir, firmware/ next to the library and the program, a
 * development build's source tree). For the analog playout, which holds the unit itself. */
pinnacle_status_t pin_session_load_image(pinnacle_bringup_t *bu, pinnacle_mode_t mode);
/* pinnacle_bringup_init plus the settings' bring-up options: [USB] deluxe_i2c_khz (the MovieBox
 * Deluxe's I2C fallback, pin_settings_deluxe_i2c_khz). Every engine open of a unit uses it. */
void pin_session_bringup_init(pinnacle_bringup_t *bu, pinnacle_device_t *dev, pinnacle_lock_t *lock);
/* The USB stream queue of a mode: the core's table (pinnacle_mode_usbq) with the settings' [USB]
 * <mode>_transfer_bytes / <mode>_queued_ms overrides; logged. */
void pin_session_usbq(pinnacle_mode_t mode, pinnacle_usbq_t *q);
pin_sync_mode_t pin_session_get_sync_mode(pin_session_t *s);

pin_status_t pin_session_deck(pin_session_t *s, pin_deck_cmd_t cmd);
/* A transport command (00 20 c3|c4 xx) or a SPECIFIC INQUIRY (02 20 ...) as AV/C bytes (len <= 8),
 * accepted when pin_session_deck() would take PLAY; retries = its NOT_IMPLEMENTED retry limit
 * (0 = the defaults, pin_deck.h). *ticket (may be NULL) identifies it for pin_session_deck_bytes_result(). */
pin_status_t pin_session_deck_bytes(pin_session_t *s, const uint8_t *cmd, unsigned len, int retries,
                                    unsigned *ticket);
/* 1 once the command of ticket was answered or given up (resp: the answer's first bytes,
 * *resp_len < 1 none), 0 while it is not, -1 if a later one took its place. */
int pin_session_deck_bytes_result(pin_session_t *s, unsigned ticket, uint8_t *resp, int resp_max,
                                  int *resp_len);

pin_status_t pin_session_check_output(pin_session_t *s, const pin_capture_opts_t *o,
                                       pin_output_check_t *out);
pin_status_t pin_session_set_output_hint(pin_session_t *s, const pin_capture_opts_t *o);
pin_status_t pin_session_reset_counters(pin_session_t *s);
pin_status_t pin_session_capture_start(pin_session_t *s, const pin_capture_opts_t *o,
                                        int overwrite);
pin_status_t pin_session_capture_stop(pin_session_t *s, pin_stop_deck_t stop_deck);

pin_status_t pin_session_get_status(pin_session_t *s, pin_status_snapshot_t *out);
pin_status_t pin_session_get_capture_end_status(pin_session_t *s, pin_status_snapshot_t *out);
int pin_session_poll_event(pin_session_t *s, pin_event_t *out);

/* Command-line script runner (pin_script_run.c); wrapped by pin_api.c. */
struct pin_script;
pin_status_t pin_session_script_run(pin_session_t *s, const struct pin_script *sc);
pin_status_t pin_session_script_cancel(pin_session_t *s);
/* Stops and joins a running script thread (pin_session_close). */
void pin_session_script_shutdown(pin_session_t *s);
/* 1 while a capture is running, waiting to start, rewinding for one, or being
 * finalised, or a capture command is still queued. */
int pin_session_capture_busy(pin_session_t *s);

void pin_session_set_aspect(pin_session_t *s, pin_aspect_t aspect);
void pin_session_set_slow_play(pin_session_t *s, int on);

/* pin_set_raw_samples (pin_api.h). */
pin_status_t pin_session_set_raw_samples(pin_session_t *s, const char *base);

void pin_session_monitor_enable(pin_session_t *s, int enabled);
int pin_session_monitor_read(pin_session_t *s, int16_t *out, int max_frames);
int pin_session_monitor_available(pin_session_t *s);

/* Global: the analog source sessions use (pin_asrc.h); NULL (the default) = no analog input. Set
 * before sessions are opened. */
void pin_session_set_analog_source(const pin_asrc_ops_t *ops);
int pin_session_analog_available(void);
/* Why the analog inputs are not available (for pin_input_available()). */
const char *pin_session_analog_unavailable_text(void);

/* Global (not per-session): firmware directory override, see pin_api.h's
 * pin_set_firmware_dir(). Where our FPGA images (dv.rbf, acap.rbf, ...) are looked for first. */
pin_status_t pin_session_set_firmware_dir(const char *utf8_dir);
/* pin_set_app_dirs(): settings, lock files and a temp file (none used at present). */
pin_status_t pin_session_set_app_dirs(const char *config_dir, const char *runtime_dir,
                                      const char *temp_dir);
/* The software decoder library (pin_swdec.h), looked for next to the core library; NULL if it
 * cannot be loaded (why says so). */
struct pin_swdec;
const struct pin_swdec *pin_session_swdec(char *why, size_t why_cap);

/* Finds the file of the FPGA image the mode takes on the model (pinnacle_mode.h) in, in order: the
 * pin_set_firmware_dir() dir, the settings key Paths/firmware_dir, firmware/ next to the core
 * library, firmware/ next to the executable, and in a development build the source tree. PIN_OK:
 * *out is an existing file (its identity is checked against the manifest when it is loaded).
 * PIN_ERR_FIRMWARE: *why (optional) says what is wrong (no such image for the model / in this
 * build, or which directories were searched). */
pin_status_t pin_session_image_path(const pinnacle_model_t *model, pinnacle_mode_t mode, char *out, size_t out_size,
                                    char *why, size_t why_size);

/* Global (not per-session): the replay (virtual device) source file, see
 * pin_api.h's pin_set_replay_file(). NULL/"" clears it. The getter returns
 * 0 and fills out[] if a file is set (by this call or PIN_REPLAY, which
 * still wins if both are set, for ctest compatibility), else -1. */
void pin_session_set_replay_file(const char *path);
int pin_session_get_replay_file(char *out, size_t out_size);

/* Process-wide device-change wait, see pin_api.h's pin_devices_wait() /
 * pin_devices_wake(). Platform-specific implementation in
 * pin_devices_wait_win.c / pin_devices_wait_unix.c. */
int pin_session_devices_wait(int timeout_ms);
void pin_session_devices_wake(void);
/* pin_devices_list(): the watcher thread lists the devices with fn (pin_api.c's
 * pin_enumerate()) and keeps the last list; pin_session_devices_list() copies it (plain
 * sizeof(pin_device_info_t) entries, up to max) and returns the total, or -1 before the first
 * list is made. */
typedef int (*pin_session_lister_fn)(pin_device_info_t *out, int max);
void pin_session_devices_set_lister(pin_session_lister_fn fn);
int pin_session_devices_list(pin_device_info_t *out, int max);
/* The lister called right now on this thread (no watcher thread, no cached list): the total, or
 * -1 when no lister was set (pin_api.c sets it before a script runs). */
int pin_session_devices_enumerate(pin_device_info_t *out, int max);

/* Format/option-rules table (pin_api.h's pin_formats()/pin_format_info()):
 * lives here, not in pin_api.c, since pin_session.c itself needs it (e.g.
 * to resolve an output extension) and pin_api.c is a thin wrapper over this
 * layer, never the other way around. */
int pin_session_formats(pin_kind_t kind, pin_format_info_t *out, int max);
pin_status_t pin_session_format_info(pin_format_t f, pin_format_info_t *out);
/* pin_format_warning(): the platform's warning for choosing f, "" if none. */
void pin_session_format_warning(pin_format_t f, char *out, size_t cap);
/* pin_format_title_help() / pin_format_aspect_help(): which formats store the title / an
 * aspect, for the GUI's name field and aspect drop-downs. Never probe the encoders. */
void pin_session_format_title_help(pin_input_t input, pin_format_t format, pin_format_t format_hdv,
                                   char *out, size_t cap);
void pin_session_format_aspect_help(pin_format_t f, char *out, size_t cap);
void pin_session_format_scene_split_help(pin_format_t f, char *out, size_t cap);
void pin_session_format_kind_help(pin_kind_t kind, char *out, size_t cap);
/* 1 if this machine can write format f: every format but the H.264 / HEVC ones, which need
 * their encoder (pin_hwenc_available(), probing on the first call). */
int pin_session_format_available(pin_format_t f);
/* The format a capture with these options writes for input kind (DV input: the DV or HDV one,
 * whichever the stream turns out to be; HDV only when the session knows it is HDV). */
pin_format_t pin_session_format_for(const pin_session_t *s, const pin_capture_opts_t *o);

#ifdef __cplusplus
}
#endif

#endif /* PIN_SESSION_H */
