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
 * marvin-core public API.
 *
 * This is the only header a front-end (the WinUI app, a future macOS or
 * Linux GUI, MarvinCaptureCLI) includes. It is a flat C ABI on purpose: opaque
 * handles, fixed-size POD structs, UTF-8 strings in fixed buffers, and no
 * callbacks into the caller. Everything that happens asynchronously is
 * *polled*:
 *
 *   - marvin_get_status()      a snapshot of the session, cheap, call at ~10 Hz
 *   - marvin_poll_event()      a FIFO of discrete happenings (state changes,
 *                              files opened/closed, log lines, errors)
 *   - marvin_preview_wait()    blocks a caller-owned render thread until a new
 *                              preview frame exists, then lock/unlock it
 *
 * That keeps managed runtimes (C#, Swift) out of the business of being
 * called back on engine threads, and it keeps per-GUI code down to widgets
 * and a renderer: option lists, what is enabled for which format, file
 * naming, status text and settings all come from here.
 *
 * Threading: every function may be called from any thread. Functions that
 * take a session serialise on it internally; the ones documented as
 * "non-blocking" only take a short lock and never touch USB. Commands that
 * drive hardware (prepare, input switch, deck, capture) are queued to the
 * session's worker thread and return at once; their outcome shows up in
 * the status snapshot and as events.
 *
 * Struct versioning: structs the caller fills or receives start with a
 * `size` field set to sizeof() as the caller compiled it. The library
 * rejects a size it does not know (MARVIN_ERR_ABI) rather than read past the
 * end. New fields are only ever appended.
 */

#ifndef MARVIN_API_H
#define MARVIN_API_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(MARVIN_BUILDING_LIBRARY)
#    define MARVIN_API __declspec(dllexport)
#  else
#    define MARVIN_API __declspec(dllimport)
#  endif
#else
#  define MARVIN_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_API_VERSION 4

#define MARVIN_PATH_MAX 1024 /* bytes of UTF-8, including the terminator */
#define MARVIN_NAME_MAX 64
#define MARVIN_TEXT_MAX 256

/* ---- basics ---------------------------------------------------------- */

typedef enum {
    MARVIN_OK = 0,
    MARVIN_ERR_ABI,         /* struct size / API version mismatch */
    MARVIN_ERR_ARG,         /* bad argument */
    MARVIN_ERR_STATE,       /* not allowed in the current session state */
    MARVIN_ERR_NOT_FOUND,   /* no such device / id (gone during a session: MARVIN_ERR_UNPLUGGED) */
    MARVIN_ERR_BUSY,        /* device in use by another process */
    MARVIN_ERR_NO_DRIVER,   /* Windows: device not bound to WinUSB */
    MARVIN_ERR_USB,
    MARVIN_ERR_FIRMWARE,    /* FPGA bitstream missing, unreadable or rejected; the error event says which */
    MARVIN_ERR_NOT_READY,   /* the unit does not answer (not returned by this core; slot kept for the ABI) */
    MARVIN_ERR_NO_CAMERA,   /* DV: no camera / deck on the 1394 bus */
    MARVIN_ERR_DECK,        /* DV: AV/C command rejected */
    MARVIN_ERR_IO,          /* file system */
    MARVIN_ERR_EXISTS,      /* output would overwrite an existing file */
    MARVIN_ERR_DISK_FULL,
    MARVIN_ERR_CODEC,       /* muxer / encoder failure */
    MARVIN_ERR_NOMEM,
    MARVIN_ERR_INTERNAL,
    MARVIN_ERR_UNSUPPORTED,  /* not available in this version / on this model (e.g. the analog inputs
                               without the core's analog source: marvin_input_available()) */
    MARVIN_ERR_UNPLUGGED,   /* the unit was unplugged (or lost its power) while a session or playout had
                               it: the session is in ERROR, a capture ended with MARVIN_STOP_DEVICE_LOST;
                               reconnect the unit and open it again. (Appended: the GUIs mirror the
                               numbers.) MARVIN_ERR_NOT_FOUND stays "no such unit" at open. */
} marvin_status_t;

MARVIN_API uint32_t marvin_api_version(void);       /* == MARVIN_API_VERSION */
MARVIN_API const char *marvin_version_string(void); /* "marvin-core 1.0" */
MARVIN_API const char *marvin_app_version(void);    /* "1.0": the "version" of the top-level VERSION file */
MARVIN_API const char *marvin_app_build_date(void); /* "2026-12-23": the day the core was built (local time) */
/* What the app is, for the About box of every GUI: one paragraph, plain text, no newline. */
MARVIN_API const char *marvin_app_about(void);
MARVIN_API const char *marvin_strerror(marvin_status_t s);
/* The same for a user to read: whole sentences with what to do ("The device is not ready. Unplug it and
 * plug it back in."), "" for MARVIN_OK. For the GUIs; marvin_strerror() is for logs and the command line. */
MARVIN_API const char *marvin_error_text(marvin_status_t s);

/* Optional. Where the FPGA bitstreams live. Searched in order: this dir,
 * the settings key Paths/firmware_dir, firmware/ next to the core library,
 * firmware/ next to the executable. The build puts firmware/ next to the
 * library. */
MARVIN_API marvin_status_t marvin_set_firmware_dir(const char *utf8_dir);

/* Optional; for an app whose process has none of the usual directories (Android). Call it once,
 * before anything else. Each NULL or "" keeps the platform default for that one (and resets an
 * earlier call's choice):
 *   config_dir   where settings.ini lives (default: %APPDATA%\PinnacleOSS,
 *                ~/Library/Application Support/PinnacleOSS, $XDG_CONFIG_HOME/pinnacle-oss)
 *   runtime_dir  where the cross-process lock files go (default: $XDG_RUNTIME_DIR/pinnacle-oss,
 *                $TMPDIR/pinnacle-oss or /tmp/pinnacle-oss-<uid>; unused on Windows). On Android
 *                none of these exists: pass the app's cache directory, or marvin_open() fails.
 *   temp_dir     where a format that needs a temporary file would write it (default: next to
 *                the output file; Android's media provider refuses a .tmp file in Movies/). No
 *                format needs one at present: HDV to MOV / MKV is written live.
 * Directories are created if missing. MARVIN_ERR_ARG (and nothing changed) if a path is longer
 * than 511 bytes. */
MARVIN_API marvin_status_t marvin_set_app_dirs(const char *config_dir, const char *runtime_dir,
                                               const char *temp_dir);

/* ---- devices ---------------------------------------------------------- */

typedef enum {
    MARVIN_DEV_READY = 0,   /* present, free */
    MARVIN_DEV_PREPARING,   /* another process is loading firmware on it */
    MARVIN_DEV_IN_USE,      /* another process has it open */
    MARVIN_DEV_OPEN_HERE,   /* this process has it open */
    MARVIN_DEV_NO_DRIVER,   /* Windows: needs WinUSB (the setup installs it); macOS / Linux: no access */
    MARVIN_DEV_UNSUPPORTED, /* a sibling model we recognise but don't drive yet */
} marvin_dev_state_t;

typedef struct {
    uint32_t size;
    char id[MARVIN_NAME_MAX];   /* stable while plugged in: USB port path, e.g. "usb:1-4.2";
                                   "replay:<file>" for the virtual device */
    char name[MARVIN_NAME_MAX];   /* "Pinnacle 500-USB" */
    char serial[MARVIN_NAME_MAX]; /* 1394 GUID as 16 hex once known (cached by the core), else "":
                                   the key for -d / settings / matching; show it to the user only
                                   through marvin_format_serial() */
    uint16_t vid, pid;
    marvin_dev_state_t state;
    uint32_t owner_pid;         /* PREPARING / IN_USE: the other process, else 0 */
    uint32_t reserved0;         /* always 0 (was a per-model "tested" flag; kept for the layout) */
    /* Appended (a caller compiled without it passes the old size and gets
     * the old layout). Hubs between the computer's root hub port and the
     * device: 0 = plugged straight into the computer, >0 = behind that many
     * hubs (it shares their bandwidth: show marvin_usb_hub_hint()), -1 =
     * unknown (backend can't tell, replay device). Advisory only: some
     * mainboards wire their own ports through a built-in hub. */
    int32_t hub_depth;
} marvin_device_info_t;

/* Lists devices without opening them. Cheap enough to call on every OS
 * device-change notification. Fills up to max entries and returns how many
 * exist (which may exceed max). Each out[i].size must be set by the caller.
 * Includes the virtual replay device (id "replay:<basename>") whenever the
 * MARVIN_REPLAY environment variable or marvin_set_replay_file() names a file. */
MARVIN_API int marvin_enumerate(marvin_device_info_t *out, int max);

/* Names a USB device found some other way, without enumerating or opening it (Android:
 * UsbManager lists the devices, the core cannot): fills name, vid, pid, state
 * (MARVIN_DEV_READY for a model the core drives, MARVIN_DEV_UNSUPPORTED for a sibling it
 * recognises but does not drive), hub_depth -1, and an empty id, serial and owner_pid.
 * out->size must be set. MARVIN_ERR_NOT_FOUND for a vid / pid that is not in the model table. */
MARVIN_API marvin_status_t marvin_usb_model(uint16_t vid, uint16_t pid, marvin_device_info_t *out);

/* One short paragraph for a device with hub_depth > 0: it shares the hub's
 * bandwidth, plug it straight into the computer, and the platform's tool to
 * check (USBTreeView / lsusb -t / System Information). Static, never NULL. */
MARVIN_API const char *marvin_usb_hub_hint(void);

/* The table --list-devices prints (id, name, vid:pid, serial, state: ready / in use (pid N) /
 * no driver / ..., behind USB hub) for the first `shown` of the n devices marvin_enumerate() listed,
 * as text in out (cap bytes; a few hundred per device). With no device: "No devices found.\n".
 * *no_driver / *behind_hub (may be NULL) say whether a device has no driver / is behind a hub, for
 * the notes that follow the table. Returns the number of rows. */
MARVIN_API int marvin_device_table_text(const marvin_device_info_t *devs, int n, int shown, char *out, size_t cap,
                                        int *no_driver, int *behind_hub);

/* --list-devices -d ID: keeps, in place and in order, the first n entries of a marvin_enumerate() list
 * that device_id names as marvin_open() takes it (the id exactly as listed, else a serial: 16 hex digits
 * or as on the box label); NULL / "" / "first" keep them all. Every devs[i].size must be
 * sizeof(marvin_device_info_t). Returns how many are kept (0: no unit matches). */
MARVIN_API int marvin_device_filter(marvin_device_info_t *devs, int n, const char *device_id);

/* Why device_id names none of the `connected` (> 0) units, as marvin_open() words it: "no connected device has
 * the serial or label "x" (5 connected)", and when the labels came from a packaged Windows app's private copy
 * of the settings, that too. */
MARVIN_API void marvin_device_no_match_text(const char *device_id, int connected, char *out, size_t cap);

/* Performance recommendations about the computer itself (power saving that makes analog capture
 * lose frames), next to the per-device hub hint above. marvin_perf_check() returns a bitmask of the
 * MARVIN_PERF_* items that apply right now (0 = nothing to recommend); marvin_perf_text() is the
 * message for one bit, and marvin_perf_fix() the shell commands that fix it (one per line, "" if
 * the front end should open the OS settings instead). Static strings, never NULL. */
#define MARVIN_PERF_CPU_LATENCY 0x1  /* Linux: /dev/cpu_dma_latency is not writable (never on Android,
                                      where nothing can be done about it) */
#define MARVIN_PERF_POWER_PLAN  0x2  /* Windows: power plan is Power saver or Balanced */
MARVIN_API int marvin_perf_check(void);
MARVIN_API const char *marvin_perf_text(int kind);
MARVIN_API const char *marvin_perf_fix(int kind);

/* Process-wide: whether a capture keeps one CPU core busy at idle priority, so the CPUs stay
 * out of the deep idle states whose wake-up latency makes analog captures lose frames
 * (docs/reference/analog.md, "Power saving and capture reliability"). It runs next to the USB read loop
 * and costs one core's worth of power and heat. Takes effect when the next read loop starts.
 *   AUTO  (default) Linux: only when the /dev/cpu_dma_latency request (the better remedy) is
 *         refused; Android: always, since an app cannot make that request
 *   ON    always (Linux, Android), even when the latency request was granted
 *   OFF   never
 * Windows and macOS: no effect. Other values are ignored. */
typedef enum {
    MARVIN_KEEP_BUSY_AUTO = 0,
    MARVIN_KEEP_BUSY_ON,
    MARVIN_KEEP_BUSY_OFF,
} marvin_keep_busy_t;
MARVIN_API void marvin_set_cpu_keep_busy(int mode);

/* Sets (or, with NULL/"", clears) the process-wide replay source: a file
 * marvin_enumerate() lists as a virtual "replay:<basename>" device and
 * marvin_open() can open by that id (or by the full path). Lets a GUI's "Open
 * a capture file..." replace the old MARVIN_REPLAY environment variable /
 * settings-key mechanism. Not persisted; set again after every restart. */
MARVIN_API void marvin_set_replay_file(const char *path);

/* marvin_enumerate() for a GUI's UI thread: the last list the device watcher made (the thread
 * behind marvin_devices_wait(), started by the first call), the same entries marvin_enumerate()
 * returns, without waiting for USB, a GUID probe or another listing. Returns the number of
 * devices (may exceed max), or -1 while the first list is still being made: show "looking for
 * devices" and wait for marvin_devices_wait(), which then returns 1. Each out[i].size must be set. */
MARVIN_API int marvin_devices_list(marvin_device_info_t *out, int max);

/* Blocks until the device set, or any known device's cross-process lock
 * state (Ready/Preparing/In use -- see marvin_device_info_t.state), may have
 * changed, so a GUI needs no polling loop. Returns 1 if something may have
 * changed (call marvin_devices_list() to see what), 0 on timeout, <0 on error.
 * Several hotplug events in quick succession (Windows in particular fires
 * more than one per physical plug) are coalesced into a single return.
 * Safe to call from one thread at a time per process; a second concurrent
 * call is not supported. */
MARVIN_API int marvin_devices_wait(int timeout_ms);

/* Makes a pending/future marvin_devices_wait() return 0 (timeout) at once;
 * for clean shutdown of a thread blocked in it. Safe to call any time,
 * including with no wait outstanding. */
MARVIN_API void marvin_devices_wake(void);

/* ---- sessions ---------------------------------------------------------- */

typedef struct marvin_session marvin_session_t;

typedef enum {
    MARVIN_STATE_CLOSED = 0,
    MARVIN_STATE_PREPARING, /* firmware upload / bring-up / input switch */
    MARVIN_STATE_READY,     /* idle, preview running if a signal is present */
    MARVIN_STATE_CAPTURING,
    MARVIN_STATE_STOPPING,  /* finalising files (may take a moment) */
    MARVIN_STATE_REWINDING, /* rewinding to the start of the tape before a capture */
    MARVIN_STATE_ERROR,     /* see last_error; close and reopen */
} marvin_state_t;

typedef enum {
    MARVIN_INPUT_DV = 0,    /* DV or HDV over 1394, auto-detected */
    MARVIN_INPUT_SVIDEO,
    MARVIN_INPUT_COMPOSITE,
} marvin_input_t;

/* Takes the device (cross-process lock), starts the worker thread. Does no
 * slow hardware work; call marvin_set_input() to bring the device up.
 *
 * device_id may be: NULL/"first" (the first ready device, or the MARVIN_REPLAY
 * env var / marvin_set_replay_file() source if set); a marvin_device_info_t.id
 * exactly as marvin_enumerate() reports it (e.g. "usb:1-8"); a device's serial
 * (marvin_device_info_t.serial, 16 hex chars, matched case-insensitively, or as on the box label
 * and marvin_format_serial() show it: the last 8 digits, or the whole 18-digit number) when
 * no id matches it literally; "replay:<basename>" for the configured replay
 * file; or a path to an existing file, which is equivalent to calling
 * marvin_set_replay_file() with it first and then opening it by name.
 *
 * Opening by serial reads each free unit's GUID (a moment's open of it), after a start delay
 * of up to 1 s derived from the serial (so processes started together for different units
 * probe at different times); a unit held elsewhere without a published GUID is asked again
 * for up to 4 s, then MARVIN_ERR_BUSY. Any open waits up to 1.5 s for a unit held only for such
 * a moment (a lock without a GUID); a unit open in a session elsewhere is MARVIN_ERR_BUSY at once.
 *
 * "fd:<n>" opens the device behind file descriptor n, a USB device the caller
 * opened itself: on Android UsbDeviceConnection.getFileDescriptor() (an app
 * cannot enumerate USB devices there), in Termux the descriptor termux-usb
 * passes. Nothing is enumerated; the model comes from the device. The caller
 * keeps the descriptor (and the UsbDeviceConnection) open until marvin_close()
 * returns; the core never closes it. The device has no port id (hub_depth -1).
 * MARVIN_ERR_ARG for a malformed "fd:" id, a descriptor that is not open, or a
 * platform that cannot do this (Linux / Android only); a descriptor that is no
 * supported USB device fails at marvin_set_input(). The MovieBox Deluxe cannot be
 * opened this way yet (see marvin_device_fd_problem()). */
MARVIN_API marvin_status_t marvin_open(const char *device_id, marvin_session_t **out);

/* The unit a session opened with device_id (the same string given to marvin_open()) holds, as
 * marvin_enumerate() lists it (state MARVIN_DEV_OPEN_HERE; the serial from the lock record): 1 and
 * *out filled (out->size set by the caller), 0 when this process has none open. With an id such
 * as "usb:2-3" only that unit is looked at: no other unit is opened (marvin_enumerate() opens a
 * free unit for a moment, once per plug-in, to read its serial). With
 * NULL, "first" or a serial it lists the units as marvin_enumerate() does. */
MARVIN_API int marvin_open_device_info(const char *device_id, marvin_device_info_t *out);

/* Stops any capture (finalising files), releases the device. Blocks until
 * done. Safe with NULL. */
MARVIN_API void marvin_close(marvin_session_t *s);

/* marvin_close() without the wait, for a GUI's UI thread: the session is closed on a thread of its
 * own and s must not be used again once this is called (stop the preview and audio monitor
 * first, as for marvin_close()). Closing can take seconds (files finalised, a unit that stopped
 * answering waits out its USB timeouts). A marvin_open() of the same unit meanwhile succeeds at
 * once; its worker waits for the close before it takes the unit (status step text "Waiting for
 * the device to be released"). Safe with NULL. */
MARVIN_API void marvin_close_async(marvin_session_t *s);

/* Waits up to timeout_ms (< 0: no limit) for the marvin_close_async() closes still running;
 * returns how many are left (0: all done). For the end of the program, after the window is
 * gone: a capture being finalised by such a close would be cut short by the process exit. */
MARVIN_API int marvin_close_wait(int timeout_ms);

/* Selects the input and (re)prepares the device for it: loads the right
 * FPGA image when switching between DV and analog (our own images; MARVIN_ERR_UNSUPPORTED for an
 * input this build does not have, see marvin_input_available()). Non-blocking; state
 * goes PREPARING -> READY or ERROR. Not allowed while capturing.
 * Commands (this one, marvin_deck, marvin_capture_start, marvin_capture_stop[_ex]) go to
 * the session's worker one at a time: a command posted while the one before is
 * still waiting for the worker waits up to about a second for it to be taken,
 * then fails with MARVIN_ERR_STATE (nothing is lost silently). An input switch
 * replaces one that was not taken yet. */
MARVIN_API marvin_status_t marvin_set_input(marvin_session_t *s, marvin_input_t input);

/* Whether this build can bring up the input at all (independent of a session and of a device):
 * 1 yes, 0 no, with the reason for the user in why (may be NULL; 256 bytes are enough). DV is
 * always available; the analog inputs are when the core has its analog source (our acap / araw
 * images, registered at library init), else marvin_set_input() refuses them with
 * MARVIN_ERR_UNSUPPORTED. GUIs disable / hide the analog inputs when this says 0. */
MARVIN_API int marvin_input_available(marvin_input_t input, char *why, size_t why_cap);

/* The FPGA image analog capture uses (our own images; docs/reference/core-runtime.md#mode-and-image-table):
 * ACAP = BT.656 + per-line audio (cheap to decode), ARAW = raw samples + lossless coder, decoded by
 * the software Y/C decoder. */
typedef enum {
    MARVIN_CAPTURE_IMAGE_ACAP = 0,
    MARVIN_CAPTURE_IMAGE_ARAW,
} marvin_capture_image_t;

/* Whether this build offers the analog capture image on this platform: 1 yes, 0 no with the reason
 * in why (may be NULL; 256 bytes are enough). A platform rule of the core, not of a GUI: on phones
 * (Android builds) analog capture is acap only and araw is not offered (owner 2026-12-19; Android
 * has no UI to choose). Also 0 when this build's image manifest lacks the image. Independent of a
 * session, a device and of marvin_input_available() (which says whether analog input works at all).
 * GUIs hide a choice this refuses. */
MARVIN_API int marvin_capture_image_available(marvin_capture_image_t image, char *why, size_t why_cap);

/* ---- analog capture: concealment and counters ------------------------------ */

/* What a frame slot shows when its frame is missing or damaged (rows that never came, or came
 * flagged: lost USB packets, FPGA drops, LONG / SHORT lines, ...; docs/reference/analog-engine.md#concealment-policy).
 * Owner's rule (2026-12-19), the defaults: a frame with up to heavy_percent of its rows
 * bad gets those rows from the frame before (PATCH); more than that, or no frame at all, shows the
 * frame before whole (REPEAT); a sync loss (no video) is black. */
typedef enum {
    MARVIN_CONCEAL_PATCH = 0,   /* the bad rows from the frame before */
    MARVIN_CONCEAL_REPEAT,      /* the frame before, whole */
    MARVIN_CONCEAL_BLACK,       /* black */
    MARVIN_CONCEAL_PASS,        /* the frame as received: bad rows as sent, missing rows black */
    MARVIN_CONCEAL_COUNT
} marvin_conceal_t;

typedef struct {
    uint32_t size;              /* sizeof(marvin_analog_conceal_t) */
    int heavy_percent;          /* 0..100: more than this share of rows bad = heavy (50) */
    marvin_conceal_t light;     /* up to heavy_percent bad (PATCH) */
    marvin_conceal_t heavy;     /* more than heavy_percent bad (REPEAT) */
    marvin_conceal_t missing;   /* no frame for the slot (REPEAT) */
    marvin_conceal_t novideo;   /* sync loss: the source stopped / unplugged (BLACK) */
    marvin_conceal_t unlocked;  /* the decoder vertically unlocked (snow, no sync between recordings,
                                 * a rolling picture): PASS (default) or REPEAT (BLACK is taken as
                                 * REPEAT); MARVIN_CTL_UNLOCKED (appended: an older, shorter struct is taken) */
} marvin_analog_conceal_t;

/* The session's policy: the settings' [Analog] conceal_heavy_percent, conceal_light / _heavy /
 * _missing / _novideo (patch | repeat | black | pass) at open, else the defaults above. Set: from
 * the next start of the analog stream (at once while READY: the stream restarts; during a capture
 * at its end). out->size / p->size must be set. */
MARVIN_API marvin_status_t marvin_get_analog_conceal(marvin_session_t *s, marvin_analog_conceal_t *out);
MARVIN_API marvin_status_t marvin_set_analog_conceal(marvin_session_t *s, const marvin_analog_conceal_t *p);
/* The defaults (no session). */
MARVIN_API void marvin_analog_conceal_defaults(marvin_analog_conceal_t *out);

/* The analog capture's own counters (the stream in progress, else the last one; they start again
 * at each start of the analog stream: input or standard switch, the decoder choice). Frame slots
 * are what the file gets, at a constant 25 / 29.97 fps: every frame received, once, and a stand-in per
 * frame period where none came. The audio is fitted to them (marvin_afit.h). The rest says why. */
typedef struct {
    uint32_t size;              /* sizeof(marvin_analog_stats_t) */
    int valid;                  /* 0: no analog stream yet */
    int image;                  /* marvin_capture_image_t of the stream: ACAP or ARAW */
    uint64_t slots, slots_good, slots_damaged, slots_repeated, slots_black, slots_novideo;
    uint64_t slots_patched;     /* damaged frames shown with rows from the frame before */
    uint64_t slots_passed;      /* damaged frames shown as received (PASS) */
    uint64_t frames_heavy;      /* frames with more than heavy_percent of their rows bad */
    uint64_t frames_missing;    /* slots without a frame (not counting sync loss) */
    uint64_t frames_extra;      /* parts of frames (under half) that a jump of the source cut: not shown */
    uint64_t lines, lines_long, lines_short, lines_other_flags, lines_missing, lines_vdrop;
    uint64_t rows_missing, rows_bad, rows_patched;
    uint64_t sync_losses, resyncs, clk_restarts;
    uint64_t raw_records, raw_lost, yc_slips, raw_badcode;   /* araw */
    uint64_t dec_frames, dec_nolock;                         /* araw: the software decoder */
    uint64_t audio_samples, audio_fill, audio_gaps, audio_jumps;
    uint64_t packets, packets_lost, crc_errors, fpga_dropped_records;
    double speed;               /* the source's speed against nominal (1.0), 0 = not known yet */
    /* the decoder's vertical sync (acap; appended: an older, shorter struct is filled up to here) */
    uint64_t slots_unlocked;    /* slots while the decoder was unlocked (in the counts above as shown,
                                 * not in slots_good) */
    uint64_t unlocks;           /* times it was taken as vertically unlocked */
    uint64_t fields_vcut;       /* fields started at the end of V blanking (the decoder's F stuck) */
    uint64_t fields_dead;       /* fields without any start for too long: no video */
    /* the host buffer between the USB reads and the decoding (appended; live streams, 0 on a
     * replay): bytes now / its size / the most it held, how far the decoding was behind the unit
     * now / at most (ms), transfers thrown away for want of room, and the keep-up state (0 keeps
     * up, 1 behind, 2 cannot: a capture stops with MARVIN_STOP_DECODE_SLOW) */
    uint64_t host_buffer_used, host_buffer_size, host_buffer_max;
    uint32_t host_lag_ms, host_lag_max_ms;
    uint64_t host_lost;
    int host_behind;
} marvin_analog_stats_t;

MARVIN_API marvin_status_t marvin_get_analog_stats(marvin_session_t *s, marvin_analog_stats_t *out);

/* How full the unit's own buffers got over the last 5 minutes, counted in frames (7,500 at 25 fps,
 * 8,991 at 29.97; docs/reference/device-buffers.md). The unit reports no fill levels today, only
 * overflow events and one high-water mark, so a peak is a range: peak_lo <= peak <= peak_hi (percent;
 * equal = exact, peak_hi 100 = "at least peak_lo", peak_hi 99 = never full). The host buffer between
 * the USB reads and the decoding is marvin_analog_stats_t host_buffer_* / analog_buffer_percent. */
typedef struct {
    int known;                  /* 0: not measurable on this unit / image yet (the rest 0 / -1) */
    int peak_lo, peak_hi;       /* bounds on the peak fill in the window, percent; -1 not known */
    uint32_t full;              /* times it overflowed in the window (data dropped there) */
    int since_start;            /* the highest exact fill since the window started, percent; -1 none */
    int peak;                   /* the peak estimate (packet-header fill quartiles, dv's Retry run), -1 none */
    int average;                /* the average fill (from the same samples), percent, -1 none */
} marvin_device_buffer_t;

typedef struct {
    uint32_t size;              /* sizeof(marvin_device_buffers_t) */
    int valid;                  /* 0: no stream yet */
    int dv;                     /* 1: the dv image (FW3226), 0: analog (acap / araw) */
    uint64_t window_frames;     /* the window's length */
    uint64_t frames_in_window;  /* how much of it is filled so far (less early in a stream) */
    marvin_device_buffer_t fx2;         /* FX2 EP2 + EP6 quad buffers (4 KB): not measurable yet */
    marvin_device_buffer_t fpga_record; /* analog: the FPGA's record FIFO (acap 5.5 KB, araw 4 KB) */
    marvin_device_buffer_t fpga_cdc;    /* analog: the FPGA's clock-crossing FIFO (256 words) */
    marvin_device_buffer_t fw3226_ir;   /* dv: the FW3226's IR FIFO (4 KB) */
    marvin_device_buffer_t total;       /* the device buffer: analog fpga_record; dv fpga_record + fw3226_ir
                                       * (8 KB; peak / average only) */
} marvin_device_buffers_t;

MARVIN_API marvin_status_t marvin_get_device_buffers(marvin_session_t *s, marvin_device_buffers_t *out);
/* A tooltip text: a heading line, then one line per buffer of the stream's image ("" when !valid). */
MARVIN_API void marvin_format_device_buffers(const marvin_device_buffers_t *d, char *out, size_t cap);

/* ---- analog controls (live, also during capture) ----------------------- */

typedef enum {
    MARVIN_STD_AUTO = 0,    /* found from the signal: PAL (50 Hz); NTSC, NTSC 4.43 or PAL-60 (60 Hz) */
    MARVIN_STD_PAL, MARVIN_STD_NTSC, MARVIN_STD_PAL_M, MARVIN_STD_PAL_N, MARVIN_STD_PAL_60,
    MARVIN_STD_NTSC_443, MARVIN_STD_NTSC_J, MARVIN_STD_SECAM,
    MARVIN_STD_COUNT
} marvin_std_t;

typedef enum {
    MARVIN_CTL_BRIGHTNESS = 0,
    MARVIN_CTL_CONTRAST,
    MARVIN_CTL_SATURATION,
    MARVIN_CTL_HUE,         /* NTSC only; see marvin_control_info_t.enabled */
    MARVIN_CTL_SHARPNESS,
    MARVIN_CTL_AUDIO_GAIN,  /* line-in gain, in dB * 10 */
    /* The decoder's further options, for a GUI's "Additional options", in display order
     * (MARVIN_CTL_FIRST_DECODER_OPTION .. MARVIN_CTL_COUNT - 1). marvin_control_kind() says how to
     * show each, marvin_format_control_value() names a value, marvin_control_help() explains it. */
    MARVIN_CTL_VIDEO_AGC,    /* toggle: 1 = automatic video gain (default), 0 = MARVIN_CTL_VIDEO_GAIN */
    MARVIN_CTL_VIDEO_GAIN,   /* fixed video gain, dB * 10, -30..60; enabled while the AGC is off. With the software decoder and MARVIN_CTL_SW_AUTO_GAIN it is disabled and marvin_control_info_t.value is the gain the automatic gain has set now (the fixed value is kept) */
    MARVIN_CTL_WHITE_PEAK,   /* toggle: the AGC's white peak limiter (default off); enabled with the AGC */
    MARVIN_CTL_COLOUR_AGC,   /* toggle: 1 = automatic colour gain (default), 0 = MARVIN_CTL_COLOUR_GAIN */
    MARVIN_CTL_COLOUR_GAIN,  /* fixed colour gain, 0..127 (36 = nominal); enabled while the colour AGC is off */
    MARVIN_CTL_FORCE_COLOUR, /* toggle: no colour killer (default off) */
    MARVIN_CTL_COLOUR_BANDWIDTH, /* choice 0..3: narrow, nominal (default), medium, wide */
    MARVIN_CTL_COLOUR_LOCK, /* choice 0..2: the standard's (default), nominal, fast */
    MARVIN_CTL_COMB_FILTER, /* toggle: NTSC chroma comb filter (default off); enabled for NTSC */
    MARVIN_CTL_RESERVED_2,  /* unused: was the luma delay (now MARVIN_CTL_CHROMA_DELAY); kept so the numbers
                               after it stay. Not listed, no option, does nothing */
    MARVIN_CTL_PREFILTER,   /* toggle: luma prefilter (default off) */
    MARVIN_CTL_PEAKING_CENTRE, /* choice 0..3: sharpening centre 4.1 (default), 3.8, 2.9, 2.6 MHz; composite only */
    /* Which decoder makes the picture, and the software decoder's options. Appended here so the
     * numbers above (and settings saved by them) stay; marvin_decoder_option_list() gives the
     * display order. */
    MARVIN_CTL_DECODER,     /* choice: 0 hardware (the SAA7113 on the acap image, default), 1 software
                               (the araw image's raw samples, decode/ycdecode; PAL S-Video, else the
                               hardware one is used). Not listed / disabled where araw is not offered
                               (phones: marvin_capture_image_available) */
    MARVIN_CTL_SW_AUTO_GAIN, /* toggle: the software decoder steers the front-end gain (default on), else MARVIN_CTL_VIDEO_GAIN */
    MARVIN_CTL_RESERVED_1,   /* unused: was the line time base correction toggle (removed, the software
                               decoder always corrects every line); kept so the numbers after it, and
                               settings saved by them, stay. Not listed, no option, does nothing */
    MARVIN_CTL_SW_DELAY_LINE, /* toggle: PAL delay line (default on) */
    MARVIN_CTL_CHROMA_DELAY,  /* both decoders: chroma against luma, tenths of a pixel, positive = to the
                               right, -40..40 (default 0). Hardware: whole pixels, -30..40. Software:
                               S-Video only (disabled for composite) */
    MARVIN_CTL_SW_H_POSITION,  /* picture position, pixels, -40..40 (default 0) */
    /* Both decoders (appended): */
    MARVIN_CTL_UNLOCKED,    /* choice: what a frame shows while the decoder is vertically unlocked (tape
                               snow, no sync between recordings, the rolling picture while it pulls in;
                               marvin_anacap V_UNLOCKED): 0 pass through (default: as the decoder made it),
                               1 repeat the last frame (a value 2 saved when 1 was black is taken as
                               repeat too). Live; default from the settings' [Analog] unlocked = pass |
                               repeat; --unlocked in the CLI */
    MARVIN_CTL_FIELD_ORDER,  /* choice: which field starts an analog frame, and so what the file says:
                               0 top field first (default), 1 bottom field first (DV's order: an NTSC
                               or PAL DV deck). A change restarts the picture; not while capturing.
                               --field-order in the CLI */
    MARVIN_CTL_SW_FULL_FRAME,  /* toggle, software decoder: whole frames, the horizontal blanking and the
                               vertical interval too: 864 x 628 (625 lines) or 864 x 528 (525), the usual
                               picture in it at 144,46 or 144,38 (default off). A change restarts the
                               picture; not while capturing. --full-frame in the CLI */
    MARVIN_CTL_COUNT
} marvin_control_t;

#define MARVIN_CTL_FIRST_DECODER_OPTION MARVIN_CTL_VIDEO_AGC

typedef enum {
    MARVIN_CTL_KIND_SLIDER = 0, /* min..max in steps of step; marvin_format_control_value() for the label */
    MARVIN_CTL_KIND_TOGGLE,     /* 0 = off, 1 = on */
    MARVIN_CTL_KIND_CHOICE,     /* min..max, each named by marvin_format_control_value() */
} marvin_control_kind_t;

typedef struct {
    uint32_t size;
    char label[MARVIN_NAME_MAX];  /* "Brightness", ... (English; GUIs may localise by id) */
    int32_t min, max, step, def;
    int32_t value;              /* current */
    int enabled;                /* e.g. hue is disabled for PAL/SECAM */
} marvin_control_info_t;

MARVIN_API const char *marvin_std_name(marvin_std_t std);
/* The standards a GUI offers, in display order: Auto, then those both decoders do, then those only
 * the hardware decoder does (marvin_format_std_item() greys them out with the software one). Returns
 * the count (MARVIN_STD_COUNT; fills up to cap). */
MARVIN_API int marvin_std_list(marvin_std_t *out, int cap);
/* A GUI's list entry for std with the hardware (software = 0) or the software decoder chosen:
 * "PAL-60", or "SECAM (not supported by s/w decoder)". Returns 1 if it can be chosen, 0 to grey it
 * out. (A standard the software decoder does not do runs on the hardware one all the same.) */
MARVIN_API int marvin_format_std_item(marvin_std_t std, int software, char *out, size_t cap);
/* The same for the decoder drop-down (MARVIN_CTL_DECODER's value: 0 hardware, 1 software) while std is
 * chosen: "Software", or "Software (selected standard not supported)" and 0. */
MARVIN_API int marvin_format_decoder_item(int decoder, marvin_std_t std, char *out, size_t cap);
MARVIN_API marvin_status_t marvin_set_standard(marvin_session_t *s, marvin_std_t std);
MARVIN_API marvin_status_t marvin_get_control(marvin_session_t *s, marvin_control_t c, marvin_control_info_t *out);
MARVIN_API marvin_status_t marvin_set_control(marvin_session_t *s, marvin_control_t c, int32_t value);
/* The other controls a GUI sets when the user changes control c to value (it moves their sliders, so
 * they are applied and saved like the user's own): full-frame on gives brightness and contrast that
 * show the blanking, off their defaults. Fills up to cap pairs; returns the count, 0 for most
 * controls. Not for values loaded from the settings or the core. */
MARVIN_API int marvin_control_linked(marvin_control_t c, int32_t value, marvin_control_t *ctl, int32_t *val, int cap);
/* What is measured right now that belongs in control c's tooltip, under marvin_control_help(); ""
 * for none. The video gain and MARVIN_CTL_SW_AUTO_GAIN with the software decoder: its peak levels. */
MARVIN_API void marvin_control_live_text(marvin_session_t *s, marvin_control_t c, char *out, size_t cap);

/* How a GUI shows control c (no session needed). */
MARVIN_API marvin_control_kind_t marvin_control_kind(marvin_control_t c);
/* A value of control c as text: "+1.5 dB" (video and audio gain), "-2 px", "Wide (1000 kHz)",
 * "On" / "Off", else the number. */
MARVIN_API void marvin_format_control_value(marvin_control_t c, int32_t value, char *out, size_t cap);
/* What control c does with the hardware (software = 0) or the software decoder, for a tooltip
 * (static, English); "" for none. */
MARVIN_API const char *marvin_control_help(marvin_control_t c, int software);
/* Control c's label with that decoder (marvin_get_control() gives the one for the decoder chosen). */
MARVIN_API const char *marvin_control_label(marvin_control_t c, int software);
/* The controls of the Additional options, in display order, for the hardware (software = 0) or
 * the software decoder: MARVIN_CTL_DECODER first, then that decoder's options. Returns the count
 * (at most MARVIN_CTL_COUNT; fills up to cap). No session needed. */
MARVIN_API int marvin_decoder_option_list(int software, marvin_control_t *out, int cap);
/* The header of the group control c starts in that list ("Input gain", "Colour", ...), else "". */
MARVIN_API const char *marvin_control_group(marvin_control_t c, int software);
/* A note a GUI shows under control c itself (not a tooltip), else "". Text between two _ is italic. */
MARVIN_API const char *marvin_control_note(marvin_control_t c);
/* Why control c may be greyed out (marvin_control_info_t.enabled 0), for a GUI to show under it while
 * it is; "" for controls whose reason is plain from the label. */
MARVIN_API const char *marvin_control_disabled_text(marvin_control_t c);

/* Control c's label, range and default without a session (value = def, enabled = 1), so a GUI
 * can show its controls before a device is open. out->size must be set, like for marvin_get_control. */
MARVIN_API marvin_status_t marvin_control_defaults(marvin_control_t c, marvin_control_info_t *out);

/* How the decoder follows the source's line sync (SAA7113 reg 0x08 HTC; the vendor's
 * "VCR mode"). VTR (the default) suits tapes: in tests on a worn VHS copy, fast locking
 * (TV) lost no fewer frames and gave about 18 % more line-to-line jitter. TV is for stable
 * sources (camera, broadcast, DVD). Kept for the session, applied live like the controls. */
typedef enum {
    MARVIN_SYNC_VTR = 0,
    MARVIN_SYNC_TV,
    MARVIN_SYNC_COUNT
} marvin_sync_mode_t;

/* ---- deck control (DV input) ------------------------------------------ */

typedef enum {
    MARVIN_DECK_UNKNOWN = 0,
    MARVIN_DECK_STOPPED,
    MARVIN_DECK_PLAYING,
    MARVIN_DECK_PAUSED,
    MARVIN_DECK_FAST_FORWARD,
    MARVIN_DECK_REWINDING,
    MARVIN_DECK_RECORDING,  /* the camera is recording (camera mode) */
    MARVIN_DECK_NO_TAPE,
} marvin_deck_state_t;

typedef enum {
    MARVIN_DECK_CMD_PLAY = 0,
    MARVIN_DECK_CMD_PAUSE,
    MARVIN_DECK_CMD_STOP,   /* while capturing: stops the capture first, then the deck */
    MARVIN_DECK_CMD_FF,
    MARVIN_DECK_CMD_REW,
    MARVIN_DECK_CMD_EJECT,  /* LOAD MEDIUM eject (optional in AV/C; status deck_can_eject says
                               whether this deck has it); a playing / winding deck is stopped first */
} marvin_deck_cmd_t;

/* Non-blocking. While a capture runs or the deck rewinds for one, only
 * MARVIN_DECK_CMD_STOP is accepted (it ends the capture); before an input is up,
 * while PREPARING and in ERROR none is (MARVIN_ERR_STATE). */
MARVIN_API marvin_status_t marvin_deck(marvin_session_t *s, marvin_deck_cmd_t cmd);

/* Every transport mode of the AV/C Tape Recorder/Player Subunit (PLAY c3: frame steps, slow,
 * x1, fast search, forward / reverse and their pauses; WIND c4: stop, rewind, high speed
 * rewind, fast forward), by name: the CLI's --play-mode NAME and --list-play-modes. A deck has
 * only some of them (only FASTEST FORWARD / REVERSE are mandatory); docs/reference/deck-control.md. */
typedef struct {
    const char *name;       /* "slow-rev-1" (lower case, as the CLI takes it) */
    const char *label;      /* "PLAY slow reverse 1" */
    uint8_t opcode;         /* 0xc3 PLAY, 0xc4 WIND */
    uint8_t operand;        /* 0x47 */
    int8_t direction;       /* 1 the tape runs forward, -1 backward, 0 it stands (pause, stop) */
} marvin_deck_mode_t;

/* The playback speed menu of the GUIs (the "..." button next to Eject): normal speed, then every fast
 * forward and every slow play mode of PLAY, then the same in reverse. The names are the AV/C ones: how fast a
 * mode is depends on the deck, and a deck may run several at the same speed. Index 0 .. count - 1;
 * out of range the label is "" and the send MARVIN_ERR_ARG. */
MARVIN_API int marvin_deck_speed_count(void);
MARVIN_API const char *marvin_deck_speed_label(int i);  /* "Fast forward 2" */
/* The same with what is known of the deck, for the slow play items while one is connected: "Slow play 1 (fastest, 0.5x)",
 * "Slow play 2 (0.33x)", "Slow play 3 (not supported)", "Slow play 4 (unknown)". st NULL: as marvin_deck_speed_label(). 64 bytes
 * are enough. */
struct marvin_status_snapshot;
MARVIN_API void marvin_format_deck_speed_label(const struct marvin_status_snapshot *st, int i, char *out, size_t cap);
MARVIN_API int marvin_deck_speed_starts_group(int i);   /* 1: a separator goes above this item */
/* Plays the tape at that speed: PLAY with that AV/C operand. A capture with
 * marvin_capture_opts_t.slow_play makes a normal-speed file of a slow play speed chosen here, and its
 * retries play at that speed too. */
MARVIN_API marvin_status_t marvin_deck_speed(marvin_session_t *s, int i);

/* ---- output formats ----------------------------------------------------- */

typedef enum {
    MARVIN_FMT_ANALOG_AVI = 0,  /* uncompressed YUY2 + PCM, OpenDML */
    MARVIN_FMT_ANALOG_FFV1_MKV, /* FFV1 level 3 + FLAC in Matroska */
    MARVIN_FMT_DV_RAW,          /* .dv */
    MARVIN_FMT_DV_AVI,          /* DV type-2 AVI */
    MARVIN_FMT_DV_MOV,          /* DV in QuickTime */
    MARVIN_FMT_HDV_TS,          /* .m2t (default) or .ts */
    MARVIN_FMT_HDV_MOV,
    MARVIN_FMT_HDV_MKV,
    /* Appended. Lossy, with the operating system's own (normally hardware) encoder: Android
     * MediaCodec, macOS VideoToolbox, Windows Media Foundation; video_quality and deinterlace
     * apply (marvin_format_options()). FLAC audio, Matroska, written live (a crash leaves a
     * playable file). Listed by marvin_formats() only where the encoder opens on this machine;
     * never on Linux. DV input is decoded first (its scene split and passes work as usual). */
    MARVIN_FMT_ANALOG_H264_MKV,
    MARVIN_FMT_ANALOG_HEVC_MKV,
    MARVIN_FMT_DV_H264_MKV,
    MARVIN_FMT_DV_HEVC_MKV,
    /* Appended. .m2t (default) or .ts: the tape's transport stream with its damaged GOPs encoded again
     * and damaged audio silenced; everything else as it came. Listed after MARVIN_FMT_HDV_TS. */
    MARVIN_FMT_HDV_TS_REPAIR,
    MARVIN_FMT_COUNT
} marvin_format_t;

typedef enum {
    MARVIN_KIND_ANALOG = 0,
    MARVIN_KIND_DV,
    MARVIN_KIND_HDV,
} marvin_kind_t;

typedef struct {
    uint32_t size;
    marvin_format_t format;
    marvin_kind_t kind;
    char label[MARVIN_NAME_MAX]; /* "DV in AVI (type 2)" */
    char extension[16];          /* "avi" (no dot) */
    int supports_title;          /* the file stores marvin_capture_opts_t.title (a raw .m2t / .ts as
                                   its DVB service name; raw .dv does not, the capture ignores it
                                   there) */
    int supports_scene_split;
    int supports_retry;         /* DV / HDV formats: marvin_capture_opts_t.retry applies */
    int is_default;             /* the default format for its kind */
    /* Appended. A caller compiled before it sets size (of out[0] for marvin_formats()) to its own
     * sizeof and gets that layout. 1 if the file stores a display aspect: marvin_capture_opts_t's
     * aspect (analog, DV) or aspect_hdv (HDV) then applies. 0 for raw DV (.dv) and the raw
     * transport stream (.m2t / .ts), which carry no aspect flag of their own: players take the
     * aspect from the video itself (DV's 16:9 flag, the MPEG-2 sequence header), so a GUI
     * disables its aspect control for them (marvin_format_aspect_help() says why). */
    int supports_aspect;
    /* Appended. 1 if the format always splits into scenes, whatever marvin_capture_opts_t's
     * scene_split says: HDV to MOV / MKV (its files take the stream's timing apart and must not
     * run across another recording, see docs/reference/hdv.md). A GUI shows its scene split option
     * checked and disabled for it; marvin_format_scene_split_help() says why. */
    int scene_split_forced;
} marvin_format_info_t;

/* Formats for a kind, in display order. Returns the count. out[0].size sets the size of every
 * entry (see supports_aspect). Only the formats this platform offers: the H.264 / HEVC formats
 * appear only where their encoder opened in marvin_encoders_probe() (which the first call runs if
 * nobody did: see there). marvin_format_info() answers for every format.
 *
 * MARVIN_FMT_HDV_MOV / MARVIN_FMT_HDV_MKV are written live: every GOP is decoded to check it;
 * undamaged GOPs are copied, damaged ones (tape dropouts: a packet lost or flagged, or anything
 * the decoder had to conceal) are encoded again from the decoded, concealed pictures as MPEG-2
 * of the same size and bit rate; the files' timestamps start at 0 and run without gaps, and
 * they always split into scenes (scene_split_forced). If the machine cannot keep up with the
 * checking or the repairs, the capture ends with an error. See docs/reference/hdv.md ("MOV and MKV").
 * MARVIN_FMT_HDV_TS_REPAIR is checked and repaired the same way, but stays the tape's transport stream
 * (its timestamps, timecode and recording date; a tape without damage gives the same file as
 * MARVIN_FMT_HDV_TS) and splits only if asked to. */
MARVIN_API int marvin_formats(marvin_kind_t kind, marvin_format_info_t *out, int max);
MARVIN_API marvin_status_t marvin_format_info(marvin_format_t f, marvin_format_info_t *out);

/* Finds out once per process which of the H.264 / HEVC formats this machine can write: opens
 * each encoder with a small test configuration (720 x 576, 25 fps) and closes it again, on a
 * thread of its own (Media Foundation must not run on a GUI's single-threaded COM apartment).
 * Blocking: typically 50-300 ms per encoder, up to about a second on a phone that needs every
 * fallback (pixel format, profile), and nothing at all on Linux. The result is cached, so later
 * calls (and marvin_formats()) return at once. A GUI calls it from a worker thread at start-up,
 * before it first lists the formats; otherwise the first marvin_formats() pays for it. Returns a
 * bitmask of MARVIN_ENC_* for the encoders that opened. */
#define MARVIN_ENC_H264 0x1
#define MARVIN_ENC_HEVC 0x2
MARVIN_API int marvin_encoders_probe(void);

/* A one-paragraph warning to show when the user picks format f on this platform, or "" when
 * there is none: the H.264 / HEVC formats (lossy; for DV input a re-encode of the DV, which is
 * already compressed), and on Android uncompressed analog AVI, whose data rate phone storage
 * may not sustain. "" for every other format. 512 bytes are enough. */
MARVIN_API void marvin_format_warning(marvin_format_t f, char *out, size_t cap);

/* Help texts (tooltips) for a GUI's "name and title" field and its aspect drop-downs, naming the
 * formats they apply to; a GUI shows them and asks again when a format selection changes.
 * Cheap, never runs the encoder probe. 512 bytes are enough.
 *
 * marvin_format_title_help(): the name field, which is the files' name and also their title.
 * input MARVIN_INPUT_DV: the DV input's field, which DV and HDV share; format is the DV format,
 * format_hdv the HDV format. An analog input: the analog field; format is the analog format
 * (format_hdv is ignored). The text says that files are numbered and which store the title; it
 * does not currently depend on the formats.
 *
 * marvin_format_aspect_help(): the aspect drop-down of format f's kind. If f stores an aspect
 * (marvin_format_info_t.supports_aspect): that the choice overrides it in the output file. If not:
 * that these files' aspect cannot be set. "" for an unknown format. */
MARVIN_API void marvin_format_title_help(marvin_input_t input, marvin_format_t format, marvin_format_t format_hdv,
                                         char *out, size_t cap);
MARVIN_API void marvin_format_aspect_help(marvin_format_t f, char *out, size_t cap);

/* The help text (tooltip) of a GUI's "split into scenes" option for format f: what it does, or,
 * for a format that always splits (marvin_format_info_t.scene_split_forced), why it is checked and
 * disabled; for a format without scene split, that its files are not split. "" for an unknown
 * format. 512 bytes are enough. */
MARVIN_API void marvin_format_scene_split_help(marvin_format_t f, char *out, size_t cap);

/* The help text (tooltip) of a GUI's format drop-down for a kind, whatever is selected in it, or
 * "" for an unknown kind. Every kind: that AVI and MOV need a clean finish (their index / movie
 * header is written at the end, so a capture cut off by a power loss or a pulled drive leaves a file
 * many players cannot open) and which of its formats stay readable (MKV, raw .dv, raw .m2t).
 * HDV also: what the repaired transport stream does (it has no note); what the other formats do with
 * damaged frames is in their marvin_format_options_t.note. 1024 bytes are enough. */
MARVIN_API void marvin_format_kind_help(marvin_kind_t kind, char *out, size_t cap);

/* The format settings of marvin_capture_opts_t and which format each applies to. */
typedef enum {
    MARVIN_DEINTERLACE_KEEP_FIELDS = 0, /* each interlaced frame is encoded as one progressive picture */
    MARVIN_DEINTERLACE_DOUBLE_RATE = 1, /* bwdif: every field becomes a frame, 25i -> 50p, 29.97i -> 59.94p */
} marvin_deinterlace_t;

typedef enum {
    MARVIN_FFV1_FAST = 0,       /* Golomb-Rice coder (FFmpeg's default): least CPU, largest files */
    MARVIN_FFV1_SMALLER,        /* range coder: a few percent smaller, more CPU */
    MARVIN_FFV1_SMALLEST,       /* range coder and the large context model: smallest, most CPU */
    MARVIN_FFV1_LEVEL_COUNT
} marvin_ffv1_compression_t;

#define MARVIN_OPT_HELP_MAX 512

/* What marvin_format_options() reports: which of the format settings apply to a format and how a
 * GUI presents them, with ready-made labels and help texts (UTF-8, English, like the other
 * ready-made texts). A GUI shows one control per has_* flag and nothing else. */
typedef struct {
    uint32_t size;
    int has_quality;            /* video_quality applies (H.264 / HEVC) */
    int has_deinterlace;        /* deinterlace applies (H.264 / HEVC) */
    int has_ffv1_compression;   /* always 0: FFV1 is always written at MARVIN_FFV1_SMALLEST (kept for the ABI) */

    /* video_quality: a slider or spin box from quality_min to quality_max in steps of 1,
     * quality_default preselected. Lower is better (bigger files), like x264's CRF; the encoder
     * gets the closest it supports (constant quality or a bit rate derived from the value). */
    int quality_min, quality_max, quality_default;
    int quality_lower_is_better;              /* 1 */
    char quality_label[MARVIN_NAME_MAX];      /* "Quality" */
    char quality_low_label[MARVIN_NAME_MAX];  /* the quality_min end of the slider: "Best" */
    char quality_high_label[MARVIN_NAME_MAX]; /* the quality_max end: "Smallest" */
    char quality_help[MARVIN_OPT_HELP_MAX];   /* what the number means, the default, lossy */

    /* deinterlace: two choices (radio buttons or a drop-down), in marvin_deinterlace_t order. */
    int deinterlace_default;                         /* MARVIN_DEINTERLACE_DOUBLE_RATE */
    char deinterlace_label[MARVIN_NAME_MAX];         /* "Interlaced video" */
    char deinterlace_keep_label[MARVIN_NAME_MAX];    /* "Leave as it is (25 or 30 fps)" */
    char deinterlace_double_label[MARVIN_NAME_MAX];  /* "Deinterlace (50/60 fps)" */
    char deinterlace_keep_help[MARVIN_OPT_HELP_MAX]; /* the warning: interlaced material loses quality */
    char deinterlace_double_help[MARVIN_OPT_HELP_MAX];

    /* ffv1_compression: MARVIN_FFV1_LEVEL_COUNT choices in marvin_ffv1_compression_t order. */
    int ffv1_default;                               /* MARVIN_FFV1_SMALLEST; the ffv1_* fields are unused */
    char ffv1_label[MARVIN_NAME_MAX];               /* "Compression" */
    char ffv1_fast_label[MARVIN_NAME_MAX];          /* "Fast" */
    char ffv1_smaller_label[MARVIN_NAME_MAX];       /* "Smaller" */
    char ffv1_smallest_label[MARVIN_NAME_MAX];      /* "Smallest" */
    char ffv1_help[MARVIN_OPT_HELP_MAX];            /* smaller files cost more CPU; all lossless */

    char note[MARVIN_OPT_HELP_MAX];  /* one line for the whole settings panel of this format, or "":
                                       H.264 / HEVC: lossy, made by the hardware encoder */

    /* pcm_audio and timecode_track: a check box each, below the display aspect ratio. */
    int has_pcm_audio;                              /* pcm_audio applies (HDV MOV, HDV MKV) */
    int pcm_audio_default;                          /* HDV MOV 1, HDV MKV 0 */
    char pcm_audio_label[MARVIN_NAME_MAX];          /* "Convert audio to PCM" */
    char pcm_audio_help[MARVIN_OPT_HELP_MAX];
    int has_timecode_track;                         /* timecode_track applies (DV MOV, HDV MOV, HDV MKV) */
    int timecode_track_default;                     /* 1 */
    char timecode_track_label[MARVIN_NAME_MAX];     /* "Add timecode track", MKV "Add timecode" */
    char timecode_track_help[MARVIN_OPT_HELP_MAX];
} marvin_format_options_t;

/* Fills *out (out->size set by the caller) for format f. Settings that do not apply have their
 * has_* flag 0 (the texts and ranges are filled all the same). MARVIN_ERR_ARG for an unknown format,
 * MARVIN_ERR_ABI for a size the library does not know. Pure, cheap. */
MARVIN_API marvin_status_t marvin_format_options(marvin_format_t f, marvin_format_options_t *out);

/* The data rate one quality setting comes to, for a line under the quality control: "About 2.9
 * GB per hour (6.4 Mbit/s)". f is an H.264 / HEVC format (else ""), is_60hz the video standard
 * (0 = PAL / SECAM 25 fps, 1 = NTSC / PAL-M 29.97 fps), deinterlace a marvin_deinterlace_t. An
 * estimate from the same mapping the encoders' bit rates come from (marvin_status_snapshot_t's
 * est_bytes_per_hour before a capture has measured its own rate). 128 bytes are enough. */
MARVIN_API void marvin_format_quality_hint(marvin_format_t f, int video_quality, int deinterlace,
                                           int is_60hz, char *out, size_t cap);

/* ---- capture ------------------------------------------------------------ */

typedef enum {
    MARVIN_ASPECT_AUTO = 0,  /* DV: from the stream; HDV: 16:9; analog: 4:3 */
    MARVIN_ASPECT_4_3,
    MARVIN_ASPECT_16_9,
} marvin_aspect_t;

typedef struct {
    uint32_t size;
    char path[MARVIN_PATH_MAX];  /* base output path; extension optional. "-" = standard output:
                                   DV raw DIF, HDV MPEG-TS, analog NUT (rawvideo YUY2 + PCM s16le);
                                   the format_* fields, scene_split, keep_raw and retry are
                                   ignored, naming, collision and disk checks do not apply, and the
                                   capture ends with MARVIN_STOP_PIPE_SLOW / MARVIN_STOP_PIPE_CLOSED if the
                                   reader cannot keep up / exits. */
    marvin_format_t format_analog; /* used when the input is analog */
    marvin_format_t format_dv;   /* used when the stream turns out to be DV */
    marvin_format_t format_hdv;  /* ... or HDV */
    char title[MARVIN_TEXT_MAX]; /* metadata title, in every file whose format stores one
                                   (marvin_format_info_t.supports_title); ignored by the others, so
                                   a tape that switches between DV and HDV gets it where it fits */
    marvin_aspect_t aspect;     /* display aspect of analog and DV files (aspect_hdv: HDV files);
                                   ignored by formats that store none (supports_aspect) */
    int scene_split;            /* DV/HDV: new numbered file per recording */
    int idle_stop_minutes;      /* stop after this long without data / signal; 0 = never */
    int retry;                  /* DV/HDV with a camera: re-read bad sections of the tape and
                                   mend them (wind back, play, merge; the retry_* fields below).
                                   The retry drives the deck while it runs, whoever started it
                                   (the GUIs set it only with start_deck). Ignored for a pipe and
                                   analog. (This field was `passes`, the number of times to
                                   capture the whole tape, which it replaces.) */
    int start_deck;             /* DV/HDV: send PLAY first ("Play and capture") */
    int keep_raw;               /* also keep the raw .dv/.ts next to a rewrapped file */
    int rewind_first;           /* DV/HDV: with start_deck, REWIND to the start of the tape,
                                    wait for BOT, then PLAY, then capture ("Play and capture"
                                    now rewinds first). Appended field, ABI-compatible. */
    unsigned first_number;      /* 0 = legacy naming (plain "base.ext"; "-NNNN" only with
                                    scene_split, from 1). >= 1: every file is numbered
                                    "base-NNNN.ext", starting at this number and counting up
                                    per scene; the caller picks an unused number. Appended. */
    int max_duration_minutes;   /* stop after this long of capture time, signal/data or not;
                                    0 = never. The time spent winding back and re-reading for a
                                    retry is not counted. Appended field, ABI-compatible. */
    char ts_extension[8];       /* extension of an HDV transport stream file (MARVIN_FMT_HDV_TS, _TS_REPAIR),
                                    without the dot: "" = "m2t", or "ts" to keep the name the user
                                    gave. Appended field, ABI-compatible. */
    /* Appended fields, ABI-compatible: the format settings (marvin_format_options() says which
     * apply to which format; the others are ignored). A caller compiled before them passes the
     * old size and gets the defaults. */
    int deinterlace;            /* H.264 / HEVC: a marvin_deinterlace_t (default DOUBLE_RATE) */
    int video_quality;          /* H.264 / HEVC: 0 (best) .. 51 (smallest), like a CRF (default 18) */
    int ffv1_compression;       /* ignored: FFV1 is always written at MARVIN_FFV1_SMALLEST (kept for the ABI) */
    /* Appended field, ABI-compatible: the display aspect of HDV files (default AUTO), as `aspect`
     * is that of DV files, so each file of a tape that switches between DV and HDV gets its own
     * kind's, whichever kind the capture started on. A caller compiled before it passes the old
     * size and gets aspect_hdv = aspect. */
    marvin_aspect_t aspect_hdv;
    /* Appended fields, ABI-compatible: how `retry` works. 0 = the default for each; out of range
     * values are clamped (marvin_capture_opts_normalize()). A caller compiled before them passes the
     * old size and gets the defaults.
     *   retry_attempts  re-reads of one bad section: 1..10, all of them used while damage is left;
     *                   MARVIN_RETRY_ATTEMPTS_AUTO(2..10), so many at most, the next one only if the
     *                   last one mended something (default: MARVIN_RETRY_ATTEMPTS_AUTO_DEFAULT); or
     *                   MARVIN_RETRY_ATTEMPTS_NONE, which turns `retry` off
     *   retry_window_s  longest stretch of tape held for one retry, 10..3600 s (at most 600 in
     *                   memory), or 0 (the default): automatic, up to 1200 s (DV and HDV are
     *                   about 3.6 MB/s): one bad spot is re-read at once, and the more damage
     *                   follows, the more of it is joined into one section (docs/retry.md).
     *                   Not a limit for MARVIN_RETRY_WHOLE_TAPE.
     *   retry_trigger   a marvin_retry_on_t: what damage asks for a re-read (default any)
     *   retry_preroll_s how far before a section PLAY starts, 1..30 s, or 0 (the default):
     *                   learned per deck and way of winding, just enough for where it lands
     *   retry_mode      a marvin_retry_mode_api_t (default AUTO)
     *   retry_storage   a marvin_retry_storage_t: where held tape is kept (default AUTO)
     * The GUIs offer only retry_attempts and retry_ignore_s; the rest is for the CLI and tests. */
    int retry_attempts;
    int retry_window_s;
    int retry_trigger;
    int retry_preroll_s;
    int retry_mode;
    int retry_storage;
    /* Appended field, ABI-compatible: damage within retry_ignore_s seconds (of tape) of an edge
     * of a recording asks for no re-read, 0..600 (default 5, 0 = off): the capture's start (a
     * deck locks on after PLAY), where the signal ends or comes back (partial frames at the end
     * of a recording), and a scene change (a confirmed jump of the timecode, the HDV DTS or the
     * DV recording date and time). A caller compiled before it passes the old size and gets 0. */
    int retry_ignore_s;
    /* Appended field, ABI-compatible: how a retry winds back, a marvin_retry_back_t (default AUTO:
     * reverse search when the camera has one, REW for a long way). */
    int retry_wind;
    /* Appended field, ABI-compatible: DV only (ignored for HDV and analog). The tape plays in slow
     * motion (some decks read certain tapes better then) and the file comes out at normal speed: every
     * tape frame once, its video and sound as on the tape (docs/slow-play.md). The speed is measured.
     * Frames that arrive at normal speed go into the file unchanged. With start_deck, and for
     * retries, the capture sends the slow PLAY itself, finding the mode this deck does best at the
     * first one (the normal PLAY if it has none);
     * otherwise the caller plays the tape so (marvin_deck_speed()). All times are of the tape then: idle_stop_minutes,
     * max_duration_minutes, elapsed_s. A caller compiled before it passes the old size and gets 0. */
    int slow_play;
    /* Appended fields, ABI-compatible: DV only, and only on a deck with slow motion.
     *   retry_slow       with retry: the tape plays at normal speed, and every re-read of a bad section in slow
     *                    motion. The first of them plays on past its section until the deck's best speed is
     *                    found (slow_play_speed 0). Ignored with slow_play: everything is slow then.
     *   slow_play_speed  the speed for slow_play and retry_slow: 0 (the default) finds the one this deck reads
     *                    best at, else a slow play item of the speed menu (marvin_deck_speed_label()); one the
     *                    deck refuses counts as 0. For slow_play the capture must play the tape itself
     *                    (start_deck). */
    int retry_slow;
    int slow_play_speed;
    /* Appended fields, ABI-compatible: format settings (marvin_format_options()).
     * A caller compiled before them passes the old size and gets the defaults.
     *   pcm_audio       HDV MOV, HDV MKV. 1: the tape's MP2 audio is decoded to 16-bit PCM, which more
     *                   programs play; 0: it is copied; -1 (the default): 1 for MOV, 0 for MKV
     *   timecode_track  DV MOV, HDV MOV: a timecode track that starts at the tape's timecode; HDV MKV: that
     *                   timecode as a tag (Matroska has no timecode track). 0 or 1 (default 1);
     *                   a recording without timecode gets none */
    int pcm_audio;
    int timecode_track;
} marvin_capture_opts_t;

/* How a retry winds the tape back (marvin_capture_opts_t.retry_wind). */
typedef enum {
    MARVIN_RETRY_BACK_AUTO = 0,  /* reverse search (PLAY FAST REVERSE: the tape stays threaded) when
                                   the camera has one, REW when that is much quicker (a long way) */
    MARVIN_RETRY_BACK_REWIND = 1, /* always REW */
    MARVIN_RETRY_BACK_SEARCH = 2, /* reverse search whenever the camera has one, however far */
} marvin_retry_back_t;

/* How the capture retries (marvin_capture_opts_t.retry_mode). */
typedef enum {
    MARVIN_RETRY_AUTO = 0,      /* the same as MARVIN_RETRY_EACH_SECTION */
    MARVIN_RETRY_EACH_SECTION = 1, /* each bad section at once: quickest for a few bad spots */
    MARVIN_RETRY_WHOLE_TAPE = 2,  /* hold everything from the first damage to the end of the recording
                                   (a temporary file), then wind back once and re-read it, pass after
                                   pass: far fewer rewinds, less deck and tape wear; the file is written
                                   at the end and the output drive needs room for the tape twice */
} marvin_retry_mode_api_t;

/* Where held tape is kept (marvin_capture_opts_t.retry_storage). */
typedef enum {
    MARVIN_RETRY_STORAGE_AUTO = 0, /* memory for a short hold, the temporary file for a long one */
    MARVIN_RETRY_IN_FILE = 1,   /* a temporary file next to the output, deleted afterwards */
    MARVIN_RETRY_IN_MEMORY = 2, /* memory only: at most 600 s held */
} marvin_retry_storage_t;

/* What damage makes the capture re-read a section (marvin_capture_opts_t.retry_trigger). */
typedef enum {
    MARVIN_RETRY_ON_ANY_DAMAGE = 0,  /* any: also what the camera concealed (DV STA 2-14, muted
                                       audio), frames lost in transit, HDV stream damage */
    MARVIN_RETRY_ON_UNCORRECTED = 1,  /* only what nobody concealed: DV STA 7/15, missing blocks,
                                       audio error code, lost frames; HDV stream damage */
} marvin_retry_on_t;

/* What the retry is doing (marvin_status_snapshot_t.retry_phase). */
typedef enum {
    MARVIN_RETRY_PHASE_IDLE = 0,    /* passing frames through (held about a second) */
    MARVIN_RETRY_PHASE_HOLDING,     /* damage seen: holding the section until it ends */
    MARVIN_RETRY_PHASE_REWINDING,   /* winding back to the section */
    MARVIN_RETRY_PHASE_FORWARDING,  /* winding forward over good tape */
    MARVIN_RETRY_PHASE_SEEKING,     /* playing toward the section */
    MARVIN_RETRY_PHASE_REREADING,   /* reading the section again, mending it */
} marvin_retry_state_t;

/* The slow play now (marvin_status_snapshot_t.deck_slow_state). */
typedef enum {
    MARVIN_SLOW_STATE_NONE = 0, /* normal speed */
    MARVIN_SLOW_STATE_NEXT,     /* normal speed on the way to the section, this slow play then */
    MARVIN_SLOW_STATE_TRYING,   /* measuring how well the deck reads in it */
    MARVIN_SLOW_STATE_PLAYING,
} marvin_slow_state_t;

/* Fills *o with the defaults. A caller compiled against an older marvin_api.h sets o->size to its
 * sizeof() first; only that many bytes are written then. Any other size (0 included) means
 * the full struct of this header. */
MARVIN_API void marvin_capture_opts_defaults(marvin_capture_opts_t *o);

/* Makes opts consistent: the retry_* fields into their ranges (0 or out of range: the default).
 * Returns 1 if anything was changed. Called by marvin_capture_start(), so command-line presets and
 * other front ends are covered too. */
MARVIN_API int marvin_capture_opts_normalize(marvin_capture_opts_t *o);

/* marvin_capture_opts_t.retry_attempts */
#define MARVIN_RETRY_ATTEMPTS_NONE (-1)
#define MARVIN_RETRY_ATTEMPTS_AUTO(n) (100 + (n))
#define MARVIN_RETRY_ATTEMPTS_AUTO_DEFAULT MARVIN_RETRY_ATTEMPTS_AUTO(3)
/* "Attempts per section": "None", "Auto, up to 3", "Auto, up to 5", then 1 to 5. marvin_retry_attempts_value() is what goes into
 * retry_attempts (and the settings), marvin_retry_attempts_item() the item of such a value (the default's if there is none,
 * so 0 for a setting that is missing gives the default). */
MARVIN_API int marvin_retry_attempts_count(void);
MARVIN_API const char *marvin_retry_attempts_label(int item);
MARVIN_API int marvin_retry_attempts_value(int item);
MARVIN_API int marvin_retry_attempts_item(int value);

/* The retry settings' ranges and defaults, for the GUIs' settings dialog: which is 0 attempts (a number of them),
 * 1 window seconds (up to 3600, of which at most 600 in memory), 2 preroll seconds, 8 the
 * seconds around the start / end of a recording and scene changes whose damage is ignored
 * (0 = off). */
MARVIN_API void marvin_retry_setting_range(int which, int *min, int *max, int *def);

/* Ready-made help texts for the retry settings (tooltips / help lines): which as above, 3 the
 * trigger choice, 4 the retry checkbox itself, 5 the mode choice, 6 the storage choice, 7 the
 * note under "whole tape" (less deck wear), 8 the ignore-near-edges seconds, 9 the wind-back
 * choice (marvin_retry_back_t). Static strings, never NULL. */
MARVIN_API const char *marvin_retry_setting_help(int which);

/* ---- "DV error repair" / "HDV error repair" of the GUIs ----
 * A check box per kind; behind its gear a mode, and what belongs to the mode chosen. */
typedef enum {
    MARVIN_REPAIR_RETRY = 0,    /* bad sections are read again */
    MARVIN_REPAIR_RETRY_SLOW,   /* ... in slow motion */
    MARVIN_REPAIR_SLOW,         /* the whole tape in slow motion */
    MARVIN_REPAIR_SLOW_RETRY,   /* ... and bad sections are read again */
    MARVIN_REPAIR_COUNT
} marvin_repair_mode_t;

/* "Retry errors", ... in the order of the enum; "" out of range. */
MARVIN_API const char *marvin_repair_mode_label(int mode);
/* Whether the mode can be chosen. HDV: only MARVIN_REPAIR_RETRY. DV: the slow ones not on a deck that said it has
 * no slow motion (deck_slow_play of the status snapshot; -1, not known, allows them). */
MARVIN_API int marvin_repair_mode_allowed(marvin_kind_t kind, int mode, int deck_slow_play);
/* The mode in effect (and shown) for the one chosen, which is kept while it is not allowed: MARVIN_REPAIR_RETRY then. */
MARVIN_API int marvin_repair_mode_effective(marvin_kind_t kind, int mode, int deck_slow_play);
/* What belongs to a mode: whether bad sections are read again (attempts, ignored damage), whether slow play is
 * used (its speed), whether the whole tape plays slowly (the minutes are tape time, marvin_stop_minutes_label()). */
MARVIN_API int marvin_repair_mode_retries(int mode);
MARVIN_API int marvin_repair_mode_slow(int mode);
MARVIN_API int marvin_repair_mode_slow_tape(int mode);
/* What the mode does, for below the drop-down. */
MARVIN_API const char *marvin_repair_mode_text(marvin_kind_t kind, int mode);
/* A note below it, "" for none: the deck has no slow motion. */
MARVIN_API const char *marvin_repair_mode_note(marvin_kind_t kind, int deck_slow_play);
/* Into the capture options: retry, retry_slow, slow_play, slow_play_speed. on: the check box of the kind;
 * mode and speed: as chosen; kind and deck_slow_play decide what of it applies. */
MARVIN_API void marvin_repair_apply(marvin_capture_opts_t *o, marvin_kind_t kind, int on, int mode, int speed,
                                    int deck_slow_play);

/* "Speed to use for slow play": item 0 is "Auto", then the slow play speeds. marvin_slow_speed_value() is what
 * goes into slow_play_speed (and the settings), marvin_slow_speed_item() the item of such a value (0 if
 * there is none). allowed: not a speed the deck does not have (missing: the status's deck_speed_missing). */
MARVIN_API int marvin_slow_speed_count(void);
MARVIN_API const char *marvin_slow_speed_label(int item);
/* The same with the deck's speeds, as marvin_format_deck_speed_label(). */
MARVIN_API void marvin_format_slow_speed_label(const struct marvin_status_snapshot *st, int item, char *out, size_t cap);
MARVIN_API int marvin_slow_speed_value(int item);
MARVIN_API int marvin_slow_speed_item(int value);
MARVIN_API int marvin_slow_speed_allowed(int item, uint32_t missing);
/* What the item does, for below the drop-down (what "Auto" does, or what a speed of one's own means). */
MARVIN_API const char *marvin_slow_speed_text(int item);

/* The labels of the two stop fields, which 0 "Stop after (mins)", 1 "Stop no signal (mins)"; with
 * slow_play (slow_play will be on) they say that the minutes are tape time. Static strings. */
MARVIN_API const char *marvin_stop_minutes_label(int which, int slow_play);
/* Their tooltips; analog: 1 for the analog fields, 0 for the DV / HDV ones. Static strings. */
MARVIN_API const char *marvin_stop_minutes_help(int which, int analog);

typedef struct {
    uint32_t size;
    uint64_t free_bytes;
    uint64_t minutes_left;      /* at the expected data rate of the chosen format */
    int fat32;                  /* files over 4 GiB would fail */
    int collision;              /* some output name already exists */
    char first_path[MARVIN_PATH_MAX]; /* the first file the capture would write */
    char message[MARVIN_TEXT_MAX];  /* human-readable summary of any problem, else "" */
    int low_space;              /* free_bytes is known and below 25 GiB: the GUI asks before capturing
                                   (not part of message, which has its own prompt). Appended field. */
} marvin_output_check_t;

/* Checks free space, file system limits and name collisions before a
 * capture. input tells it which format/data rate applies. MARVIN_ERR_CODEC, with the
 * reason in message, when the format for the current input is an H.264 / HEVC one whose
 * encoder this machine does not have (marvin_capture_start() refuses it the same way). */
MARVIN_API marvin_status_t marvin_check_output(marvin_session_t *s, const marvin_capture_opts_t *o,
                                               marvin_output_check_t *out);

/* What to ask before a capture may start, one question for everything the check found but a taken name
 * (collision: ask separately whether to overwrite): "Check the destination" or "Low disk space", and "<the
 * note>\n\n12.3 GB free: room for about 1 h 05 min at this format." ("Only 12.3 GB free: ..." when low_space).
 * Returns 1 when there is something to ask ("Capture anyway" / "Cancel"), else 0. Pass 64 bytes for the title,
 * 512 for the text. */
MARVIN_API int marvin_format_output_question(const marvin_output_check_t *c, char *title, size_t title_cap,
                                             char *text, size_t text_cap);

/* Non-blocking. Lets the core track the target volume/format while READY
 * (before a capture actually starts), so marvin_get_status()'s disk_free_bytes
 * / est_seconds_left / disk_low are meaningful in the GUI's output panel
 * ahead of time. Safe to call repeatedly (e.g. every time the user edits
 * the output path or format); has no effect once CAPTURING (the real
 * capture's own opts take over then). */
MARVIN_API marvin_status_t marvin_set_output_hint(marvin_session_t *s, const marvin_capture_opts_t *o);

/* Non-blocking. Zeroes the frame counters, also the kept totals of an ended capture
 * (counters_frozen); what arrives next counts from 0. Only in state READY with no video coming
 * in, else MARVIN_ERR_STATE. marvin_get_capture_end_status() keeps the ended capture's.
 * marvin_counters_reset_hint(): the line for the frame counter's tooltip ("Click to reset the
 * counters") while it is allowed, else "" (state, signal: the status snapshot's). Static. */
MARVIN_API marvin_status_t marvin_reset_counters(marvin_session_t *s);
MARVIN_API const char *marvin_counters_reset_hint(marvin_state_t state, int signal);

/* Forgets what was learned about how the connected deck winds (the status snapshot's deck_learned), also in cameras.ini:
 * the next retry measures it afresh. Only while deck_learned_reset is 1, else MARVIN_ERR_STATE; MARVIN_ERR_IO when the file
 * could not be written. */
MARVIN_API marvin_status_t marvin_reset_deck_learned(marvin_session_t *s);

/* Non-blocking. Refuses with MARVIN_ERR_EXISTS if a target file exists unless
 * overwrite is set (the GUI asks the user first), and with MARVIN_ERR_CODEC when the
 * format for the current input needs an encoder this machine does not have (see
 * marvin_check_output() for the message). An encoder that fails later, while capturing,
 * ends the capture like a write error (MARVIN_STOP_ERROR, "the video encoder failed").
 * MARVIN_ERR_STATE unless READY with no capture running or waiting to start. */
MARVIN_API marvin_status_t marvin_capture_start(marvin_session_t *s, const marvin_capture_opts_t *o, int overwrite);

/* Non-blocking. State goes STOPPING -> READY. Also stops the deck if the
 * capture started it (start_deck). */
MARVIN_API marvin_status_t marvin_capture_stop(marvin_session_t *s);

typedef enum {
    MARVIN_STOP_DECK_AS_STARTED = 0, /* send deck Stop only if the capture was started with start_deck */
    MARVIN_STOP_DECK_NO = 1,      /* never: "stop capture & continue tape" */
    MARVIN_STOP_DECK_YES = 2      /* always, even for a manual capture: "stop capture & stop tape" */
} marvin_stop_deck_t;

/* Like marvin_capture_stop(), but the caller decides whether the deck gets a Stop
 * too, regardless of how the capture was started. Needs a camera on the bus
 * for YES (silently nothing without one). */
MARVIN_API marvin_status_t marvin_capture_stop_ex(marvin_session_t *s, marvin_stop_deck_t stop_deck);

/* ---- status --------------------------------------------------------------- */

/* Why a capture ended (marvin_status_snapshot_t.stop_reason, MARVIN_EVT_CAPTURE_ENDED).
 * marvin_stop_reason_abnormal() splits them: an abnormal end (something failed or
 * was disconnected) deserves a dialog; a normal one (the user, a limit that
 * was set, the end of the tape) a line in the status bar. */
typedef enum {
    MARVIN_STOP_NONE = 0,       /* no capture has ended in this session yet */
    MARVIN_STOP_USER,           /* marvin_capture_stop[_ex], deck Stop, input switch, close */
    MARVIN_STOP_NO_SIGNAL,      /* idle_stop_minutes without data / signal, in the last pass */
    MARVIN_STOP_TIME_LIMIT,     /* max_duration_minutes reached, in the last pass */
    MARVIN_STOP_END_OF_TAPE,    /* replay device: the end of the source file, in the last pass; a
                                   camera (start_deck): it left PLAY by itself (deck_left_play) */
    MARVIN_STOP_DEVICE_LOST,    /* the capture device stopped answering on USB (unplugged);
                                   the session goes to MARVIN_STATE_ERROR */
    MARVIN_STOP_CAMERA_LOST,    /* DV / HDV: the FireWire bus was reset during the capture (cable
                                   moved, camera switched off): frames were lost, so it stops */
    MARVIN_STOP_DISK_FULL,      /* the output drive got too full to go on; stopped while there
                                   was still room to finish the file */
    MARVIN_STOP_WRITE_ERROR,    /* writing or opening an output file failed */
    MARVIN_STOP_ERROR,          /* any other error (see last_error / error_text) */
    MARVIN_STOP_PIPE_SLOW,      /* output to stdout ("-"): the program reading it could not keep up
                                   and the queue in front of the pipe filled. Appended. */
    MARVIN_STOP_PIPE_CLOSED,    /* output to stdout ("-"): the reading program exited. Appended. */
    MARVIN_STOP_DISK_SLOW,      /* the output drive could not keep up and the queue in front of
                                   it filled: the file ends before the first lost unit. Appended. */
    MARVIN_STOP_DECODE_SLOW,    /* analog: this computer could not keep up with the stream (the
                                   software decoder slower than real time, or a stall longer than
                                   the host buffer holds): stopped before a frame was lost, the file
                                   complete up to there; the text suggests the hardware decoder.
                                   Appended. */
} marvin_stop_reason_t;

typedef struct marvin_status_snapshot {
    uint32_t size;
    marvin_state_t state;
    marvin_status_t last_error;
    char error_text[MARVIN_TEXT_MAX];

    marvin_input_t input;
    marvin_kind_t stream_kind;  /* what is actually arriving (DV vs HDV detected); only once
                                   stream_kind_known (appended below) is 1 */
    int signal;                 /* analog: decoder locked; DV: data arriving */
    int is_60hz;
    int width, height;
    int dar_num, dar_den;       /* display aspect of what is arriving */
    marvin_std_t detected_std;

    marvin_deck_state_t deck;
    int deck_busy;              /* an AV/C command is in flight / being retried */
    char timecode[16];          /* "HH:MM:SS:FF" (";" before FF for drop-frame), or "" */
    char rec_datetime[32];      /* "YYYY-MM-DD HH:MM:SS" from the tape, or "" */
    int tape_percent;           /* 0..100, or -1 when the deck doesn't report it */

    /* capture */
    int retry_attempt;          /* the attempt running on the current section (1-based), 0 = none */
    int retry_attempts;         /* the most it can get: as configured, or one per slow speed left to try (0 when the capture does not retry) */
    int scene;                  /* 1-based scene / file number */
    char current_file[MARVIN_PATH_MAX];
    double elapsed_s;
    uint64_t frames;
    uint64_t frames_dropped;    /* frames lost: see "frames_dropped" below the error statistics */
    uint64_t frames_damaged;    /* analog: the dropped frames that arrived short; DV: units that could not be parsed
                                   as a frame (neither 10 nor 12 sequences; dropped, not in `frames`); HDV 0. Not
                                   the count of frames with errors (frames_error) */
    uint64_t lost_blocks;       /* Diagnostic only, not for display: DV/HDV CIP data blocks (DV 480 bytes, HDV 24)
                                   the DBC says were lost in transit. The DBC counts modulo 256, so a hole of 256
                                   blocks or more is undercounted. What the loss did to frames is in
                                   frames_error / frames_dropped: a frame that lost a block is a frame with error
                                   (or a dropped one), and that is what to show. */
    uint64_t ts_errors;         /* HDV: transport packets whose adaptation field sets discontinuity_indicator (the
                                   camera marking a break in the stream), not continuity errors; those are in
                                   frames_error / err_missing_blocks */
    uint64_t bytes_written;
    uint64_t writer_backlog;    /* bytes queued for the disk */
    uint64_t writer_backlog_max;
    double idle_s;              /* seconds since data / signal was last seen */

    float audio_peak_db[2];     /* dBFS, -inf as -144; loudest sample since the previous status read (the latest block if none new) */
    float audio_rms_db[2];

    /* Appended fields, ABI-compatible (MARVIN_API_VERSION unchanged). Disk
     * space on the output volume: while CAPTURING, from the live data rate;
     * else estimated from marvin_set_output_hint()'s format at its nominal
     * rate. Without a hint, or while the volume cannot be asked (a folder
     * that does not exist yet, a drive that is gone): disk_free_bytes 0,
     * est_seconds_left -1 (unknown, not "0 left") and disk_low 0. */
    uint64_t disk_free_bytes;
    double est_seconds_left;    /* < 0 = unknown */
    int disk_low;               /* free space/time is getting low (< 1 hour or < 50 GB) */

    /* Appended fields, ABI-compatible.
     * detail: one line saying what the session is doing or waiting for, in
     * plain English -- the current bring-up step while PREPARING ("Uploading
     * FPGA firmware (42%)"), and the reason there is no picture while READY
     * without a signal ("No camera found ..."); after a capture that ended on its
     * own, the status bar's stop sentence with what to do next
     * (marvin_format_status_short()). Empty when there is nothing
     * to say. Shown in the preview pane and the status bar by every GUI.
     * progress_percent: 0..100 for the current PREPARING step if it has a
     * measurable length, else -1.
     * camera_present: DV / HDV input only -- 1 a camera answered on the 1394
     * bus, 0 none did (the deck controls have nothing to talk to), -1 not
     * applicable (analog input) or not known yet. */
    char detail[MARVIN_TEXT_MAX];
    int progress_percent;
    int camera_present;

    /* Appended fields, ABI-compatible. Video frames that arrived but never
     * reached the file because the disk writer's queue was full (or the file
     * had already failed). Always 0 in a good capture. Part of the "dropped"
     * total (frames_dropped + write_dropped); clip_frames_dropped includes
     * the same count for the current file. Audio blocks the queue refused
     * are not frames and are only logged. */
    uint64_t write_dropped;

    /* Appended fields, ABI-compatible. Seconds until the capture stops by
     * itself, -1 when that limit is off or no capture is running:
     * idle_stop_remaining_s: the no-signal timeout (idle_stop_minutes); counts
     *   down from the full timeout while data / signal arrives (it restarts
     *   with every frame), so show it only while `signal` is 0.
     * duration_remaining_s: the capture time limit of the current pass
     *   (max_duration_minutes), restarting with each pass. */
    double idle_stop_remaining_s;
    double duration_remaining_s;

    /* Appended fields, ABI-compatible. Frame error statistics. `frames`,
     * `frames_dropped` and frames_error are the TOTAL: since the capture
     * started, or since the session started (or the input was switched) while
     * not capturing. The clip_* ones are the same for the current output file:
     * they restart whenever a file is opened (capture start, scene split, new
     * pass); while not capturing they equal the total.
     * A frame is "with error" if any of these hit it:
     *   DV:     a DIF block missing/garbled (a lost sequence is zero-padded by
     *           the reassembler), a video block with a non-zero STA error /
     *           concealment status, an audio block carrying the error fill, a
     *           camera that re-encoded the whole frame (STA 14, Samsung quirk);
     *   both:   muted sound: digital silence on all channels for 20 ms to 5 s with
     *           sound on both sides, not where a recording starts. Counted once
     *           the sound is back, so up to 5 s late;
     *   HDV:    transport_error_indicator, a continuity gap, a missing PES /
     *           picture header; and any B / P picture that depends on a
     *           damaged I / P picture of the same GOP. Into HDV MOV / MKV
     *           instead the files' own count: every frame re-encoded (a
     *           damaged GOP, decoded with concealment and encoded again,
     *           including frames that repeat a neighbour for a lost picture)
     *           or played with its audio replaced by silence; it lags the
     *           picture count by a GOP or a repair;
     *   analog: up to half of its lines missed (taken from the frame
     *           before); a frame repeated whole is only dropped, see below.
     * HDV data lost in transit (the 1394 block count jumped) makes the picture it
     * fell into "with error" too.
     * frames_dropped: frames whose picture is lost. Two kinds:
     *   in the output (also in `frames`, and except analog in frames_error): DV frames
     *     with >= 90 % of their blocks missing (written zero-padded), analog repeated
     *     frames, HDV MOV / MKV frames that repeat a neighbour because their picture was lost;
     *   not in the output at all (so not in `frames`): DV frames lost in transit
     *     whole (estimated from the CIP DBC and the DIF block IDs, see
     *     marvin_dvunits.h; a frame that loses only some sequences, or only its
     *     first, comes out padded and counts as an error instead), DV units that
     *     cannot be parsed as a frame (frames_damaged), and HDV pictures lost
     *     after a format change because a file must start on a sequence header.
     * Raw HDV has no other dropped frames. Frames that arrive while a capture runs
     * but have no file to go to (between passes, during a rewind) are not counted
     * at all; frames the disk writer's queue refused are in write_dropped instead
     * (not in `frames`).
     * err_*_blocks: diagnostic only, running totals behind the verdicts (DV: video blocks with
     * STA != 0, audio blocks bad, blocks missing; analog: audio
     * packets replaced by silence (they add no frame with error); HDV: damaged
     * pictures in err_video_blocks, TEI + continuity gaps + sync losses + transit
     * losses in err_missing_blocks). Show the frame counts, not these. */
    uint64_t frames_error;
    uint64_t clip_frames;
    uint64_t clip_frames_error;
    uint64_t clip_frames_dropped;
    uint64_t err_video_blocks;
    uint64_t err_audio_blocks;
    uint64_t err_missing_blocks;

    /* Appended fields, ABI-compatible. Sizes and the time-left estimate.
     * bytes_written above is the CURRENT file (show total_bytes_written next to
     * the total frame counts, not this); clip_bytes_written is the same
     * value under a clearer name and total_bytes_written adds the files this
     * capture already finished (0 before the first capture; stays at the last
     * capture's total until the next one starts).
     * est_seconds_left (and disk_free_bytes) refer to the output volume;
     * hours left = est_seconds_left / 3600. It uses est_bytes_per_hour:
     * est_rate_source 0 = built-in nominal rate (DV and HDV 13 GB/h, analog AVI
     * computed from the picture size, FFV1 30 GB/h), 1 = FFV1 rate learned from
     * an earlier capture (settings key core.ffv1_bytes_per_hour, the average of
     * the last 10 minutes of that capture), 2 = measured on the running
     * capture over the last 10 minutes (once >= 60 s of data exist). */
    uint64_t clip_bytes_written;
    uint64_t total_bytes_written;
    double est_bytes_per_hour;
    int est_rate_source;

    /* Appended fields, ABI-compatible. Video format of what is arriving, for
     * every kind (width / height above): the frame rate as a fraction
     * (analog and DV: 25/1 or 30000/1001; HDV: from the stream's sequence
     * header, 0/0 until the first one is seen), whether it is interlaced
     * (analog and DV always; HDV as its sequence extension says, so 720p and
     * 1080p are progressive), and video_label, a short ready-made name so
     * every GUI shows the same: "PAL", "NTSC", "1080i25", "1080i29.97",
     * "720p50", "720p59.94" (HDV 720p is untested, no hardware). Empty while
     * there is no signal or the format is not known yet. */
    int video_fps_num, video_fps_den;
    int video_interlaced;
    char video_label[16];

    /* Appended fields, ABI-compatible. How the last capture of this session
     * ended (MARVIN_STOP_NONE until one has; cleared when a capture starts):
     * stop_captured_s is the length of what was captured (all passes, from
     * the frame count), stop_text the same ready-made sentence as the
     * MARVIN_EVT_CAPTURE_ENDED event. */
    marvin_stop_reason_t stop_reason;
    double stop_captured_s;
    char stop_text[MARVIN_TEXT_MAX];

    /* Appended. 1 if the last capture ended without a single video frame having been
     * written (e.g. an empty tape): whatever the reason, no output file was left
     * behind (a file is created by its first frame, never before). When the end was
     * not abnormal (marvin_stop_reason_abnormal), stop_text then says so instead of
     * "Capture finished: 0s captured." and MARVIN_EVT_NO_VIDEO was sent. Cleared
     * when a capture starts. */
    int stop_no_video;

    /* Appended. The running capture's own limits, however it was started (a GUI, a script, the
     * CLI), so every caller can show the countdowns and progress against them
     * (marvin_status_progress()): capture_idle_stop_s the no-signal timeout (idle_stop_minutes)
     * and capture_duration_s the per-pass time limit (max_duration_minutes), in seconds, 0 when
     * off; capture_with_deck 1 if the capture drives the deck (start_deck). Set from the
     * capture start until its files are finished (waiting to start, rewinding between passes
     * and STOPPING included), else all 0.
     * capture_files: the files this capture has put video into so far (the finished ones and
     * the open one); like total_bytes_written it stays at the last capture's count until the
     * next one starts. */
    int capture_with_deck;
    uint32_t capture_files;
    double capture_idle_stop_s;
    double capture_duration_s;

    /* Appended. Retry of bad sections (marvin_capture_opts_t.retry), the running capture's, or the
     * last one's once it ended (until the next starts):
     * retry_on 1 if the capture retries; retry_phase a marvin_retry_state_t; retry_held_s the
     * tape held in memory; retry_section_s the open / retried section's length and retry_bad its
     * bad frames (DV) / GOPs (HDV); retry_sections the sections retried, of which retry_fixed
     * came out clean, retry_partly better but not clean, retry_failed unchanged; retry_mended the
     * frames / GOPs a re-read made better; retry_rewinds the REW commands; retry_wind_speed the
     * deck's wind speed learned (x real time, 0 = not yet). marvin_format_retry_status() makes the
     * line to show. camera_name: "Vendor Model" from the camera's configuration ROM (the brand
     * from its company id where the ROM has no vendor name: "Sony" for a DSR deck), "" if it
     * has none or no camera answered. */
    int retry_on;
    int retry_phase;
    double retry_held_s;
    double retry_section_s;
    uint32_t retry_bad;
    uint64_t retry_sections;
    uint64_t retry_fixed;
    uint64_t retry_partly;
    uint64_t retry_failed;
    uint64_t retry_mended;
    uint64_t retry_rewinds;
    double retry_wind_speed;
    char camera_name[96];
    /* Appended. retry_whole_tape 1 while the capture holds the whole tape (WHOLE_TAPE);
     * retry_spool_bytes the size of the temporary file now. */
    int retry_whole_tape;
    uint64_t retry_spool_bytes;
    /* Appended. retry_searches: winds back done by reverse search (counted in retry_rewinds too);
     * retry_search_op the AV/C PLAY operand of the reverse search the camera takes (0x49-0x4F;
     * 0 = none found / not tried), retry_search_speed its learned speed (x real time, 0 = not
     * measured). */
    uint64_t retry_searches;
    unsigned retry_search_op;
    double retry_search_speed;
    /* Appended. Whether the deck ejects the cassette on command (MARVIN_DECK_CMD_EJECT): 1 yes, 0 no
     * (it answered NOT IMPLEMENTED: most camcorders eject only by hand), -1 not known yet (asked
     * once per camera with a SPECIFIC INQUIRY, which changes nothing on the deck). */
    int deck_can_eject;
    /* Appended. 1 once the deck left PLAY by itself after playing the tape forward for a moment:
     * it stopped, or rewound or searched back on its own, as camcorders do at the end of the
     * tape (or someone pressed stop on the camera). A transport command from this program (a
     * retry winding back, a script's --stop, a GUI button) starts it over at 0. A script's
     * tape-end condition; an "Automatic rewind & capture" (start_deck) ends with
     * MARVIN_STOP_END_OF_TAPE on it. */
    int deck_left_play;
    /* Appended. Analog: the buffer between the USB reads and the decoding (araw: the software
     * decoder) while a live stream runs: how full it is (percent), how far the decoding is behind
     * the unit (ms), and whether it keeps up: 0 yes, 1 behind (catching up after a stall, or
     * falling behind), 2 it cannot (a capture stops: MARVIN_STOP_DECODE_SLOW). All 0 otherwise. */
    int analog_buffer_percent;
    unsigned analog_buffer_lag_ms;
    int analog_behind;
    /* Appended. 1 once stream_kind says what arrives: the first frame (DV), GOP (HDV) or analog
     * picture of this input was seen. 0 before that (a new input, a capture waiting for its first
     * frame): stream_kind is then MARVIN_KIND_ANALOG (0) by default and means nothing. */
    int stream_kind_known;
    /* Appended. Analog: frames_unlocked the frames (in `frames`) that came while the video decoder
     * was unlocked: no signal on the input, tape snow, no sync between recordings, a new recording
     * rolling in. They are in the file as "While the sync is lost" says (marvin_analog_conceal_t
     * .unlocked: as the decoder made them by default, or black, or the frame before; the last ones
     * also count as dropped). clip_frames_unlocked the same for the current file. video_unlocked 1
     * while the latest frame was such a one. All 0 for DV / HDV. marvin_format_status_line() and
     * marvin_format_capture_summary() show them. */
    uint64_t frames_unlocked;
    uint64_t clip_frames_unlocked;
    int video_unlocked;
    /* Appended. Frame counters by cause (totals, like `frames`; marvin_format_frames_detail() shows them).
     * Analog, each frame has one cause:
     *   frames_unlocked             came while the decoder was unlocked, or did not come at all for a
     *                               frame period or more with nothing lost on the way (the signal
     *                               jumped or stopped); frames_unlocked_repeated of them show the
     *                               frame before (the REPEAT policy, no frame to pass through, or
     *                               more than half of it damaged), the rest passed through as the
     *                               decoder made them
     *   frames_lost_transfer        no frame for the slot, and data was lost on the way meanwhile (the
     *                               computer did not read in time): the frame before repeated. (DV / HDV: see
     *                               frames_lost_mended)
     *   frames_damaged              more than half of the frame's lines missed (not received, or flagged): repeated
     *   frames_error                up to half missed: those lines from the frame before
     *   frames_dropped              every repeated frame (the sum of the repeat causes above)
     *   audio_fill_samples          48 kHz samples filled in for audio lost on the way
     *   audio_long_gaps             audio gaps too long to fill (more than 0.68 s)
     *   source_speed                the source's speed against nominal (1.0) over the last 5 min, 0 = not known
     * DV / HDV: window_frames / window_frames_error the frames and frames with errors among the last
     * window_size (5 minutes of frames, 7500 PAL / 8991 NTSC; fewer at the start); window_valid 0
     * when the file counts its own errors (HDV MOV / MKV, DV to H.264 / HEVC): no window then.
     * counters_frozen 1 once a capture has ended: the totals stay that capture's (nothing more is
     * counted) until the next capture or input switch; capture_end_time its end (time(NULL)).
     * counters_age_s: seconds since the totals started (the capture start, the input switch). */
    uint64_t frames_unlocked_repeated;
    uint64_t frames_lost_transfer;
    uint64_t audio_fill_samples;
    uint64_t audio_long_gaps;
    double source_speed;
    uint64_t window_frames;
    uint64_t window_frames_error;
    uint32_t window_size;
    int window_valid;
    int counters_frozen;
    double counters_age_s;
    int64_t capture_end_time;
    /* Appended. The device buffer over the last 5 minutes of frames (marvin_get_device_buffers() .total:
     * analog the FPGA's record FIFO, DV / HDV the FPGA's stream FIFO and the FW3226's receive FIFO
     * together): its peak and average fill, percent; -1 not known (no stream, an image without the fill
     * in its packet headers). marvin_format_frames_detail() shows them. */
    int device_buffer_peak;
    int device_buffer_avg;
    /* Appended. Whether the deck has slow motion (AV/C PLAY slow-fwd-1, for
     * marvin_capture_opts_t.slow_play): 1 yes, 0 no, -1 not known yet (asked once per camera, like
     * deck_can_eject). */
    int deck_slow_play;
    /* Appended. The playback speeds (marvin_deck_speed_label()) the deck does not have: bit i set once it
     * answered NOT IMPLEMENTED for speed i (asked once per camera, like deck_can_eject). A speed not
     * asked yet, or without a clear answer, has no bit, nor has normal speed. For marvin_deck_speed_allowed(). */
    uint32_t deck_speed_missing;
    /* Appended. DV / HDV: which kind of error the frames with errors have (frames_error,
     * clip_frames_error, window_frames_error above); a frame with both is in both, and each is in at
     * least one. Analog: 0.
     *   DV   audio: an audio block missing, carrying the error code, muted sound; video: everything else (a
     *        video block with an STA error or concealment, a missing block of any other kind)
     *   HDV  audio: a continuity gap, transport error or bad sync byte on the audio PID, muted sound; video: everything
     *        else (the picture's own damage or that of a picture it depends on, data lost in transit, damage on
     *        PAT / PMT / AUX). HDV MOV / MKV: re-encoded frames, frames whose audio is silence instead */
    uint64_t frames_error_video;
    uint64_t frames_error_audio;
    uint64_t clip_frames_error_video;
    uint64_t clip_frames_error_audio;
    uint64_t window_frames_error_video;
    uint64_t window_frames_error_audio;
    /* Appended. What the running capture (or the last one, until the next starts) is called: its
     * title (marvin_capture_opts_t.title), else its file name without the extension; "" before the first
     * capture and for an untitled one to stdout. For marvin_format_capture_notification(). */
    char capture_title[MARVIN_TEXT_MAX];
    /* Appended. 1 while the totals count since marvin_reset_counters() (counters_age_s: how long). */
    int counters_reset;
    /* Appended. The slow play a capture plays the tape in (a slow re-read, or the whole tape):
     * deck_slow_state a marvin_slow_state_t; deck_slow_mode its number as in the speed menu ("Slow
     * play 2" = 2), 0 none; deck_slow_speed its measured speed (0.33 ...), 0 not known yet. */
    int deck_slow_state;
    int deck_slow_mode;
    double deck_slow_speed;
    /* Appended. DV: the DIF blocks that arrived and the bad ones of them (video: an STA error or
     * concealment; audio: the error code) by the drum head that read them,
     * [0 video, 1 audio][0 head A, 1 head B]: head A read the even tracks (DIF sequences), head B the odd
     * ones; which of the two is which the data does not say. Bad in % of the blocks: much more on one head
     * than on the other means a worn or dirty head, in the deck or in what recorded the tape. Blocks lost
     * on the way are in neither. Totals like `frames`; clip_* the current file. HDV and analog: 0. */
    uint64_t head_blocks[2][2];
    uint64_t head_bad[2][2];
    uint64_t clip_head_blocks[2][2];
    uint64_t clip_head_bad[2][2];
    /* Appended. Bytes per second read from the unit over USB, the average of the last 5 minutes (all it
     * sends, headers included); -1 not known (no stream yet). */
    double usb_bytes_per_s;
    /* Appended. The open unit's name as in the device list ("Pinnacle 500-USB"); "" for a replay. */
    char device_name[MARVIN_NAME_MAX];
    /* Appended. The last file the last capture saved, whole path: from the capture's end until the next
     * capture, an input switch or marvin_reset_counters(). "" when it saved none (or wrote to standard
     * output). For "Show in folder"; marvin_format_saved_file() is its text. */
    char saved_file[MARVIN_PATH_MAX];
    /* Appended. DV / HDV: frames data was lost of between the deck and the computer (USB or FireWire). frames_lost_transfer
     * (above) those still missing (DV: in frames_dropped; HDV: the damaged pictures, in frames_error), frames_lost_mended
     * those a retry read again: they are in the file, and in none of the counts of bad frames. frames_lost_retry 1 when
     * a retry has run in this capture, so that what is still missing is what it could not get. */
    uint64_t frames_lost_mended;
    int frames_lost_retry;
    /* Appended. Of frames_dropped: frames of an HDV MOV / MKV (or DV to H.264 / HEVC) that repeat a neighbour because
     * their own picture could not be decoded, as in a dropout of the tape. */
    uint64_t frames_repeated_lost;
    /* Appended. Retry: retry_missing the frames of the tape known to be missing from the output, because the deck could
     * not be brought back to them; retry_paused 1 when retry gave up for the rest of the capture, the deck not following,
     * 2 while it waits for new tape: nothing is written until then (both kept after the capture ends, until the next starts). */
    uint64_t retry_missing;
    int retry_paused;
    /* Appended. DV / HDV with rewind and retry on (the running capture's, else marvin_set_output_hint()'s options): what is
     * known about how this deck winds, a line for each kind ("Rewind 48.5x, lands within 6.1 s"), measured by retries and
     * kept in cameras.ini by the deck's GUID or model; "" for nothing. deck_learned_reset 1: marvin_reset_deck_learned() is
     * allowed now. marvin_format_deck_learned() makes the tooltip's text of them. */
    char deck_learned[MARVIN_TEXT_MAX];
    int deck_learned_reset;
    /* Appended. How fast the deck's slow play modes ("Slow play 1" ...) are, x real time (0.5): as measured while they played in a
     * capture, with rewind and retry on also in earlier ones; 0 not known, -1 the deck does not play slowly in it. For
     * marvin_format_deck_speed_label() and marvin_format_slow_speed_label(). */
    double deck_slow_speeds[7];
    /* Appended. DV: the speed the tape was recorded at, by the track numbers of its frames: 1 SP, 2 LP, 3 DVCAM; 0 not known (yet), HDV, no
     * signal. marvin_format_signal() shows it. */
    int dv_tape_speed;
    /* Appended. HDV with retry: frames in dropouts that no read got over. An MOV / MKV or a repaired .m2t has the picture next to them
     * instead (they are in frames_repeated_lost and frames_error then), a plain .m2t lacks them. */
    uint64_t retry_unread;
} marvin_status_snapshot_t;

/* Non-blocking. out->size is the caller's sizeof(): a caller built against an older, shorter
 * struct gets those fields only (0 means sizeof of this header's). MARVIN_ERR_ABI for a size
 * below 4. */
MARVIN_API marvin_status_t marvin_get_status(marvin_session_t *s, marvin_status_snapshot_t *out);

/* Non-blocking. The status as it stood when the last capture of this session ended (after its
 * files were closed): its totals, which marvin_get_status() no longer shows once the next capture
 * has begun (a script starts it at once). Same size rules as marvin_get_status(). MARVIN_ERR_STATE
 * until a capture has ended. */
MARVIN_API marvin_status_t marvin_get_capture_end_status(marvin_session_t *s, marvin_status_snapshot_t *out);

/* Ready-made text so every GUI shows the same thing. While capturing:
 * "REC <timecode> [deck]  scene 2  123.4 MB  60 s  err 0  missed 0" (and while a retry works on
 * a section, two spaces and marvin_format_retry_status()), all of it the
 * whole capture's (MB = total_bytes_written, frames since the capture started). Without a
 * signal "  (no signal 14s)" after the deck (seconds since the capture's start or its last
 * frame), analog with a signal but the decoder unlocked "  (sync lost)"; analog frames written
 * without sync (frames_unlocked) "  no sync 120" after the drops, once there are any. */
MARVIN_API void marvin_format_status_line(const marvin_status_snapshot_t *st, char *out, size_t cap);
/* Seconds as "5m30s" / "1h02m10s" / "45s" (rounded up), for the stop countdowns
 * (idle_stop_remaining_s, duration_remaining_s). */
MARVIN_API void marvin_format_remaining(double seconds, char *out, size_t cap);
/* The no-signal countdown for the box over the preview: "Stopping capture in 1m30s", and 1; "" and 0 while it does
 * not run. */
MARVIN_API int marvin_format_stop_countdown(const marvin_status_snapshot_t *st, char *out, size_t cap);
/* The line under the stop button the capture was started with: "Stopping in 1m30s, no signal" while that countdown
 * runs, else "Stopping in 12m30s" to the time limit ("Stopping capture and tape in ..." when the capture drives the
 * deck), and 1; "" and 0 without either. */
MARVIN_API int marvin_format_stop_line(const marvin_status_snapshot_t *st, char *out, size_t cap);
/* 1 if a capture that ended this way failed or lost something (device or
 * camera gone, disk full, write error, any error): show a dialog. 0 for the
 * user's own stop and for the limits and end of tape the user asked for. */
MARVIN_API int marvin_stop_reason_abnormal(marvin_stop_reason_t reason);

/* What a taskbar / dock progress indicator should show for a status snapshot,
 * so every GUI picks the same mode. idle_total_s / duration_total_s are the
 * running capture's no-signal timeout and per-pass time limit in seconds (0 =
 * off; the snapshot only carries what is left). *fraction (0..1, may be NULL)
 * is set for MARVIN_PROGRESS_NORMAL / PAUSED / ERROR, else 0.
 *   ERROR          session in the error state
 *   PREPARING      NORMAL with progress_percent, or INDETERMINATE if unmeasurable
 *   CAPTURING      no signal with a timeout: NORMAL, remaining / timeout (falls);
 *                  else a per-pass limit: NORMAL, elapsed / limit (rises);
 *                  else no signal: PAUSED (waiting for the signal);
 *                  else INDETERMINATE (running, end unknown)
 *                  disk_low (while writing, not an error): PAUSED (yellow) instead, with
 *                  the value of a bar mode kept (countdown / limit), else full
 *   REWINDING      PAUSED (between passes)
 *   STOPPING       INDETERMINATE
 *   otherwise      NONE */
typedef enum {
    MARVIN_PROGRESS_NONE = 0,
    MARVIN_PROGRESS_INDETERMINATE,
    MARVIN_PROGRESS_NORMAL,
    MARVIN_PROGRESS_PAUSED,
    MARVIN_PROGRESS_ERROR
} marvin_progress_mode_t;
MARVIN_API marvin_progress_mode_t marvin_status_progress(const marvin_status_snapshot_t *st, double idle_total_s,
                                                         double duration_total_s, double *fraction);
/* The main window's title: "[Capturing <timecode> - ]<device> - MarvinCapture"; device_name NULL
 * or "" (no unit selected): "[Capturing <timecode> - ]MarvinCapture". */
MARVIN_API void marvin_format_window_title(const marvin_status_snapshot_t *st, const char *device_name,
                                           char *out, size_t cap);

/* ---- events ----------------------------------------------------------- */

typedef enum {
    MARVIN_EVT_STATE = 0,   /* state changed: a = new marvin_state_t */
    MARVIN_EVT_FILE_OPENED, /* text = path */
    MARVIN_EVT_FILE_CLOSED, /* text = path, a = marvin_status_t of the finalise */
    MARVIN_EVT_SCENE,       /* a new scene started: a = scene number */
    MARVIN_EVT_RETRY,       /* the retry changed what it does: a = marvin_retry_state_t, text =
                               marvin_format_retry_status() (this value was PIN_EVT_PASS) */
    MARVIN_EVT_DECK,         /* a = marvin_deck_state_t */
    MARVIN_EVT_INPUT_FORMAT, /* signal / stream format changed; re-read the status */
    MARVIN_EVT_LOG,          /* a = level (0 debug .. 3 error), text = message. In a session's queue: a
                               message for the user, e.g. "This is an NTSC tape in a PAL camera. ..."
                               (2 = warning); show it where the user can dismiss it */
    MARVIN_EVT_ERROR,         /* a = marvin_status_t, text = message */
    MARVIN_EVT_DONE,          /* marvin_script_run finished: a = exit code (0 ok, see marvin_script_run), text = reason */
    MARVIN_EVT_DEVICES,       /* device list may have changed (this process's own view) */
    MARVIN_EVT_CAPTURE_ENDED, /* a capture ended (after its files were closed): a = marvin_stop_reason_t,
                               text = "Capture finished: 12m30s captured. ..." or, abnormal,
                               "Capture stopped with 12m30s captured, because ..." */
    MARVIN_EVT_STEP,        /* marvin_script_run: a step starts: a = step index, text = its description */
    MARVIN_EVT_NO_VIDEO,    /* a capture ended that was not abnormal but received no video at all (sent
                               right after MARVIN_EVT_CAPTURE_ENDED): a = marvin_stop_reason_t, text =
                               "No video received; nothing was captured to PATH." No file was
                               left. Appended. */
    MARVIN_EVT_MESSAGE,     /* marvin_script_run: a line of a step's report for the user (text), e.g.
                               one per mode of --list-play-modes. Appended. */
} marvin_event_kind_t;

typedef struct {
    uint32_t size;
    marvin_event_kind_t kind;
    int32_t a;
    char text[MARVIN_PATH_MAX];
} marvin_event_t;

/* Non-blocking. Returns 1 and fills *out if an event was pending, else 0.
 * The queue is bounded; if the caller falls behind, the oldest log events
 * are dropped first. s may be NULL for process-wide log events. */
MARVIN_API int marvin_poll_event(marvin_session_t *s, marvin_event_t *out);

/* The event as a line for the log file and the console: "Deck: Playing", "Session: capturing",
 * "File opened: PATH", "Capture ended: ...". Returns 1, or 0 (out "") for an event that needs no
 * line: MARVIN_EVT_NO_VIDEO, whose sentence MARVIN_EVT_CAPTURE_ENDED has just given. MARVIN_EVENT_LINE_MAX
 * bytes are enough. */
#define MARVIN_EVENT_LINE_MAX (MARVIN_PATH_MAX + 128)
MARVIN_API int marvin_format_event(const marvin_event_t *e, char *out, size_t cap);

/* Minimum level for MARVIN_EVT_LOG (default 1 = info). The log file (marvin_log_file_start()) gets
 * info and up, and debug lines too once this is 0. */
MARVIN_API void marvin_set_log_level(int level);

/* ---- diagnostics (a GUI that stops responding) -------------------------- */

/* Writes every core log line, as the thread that logs it writes it (so complete even while the
 * UI thread hangs), into a new file "<prefix>-YYYYMMDD-HHMMSS-<pid>.log" in dir; NULL or "" for
 * the system's temporary directory (Windows %TEMP%, macOS the per-user $TMPDIR; Android: pass
 * the app's cache directory), which the system cleans up. Files "<prefix>-*.log" there dated
 * more than 7 days ago are deleted first. prefix NULL: "MarvinCapture". The file's path goes
 * to path_out (may be NULL). MARVIN_OK, or MARVIN_ERR_IO if the file cannot be made. */
MARVIN_API marvin_status_t marvin_log_file_start(const char *dir, const char *prefix, char *path_out,
                                                 size_t cap);
/* A front end's own line for the file (one it prints to its console that is not a core log
 * line: an event, an exception); the time is put in front. Nothing without a file. */
MARVIN_API void marvin_log_file_write(const char *line);
/* Closes the file. */
MARVIN_API void marvin_log_file_stop(void);
/* The path of the file marvin_log_file_start() made (Windows: backslashes), for a GUI's "Open
 * current log file" / "Open log folder". MARVIN_OK; MARVIN_ERR_STATE (out "") when there is none (not
 * started, or stopped); MARVIN_ERR_ARG for no buffer or one too short. */
MARVIN_API marvin_status_t marvin_log_file_path(char *out, size_t cap);

/* Call with 1 from the UI thread's timer (every status tick): when the UI thread has not
 * called it for 3 s, the core logs so (warning), with the call into the core the UI thread is
 * in, and logs again when it is back. Calls a GUI makes from its UI thread that take 0.25 s or
 * more are logged when they return, and those still running after 2 s while they run. 0 stops
 * watching (before the window goes, or while the UI timer is stopped on purpose). */
MARVIN_API void marvin_ui_heartbeat(int alive);

/* ---- preview ------------------------------------------------------------ */

typedef enum {
    MARVIN_MATRIX_BT601 = 0,
    MARVIN_MATRIX_BT709,
} marvin_matrix_t;

typedef struct {
    uint32_t size;
    uint64_t seq;               /* rises with every new frame, across all sessions of the process:
                                 * a seq kept from a closed session never hides a new one's frames */
    int width, height;          /* luma plane */
    int chroma_shift_x;         /* chroma width = width >> shift (1 for 4:2:2/4:2:0, 2 for 4:1:1) */
    int chroma_shift_y;         /* chroma height = height >> shift (1 for 4:2:0) */
    const uint8_t *plane[3];    /* Y, Cb, Cr */
    int stride[3];
    marvin_matrix_t matrix;
    int full_range;             /* 0 = limited (16-235) */
    int dar_num, dar_den;       /* display aspect ratio, aspect override applied */
    int interlaced;
    int top_field_first;
    double present_time;        /* marvin_clock_now() time to show it at (jitter buffer) */
} marvin_frame_t;

/* The preview decodes on its own low-priority thread and never slows a
 * capture: if the renderer falls behind, frames are skipped.
 *
 * Pacing: each decoded frame gets a present_time on a smoothed grid at the
 * source frame rate, a few ms (more for a jittery source) after it was
 * decoded, so USB / decode jitter doesn't reach the screen. A renderer
 * that cares calls marvin_preview_lock_due() once per display refresh with
 * the time of the refresh it just saw, and presents whatever it gets; a
 * frame then appears on the first refresh at or after its present_time.
 * Audio monitoring (marvin_monitor_read()) is held back by the same delay. */

/* Blocks up to timeout_ms for a frame newer than after_seq. Returns 1 if
 * one is available, 0 on timeout, -1 if the session is closing. */
MARVIN_API int marvin_preview_wait(marvin_session_t *s, uint64_t after_seq, int timeout_ms);

/* Borrows the newest frame. Planes stay valid until marvin_preview_unlock();
 * hold them only long enough to upload. Returns MARVIN_ERR_STATE if none. */
MARVIN_API marvin_status_t marvin_preview_lock(marvin_session_t *s, marvin_frame_t *out);
MARVIN_API void marvin_preview_unlock(marvin_session_t *s);

/* Like marvin_preview_lock(), but borrows the newest frame whose present_time
 * is <= now, dropping older ones. MARVIN_ERR_STATE if none is due yet. */
MARVIN_API marvin_status_t marvin_preview_lock_due(marvin_session_t *s, double now, marvin_frame_t *out);

/* The earliest present_time of the frames waiting to be shown; returns 0
 * (and leaves *t alone) if there are none. Lets a renderer sleep instead of
 * waking every refresh. */
MARVIN_API int marvin_preview_next_time(marvin_session_t *s, double *t);

/* Seconds on the monotonic clock present_time is on. On Windows it is
 * QueryPerformanceCounter, so DXGI / DWM timestamps compare directly. On
 * macOS it is mach_absolute_time (CLOCK_UPTIME_RAW, which does not count
 * system sleep), the clock of CACurrentMediaTime() and CADisplayLink /
 * CVDisplayLink timestamps. Elsewhere CLOCK_MONOTONIC. */
MARVIN_API double marvin_clock_now(void);

/* Stop decoding while the preview isn't visible (window minimised etc.). */
MARVIN_API void marvin_preview_enable(marvin_session_t *s, int enabled);

/* Aspect override for the preview of whatever arrives (and what an analog capture's AUTO aspect
 * resolves to). The files take theirs from marvin_capture_opts_t (aspect, aspect_hdv). */
MARVIN_API void marvin_set_aspect(marvin_session_t *s, marvin_aspect_t aspect);

/* Letterbox helper: the largest rectangle with display aspect dar inside a
 * w x h surface, centred. */
MARVIN_API void marvin_fit_rect(int dar_num, int dar_den, int w, int h,
                                int *x, int *y, int *rw, int *rh);

/* Y'CbCr -> R'G'B' as a row-major 3x4 matrix (the fourth column is the
 * offset) that expects 0..1 normalised samples, for the preview shader. */
MARVIN_API void marvin_yuv_to_rgb_matrix(marvin_matrix_t m, int full_range, float out[12]);

/* ---- audio monitoring --------------------------------------------------- */

/* When enabled the core keeps a short ring of 48 kHz 16-bit stereo PCM of
 * what is being captured / previewed -- analog line-in, DV (extracted from
 * the DIF audio blocks) and HDV (the TS's MPEG-1 Layer II audio PID
 * decoded), all resampled to 48 kHz if the source wasn't already. The
 * GUI's audio output pulls from it, and is a dumb pump: the core keeps a
 * reserve of ~80 ms against jitter (plus the preview's jitter delay, see
 * marvin_preview_lock_due()), follows the sound card's clock by playing up to
 * 0.5 % faster or slower, and fades where the sound has to stop, start or
 * be cut (more than ~200 ms buffered). While enabled the preview's pictures
 * are shown 60 ms later, so sound and picture stay in step. */
MARVIN_API void marvin_monitor_enable(marvin_session_t *s, int enabled);

/* Interleaved stereo frames: fills all of out and returns max_frames, or
 * returns 0 (play silence) while there is no sound or the reserve is being
 * built up. The GUI needs no prebuffer of its own. */
MARVIN_API int marvin_monitor_read(marvin_session_t *s, int16_t *out, int max_frames);

/* Frames currently buffered beyond the preview's jitter delay. */
MARVIN_API int marvin_monitor_available(marvin_session_t *s);

/* ---- analog playout (to tape / a monitor) ---------------------------------- */

/* Plays a file (or stdin, or the image's colour bars) out of the unit's analog outputs (S-Video and
 * composite at once, with the audio out) on the aplay image: MovieBox Deluxe, 700-USB, 710-USB (models
 * with analog outputs; the 500 / 510 have none). The playout takes the unit for itself: close a session
 * on it first (marvin_close), or marvin_playout_start fails with MARVIN_ERR_BUSY. Everything runs on a thread of
 * the playout's own; marvin_playout_get_status says how it goes. MarvinPlayoutAnalog is its command line
 * (marvin_playout_parse_args). On hardware 2026-12-20 (700: a DV file, 0 underruns while playing;
 * docs/reference/fpga-aplay.md#video-line-coding). */

typedef struct marvin_playout marvin_playout_t;

typedef enum {
    MARVIN_PLAYOUT_FILE = 0,    /* path: a file, or "-" for stdin (a stream: NUT, Matroska, ...): the picture
                                   720 x 576 at 25 fps or 720 x 480 at 29.97 fps (what the analog and DV
                                   captures write; other sizes are refused, no scaling) */
    MARVIN_PLAYOUT_BARS,        /* the image's own 75 % colour bars with silence: no stream from the host */
} marvin_playout_source_t;

/* Every field's 0 is the default, so a zeroed struct (with size set) plays a file as it always did. */
typedef struct {
    uint32_t size;              /* sizeof(marvin_playout_opts_t) */
    marvin_playout_source_t source;
    char path[MARVIN_PATH_MAX]; /* MARVIN_PLAYOUT_FILE: UTF-8; "-" = stdin */
    marvin_std_t std;           /* MARVIN_STD_AUTO: from the picture's height (bars: PAL). PAL and PAL-N take
                                   576 lines; NTSC, NTSC-J, PAL-60 and NTSC 4.43 480; PAL-M (the ADV7179 has
                                   none) and SECAM are refused */
    double seconds;             /* > 0: stop after this long; 0: at the file's end (bars: until stopped) */
    int loop;                   /* a file (not stdin): from its start again at its end */
    double hold;                /* after the end keep the last frame up this many seconds (silence); < 0:
                                   until stopped; 0: the outputs go dark at the end */
    /* the video encoder (ADV7179; docs/reference/adv717x.md) */
    int output;                 /* 0 S-Video and composite, 1 composite only, 2 S-Video only (the others'
                                   DACs powered down) */
    int pedestal;               /* 0 the standard's (7.5 IRE for NTSC), 1 on, 2 off; 525-line standards only */
    int luma_filter;            /* 0 the standard's low-pass, else 1 + MR0 bits 4:2: 1 lp-ntsc, 2 lp-pal,
                                   3 notch-ntsc, 4 notch-pal, 5 ssaf, 6 cif, 7 qcif */
    int chroma_filter;          /* MR0 bits 7:5: 0 1.3 MHz, 1 0.65, 2 1.0, 3 2.0, 5 cif, 6 qcif */
    int luma_delay;             /* 0..3: Y later than C by 0, 74, 148, 222 ns */
    int mono;                   /* colour off (colour kill) */
    int no_burst;               /* no colour burst */
    int narrow_line;            /* 710 (NTSC) / 702 (PAL) active pixels per line instead of 720 */
    int black_zero;             /* pixel code 0 shows black */
    int active_video_filter;    /* sync edges kept in spec whatever the luma filter */
    int low_power;              /* DAC current -45 % */
    int sch_phase;              /* subcarrier phase 0..255 (1.41 degrees each) */
    int wss_on, wss;            /* PAL wide-screen signalling on line 23 (14 bits); 625-line only */
    int cgms_on, cgms;          /* NTSC CGMS-A on lines 20 / 283 (14 bits, the CRC by the encoder); 525-line only */
    /* the audio codec (AC'97) */
    int volume_steps;           /* line out attenuation in 1.5 dB steps, 0 (0 dB) to 31 (-46.5 dB) */
    int mute_audio;             /* line out muted */
    int field_order;            /* 0 the file's (unknown: top first for 576 lines, bottom first for 480),
                                   1 top field first, 2 bottom field first */
} marvin_playout_opts_t;

typedef enum {
    MARVIN_PLAYOUT_PREPARING = 0,  /* the unit, our firmware, the aplay image, the set-up */
    MARVIN_PLAYOUT_PLAYING,
    MARVIN_PLAYOUT_ENDED,       /* the file ended (or seconds, or stopped): the unit is let go */
    MARVIN_PLAYOUT_FAILED,      /* see error / error_text: the unit is let go */
} marvin_playout_state_t;

typedef struct {
    uint32_t size;              /* sizeof(marvin_playout_status_t) */
    marvin_playout_state_t state;
    marvin_status_t error;
    char error_text[MARVIN_TEXT_MAX];
    int ntsc;                   /* the raster: 525 lines (else 625) */
    double seconds;             /* played (frames made / frame rate; bars: the image's lines played) */
    uint64_t frames;            /* frames made (bars: played) */
    uint64_t frames_repeated;   /* the host could not keep up: the frame before again */
    uint64_t frames_black;
    uint64_t samples_silence;   /* audio the host had not ready: silence */
    uint64_t fpga_lines_played, fpga_underruns, fpga_late; /* the image's own counters */
    int64_t lead_lines;         /* lines the host is ahead of the image */
    uint64_t video_bytes_raw;   /* video bytes of the lines made, uncoded */
    uint64_t video_bytes_sent;  /* the same as sent: lossless line coding (always on; docs/reference/fpga-aplay.md#video-line-coding) */
    marvin_playout_source_t source;
    marvin_std_t std;           /* the standard played (once known) */
    int holding;                /* the file has ended: the last frame is held (marvin_playout_opts_t.hold) */
    unsigned loops;             /* times the file started again (loop) */
} marvin_playout_status_t;

/* Whether the unit (device_id as marvin_open's; NULL or "first": the first free unit that can play)
 * can play out: 1 yes, 0 no with the reason in why (no analog outputs, in use, ...). */
MARVIN_API int marvin_playout_available(const char *device_id, char *why, size_t why_cap);
/* Non-blocking: starts the playout's thread (state PREPARING, then PLAYING). MARVIN_ERR_ARG for bad
 * options (a file the playout cannot play is refused here with MARVIN_ERR_CODEC and its reason in the
 * status), MARVIN_ERR_NOT_FOUND / MARVIN_ERR_BUSY / MARVIN_ERR_UNSUPPORTED for the unit. */
MARVIN_API marvin_status_t marvin_playout_start(const char *device_id, const marvin_playout_opts_t *o, marvin_playout_t **out);
/* out->size must be set. */
MARVIN_API marvin_status_t marvin_playout_get_status(marvin_playout_t *p, marvin_playout_status_t *out);
/* Ends the playout (the outputs go dark), lets the unit go and frees p. Blocks up to ~2 s. Safe
 * with NULL. */
MARVIN_API void marvin_playout_stop(marvin_playout_t *p);
/* The status as one line for a status display / the CLI: "Preparing the playout", "PLAY  01:23
 * (2075 frames)  repeated 0  black 0  silence 0  underruns 0  late 0  lead 1234 lines", "Playout
 * ended: ...", "Playout failed: ...". */
MARVIN_API void marvin_format_playout_status(const marvin_playout_status_t *st, char *out, size_t cap);
/* The MarvinPlayoutAnalog command line (UTF-8, without the program name):
 *   MarvinPlayoutAnalog [options] INPUT | --bars
 * -h / --help (or no arguments): help set; --version: version set (the rest is not looked at then).
 * MARVIN_ERR_ARG with a one-line message in err for a usage error. */
typedef struct {
    uint32_t size;                /* sizeof(marvin_playout_cmdline_t) */
    marvin_playout_opts_t opts;   /* size set */
    char device[MARVIN_PATH_MAX]; /* -d / --device ID ("" = the first unit with analog outputs) */
    char log_path[MARVIN_PATH_MAX];/* --log FILE ("" none) */
    int debug, quiet, help, version;
} marvin_playout_cmdline_t;
MARVIN_API marvin_status_t marvin_playout_parse_args(int argc, const char *const *argv, marvin_playout_cmdline_t *out,
                                                     char *err, size_t err_cap);
/* MarvinPlayoutAnalog's help text (static storage). */
MARVIN_API const char *marvin_playout_help(void);
/* MarvinPlayoutAnalog's exit code for a playout that has ended (cancelled: stopped by the user): 0 played,
 * 1 the input cannot be played (or bad options for it), 2 the unit failed, 130 cancelled. */
MARVIN_API int marvin_playout_exit_code(const marvin_playout_status_t *st, int cancelled);

/* ---- DV playout (to a camcorder / deck over FireWire) ----------------------- */

/* Plays a DV or HDV recording out of the unit's FireWire port on the dvout image (every model: 500,
 * 510, 700, 710, MovieBox Deluxe), as a virtual deck: the unit appears on the 1394 bus as an AV/C
 * tape recorder (oMPR / oPCR[0], FCP), the device that records (a camcorder or deck in DV-in mode, a
 * capture program) connects to it and sends PLAY / STOP / wind / search like to any deck. The file is
 * the "tape". The playout takes the unit for itself: close a session on it first (marvin_close), or
 * marvin_dvplay_start fails with MARVIN_ERR_BUSY. Everything runs on threads of the playout's own;
 * marvin_dvplay_get_status says how it goes.
 *
 * Behaviour: FCP answers batched (~63 ms, within the 100 ms AV/C budget); our node holds the root (cycle
 * master) so the stream runs whatever else is on the bus. A bus reset (a device plugged in or out) stops
 * the stream until the recorder connects again; the virtual deck keeps running meanwhile, like a real
 * deck whose tape keeps moving: the frames played during the interruption are not sent
 * (frames_skipped_resets). Measured on hardware: docs/reference/fpga-dv.md#the-dvout-image. */

typedef struct marvin_dvplay marvin_dvplay_t;

typedef struct {
    uint32_t size;              /* sizeof(marvin_dvplay_opts_t) */
    char path[MARVIN_PATH_MAX]; /* UTF-8: a raw DV file (.dv / .dif: what the DV capture's raw sink writes)
                                   or an HDV transport stream (.m2t / .ts); AVI / MOV are not read */
    double seconds;             /* > 0: end this long after the first PLAY; 0: when the file ends after a
                                   PLAY, or marvin_dvplay_stop */
    int play;                   /* 1: the virtual deck starts playing as soon as the stream runs (for a
                                   recorder that does not send PLAY); 0: it waits for the controller's PLAY */
    int channel;                /* 0: wait for the recorder to connect oPCR[0] (the normal case); 1..63: send
                                   at once on this channel (a local broadcast connection, for a recorder
                                   that only listens; 63 needs no IRM) */
} marvin_dvplay_opts_t;

typedef enum {
    MARVIN_DVPLAY_PREPARING = 0, /* the unit, our firmware, the dvout image, the 1394 link */
    MARVIN_DVPLAY_WAITING,       /* on the bus as a deck: no recorder has connected yet (or after a bus reset) */
    MARVIN_DVPLAY_PLAYING,       /* the stream runs (the deck may be stopped: then it sends no frames) */
    MARVIN_DVPLAY_ENDED,         /* the file ended (or seconds, or stopped): the unit is let go */
    MARVIN_DVPLAY_FAILED,        /* see error / error_text: the unit is let go */
} marvin_dvplay_state_t;

typedef struct {
    uint32_t size;              /* sizeof(marvin_dvplay_status_t) */
    marvin_dvplay_state_t state;
    marvin_status_t error;
    char error_text[MARVIN_TEXT_MAX]; /* FAILED: why; ENDED: what went wrong in the stream ("" when clean) */
    char deck[MARVIN_TEXT_MAX]; /* the deck: "PLAY  00:00:07:19  file 1/1 tape.dv  frames sent 194 ..." */
    uint64_t frames_sent;       /* frames put on the stream */
    int controller;             /* the recorder's node, -1 none yet */
    unsigned channel;           /* while playing */
    unsigned bus_resets;
    uint64_t frames_skipped_resets; /* played by the deck while a bus reset kept the stream off */
    uint64_t fcp_commands, fcp_over_budget;   /* AV/C commands answered; answers later than 100 ms */
    unsigned fcp_max_ms, fcp_avg_ms;
    uint64_t underruns;         /* cycles the unit sent empty because the host was late */
    uint64_t underruns_frames;  /* ... of them while frames were queued: frames were late on the bus */
} marvin_dvplay_status_t;

/* Non-blocking: checks the file (MARVIN_ERR_CODEC with the reason in the log when it is no DV / HDV
 * recording, MARVIN_ERR_IO when it cannot be read) and starts the playout's threads (state PREPARING,
 * then WAITING / PLAYING). MARVIN_ERR_ARG for bad options, MARVIN_ERR_NOT_FOUND / MARVIN_ERR_BUSY for the unit. */
MARVIN_API marvin_status_t marvin_dvplay_start(const char *device_id, const marvin_dvplay_opts_t *o, marvin_dvplay_t **out);
/* out->size must be set. */
MARVIN_API marvin_status_t marvin_dvplay_get_status(marvin_dvplay_t *p, marvin_dvplay_status_t *out);
/* Asks the playout to end and returns at once: the stream stops, the deck leaves the bus, the state goes
 * to ENDED (get_status shows the final counters); then marvin_dvplay_stop frees it. Safe with NULL. */
MARVIN_API void marvin_dvplay_request_stop(marvin_dvplay_t *p);
/* Ends the playout (the stream stops, the deck leaves the bus), lets the unit go and frees p. Blocks up
 * to ~3 s. Safe with NULL. */
MARVIN_API void marvin_dvplay_stop(marvin_dvplay_t *p);
/* The MarvinPlayoutDV command line (UTF-8, without the program name):
 *   MarvinPlayoutDV [-d ID] [--play] [--channel N] [--for DUR] [--log FILE] [--debug] FILE
 * -h / --help (or no arguments): help set; --version: version set (the rest is not looked at then).
 * MARVIN_ERR_ARG with a one-line message in err for a usage error. */
typedef struct {
    uint32_t size;                /* sizeof(marvin_dvplay_cmdline_t) */
    marvin_dvplay_opts_t opts;    /* size set, path = FILE */
    char device[MARVIN_PATH_MAX]; /* -d / --device ID ("" = the first unit) */
    char log_path[MARVIN_PATH_MAX];/* --log FILE ("" none) */
    int debug, help, version;
} marvin_dvplay_cmdline_t;
MARVIN_API marvin_status_t marvin_dvplay_parse_args(int argc, const char *const *argv, marvin_dvplay_cmdline_t *out,
                                                    char *err, size_t err_cap);
/* MarvinPlayoutDV's help text (static storage). */
MARVIN_API const char *marvin_dvplay_help(void);

/* One line for the user about the playout: "On FireWire as a deck: waiting for the recorder to connect
 * ...", "Playing on channel 63: PLAY 00:00:07:19 ...; AV/C answers max 71 ms", "Ended: 250 frames
 * sent", "Failed: ...". */
MARVIN_API void marvin_format_dvplay_status(const marvin_dvplay_status_t *st, char *out, size_t cap);
/* MarvinPlayoutDV's exit code for a playout that has ended (cancelled: stopped by the user): 0 played, 1 the file
 * cannot be played, 2 the unit failed, 4 the stream had a fault (error_text), 5 nothing was sent (no
 * recorder connected), 130 cancelled. */
MARVIN_API int marvin_dvplay_exit_code(const marvin_dvplay_status_t *st, int cancelled);

/* ---- playback of captured files ----------------------------------------- */

/* Plays the files a capture makes (DV raw / AVI / MOV, HDV TS / MOV / MKV, FFV1 MKV, uncompressed
 * YUY2 AVI) with the core's own decoders, for a platform whose media stack cannot (Android plays
 * neither DV nor MPEG-2 nor FFV1). No device or session is involved. The picture and sound come
 * out the way the live preview's do, so a GUI reuses its preview renderer and audio output:
 *
 *   - marvin_player_wait / lock_due / next_time / unlock   like marvin_preview_*: planar Y'CbCr frames
 *     (marvin_frame_t) with the time to show each at, on the marvin_clock_now() clock
 *   - marvin_player_audio_read                              like marvin_monitor_read: 48 kHz s16 stereo
 *
 * The player decodes on a thread of its own, a little ahead of the clock. The clock runs while
 * playing; a seek or play waits until the first picture is decoded before it starts, so the
 * picture never runs ahead of the sound. Without an audio output the clock still runs (the sound
 * is simply not read). H.264 / HEVC (the hardware-encoder formats) are not decoded: the platform's
 * own player plays those (marvin_media_info_t.playable says which to use). */

typedef struct marvin_player marvin_player_t;

typedef struct {
    uint32_t size;
    double duration;            /* seconds; 0 if the file does not say */
    int has_video, has_audio;
    int width, height;          /* coded picture size */
    int dar_num, dar_den;       /* display aspect ratio (4:3 if the file does not say) */
    double frame_rate;          /* frames per second; 0 if unknown */
    int interlaced;             /* the first picture is interlaced (best effort) */
    int audio_rate;             /* the stream's own rate (the player always gives 48 kHz) */
    int audio_channels;
    char container[32];         /* FFmpeg's short name: "dv", "avi", "mov,mp4,...", "matroska,webm" */
    char video_codec[32];       /* "dvvideo", "mpeg2video", "ffv1", "rawvideo", "h264", "" */
    char audio_codec[32];       /* "pcm_s16le", "mp2", "flac", "" */
    int playable;               /* marvin_player_open() can play it: every stream it has can be
                                 * decoded here (else use the platform's own player) */
} marvin_media_info_t;

/* Reads the file's header (a few KB to a few MB; no picture is decoded). MARVIN_ERR_IO if it cannot
 * be opened or is not a media file; the info of a file the core cannot decode has playable 0. */
MARVIN_API marvin_status_t marvin_media_probe(const char *utf8_path, marvin_media_info_t *out);

/* A still for a file list: the picture at 1 s (or half way into a shorter file), fitted into
 * max_w x max_h by its display aspect, as 0xAARRGGBB pixels (alpha 0xff) in argb[] row by row
 * (stride *out_w). argb must hold max_w * max_h values. MARVIN_ERR_CODEC if the video cannot be
 * decoded here, MARVIN_ERR_IO as for marvin_media_probe, MARVIN_ERR_ARG for sizes under 1 or over 4096. */
MARVIN_API marvin_status_t marvin_media_thumbnail(const char *utf8_path, int max_w, int max_h,
                                                  uint32_t *argb, int *out_w, int *out_h);

/* Opens the file paused at its start (the first picture is decoded and shown as soon as a
 * renderer looks). MARVIN_ERR_IO as for marvin_media_probe, MARVIN_ERR_CODEC if it is not playable. */
MARVIN_API marvin_status_t marvin_player_open(const char *utf8_path, marvin_player_t **out);

/* Stop the renderer and the audio output from calling in first (as with marvin_close()); p is gone
 * when this returns. Safe with NULL. */
MARVIN_API void marvin_player_close(marvin_player_t *p);

/* Non-blocking. play at the end of the file starts again from the beginning. */
MARVIN_API void marvin_player_play(marvin_player_t *p);
MARVIN_API void marvin_player_pause(marvin_player_t *p);

/* Non-blocking: goes to the picture at `seconds` (clamped to the file), playing on if it was
 * playing. A newer seek replaces one still in progress, so a slider can call it as it moves;
 * paused, each seek's picture is shown as soon as it is decoded. */
MARVIN_API void marvin_player_seek(marvin_player_t *p, double seconds);

typedef struct {
    uint32_t size;
    double position;            /* seconds; while seeking, where the seek goes */
    double duration;            /* as marvin_media_info_t, or the end once reached if longer */
    int playing;                /* the user's intent: 1 after play until pause or the end */
    int ended;                  /* reached the end (playing is 0 then) */
    int seeking;                /* a seek has not produced its picture yet */
    marvin_status_t error;      /* MARVIN_OK, or what stopped playback (read / decode failure) */
} marvin_player_status_t;

/* Cheap, non-blocking; call it from a UI timer for the position slider. out->size must be set. */
MARVIN_API marvin_status_t marvin_player_get_status(marvin_player_t *p, marvin_player_status_t *out);

/* As marvin_preview_wait(): up to timeout_ms for a frame newer than after_seq that can be shown
 * (paused, only a seek's picture can). 1 if there is one, 0 on timeout, -1 for NULL. */
MARVIN_API int marvin_player_wait(marvin_player_t *p, uint64_t after_seq, int timeout_ms);
/* As marvin_preview_lock_due(): the newest frame whose time has come at `now`, older ones dropped. */
MARVIN_API marvin_status_t marvin_player_lock_due(marvin_player_t *p, double now, marvin_frame_t *out);
MARVIN_API void marvin_player_unlock(marvin_player_t *p);
/* As marvin_preview_next_time(): 0 when nothing waiting can be shown (paused, or the end). */
MARVIN_API int marvin_player_next_time(marvin_player_t *p, double *t);

/* For the audio output's callback: fills out with max_frames interleaved 48 kHz stereo s16
 * frames (silence where there is no sound: paused, before the clock starts, a file without
 * audio) and returns max_frames. latency is how long the output takes to make the first of them
 * audible (seconds, 0 if unknown); the player keeps the sound within ~40 ms of the picture by
 * skipping or delaying samples. Never blocks for long (a short lock). */
MARVIN_API int marvin_player_audio_read(marvin_player_t *p, int16_t *out, int max_frames, double latency);

/* "1:05" or "1:02:03": a playback position or length (h:mm:ss when it or `total` is an hour or
 * more, so the position and the length of one file line up). Negative is 0. */
MARVIN_API void marvin_format_play_time(double seconds, double total, char *out, size_t cap);

/* ---- settings ----------------------------------------------------------- */

/* A small INI in the platform's config directory, shared by all front-ends.
 * Keys are "section.key". The file is re-read on every get and written
 * atomically on every set (under a process-wide lock), so concurrent threads don't lose
 * updates. A key the file cannot hold (a line break in the value, a key starting with ';' '#'
 * or '[', a section name of 64 or more characters) is MARVIN_ERR_ARG on set and on get.
 * get: MARVIN_ERR_IO if the file exists but cannot be read (out is ""); MARVIN_ERR_ARG with out
 * filled up to a character boundary if cap is too small for the value. */
MARVIN_API marvin_status_t marvin_settings_get(const char *key, char *out, size_t cap);
MARVIN_API marvin_status_t marvin_settings_set(const char *key, const char *value);

/* Per-device settings: builds the key "dev_<ID>.<key>" for a unit so each
 * device keeps its own independent set (GUI options, output paths, ...).
 * <ID> is the unit's GUID (marvin_device_info_t.serial) when known, else the
 * device id (sanitised; only stable while plugged into the same port). Pass
 * the serial and id fields of marvin_device_info_t; either may be "" but not both.
 * key NULL/"" returns just the prefix "dev_<ID>." to append keys to. Use the
 * result with marvin_settings_get/set. App-global settings (window geometry, last
 * used device) keep their plain keys. */
MARVIN_API marvin_status_t marvin_device_settings_key(const char *serial, const char *id, const char *key,
                                            char *out, size_t cap);

/* ---- command line: settings + actions (docs/cli.md) --------------------------- */

/* The command-line language shared by every front end (MarvinCaptureCLI, the
 * GUI): settings and actions, processed left to right, e.g.
 *     --rew --wait --play --capture tape01.avi --wait --rew --wait
 * The core parses it (marvin_script_parse), checks it as far as it can without a
 * device (unknown options, bad values, malformed timecodes, transport actions
 * on an analog input, ...), and runs it as a sequence of steps on a helper
 * thread (marvin_script_run). A "step" is one action: --rew --ff --play --pause
 * --stop --capture PATH --wait-any|--wait-all|--wait CONDS. Settings (--input, --std, --format,
 * ...) are not steps; they change what the steps after them do. */

typedef struct marvin_script marvin_script_t;

/* Parses argv (UTF-8, WITHOUT the program name). On success *out is a script to
 * free with marvin_script_free(). A usage error returns MARVIN_ERR_ARG with a one-line
 * message naming the offending argument in err. -h / --help anywhere, or no
 * arguments at all, give a script with marvin_script_help_requested() set (the
 * rest of the line is not looked at then). */
MARVIN_API marvin_status_t marvin_script_parse(int argc, const char *const *argv, marvin_script_t **out,
                                               char *err, size_t err_cap);
MARVIN_API void marvin_script_free(marvin_script_t *sc);  /* safe with NULL; a running script has its own copy */

/* The full help text (docs/cli.md), static storage. */
MARVIN_API const char *marvin_script_help(void);

MARVIN_API int marvin_script_help_requested(const marvin_script_t *sc);
/* --version / --list-devices anywhere: the front end prints its version / the device list and
 * does nothing else (the rest of the line is not looked at then). */
MARVIN_API int marvin_script_version_requested(const marvin_script_t *sc);
MARVIN_API int marvin_script_list_devices_requested(const marvin_script_t *sc);
/* -d / --device value (an id, a serial, "fd:<n>", or a file to replay; pass it to
 * marvin_open()), or NULL when none was given (= the first device). */
MARVIN_API const char *marvin_script_device(const marvin_script_t *sc);
/* --log FILE: the front end writes everything it prints into FILE too; NULL when none. */
MARVIN_API const char *marvin_script_log_path(const marvin_script_t *sc);
/* --debug was given: the front end sets the log level to 0 and prints the status
 * as one plain line per second. */
MARVIN_API int marvin_script_debug(const marvin_script_t *sc);
/* --exit-when-done was given: a GUI closes itself when the script ends (MARVIN_EVT_DONE),
 * with the exit code from the event. The CLI always exits and ignores it. */
MARVIN_API int marvin_script_exit_when_done(const marvin_script_t *sc);
/* Number of steps (actions). */
MARVIN_API int marvin_script_step_count(const marvin_script_t *sc);
/* 1 if running the script needs an open session (it has at least one step). */
MARVIN_API int marvin_script_needs_session(const marvin_script_t *sc);

/* The settings given before the first action (all of them if the script has no
 * actions), for a front end that shows them in its own controls. Set size to
 * sizeof() before the call. Controls are in the units of marvin_set_control(). */
typedef struct {
    uint32_t size;
    int has_input;          marvin_input_t input;
    int has_std;            marvin_std_t std;
    int has_format_analog;  marvin_format_t format_analog;
    int has_format_dv;      marvin_format_t format_dv;
    int has_format_hdv;     marvin_format_t format_hdv;
    int has_aspect;         marvin_aspect_t aspect;
    int has_split;          int split;
    int has_title;          char title[MARVIN_TEXT_MAX];
    int has_keep_raw;       int keep_raw;
    uint32_t controls_set;  /* bit (1 << marvin_control_t) per control that was given */
    int32_t control_brightness, control_contrast, control_saturation;
    int32_t control_hue, control_sharpness, control_audio_gain;
    /* Appended: --deinterlace, --quality, and the former --ffv1-compression (has_ffv1_compression
     * is always 0 now) (marvin_capture_opts_t's fields). A
     * caller compiled before them passes the old size and gets the old layout. */
    int has_deinterlace;    int deinterlace;
    int has_video_quality;  int video_quality;
    int has_ffv1_compression; int ffv1_compression;
    /* Appended: every control by marvin_control_t (those whose controls_set bit is set; the
     * decoder options have no field above). */
    int32_t controls[32];
    /* Appended: --pcm-audio, --timecode-track. */
    int has_pcm_audio;      int pcm_audio;
    int has_timecode_track; int timecode_track;
} marvin_script_settings_t;

MARVIN_API marvin_status_t marvin_script_settings(const marvin_script_t *sc, marvin_script_settings_t *out);

/* Runs the script on a helper thread (non-blocking; the script is copied). The
 * session must be open: the runner applies the input (marvin_set_input, if the
 * script names one or the session was never brought up; then waits for READY),
 * the analog standard and controls, and performs the steps in order.
 *   - MARVIN_EVT_STEP (a = step index, text = the step's description) as each step starts.
 *   - MARVIN_EVT_DONE at the end: a = the exit code (0 ok, 1 usage-type error found
 *     at run time, e.g. an existing file without --overwrite or --capture - which is
 *     not supported yet, 2 device or bring-up error, 3 deck error, 4 a capture ended
 *     abnormally, 5 a capture got no video at all (no file was left; the script
 *     still ran to its end, any more severe code wins), 130 cancelled);
 *     text = a one-line reason when a != 0.
 * Capture: a manual capture with the current settings; it is closed (and
 * finalised) by the next transport action, the next --capture or the end of the
 * script. Returns MARVIN_ERR_STATE if a script is already running in this session. */
MARVIN_API marvin_status_t marvin_script_run(marvin_session_t *s, const marvin_script_t *sc);

/* Ctrl-C: finalises an open capture, stops the tape if the script moved it, and
 * finishes with MARVIN_EVT_DONE a = 130. Non-blocking. MARVIN_ERR_STATE if no script is
 * running. */
MARVIN_API marvin_status_t marvin_script_cancel(marvin_session_t *s);

/* ---- ready-made texts and enable rules (the same in every GUI) ---------------------
 *
 * Everything below is logic a front end would otherwise have to copy: the strings
 * (UTF-8, English; "·" is U+00B7, "…" is U+2026) and which buttons are enabled when.
 * A front end keeps only widgets, layout and bindings. Text functions write a
 * NUL-terminated string into out (truncated to cap); 512 bytes hold any of
 * them, including the multi-line ones, except marvin_format_status_short(), which can carry a
 * file name (MARVIN_PATH_MAX + 128). Numbers use '.' as the
 * decimal separator and ',' as the thousands separator whatever the system locale. */

/* "123 B", "1.5 GB": B KB MB GB TB in 1024 steps, one decimal above bytes. */
MARVIN_API void marvin_format_bytes(uint64_t bytes, char *out, size_t cap);

/* "12 h left" (10 h and more: whole hours) / "2 h 05 min left" / "45 min left": truncated,
 * never negative. */
MARVIN_API void marvin_format_time_left(double seconds, char *out, size_t cap);

/* The number to put in marvin_capture_opts_t.first_number for a capture to `path` (the
 * output directory + base name, the extension optional): one higher than the highest
 * "<name>-<digits>.<ext>" file already in that directory (any extension, name matched
 * case-insensitively), so no format's earlier takes are overwritten. A trailing ".ext" of
 * the name is dropped if it is the extension of any output format. Returns 1 if the
 * directory doesn't exist or can't be read, or the name is empty. An empty directory
 * part means ".". */
MARVIN_API uint32_t marvin_next_file_number(const char *path);

/* Checks the file NAME the user typed, before the GUI combines it with the output folder:
 * returns 1 if usable, else 0 with the reason (UTF-8) in reason. Rejects what
 * marvin_check_output() reports for a bad name and also a name that reaches outside the chosen
 * folder: a '/' or '\\' in it, or a drive prefix such as "E:". marvin_check_output() only sees the
 * combined path and cannot tell the two parts apart. Show the reason as "Invalid file name". */
MARVIN_API int marvin_validate_output_name(const char *name, char *reason, size_t cap);

/* Checks that the combined output path and the title fit marvin_capture_opts_t.path
 * (MARVIN_PATH_MAX) and .title (MARVIN_TEXT_MAX) in UTF-8 bytes. The fixed fields would cut
 * a longer text silently, and the capture would then write somewhere other than the path
 * shown. Call it with the strings BEFORE they are copied into the options (a copy has
 * already lost the end). title may be NULL. Returns 1 if both fit, else 0 with the
 * reason in reason (may be NULL); show it as "Invalid file name". */
MARVIN_API int marvin_check_text_lengths(const char *path, const char *title, char *reason, size_t cap);

/* Deck state as shown in the status bar: "Stopped", "Playing", "Paused", "Fast forward",
 * "Rewinding", "Camera recording", "No tape", else "—" (an em dash). Static, never NULL. */
MARVIN_API const char *marvin_deck_state_name(marvin_deck_state_t s);

/* The deck state with the camera in front, as shown next to the Tape heading and in the status
 * bar: "Sony DCR-TRV900 — Stopped" (em dash). camera_name is the status snapshot's (may be NULL
 * or ""): without one it is marvin_deck_state_name(s); with one and no known state the name alone.
 * 128 bytes are enough. */
MARVIN_API void marvin_format_deck_state(marvin_deck_state_t s, const char *camera_name, char *out, size_t cap);

/* Tooltip of the deck status, always two lines: "Deck: Playing\n ", or while the deck has a command pending
 * (busy != 0; status snapshot deck_busy) "Deck: Playing\nWaiting for the deck to respond".
 * 80 bytes are enough. */
MARVIN_API void marvin_format_deck_tip(marvin_deck_state_t s, int busy, char *out, size_t cap);
/* What follows it in the tooltip, on lines of its own: "Deck performance parameters for error retry:", the status snapshot's
 * deck_learned and, when a click may reset them (marvin_reset_deck_learned(); the return value is 1 then), "Click to reset".
 * "" and 0 when nothing is known or rewind and retry is off. MARVIN_TEXT_MAX + 80 bytes are enough. */
MARVIN_API int marvin_format_deck_learned(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* Whether the deck button for cmd is enabled. Inputs are what the status snapshot
 * has (state, deck; deck_available = the input is DV/HDV with camera_present != 0,
 * i.e. false only when no camera answered on the bus). All commands need state READY
 * (never while capturing or finalising), a camera, and a deck that has a tape; then each
 * is disabled when the deck is already doing what it asks: PLAY while playing or
 * recording, PAUSE while paused, STOP while stopped, FF while fast-forwarding, REW
 * while rewinding. Cheap: call it per button per status tick. */
MARVIN_API int marvin_deck_cmd_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                       marvin_deck_cmd_t cmd);

/* The Eject button: shown only for a deck that can eject (can_eject = the status snapshot's
 * deck_can_eject == 1, deck_available as above); enabled like the other deck buttons (READY, a
 * tape in). Returns whether it is shown; *enabled (may be NULL) whether it can be pressed. */
MARVIN_API int marvin_deck_eject_button(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                        int can_eject, int *enabled);

/* The playback speed menu: whether its button is enabled (READY, a camera, a tape in, not recording),
 * and whether its item i is: the button's rule, and not a speed the deck said it does not have
 * (missing = the status snapshot's deck_speed_missing). */
MARVIN_API int marvin_deck_speed_button(marvin_state_t state, int deck_available, marvin_deck_state_t deck);
MARVIN_API int marvin_deck_speed_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                         uint32_t missing, int i);

/* The capture buttons. A button that starts a capture turns into the matching stop
 * button while one runs, so a GUI asks for the start action when state is READY or
 * the stop action when marvin_state_is_capturing() (the capture's own states):
 *   START_MANUAL  analog "Capture", DV/HDV "Manual capture": READY
 *   START_AUTO    DV/HDV "Automatic rewind & capture" (drives the deck): READY and a camera
 *   STOP          stop the capture, leave the tape: CAPTURING or REWINDING (not while
 *                 STOPPING, the file is already being finalised)
 *   STOP_TAPE     stop the capture and the tape: STOP, and a camera */
typedef enum {
    MARVIN_CAPTURE_START_MANUAL = 0,
    MARVIN_CAPTURE_START_AUTO,
    MARVIN_CAPTURE_STOP,
    MARVIN_CAPTURE_STOP_TAPE,
} marvin_capture_action_t;

MARVIN_API int marvin_capture_action_allowed(marvin_state_t state, int deck_available,
                                             marvin_capture_action_t action);
/* The DV/HDV capture buttons' tooltips: what the action does. Static. */
MARVIN_API const char *marvin_capture_action_help(marvin_capture_action_t action);

/* DV/HDV "Manual capture" (START_MANUAL, but it records what is already arriving and
 * never issues deck commands): enabled only in state READY with an incoming video signal
 * (signal = the status snapshot's signal != 0); the deck state does not matter. While a
 * capture runs the button is the Stop button and marvin_capture_action_allowed(STOP) applies
 * instead. marvin_manual_capture_block_text() is the tooltip for the disabled button:
 * "No incoming video signal", or "" when the signal does not block it. Static, never NULL. */
MARVIN_API int marvin_manual_capture_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                             int signal);
MARVIN_API const char *marvin_manual_capture_block_text(int deck_available, marvin_deck_state_t deck,
                                                        int signal);

/* 1 for CAPTURING, STOPPING and REWINDING: a capture is running (or ending), so the
 * options are locked and the stop buttons show instead of the start buttons. */
MARVIN_API int marvin_state_is_capturing(marvin_state_t state);

/* Session state: "Closed", "Preparing…", "Ready", "Capturing", "Finalizing…",
 * "Rewinding to the start", "Error". */
MARVIN_API void marvin_format_state(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* "Saved tape-0001.avi" / "Saved 3 files (last: tape-0003.avi)" (saved_file), and 1; "" and 0 without one. */
MARVIN_API int marvin_format_saved_file(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* The status bar's first line: while capturing the file name (no directory) and, while the
 * retry works on a section, marvin_format_retry_status() + "  ·  " in front of it (what does not fit is cut
 * at the end); a tape played slowly has "  ·  slow 2 (0.33x)" / "  ·  trying slow 2" after it; while READY
 * after a capture, until the next one: when it ended on its own or without video the core's stop_text and,
 * without video or a signal, what to do to see the picture ("... Rewind and press Play to see the
 * picture.", by the deck state now); then the saved file (marvin_format_saved_file(), alone after the user's
 * own stop); "Error: "
 * + the error text; "Preparing: " + detail; else marvin_format_state(). behind_hub = the open
 * device sits behind a USB hub (marvin_device_info_t.hub_depth > 0): READY then reads
 * "Ready (connection via USB hub detected, see readme)" and the function returns 1 (the
 * tooltip should then be marvin_usb_hub_hint()); else 0. */
MARVIN_API int marvin_format_status_short(const marvin_status_snapshot_t *st, int behind_hub,
                                          char *out, size_t cap);

/* The retry of bad sections in one line, "" when the capture does not retry and none did:
 *   holding:    "Errors found: keeping 8s to re-read, 5 bad frames" (HDV, which counts GOPs, just "5 bad")
 *               (whole tape: "Errors found: keeping 12m30s to re-read at the end, 5 bad frames")
 *   rewinding:  "Retry 1/3: rewinding 14s, 5 bad frames"
 *   forwarding: "Retry 1/3: winding forward, 5 bad frames"
 *   seeking:    "Retry 1/3: finding the section", and with slow play ", then slow 2 (0.33x)" (at normal
 *               speed until there) / " at slow 2 (0.33x)" / ", trying slow 2"
 *   re-reading: "Retry 2/3: re-reading 14s at slow 2 (0.33x), 5 bad frames left" / "... 14s, trying slow 2, ..."
 *               / "... 14s, 5 bad frames left" at normal speed
 *   otherwise:  "Retry: 4 sections, 3 mended, 1 partly" / "Retry: no damage so far"
 * and the multi-line tooltip marvin_format_retry_tooltip(): the counts, the learned wind speed,
 * the camera's name. */
MARVIN_API void marvin_format_retry_status(const marvin_status_snapshot_t *st, char *out, size_t cap);
MARVIN_API void marvin_format_retry_tooltip(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* What is arriving: "S-Video", "Composite", "HDV", "DV" or "DV/HDV" for the input, and with a
 * signal " · " + the format: DV/HDV the snapshot's video_label ("PAL", "1080i25"), for DV with the tape's
 * speed before it once it is known ("DV · SP · PAL", "DV · LP · NTSC", "DV · DVCAM · PAL"), analog
 * the decoder's standard (PAL, NTSC, PAL-M, PAL-N, PAL-60, NTSC-4.43, NTSC-J, SECAM). */
MARVIN_API void marvin_format_signal(const marvin_status_snapshot_t *st, char *out, size_t cap);
/* Its tooltip: "Receiving DV · PAL", "No signal from the camera or deck", "No signal on the S-Video input". */
MARVIN_API void marvin_format_signal_tip(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* The message box a GUI floats over its preview (black while there is no picture): whether to
 * show it (1) and its text. has_picture: 1 the preview drew a frame lately, 0 not, -1 not, because
 * drawing fails (a lost graphics device: with a signal the text then says so instead of "Waiting for
 * the picture..."); shown: the box was up at the previous call. Without a picture it always shows (why: the bring-up step, the error,
 * "No video signal on the composite input. Check ...", "No camera or deck signal.", "Waiting
 * for the picture..." while the signal is there; while a retry winds back, seeks or re-reads its
 * marvin_format_retry_status() line, as in the status bar); with a picture and a signal never. A picture
 * without a signal (the analog decoder free-runs and keeps sending dark, noisy frames): a box
 * that is up stays up, so a device or input switch does not make it flash away and back;
 * otherwise it comes after 1 s without a signal (idle_s), so a short dropout on a worn tape does
 * not make it come and go. The GUI adds the preparing progress and the stop countdown. Without
 * a session (st NULL) 1 and "" (the GUI has its own text: no device, opening, ...). The text does
 * not depend on shown, and on has_picture only for -1; out may be NULL (only whether to show it). */
MARVIN_API int marvin_preview_message(const marvin_status_snapshot_t *st, int has_picture, int shown,
                                      char *out, size_t cap);
/* What that box shows below its text, in a text element of its own: the last capture's counts
 * (marvin_format_frames_detail(), a MARVIN_FRAMES_DETAIL_MAX buffer), 1 when there is something to show. From a
 * capture's end, however it ended, while the device is ready and no video comes in; not once the
 * counters start over (the next capture, an input switch, marvin_reset_counters()). Else 0 and "". */
MARVIN_API int marvin_preview_capture_info(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* The status bar's frame counts (next to a frames icon or label), short ("999", "1.2k", "61.8k", "123k", "1.2M"):
 *   DV / HDV  "61.8k · 45 err · 0 missed" (missed = frames_dropped + write_dropped)
 *   analog    "61.8k · 18 missed" (frames_dropped + write_dropped: every frame lost, the one before
 *             shown again in its place; the damaged ones are in the tooltip)
 * marvin_format_frames_detail(): its multi-line tooltip, the same short counts. A heading "Since capture
 * start (41:12)" / "Since the input was selected (3m05s)" / "Since the counters were reset (12s)" /
 * "Last capture (ended 14:32, 41m12s long, 3 files)" (counters_frozen), and once there are frames a verdict:
 * ": no problems" / ": good" / ": some problems" / ": many problems" (the last two from more than 0.1 % and
 * 0.25 % of the frames bad, or 0.01 % and 0.025 % missed or not written; of at least 7500 frames). Then "45 of
 * 61.8k frames have errors (0.07 %), 12 in the last 5 min (0.2 %)" (the last 5 minutes DV / HDV only, while
 * counting) and the causes (marvin_status_snapshot_t "Frame counters by cause") in groups:
 *   DV / HDV  "Tape and deck": the frames with picture and with sound errors; DV: the data each drum head could
 *             not read (head_bad), a warning when they are more than 1 percentage point apart; frames without a
 *             picture of their own (frames_repeated_lost and other dropped ones that were not lost on the way)
 *   analog    "Signal": the frames without sync, the source speed (last 5 min); "Incomplete frames": those with
 *             lines missing
 *   both      "Computer and USB (<device>)": missed (above 0.01 % with a hint about sharing USB bandwidth) and
 *             not written frames, DV / HDV those a retry recovered, analog the sound lost, the device buffer (device_buffer_peak / _avg) and the
 *             data rate (usb_bytes_per_s), each when known
 *   DV / HDV  "This file" while a capture has one open whose counts are not the totals (after a scene cut)
 * A cause without frames is left out, a group without any says so in one line. Pass a MARVIN_FRAMES_DETAIL_MAX
 * buffer. */
#define MARVIN_FRAMES_DETAIL_MAX 2048
MARVIN_API void marvin_format_frames(const marvin_status_snapshot_t *st, char *out, size_t cap);
/* One line for the end of a capture: "Frames 1,234, with errors 2, missed 0; 1.5 GB in 2 files"
 * (total_bytes_written, capture_files; "nothing written" when no file got video); analog frames
 * written without sync (frames_unlocked) as ", without sync 120" after the drops, when any. */
MARVIN_API void marvin_format_capture_summary(const marvin_status_snapshot_t *st, char *out, size_t cap);
/* The desktop notification for a capture that ended; st from marvin_get_capture_end_status().
 *   normal end    "Capture for Holiday 1998 finished"
 *                 "41m12s · 8.9 GB in 2 files · 12 frames with errors, 3 missed" (or "no errors", or "good"
 *                 for few enough, as in marvin_format_frames_detail's heading),
 *                 and on a second line why it ended ("End of the tape", "Time limit reached", ...)
 *   abnormal end  "Capture for Holiday 1998 stopped" and stop_text
 *   no video      "Capture for Holiday 1998: no video received" and stop_text
 * Without a capture_title "Capture finished" etc. Pass 320 bytes for the title, 512 for the body. */
MARVIN_API void marvin_format_capture_notification(const marvin_status_snapshot_t *st, char *title, size_t title_cap,
                                                   char *body, size_t body_cap);
MARVIN_API void marvin_format_frames_detail(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* "1.5 GB (300.0 MB this file)": everything this capture wrote and the current file; one file: "1.5 GB". */
MARVIN_API void marvin_format_sizes(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* "· 20.0 GB free · 1 h 35 min left": the free space (only when known, disk_free_bytes
 * > 0) and the time left (only when est_seconds_left >= 0), else "". */
MARVIN_API void marvin_format_storage_free(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* Multi-line tooltip for the storage item: bytes written (capture, file), free space,
 * time left, and a warning when disk_low. */
MARVIN_API void marvin_format_storage_detail(const marvin_status_snapshot_t *st, char *out, size_t cap);

/* Device list. "Ready" = READY or OPEN_HERE. */

/* The name shown in device lists. */
MARVIN_API void marvin_device_display_name(const marvin_device_info_t *d, char *out, size_t cap);

/* Badge text: "Capturing" if capturing_here (this window records from it), else "Ready",
 * "Preparing…", "In use", "Driver missing", "Unsupported" or "Unknown". */
MARVIN_API void marvin_device_status_text(const marvin_device_info_t *d, int capturing_here,
                                          char *out, size_t cap);

/* Tooltip for a device that can't be picked ("In use by another window (pid 123)", ...).
 * Returns 0 and "" for one that can (READY, OPEN_HERE), else 1. MARVIN_DEV_NO_DRIVER is
 * also what a failed permission check on macOS / Linux reports, so its text depends on
 * the platform (Windows: the setup installs WinUSB; Linux: a udev rule; macOS: something
 * else holds the device). */
MARVIN_API int marvin_device_unavailable_reason(const marvin_device_info_t *d, char *out, size_t cap);

/* The sentence for a failed attempt to open such a device ("This device is in use by
 * another program (process 123)."), platform-specific like the above. Same return values. */
MARVIN_API int marvin_device_open_problem(const marvin_device_info_t *d, char *out, size_t cap);

/* The hint shown while marvin_enumerate() finds nothing; platform-specific. Static. */
MARVIN_API const char *marvin_no_devices_hint(void);

/* The short status while no session is open, from marvin_devices_list()'s return value:
 * -1 "Looking for devices...", 0 "No device connected", more "No device open". Static. */
MARVIN_API const char *marvin_devices_list_text(int count);

/* The unit a GUI opens while it has none open: at start-up, and when the device list changes
 * with nothing open. devs / n: the marvin_devices_list() entries. wanted: the command line's
 * --device (an id or a serial; NULL / "" = none; "first" = the first usable unit, the remembered
 * one is not looked at). remembered: the "gui.last_device" setting, as
 * marvin_device_remember_value() made it (NULL / "" = none). Returns the index to open, -1 none.
 * Rule: the wanted unit if listed and usable (READY / OPEN_HERE), else the remembered one if
 * listed and usable, else the first usable one. A different unit than the one asked for or used
 * last time is never taken silently: note (may be NULL) is then one or two sentences for the
 * user ("The device used last time (NV-GS17E) is not connected. Opened Pinnacle 510-USB
 * (MV890) instead."), else "". A remembered value this version does not write (a key of an older
 * version, a replay file) is ignored: forgotten without a word. */
MARVIN_API int marvin_device_pick_initial(const marvin_device_info_t *devs, int n, const char *wanted,
                                          const char *remembered, char *note, size_t note_cap);

/* What a GUI stores as "gui.last_device" after opening d: its serial when known, else its id;
 * "" for the replay device (nothing to store: keep the previous value). */
MARVIN_API void marvin_device_remember_value(const marvin_device_info_t *d, char *out, size_t cap);

/* ---- recent devices (Windows jump list, macOS Dock menu) ---- */

/* Puts d first in the stored list of recently opened units; a GUI calls it after opening d.
 * The replay device is not stored. */
MARVIN_API void marvin_device_recent_add(const marvin_device_info_t *d);

/* Entry index (0 = newest, at most 5 are kept) of that list: 1 and value (what to pass as
 * --device) and text ("name (label)", for the menu) filled; 0 past the end. 0 for every index
 * while fewer than two units are stored: show no menu section then. */
MARVIN_API int marvin_device_recent(int index, char *value, size_t value_cap, char *text, size_t text_cap);

/* The menu section's heading. Static. */
MARVIN_API const char *marvin_device_recent_heading(void);

/* The process that has the unit want (as --device takes it) open, to bring its window forward:
 * its pid, 0 when the unit is free, not connected or held by an unknown process. The pid may
 * be a program without a window (the CLI). Enumerates (marvin_enumerate()): waits for USB. */
MARVIN_API uint32_t marvin_device_holder_pid(const char *want);

/* Device labels: a name the user gives a unit on this computer ("Sony DSR-11", "Canon XL1"),
 * shown in device lists in place of its serial. Stored in the settings, per device
 * (marvin_device_settings_key(), key "label"), not on the device. serial and id are the
 * marvin_device_info_t fields; either may be "" but not both. */
#define MARVIN_DEVICE_LABEL_MAX 40  /* characters (code points); up to 4 bytes each in UTF-8 */

/* A device's serial (marvin_device_info_t.serial, the 16-hex 1394 GUID) as on its box label, the
 * one way every list, status text and log summary shows it. The label number has 18 decimal
 * digits, of which only the last 8 are in the GUID (its low word), so it shows as those
 * digits: GUID 00308D1203AD82FB, label 241000845161702907 -> "61702907". A GUID that is not
 * unique to the unit (FFFF01010909A4A4, the constant a MovieBox Deluxe reports when its ID EEPROM could not be read) gets " (not unique)"
 * after it. Anything else (e.g. "" or "REPLAY") is copied as is. -d / marvin_open() take it back
 * (the digits or the whole label number; also a unit's label, marvin_device_label_set()). */
MARVIN_API void marvin_format_serial(const char *serial, char *out, size_t cap);

/* The text shown after the device's name in lists: its label if it has one, else its serial as
 * marvin_format_serial() shows it, else its id. */
MARVIN_API void marvin_device_label(const char *serial, const char *id, char *out, size_t cap);

/* What a device without a label shows: the serial as marvin_format_serial() shows it, else the id.
 * Also what the relabel field starts with when there is no label. */
MARVIN_API void marvin_device_label_default(const char *serial, const char *id, char *out, size_t cap);

/* The label as it would be stored (marvin_device_label_set()): line breaks, tabs and other control
 * characters become spaces, runs of spaces one, both ends trimmed, invalid UTF-8 dropped, cut to
 * MARVIN_DEVICE_LABEL_MAX characters. A GUI can show it while the user types. */
MARVIN_API void marvin_device_label_clean(const char *label, char *out, size_t cap);

/* Stores the label (cleaned as above). "", only spaces, the default text
 * (marvin_device_label_default(), case ignored) or the 16-hex serial removes it, so the device shows its serial again.
 * MARVIN_ERR_ARG without serial and id, MARVIN_ERR_IO if the settings cannot be written. */
MARVIN_API marvin_status_t marvin_device_label_set(const char *serial, const char *id, const char *label);

/* The texts of the relabel dialog: its title ("Relabel device"), the explanation above the
 * field and the tooltip of the button beside it that puts the default text
 * (marvin_device_label_default()) back. Static. */
MARVIN_API const char *marvin_device_label_title(void);
MARVIN_API const char *marvin_device_label_help(void);
MARVIN_API const char *marvin_device_label_reset_help(void);

/* For a device opened from a file descriptor (marvin_open("fd:<n>"), Android): returns 1 and a
 * sentence for the user when its model cannot be driven that way yet, else 0 and "". d is
 * typically filled by marvin_usb_model(). Today that is the MovieBox Deluxe, which reappears as
 * a new USB device after the core loads its USB controller firmware. */
MARVIN_API int marvin_device_fd_problem(const marvin_device_info_t *d, char *out, size_t cap);

/* ---- update check ---------------------------------------------------------
 * The published VERSION file (JSON: "version", "release_notes", "download_url") is
 * fetched from the project's GitHub repository and compared with marvin_app_version().
 * The environment variable MARVIN_UPDATE_URL replaces the address (http(s) URL or a
 * local file path; empty turns the check off). */

#define MARVIN_UPDATE_NOTES_MAX 2048

typedef struct {
    uint32_t size;
    int32_t available;                   /* 1: `latest` is newer than `current` */
    char current[MARVIN_NAME_MAX];       /* marvin_app_version() */
    char latest[MARVIN_NAME_MAX];        /* the published version */
    char download_url[MARVIN_PATH_MAX];  /* where to get it (a web page) */
    char notes[MARVIN_UPDATE_NOTES_MAX]; /* release notes, plain text, may contain '
' */
} marvin_update_info_t;

/* The one-line notice for an available update: "MarvinCapture 1.1 is available (you
 * have 1.0)." "" when info->available is 0. */
MARVIN_API void marvin_format_update(const marvin_update_info_t *info, char *out, size_t cap);

/* The same check driven by the front end, for platforms where the core cannot download the file
 * (Android: no libcurl; the app fetches it with the platform's own HTTP client). All of the
 * decisions stay here: when to look, what the file says, what to remember.
 *
 *   1. if (marvin_update_due(now)) { url = marvin_update_url(); download it, give up silently on any
 *      failure; then marvin_update_check_json(...) }.
 *   2. whenever the user can see the notice (options panel): marvin_update_known().
 *
 * `now` is the current time in seconds since 1970 (UTC). The check runs at most once a week:
 * the time of the last successful one is kept in the settings (key update.last_check), so a
 * failed download is tried again at the next start. */

/* The address of the published VERSION file (http(s) URL). "" = the check is turned off
 * (MARVIN_UPDATE_URL set empty). Static string, never NULL. */
MARVIN_API const char *marvin_update_url(void);

/* 1 when the check is on and none succeeded in the last 7 days (or ever). */
MARVIN_API int marvin_update_due(int64_t now);

/* Takes the downloaded VERSION file (len bytes), compares it with marvin_app_version() and fills
 * *info (size set by the caller). On MARVIN_OK it remembers `now` as the last check and the
 * published version, download address and release notes (for marvin_update_known(), so the notice
 * stays up between checks). MARVIN_ERR_IO when the file is not a valid VERSION file: nothing is remembered, so the
 * next start tries again. */
MARVIN_API marvin_status_t marvin_update_check_json(const char *json, size_t len, int64_t now,
                                                    marvin_update_info_t *info);

/* The same, for platforms where the core downloads the file itself (Windows, macOS, Linux; the
 * CLI): blocking (network), call it off the UI thread. When marvin_update_due() it fetches the file
 * (timeout_ms bounds the fetch, 0 = 5000), evaluates it and remembers the result like
 * marvin_update_check_json(); otherwise, or when the fetch fails (silently; tried again at the next
 * start), it uses what was remembered, like marvin_update_known(). Returns 1 and fills *info
 * (size set by the caller) when a newer version is known, else 0. */
MARVIN_API int marvin_update_refresh(marvin_update_info_t *info, uint32_t timeout_ms);

/* 1 and *info filled (current, latest, download_url, notes, available = 1) when the
 * last check found a version newer than this one, else 0. Compared against the running version
 * each time, so the notice goes away by itself after the app was updated. No network. */
MARVIN_API int marvin_update_known(marvin_update_info_t *info);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_API_H */
