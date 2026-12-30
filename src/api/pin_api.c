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
 * marvin-core: the exported ABI (pin_api.h). Every function here is a
 * thin wrapper over src/engine (mostly pin_session.h) and the hardware-free
 * engine modules (pin_settings.h, pin_script.h) -- no logic of its own
 * beyond argument checking and translating between this library's frozen
 * public types and the engine's internal ones. See src/engine/pin_session.h
 * for what actually happens.
 */

#include "pin_api.h"
#include "../engine/pin_session.h"
#include "../engine/pin_session_priv.h" /* pin_session_push_event(NULL, ...) and s->preview */
#include "../engine/pin_deck.h"
#include "../engine/pin_deck_modes.h"
#include "../engine/pin_format_opts.h"
#include "../engine/pin_playback.h"
#include "../engine/pin_handover.h"
#include "../engine/pin_diag.h"
#include "../engine/pin_settings.h"
#include "../engine/pin_script.h"
#include "../engine/pin_stop.h"
#include "../engine/pin_ui_text.h"
#include "../engine/pin_controls.h"
#include "../engine/pin_swdec.h"
#include "../engine/pin_asrc_anacap.h"
#include "../engine/pin_aplayout.h"
#include "../engine/pin_dvplay.h"
#include "../engine/pin_update.h"
#include "../engine/pin_usb_topology.h"
#include "../engine/pin_devsel.h"
#include "../engine/pin_devbuf.h"
#include "../core/pin_host_perf.h"
#include "../core/pin_thread_boost.h"
#include "../core/pinnacle_enum.h"
#include "../core/pinnacle_lock.h"
#include "../core/pinnacle_model.h"
#include "../core/pinnacle_mode.h"
#include "../core/pin_log.h"
#include "../core/pin_str.h"
#include "../sinks/pin_hwenc.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h> /* offsetof */
#include <pthread.h>
#include <stdio.h>
#include <unistd.h> /* getpid (MinGW provides it too) */
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <strings.h> /* strcasecmp */

/* The calls a GUI makes from its UI thread are watched (pin_diag.h): a slow one is logged when
 * it returns, a stuck one while it runs. */
#define WATCHED(type, expr)                                                                       \
    do {                                                                                          \
        pin_diag_call_t cw_;                                                                      \
        pin_diag_call_enter(&cw_, __func__);                                                      \
        type r_ = (expr);                                                                         \
        pin_diag_call_leave(&cw_);                                                                \
        return r_;                                                                                \
    } while (0)
#define WATCHED_VOID(stmt)                                                                        \
    do {                                                                                          \
        pin_diag_call_t cw_;                                                                      \
        pin_diag_call_enter(&cw_, __func__);                                                      \
        stmt;                                                                                     \
        pin_diag_call_leave(&cw_);                                                                \
    } while (0)

/* ========================================================================
 * version / errors
 * ==================================================================== */

uint32_t pin_api_version(void) { return PIN_API_VERSION; }

const char *pin_version_string(void)
{
    return "marvin-core " PIN_APP_VERSION;
}

const char *pin_app_version(void) { return PIN_APP_VERSION; }

const char *pin_app_about(void)
{
    return "Open-source driver and capture app for the Pinnacle MovieBox USB boxes (500-USB, 510-USB, "
           "700-USB, 710-USB, MovieBox Deluxe): DV and HDV over FireWire, S-Video and composite. "
           "It runs on its own USB controller firmware and FPGA images.";
}

void pin_format_update(const pin_update_info_t *info, char *out, size_t cap)
{
    pin_update_format(info, out, cap);
}

#define UPDATE_KEY_LAST "update.last_check"
#define UPDATE_KEY_LATEST "update.latest"
#define UPDATE_KEY_URL "update.download_url"
#define UPDATE_KEY_NOTES "update.release_notes"   /* newlines as \n, see pin_update_notes_encode */
#define UPDATE_NOTES_LINE 3000   /* the settings file reads lines of up to 4096 bytes */

const char *pin_update_url(void) { return pin_update_address(); }

int pin_update_due(int64_t now)
{
    if (!pin_update_address()[0])
        return 0;
    char v[64] = "";
    pin_settings_get(UPDATE_KEY_LAST, v, sizeof(v));
    return pin_update_interval_elapsed((int64_t)strtoll(v, NULL, 10), now);
}

/* Remembers a successful check: the result first, the time last (a check counts only once its
 * result is kept). */
static int update_remember(const pin_update_info_t *info, int64_t now)
{
    char v[32];
    snprintf(v, sizeof(v), "%lld", (long long)now);
    char notes[UPDATE_NOTES_LINE];
    pin_update_notes_encode(info->notes, notes, sizeof(notes));
    char path[PIN_PATH_MAX];
    if (pin_settings_default_path(path, sizeof(path)) != 0)
        return -1;
    /* one load and one save, so a concurrent settings write cannot fall between the keys */
    const pin_settings_kv_t kv[] = {
        { UPDATE_KEY_LATEST, info->latest },
        { UPDATE_KEY_URL, info->download_url },
        { UPDATE_KEY_NOTES, notes },
        { UPDATE_KEY_LAST, v },
    };
    int rc = pin_settings_update(path, kv, sizeof(kv) / sizeof(kv[0]));
    if (rc != 0)
        pin_logf(PIN_LOG_WARN, "settings: could not remember the update check (%s)\n",
                 rc == PIN_SETTINGS_BAD_KEY ? "a value cannot be stored" : "the file cannot be written");
    return rc;
}

pin_status_t pin_update_check_json(const char *json, size_t len, int64_t now, pin_update_info_t *info)
{
    if (!json || !info)
        return PIN_ERR_ARG;
    if (info->size < sizeof(*info))
        return PIN_ERR_ABI;
    if (pin_update_from_json(json, len, PIN_APP_VERSION, info) != 0)
        return PIN_ERR_IO;
    update_remember(info, now);
    return PIN_OK;
}

int pin_update_refresh(pin_update_info_t *info, uint32_t timeout_ms)
{
    if (!info || info->size < sizeof(*info))
        return 0;
    int64_t now = (int64_t)time(NULL);
    if (pin_update_due(now)) {
        pin_update_info_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        fresh.size = sizeof(fresh);
        if (pin_update_net_check(&fresh, timeout_ms) == PIN_OK) {
            update_remember(&fresh, now);
            uint32_t size = info->size;
            memcpy(info, &fresh, sizeof(fresh));
            info->size = size;
            return info->available;
        }
    }
    return pin_update_known(info);
}

int pin_update_known(pin_update_info_t *info)
{
    if (!info || info->size < sizeof(*info))
        return 0;
    uint32_t size = info->size;
    memset(info, 0, sizeof(*info));
    info->size = size;
    snprintf(info->current, sizeof(info->current), "%s", PIN_APP_VERSION);
    pin_settings_get(UPDATE_KEY_LATEST, info->latest, sizeof(info->latest));
    pin_settings_get(UPDATE_KEY_URL, info->download_url, sizeof(info->download_url));
    char notes[UPDATE_NOTES_LINE] = "";
    pin_settings_get(UPDATE_KEY_NOTES, notes, sizeof(notes));
    pin_update_notes_decode(notes, info->notes, sizeof(info->notes));
    info->available = info->latest[0] && pin_update_compare(info->latest, info->current) > 0;
    return info->available;
}

const char *pin_error_text(pin_status_t s)
{
    switch (s) {
    case PIN_OK: return "";
    case PIN_ERR_ABI: return "The parts of MarvinCapture do not match. Install it again.";
    case PIN_ERR_ARG: return "One of the settings is not valid.";
    case PIN_ERR_STATE: return "This is not possible right now.";
    case PIN_ERR_NOT_FOUND: return "The device was not found. Check that it is plugged in.";
    case PIN_ERR_BUSY: return "Another program is using the device. Close it and try again.";
#ifdef _WIN32
    case PIN_ERR_NO_DRIVER: return "The device's driver is not installed. Run the MarvinCapture setup again.";
#else
    case PIN_ERR_NO_DRIVER: return "There is no driver for the device.";
#endif
    case PIN_ERR_USB: return "The USB connection to the device failed. Unplug the device and plug it back in.";
    case PIN_ERR_FIRMWARE: return "The device could not be started (firmware). Unplug it and plug it back in; "
                                  "if that does not help, install MarvinCapture again.";
    case PIN_ERR_NOT_READY: return "The device is not ready. Unplug it and plug it back in.";
    case PIN_ERR_NO_CAMERA: return "No camera or deck was found on the FireWire port.";
    case PIN_ERR_DECK: return "The camera or deck did not accept the command.";
    case PIN_ERR_IO: return "The file or folder could not be read or written.";
    case PIN_ERR_EXISTS: return "A file with this name already exists.";
    case PIN_ERR_DISK_FULL: return "The disk is full.";
    case PIN_ERR_CODEC: return "The file format or the video encoder failed.";
    case PIN_ERR_NOMEM: return "There is not enough memory.";
    case PIN_ERR_INTERNAL: return "Something went wrong inside MarvinCapture. The log file has the details.";
    case PIN_ERR_UNSUPPORTED: return "This is not available.";
    case PIN_ERR_UNPLUGGED: return "The device was disconnected.";
    }
    return "Unknown error.";
}

const char *pin_strerror(pin_status_t s)
{
    switch (s) {
    case PIN_OK: return "ok";
    case PIN_ERR_ABI: return "ABI/struct size mismatch";
    case PIN_ERR_ARG: return "invalid argument";
    case PIN_ERR_STATE: return "not allowed in the current state";
    case PIN_ERR_NOT_FOUND: return "device not found";
    case PIN_ERR_BUSY: return "device is in use by another process";
    case PIN_ERR_NO_DRIVER: return "no driver for the device (Windows: run the MarvinCapture setup again, it installs WinUSB)";
    case PIN_ERR_USB: return "USB error";
    case PIN_ERR_FIRMWARE: return "FPGA bitstream problem";
    case PIN_ERR_NOT_READY: return "the unit is not ready (replug it)";
    case PIN_ERR_NO_CAMERA: return "no camera/deck found on the 1394 bus";
    case PIN_ERR_DECK: return "deck command rejected or timed out";
    case PIN_ERR_IO: return "file system error";
    case PIN_ERR_EXISTS: return "output file already exists";
    case PIN_ERR_DISK_FULL: return "disk full";
    case PIN_ERR_CODEC: return "muxer/encoder error";
    case PIN_ERR_NOMEM: return "out of memory";
    case PIN_ERR_INTERNAL: return "internal error";
    case PIN_ERR_UNSUPPORTED: return "not available";
    case PIN_ERR_UNPLUGGED: return "the device was disconnected";
    }
    return "?";
}

pin_status_t pin_set_firmware_dir(const char *utf8_dir)
{
    return pin_session_set_firmware_dir(utf8_dir);
}

pin_status_t pin_set_app_dirs(const char *config_dir, const char *runtime_dir, const char *temp_dir)
{
    return pin_session_set_app_dirs(config_dir, runtime_dir, temp_dir);
}

/* ========================================================================
 * devices / enumeration
 * ==================================================================== */

/* The caller's array stride: its sizeof(pin_device_info_t) as compiled
 * (out[0].size), so a caller built before an appended field still gets its
 * own layout; 0 or anything below the oldest layout means ours. */
static size_t device_info_stride(const pin_device_info_t *out)
{
    size_t s = out->size;
    return s >= offsetof(pin_device_info_t, hub_depth) ? s : sizeof(pin_device_info_t);
}

/* Copies a filled entry into the caller's slot, no more than it has room for. */
static void device_info_store(pin_device_info_t *out, int index, size_t stride, pin_device_info_t *d)
{
    d->size = (uint32_t)stride;
    memcpy((char *)out + (size_t)index * stride, d, stride < sizeof(*d) ? stride : sizeof(*d));
}

const char *pin_usb_hub_hint(void) { return pin_usb_hub_hint_text(); }

int pin_device_table_text(const pin_device_info_t *devs, int n, int shown, char *out, size_t cap,
                          int *no_driver, int *behind_hub)
{
    if (!out || !cap)
        return 0;
    return pin_devsel_table_text(out, cap, devs, n, shown, -1, no_driver, behind_hub);
}

int pin_device_filter(pin_device_info_t *devs, int n, const char *device_id)
{
    return pin_devsel_filter(devs, n, device_id);
}

int pin_perf_check(void) { return pin_host_perf_check(); }
const char *pin_perf_text(int kind) { return pin_host_perf_text(kind); }
const char *pin_perf_fix(int kind) { return pin_host_perf_fix(kind); }

void pin_set_cpu_keep_busy(int mode)
{
    /* pin_keep_busy_t and the core's PIN_THREAD_KEEP_BUSY_* are the same numbers */
    pin_thread_set_keep_busy(mode);
}

pin_status_t pin_usb_model(uint16_t vid, uint16_t pid, pin_device_info_t *out)
{
    if (!out)
        return PIN_ERR_ARG;
    const pinnacle_model_t *m = vid == PINNACLE_VID ? pinnacle_model_lookup(pid) : NULL;
    if (!m)
        return PIN_ERR_NOT_FOUND;
    pin_device_info_t d;
    memset(&d, 0, sizeof(d));
    snprintf(d.name, sizeof(d.name), "%s", m->name);
    d.vid = vid;
    d.pid = pid;
    d.state = m->supported ? PIN_DEV_READY : PIN_DEV_UNSUPPORTED;
    d.hub_depth = -1;   /* not known for a device the core did not enumerate */
    device_info_store(out, 0, device_info_stride(out), &d);
    return PIN_OK;
}

/* A unit that gets its USB controller firmware from the host (MovieBox Deluxe) leaves the bus
 * for a few seconds during its own bring-up and comes back on the same port. Without this, a
 * GUI saw its open device vanish, closed the session (which only ends once the bring-up step
 * finishes) and opened the unit again at once, which hit the still-held lock: "in use by another
 * process". So while this process's session is still preparing such a unit, the last listing of
 * it stands in for it. A unit really unplugged then fails the bring-up, the session goes to
 * ERROR, the lock leaves PREPARING and the entry goes. */
static pthread_mutex_t g_last_enum_mtx = PTHREAD_MUTEX_INITIALIZER;
static pinnacle_enum_entry_t g_last_enum[16];
static int g_last_enum_n;

static int keep_reenumerating(pinnacle_enum_entry_t *entries, int total)
{
    pthread_mutex_lock(&g_last_enum_mtx);
    for (int i = 0; i < g_last_enum_n && total < 16; i++) {
        const pinnacle_enum_entry_t *prev = &g_last_enum[i];
        int present = 0;
        for (int j = 0; j < total && !present; j++)
            present = strcmp(entries[j].id, prev->id) == 0;
        const pinnacle_model_t *m = pinnacle_model_lookup(prev->pid);
        if (present || !m || m->fx2_board != PINNACLE_MODEL_FX2_DELUXE)
            continue;
        pinnacle_lock_info_t li;
        if (pinnacle_lock_query(prev->id, &li) == PINNACLE_OK && li.held &&
            li.owner_pid == (uint32_t)getpid() && li.state == PINNACLE_LOCK_PREPARING) {
            entries[total] = *prev;
            entries[total].state = PINNACLE_ENUM_IN_USE;
            entries[total].owner_pid = li.owner_pid;
            total++;
        }
    }
    memcpy(g_last_enum, entries, (size_t)total * sizeof(entries[0]));
    g_last_enum_n = total;
    pthread_mutex_unlock(&g_last_enum_mtx);
    return total;
}

int pin_enumerate(pin_device_info_t *out, int max)
{
    pinnacle_enum_entry_t entries[16];
    int n = pinnacle_enumerate(entries, 16);
    int total = keep_reenumerating(entries, n > 16 ? 16 : n);
    int written = 0;
    size_t stride = out && max > 0 ? device_info_stride(out) : sizeof(pin_device_info_t);
    if (!out)
        max = 0;

    for (int i = 0; i < total && written < max; i++) {
        pin_device_info_t dev_buf;
        pin_device_info_t *d = &dev_buf;
        pin_devsel_fill_info(&entries[i], d);
        device_info_store(out, written, stride, d);
        written++;
    }
    int total_out = total;

    /* Replay virtual device: PIN_REPLAY=<file>, or pin_set_replay_file(),
     * shows up as one extra "replay:<basename>" entry in state READY -- see
     * the plan's "Replay/virtual device". */
    const char *replay = getenv("PIN_REPLAY");
    char global_replay[PIN_PATH_MAX] = { 0 };
    if ((!replay || !replay[0]) && pin_session_get_replay_file(global_replay, sizeof(global_replay)) == 0)
        replay = global_replay;
    if (replay && replay[0]) {
        total_out++;
        if (written < max) {
            pin_device_info_t dev_buf;
            pin_device_info_t *d = &dev_buf;
            memset(d, 0, sizeof(*d));
            const char *base = strrchr(replay, '/');
            const char *base2 = strrchr(replay, '\\');
            if (base2 && (!base || base2 > base)) base = base2;
            base = base ? base + 1 : replay;
            /* Just the file name: the id field is short, and pin_open()
             * maps it back to the configured full path. */
            snprintf(d->id, sizeof(d->id), "replay:%.55s", base);
            snprintf(d->name, sizeof(d->name), "Replay: %.55s", base);
            strncpy(d->serial, "REPLAY", sizeof(d->serial) - 1);
            d->state = PIN_DEV_READY;
            d->hub_depth = -1;   /* a file, not a USB device */
            device_info_store(out, written, stride, d);
            written++;
        }
    }
    return total_out;
}

int pin_open_device_info(const char *device_id, pin_device_info_t *out)
{
    if (!out)
        return 0;
    pinnacle_enum_entry_t entries[16];
    int n;
    if (pin_devsel_is_explicit_id(device_id)) {
        n = pinnacle_enumerate_one(device_id, &entries[0]);   /* no other unit looked at */
    } else {
        n = pinnacle_enumerate(entries, 16);
        n = keep_reenumerating(entries, n > 16 ? 16 : n);
    }
    pin_device_info_t d;
    if (!pin_devsel_open_unit_info(entries, n, device_id, &d))
        return 0;
    device_info_store(out, 0, device_info_stride(out), &d);
    return 1;
}

void pin_set_replay_file(const char *path) { pin_session_set_replay_file(path); }

static int devices_list(pin_device_info_t *out, int max)
{
    pin_session_devices_set_lister(pin_enumerate);
    pin_device_info_t list[16];
    int total = pin_session_devices_list(list, 16);
    if (total < 0 || !out || max <= 0)
        return total;
    size_t stride = device_info_stride(out);
    int n = total < 16 ? total : 16;
    for (int i = 0; i < n && i < max; i++)
        device_info_store(out, i, stride, &list[i]);
    return total;
}

int pin_devices_list(pin_device_info_t *out, int max) { WATCHED(int, devices_list(out, max)); }

int pin_devices_wait(int timeout_ms)
{
    pin_session_devices_set_lister(pin_enumerate);
    return pin_session_devices_wait(timeout_ms);
}

void pin_devices_wake(void) { pin_session_devices_wake(); }

/* ========================================================================
 * sessions
 * ==================================================================== */

pin_status_t pin_open(const char *device_id, pin_session_t **out)
{
    WATCHED(pin_status_t, pin_session_open(device_id, out));
}

/* not watched: it blocks by design (the CLI's close, Android's close thread) */
void pin_close(pin_session_t *s) { pin_session_close(s); }
void pin_close_async(pin_session_t *s) { WATCHED_VOID(pin_session_close_async(s)); }
int pin_close_wait(int timeout_ms) { return pin_session_close_wait(timeout_ms); }

int pin_input_available(pin_input_t input, char *why, size_t why_cap)
{
    if (why && why_cap)
        why[0] = 0;
    if (input == PIN_INPUT_DV)
        return 1;
    if (input != PIN_INPUT_SVIDEO && input != PIN_INPUT_COMPOSITE) {
        if (why && why_cap)
            snprintf(why, why_cap, "no such input");
        return 0;
    }
    if (pin_session_analog_available())
        return 1;
    if (why && why_cap)
        snprintf(why, why_cap, "%s", pin_session_analog_unavailable_text());
    return 0;
}

int pin_capture_image_available(pin_capture_image_t image, char *why, size_t why_cap)
{
    if (why && why_cap)
        why[0] = 0;
    pinnacle_mode_t mode = image == PIN_CAPTURE_IMAGE_ACAP   ? PINNACLE_MODE_ACAP
                           : image == PIN_CAPTURE_IMAGE_ARAW ? PINNACLE_MODE_ARAW
                                                             : PINNACLE_MODE_NONE;
    /* the core's mode table holds the platform rule (pinnacle_mode_image: araw not on phones) */
    return pinnacle_mode_image(NULL, mode, why, why_cap) != NULL;
}

pin_status_t pin_get_analog_conceal(pin_session_t *s, pin_analog_conceal_t *out)
{
    WATCHED(pin_status_t, pin_session_get_analog_conceal(s, out));
}

pin_status_t pin_set_analog_conceal(pin_session_t *s, const pin_analog_conceal_t *p)
{
    WATCHED(pin_status_t, pin_session_set_analog_conceal(s, p));
}

void pin_analog_conceal_defaults(pin_analog_conceal_t *out)
{
    if (!out)
        return;
    pin_anacap_policy_t p;
    pin_anacap_policy_default(&p);
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->heavy_percent = (int)(p.heavy_frac * 100.0 + 0.5);
    out->light = (pin_conceal_t)p.light;
    out->heavy = (pin_conceal_t)p.heavy;
    out->missing = (pin_conceal_t)p.missing;
    out->novideo = (pin_conceal_t)p.novideo;
    out->unlocked = (pin_conceal_t)p.unlocked;
}

pin_status_t pin_get_analog_stats(pin_session_t *s, pin_analog_stats_t *out)
{
    WATCHED(pin_status_t, pin_session_get_analog_stats(s, out));
}

pin_status_t pin_get_device_buffers(pin_session_t *s, pin_device_buffers_t *out)
{
    WATCHED(pin_status_t, pin_session_get_device_buffers(s, out));
}

#ifndef MIDDOT
#define MIDDOT "\xc2\xb7"           /* U+00B7 */
#endif
static int devbuf_line(char *out, size_t cap, int n, const char *name, const pin_device_buffer_t *b, int since)
{
    if (n < 0 || (size_t)n >= cap)
        return n;
    char t[96] = "not measurable yet";
    if (b->known && b->peak_lo >= 0) {
        pin_devbuf_obs_t o;
        pin_devbuf_obs_none(&o);
        o.lo = b->peak_lo;
        o.hi = b->peak_hi;
        o.full = b->full;
        pin_devbuf_peak_text(&o, t, sizeof(t));
    } else if (b->known) {
        snprintf(t, sizeof(t), "%s", b->full ? "overflowed" : "");
    }
    if (b->known && b->peak >= 0) {
        size_t l = strlen(t);
        snprintf(t + l, sizeof(t) - l, "%s%d %% peak", l ? "; " : "", b->peak);
        l = strlen(t);
        if (b->average >= 0)
            snprintf(t + l, sizeof(t) - l, " " MIDDOT " %d %% average", b->average);
    }
    int k = snprintf(out + n, cap - (size_t)n, "\n%s: %s", name, t);
    if (k > 0 && since && b->known && b->since_start >= 0 && (size_t)(n + k) < cap)
        k += snprintf(out + n + k, cap - (size_t)(n + k), "; highest seen %d %%", b->since_start);
    return k < 0 ? n : n + k;
}

void pin_format_device_buffers(const pin_device_buffers_t *d, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    out[0] = 0;
    if (!d || !d->valid)
        return;
    int n = d->window_frames && d->frames_in_window < d->window_frames
                ? snprintf(out, cap, "Unit buffers, last 5 minutes (%u s so far):",
                           (unsigned)(d->frames_in_window * 300 / d->window_frames))
                : snprintf(out, cap, "Unit buffers, last 5 minutes:");
    if (d->total.known && d->total.peak >= 0)
        n = devbuf_line(out, cap, n, "Device buffer", &d->total, 0);
    if (d->dv) {
        n = devbuf_line(out, cap, n, "FPGA stream FIFO", &d->fpga_record, 0);
        n = devbuf_line(out, cap, n, "FireWire chip (FW3226) receive FIFO", &d->fw3226_ir, 0);
    } else {
        n = devbuf_line(out, cap, n, "FPGA record FIFO", &d->fpga_record, 0);
        n = devbuf_line(out, cap, n, "FPGA clock-crossing FIFO", &d->fpga_cdc, 1);
    }
    devbuf_line(out, cap, n, "USB chip (FX2) buffers", &d->fx2, 0);
}

int pin_playout_available(const char *device_id, char *why, size_t why_cap)
{
    return pin_aplayout_available(device_id, why, why_cap);
}

pin_status_t pin_playout_start(const char *device_id, const pin_playout_opts_t *o, pin_playout_t **out)
{
    WATCHED(pin_status_t, pin_aplayout_start(device_id, o, out));
}

pin_status_t pin_playout_get_status(pin_playout_t *p, pin_playout_status_t *out)
{
    return pin_aplayout_status(p, out);
}

void pin_playout_stop(pin_playout_t *p) { pin_aplayout_stop(p); }

pin_status_t pin_playout_parse_args(int argc, const char *const *argv, pin_playout_cmdline_t *out, char *err,
                                    size_t err_cap)
{
    return pin_aplayout_cmdline_parse(argc, argv, out, err, err_cap);
}

const char *pin_playout_help(void) { return pin_aplayout_help_text(); }

int pin_playout_exit_code(const pin_playout_status_t *st, int cancelled)
{
    return pin_aplayout_exit_code_of(st, cancelled);
}

pin_status_t pin_dvplay_start(const char *device_id, const pin_dvplay_opts_t *o, pin_dvplay_t **out)
{
    WATCHED(pin_status_t, pin_dvplay_engine_start(device_id, o, out));
}

pin_status_t pin_dvplay_get_status(pin_dvplay_t *p, pin_dvplay_status_t *out)
{
    return pin_dvplay_engine_status(p, out);
}

void pin_dvplay_request_stop(pin_dvplay_t *p) { pin_dvplay_engine_request_stop(p); }

void pin_dvplay_stop(pin_dvplay_t *p) { pin_dvplay_engine_stop(p); }

pin_status_t pin_dvplay_parse_args(int argc, const char *const *argv, pin_dvplay_cmdline_t *out, char *err,
                                   size_t err_cap)
{
    return pin_dvplay_cmdline_parse(argc, argv, out, err, err_cap);
}

const char *pin_dvplay_help(void) { return pin_dvplay_help_text(); }

void pin_format_dvplay_status(const pin_dvplay_status_t *st, char *out, size_t cap)
{
    pin_dvplay_format_status(st, out, cap);
}

int pin_dvplay_exit_code(const pin_dvplay_status_t *st, int cancelled)
{
    return pin_dvplay_exit_code_of(st, cancelled);
}

void pin_format_playout_status(const pin_playout_status_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    out[0] = 0;
    if (!st)
        return;
    long long t = st->seconds > 0 ? (long long)st->seconds : 0;
    char tm[32];
    if (t >= 3600)
        snprintf(tm, sizeof(tm), "%lld:%02lld:%02lld", t / 3600, t / 60 % 60, t % 60);
    else
        snprintf(tm, sizeof(tm), "%02lld:%02lld", t / 60, t % 60);
    /* the standard once known (else PAL / NTSC from the raster) */
    const char *std = st->std != PIN_STD_AUTO && (unsigned)st->std < PIN_STD_COUNT ? pin_aplayout_std_name(st->std)
                      : st->ntsc ? "NTSC" : "PAL";
    char counts[256];
    if (st->source == PIN_PLAYOUT_BARS)
        snprintf(counts, sizeof(counts), "colour bars %s; image: lines %llu", std,
                 (unsigned long long)st->fpga_lines_played);
    else
        snprintf(counts, sizeof(counts), "%llu frames %s, repeated %llu, black %llu, silence %llu samples; "
                 "image: lines %llu, underruns %llu, late %llu",
                 (unsigned long long)st->frames, std, (unsigned long long)st->frames_repeated,
                 (unsigned long long)st->frames_black, (unsigned long long)st->samples_silence,
                 (unsigned long long)st->fpga_lines_played, (unsigned long long)st->fpga_underruns,
                 (unsigned long long)st->fpga_late);
    char extra[64] = "";
    if (st->loops)
        snprintf(extra, sizeof(extra), "; looped %u time%s", st->loops, st->loops == 1 ? "" : "s");
    switch (st->state) {
    case PIN_PLAYOUT_PREPARING:
        snprintf(out, cap, "Preparing the playout");
        break;
    case PIN_PLAYOUT_PLAYING:
        if (st->source == PIN_PLAYOUT_BARS)
            snprintf(out, cap, "BARS  %s  %s", tm, counts);
        else
            snprintf(out, cap, "%s  %s  %s%s; lead %lld lines", st->holding ? "HOLD" : "PLAY", tm, counts, extra,
                     (long long)st->lead_lines);
        break;
    case PIN_PLAYOUT_ENDED:
        snprintf(out, cap, "Playout ended after %s: %s%s", tm, counts, extra);
        break;
    default:
        snprintf(out, cap, "Playout failed: %s", st->error_text[0] ? st->error_text : pin_strerror(st->error));
        pin_utf8_trim_end(out);
        break;
    }
}

pin_status_t pin_set_input(pin_session_t *s, pin_input_t input)
{
    WATCHED(pin_status_t, pin_session_set_input(s, input));
}

/* ========================================================================
 * analog controls
 * ==================================================================== */

const char *pin_std_name(pin_std_t std)
{
    static const char *names[PIN_STD_COUNT] = {
        "Auto", "PAL", "NTSC", "PAL-M", "PAL-N", "PAL-60", "NTSC 4.43", "NTSC-J", "SECAM",
    };
    return ((unsigned)std < PIN_STD_COUNT) ? names[std] : "?";
}

int pin_std_list(pin_std_t *out, int cap)
{
    static const pin_std_t list[] = {
        PIN_STD_AUTO, PIN_STD_PAL, PIN_STD_NTSC, PIN_STD_NTSC_443, PIN_STD_PAL_60,
        PIN_STD_SECAM, PIN_STD_PAL_M, PIN_STD_PAL_N, PIN_STD_NTSC_J,   /* the hardware decoder only */
    };
    int n = (int)(sizeof(list) / sizeof(list[0]));
    for (int i = 0; i < n && out && i < cap; i++)
        out[i] = list[i];
    return n;
}

static int decoder_does(int software, pin_std_t std)
{
    /* (pin_std_t = pinnacle_std_t + 1, 0 = Auto) */
    return !software || std == PIN_STD_AUTO || pin_asrc_raw_standard((int)std - 1);
}

int pin_format_std_item(pin_std_t std, int software, char *out, size_t cap)
{
    int ok = decoder_does(software, std);
    if (out && cap)
        snprintf(out, cap, "%s%s", pin_std_name(std), ok ? "" : " (not supported by s/w decoder)");
    return ok;
}

int pin_format_decoder_item(int decoder, pin_std_t std, char *out, size_t cap)
{
    int ok = decoder_does(decoder != 0, std);
    char name[64];
    pin_controls_value_text(PIN_CTL_DECODER, decoder, name, sizeof(name));
    if (out && cap)
        snprintf(out, cap, "%s%s", name, ok ? "" : " (selected standard not supported)");
    return ok;
}

pin_status_t pin_set_standard(pin_session_t *s, pin_std_t std)
{
    WATCHED(pin_status_t, pin_session_set_standard(s, std));
}

pin_status_t pin_get_control(pin_session_t *s, pin_control_t c, pin_control_info_t *out)
{
    WATCHED(pin_status_t, pin_session_get_control(s, c, out));
}

void pin_control_live_text(pin_session_t *s, pin_control_t c, char *out, size_t cap)
{
    pin_session_control_live_text(s, c, out, cap);
}

pin_status_t pin_set_control(pin_session_t *s, pin_control_t c, int32_t value)
{
    WATCHED(pin_status_t, pin_session_set_control(s, c, value));
}

pin_control_kind_t pin_control_kind(pin_control_t c) { return pin_controls_kind(c); }
int pin_control_linked(pin_control_t c, int32_t value, pin_control_t *ctl, int32_t *val, int cap)
{
    return pin_controls_linked(c, value, ctl, val, cap);
}

void pin_format_control_value(pin_control_t c, int32_t value, char *out, size_t cap)
{
    pin_controls_value_text(c, value, out, cap);
}

const char *pin_control_help(pin_control_t c, int software) { return pin_controls_help(c, software); }

const char *pin_control_label(pin_control_t c, int software) { return pin_controls_label(c, software); }

int pin_decoder_option_list(int software, pin_control_t *out, int cap)
{
    /* without the araw image (phones) there is no decoder choice: the hardware decoder's options */
    if (!pinnacle_mode_image(NULL, PINNACLE_MODE_ARAW, NULL, 0)) {
        pin_control_t all[PIN_CTL_COUNT];
        int n = pin_controls_option_list(0, all, PIN_CTL_COUNT), k = 0;
        for (int i = 0; i < n; i++)
            if (all[i] != PIN_CTL_DECODER) {
                if (out && k < cap)
                    out[k] = all[i];
                k++;
            }
        return k;
    }
    return pin_controls_option_list(software, out, cap);
}

const char *pin_control_group(pin_control_t c, int software) { return pin_controls_group(c, software); }

const char *pin_control_note(pin_control_t c) { return pin_controls_note(c); }

const char *pin_control_disabled_text(pin_control_t c) { return pin_controls_disabled_text(c); }

pin_status_t pin_control_defaults(pin_control_t c, pin_control_info_t *out)
{
    const pin_control_desc_t *d = pin_controls_desc(c);
    if (!d || !out || out->size < sizeof(*out)) return PIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    snprintf(out->label, sizeof(out->label), "%s", d->label);
    out->min = d->min;
    out->max = d->max;
    out->step = d->step;
    out->def = d->def;
    out->value = d->def;
    out->enabled = 1;
    return PIN_OK;
}

/* ========================================================================
 * deck
 * ==================================================================== */

pin_status_t pin_deck(pin_session_t *s, pin_deck_cmd_t cmd)
{
    WATCHED(pin_status_t, pin_session_deck(s, cmd));
}

static pin_status_t deck_send_mode(pin_session_t *s, uint8_t opcode, uint8_t operand)
{
    if (opcode != 0xc3 && opcode != 0xc4)
        return PIN_ERR_ARG;
    const uint8_t b[4] = { 0x00, 0x20, opcode, operand };
    WATCHED(pin_status_t, pin_session_deck_bytes(s, b, sizeof(b), 0, NULL));
}

int pin_deck_speed_count(void) { return pin_deck_speeds_count(); }
const char *pin_deck_speed_label(int i) { return pin_deck_speeds_label(i); }
int pin_deck_speed_starts_group(int i) { return pin_deck_speeds_starts_group(i); }

pin_status_t pin_deck_speed(pin_session_t *s, int i)
{
    int operand = pin_deck_speeds_operand(i);
    return operand < 0 ? PIN_ERR_ARG : deck_send_mode(s, 0xc3, (uint8_t)operand);
}

/* ========================================================================
 * formats
 * ==================================================================== */

/* sizeof(pin_format_info_t) before supports_aspect, and before scene_split_forced was appended. */
#define FORMAT_INFO_SIZE_V1 offsetof(pin_format_info_t, supports_aspect)
#define FORMAT_INFO_SIZE_V2 offsetof(pin_format_info_t, scene_split_forced)

/* The caller's entry size: an older caller's known size, else (0 or garbage too) ours. */
static size_t format_info_stride(const pin_format_info_t *out)
{
    if (out->size == FORMAT_INFO_SIZE_V1 || out->size == FORMAT_INFO_SIZE_V2)
        return out->size;
    return sizeof(*out);
}

int pin_formats(pin_kind_t kind, pin_format_info_t *out, int max)
{
    pin_format_info_t all[PIN_FMT_COUNT];
    int n = pin_session_formats(kind, all, PIN_FMT_COUNT);
    if (out && max > 0) {
        size_t stride = format_info_stride(out);
        for (int i = 0; i < n && i < max; i++) {
            all[i].size = (uint32_t)stride;
            memcpy((char *)out + (size_t)i * stride, &all[i], stride);
        }
    }
    return n;
}

pin_status_t pin_format_info(pin_format_t f, pin_format_info_t *out)
{
    if (!out)
        return PIN_ERR_ARG;
    pin_format_info_t fi;
    pin_status_t st = pin_session_format_info(f, &fi);
    if (st == PIN_OK) {
        size_t stride = format_info_stride(out);
        fi.size = (uint32_t)stride;
        memcpy(out, &fi, stride);
    }
    return st;
}

void pin_format_warning(pin_format_t f, char *out, size_t cap)
{
    pin_session_format_warning(f, out, cap);
}

void pin_format_title_help(pin_input_t input, pin_format_t format, pin_format_t format_hdv,
                           char *out, size_t cap)
{
    pin_session_format_title_help(input, format, format_hdv, out, cap);
}

void pin_format_kind_help(pin_kind_t kind, char *out, size_t cap)
{
    pin_session_format_kind_help(kind, out, cap);
}

void pin_format_scene_split_help(pin_format_t f, char *out, size_t cap)
{
    pin_session_format_scene_split_help(f, out, cap);
}

void pin_format_aspect_help(pin_format_t f, char *out, size_t cap)
{
    pin_session_format_aspect_help(f, out, cap);
}

int pin_encoders_probe(void)
{
    int m = pin_hwenc_probe();
    return ((m >> PIN_HWENC_H264) & 1 ? PIN_ENC_H264 : 0) | ((m >> PIN_HWENC_HEVC) & 1 ? PIN_ENC_HEVC : 0);
}

pin_status_t pin_format_options(pin_format_t f, pin_format_options_t *out)
{
    if (!out)
        return PIN_ERR_ARG;
    if (out->size != sizeof(*out))
        return PIN_ERR_ABI;
    return pin_fmt_options(f, out);
}

void pin_format_quality_hint(pin_format_t f, int video_quality, int deinterlace, int is_60hz,
                             char *out, size_t cap)
{
    pin_fmt_quality_hint(f, video_quality, deinterlace, is_60hz, out, cap);
}

/* ========================================================================
 * capture
 * ==================================================================== */

/* sizeof(pin_capture_opts_t) before the format settings were appended, and before aspect_hdv:
 * what a front end compiled against those headers passes (the Windows GUI sets size itself). */
#define CAPTURE_OPTS_SIZE_V3 offsetof(pin_capture_opts_t, deinterlace)
#define CAPTURE_OPTS_SIZE_V4 offsetof(pin_capture_opts_t, aspect_hdv)
#define CAPTURE_OPTS_SIZE_V5 offsetof(pin_capture_opts_t, retry_attempts)
#define CAPTURE_OPTS_SIZE_V6 offsetof(pin_capture_opts_t, retry_ignore_s)
#define CAPTURE_OPTS_SIZE_V7 offsetof(pin_capture_opts_t, slow_play)
#define CAPTURE_OPTS_SIZE_V8 offsetof(pin_capture_opts_t, retry_slow)
#define CAPTURE_OPTS_SIZE_V9 offsetof(pin_capture_opts_t, pcm_audio)

static void opts_full_defaults(pin_capture_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
#if defined(__ANDROID__)
    o->format_analog = PIN_FMT_ANALOG_FFV1_MKV;   /* the Android default, see the format table */
#else
    o->format_analog = PIN_FMT_ANALOG_AVI;
#endif
    o->format_dv = PIN_FMT_DV_RAW;
    o->format_hdv = PIN_FMT_HDV_TS;
    o->aspect = PIN_ASPECT_AUTO;
    o->retry = 0;
    o->retry_attempts = PIN_RETRY_ATTEMPTS_DEFAULT;
    o->retry_window_s = PIN_RETRY_WINDOW_DEFAULT;
    o->retry_trigger = PIN_RETRY_ON_ANY_DAMAGE;
    o->retry_preroll_s = PIN_RETRY_PREROLL_DEFAULT;
    o->retry_mode = PIN_RETRY_AUTO;
    o->retry_storage = PIN_RETRY_STORAGE_AUTO;
    o->retry_ignore_s = PIN_RETRY_IGNORE_DEFAULT;
    o->deinterlace = PIN_DEINTERLACE_DEFAULT;
    o->video_quality = PIN_QUALITY_DEFAULT;
    o->ffv1_compression = PIN_FFV1_DEFAULT;
    o->pcm_audio = -1;
    o->timecode_track = 1;
    o->aspect_hdv = PIN_ASPECT_AUTO;
}

/* How many bytes of the caller's struct are there: an older caller's known size, else (0 from
 * a zero-initialised struct, or garbage from an uninitialised one) the whole struct, as before
 * sizes were looked at. Only exact older sizes count, so stack garbage cannot shrink it. */
static size_t opts_caller_size(const pin_capture_opts_t *o)
{
    return o->size == CAPTURE_OPTS_SIZE_V3 || o->size == CAPTURE_OPTS_SIZE_V4 ||
                   o->size == CAPTURE_OPTS_SIZE_V5 || o->size == CAPTURE_OPTS_SIZE_V6 ||
                   o->size == CAPTURE_OPTS_SIZE_V7 || o->size == CAPTURE_OPTS_SIZE_V8 ||
                   o->size == CAPTURE_OPTS_SIZE_V9
               ? o->size
               : sizeof(*o);
}

void pin_capture_opts_defaults(pin_capture_opts_t *o)
{
    if (!o)
        return;
    size_t n = opts_caller_size(o);
    pin_capture_opts_t full;
    opts_full_defaults(&full);
    full.size = (uint32_t)n;
    memcpy(o, &full, n);
}

/* The caller's options as this library's struct: an older caller's fields over the defaults.
 * A caller from before aspect_hdv had one aspect for every file: HDV files keep getting it.
 * Not static: tests/engine/test_pin_platform_api.c checks it (not in pin_api.h). */
const pin_capture_opts_t *pin_capture_opts_import(const pin_capture_opts_t *o, pin_capture_opts_t *buf);
const pin_capture_opts_t *pin_capture_opts_import(const pin_capture_opts_t *o, pin_capture_opts_t *buf)
{
    if (!o)
        return NULL;
    size_t n = opts_caller_size(o);
    if (n == sizeof(*o))
        return o;
    opts_full_defaults(buf);
    memcpy(buf, o, n);
    buf->size = sizeof(*buf);
    if (n < CAPTURE_OPTS_SIZE_V5)
        buf->aspect_hdv = buf->aspect;
    return buf;
}

static int clamp_or_default(int v, int lo, int hi, int def)
{
    return v < lo || v > hi ? (v > hi ? hi : def) : v;
}

int pin_capture_opts_normalize(pin_capture_opts_t *o)
{
    if (!o)
        return 0;
    pin_capture_opts_t before = *o;
    o->retry = o->retry ? 1 : 0;
    o->retry_attempts = clamp_or_default(o->retry_attempts, 1, PIN_RETRY_ATTEMPTS_MAX,
                                         PIN_RETRY_ATTEMPTS_DEFAULT);
    /* 0: automatic */
    if (o->retry_window_s != 0)
        o->retry_window_s = clamp_or_default(o->retry_window_s, PIN_RETRY_WINDOW_MIN,
                                             PIN_RETRY_WINDOW_MAX, PIN_RETRY_WINDOW_DEFAULT);
    if (o->retry_trigger != PIN_RETRY_ON_UNCORRECTED)
        o->retry_trigger = PIN_RETRY_ON_ANY_DAMAGE;
    if (o->retry_preroll_s != 0)    /* 0: learned */
        o->retry_preroll_s = clamp_or_default(o->retry_preroll_s, 1, PIN_RETRY_PREROLL_MAX,
                                              PIN_RETRY_PREROLL_DEFAULT);
    if (o->retry_mode != PIN_RETRY_EACH_SECTION && o->retry_mode != PIN_RETRY_WHOLE_TAPE)
        o->retry_mode = PIN_RETRY_AUTO;
    if (o->retry_storage != PIN_RETRY_IN_FILE && o->retry_storage != PIN_RETRY_IN_MEMORY)
        o->retry_storage = PIN_RETRY_STORAGE_AUTO;
    if (o->retry_storage == PIN_RETRY_IN_MEMORY && o->retry_window_s > PIN_RETRY_WINDOW_MAX_RAM)
        o->retry_window_s = PIN_RETRY_WINDOW_MAX_RAM;
    o->retry_ignore_s = clamp_or_default(o->retry_ignore_s, 0, PIN_RETRY_IGNORE_MAX, PIN_RETRY_IGNORE_DEFAULT);
    if (o->retry_wind != PIN_RETRY_BACK_REWIND && o->retry_wind != PIN_RETRY_BACK_SEARCH)
        o->retry_wind = PIN_RETRY_BACK_AUTO;
    o->slow_play = o->slow_play ? 1 : 0;
    o->retry_slow = o->retry_slow && o->retry && !o->slow_play ? 1 : 0;
    if (pin_slow_speed_item(o->slow_play_speed) == 0)
        o->slow_play_speed = 0;
    o->pcm_audio = o->pcm_audio < 0 ? -1 : o->pcm_audio ? 1 : 0;
    o->timecode_track = o->timecode_track ? 1 : 0;
    return memcmp(&before, o, sizeof(*o)) != 0;
}

void pin_retry_setting_range(int which, int *min, int *max, int *def)
{
    int lo = 0, hi = 0, d = 0;
    switch (which) {
    case 0: lo = 1; hi = PIN_RETRY_ATTEMPTS_MAX; d = PIN_RETRY_ATTEMPTS_DEFAULT; break;
    case 1: lo = PIN_RETRY_WINDOW_MIN; hi = PIN_RETRY_WINDOW_MAX; d = PIN_RETRY_WINDOW_DEFAULT; break;
    case 2: lo = 1; hi = PIN_RETRY_PREROLL_MAX; d = PIN_RETRY_PREROLL_DEFAULT; break;
    case 8: lo = 0; hi = PIN_RETRY_IGNORE_MAX; d = PIN_RETRY_IGNORE_DEFAULT; break;
    default: break;
    }
    if (min) *min = lo;
    if (max) *max = hi;
    if (def) *def = d;
}

/* ---- error repair: the modes, and the speed for slow play ---------------- */

static const struct {
    const char *label, *text;
    int retries, slow, slow_tape;
} REPAIR[PIN_REPAIR_COUNT] = {
    { "Retry errors",
      "When the camera reads a section of the tape with errors, wind back, read the section again and keep the best of "
      "every read. Works with \"Automatic rewind & capture\" only.",
      1, 0, 0 },
    { "Retry errors, with slow play",
      "The tape plays at normal speed. When the camera reads a section of the tape with errors, wind back, read the "
      "section again in slow play and keep the best of every read: some decks read certain tapes better slowly. Takes "
      "longer per section with errors than normal retries, but much less time than playing the whole tape slowly. "
      "Works with \"Automatic rewind & capture\" only.",
      1, 1, 0 },
    { "Slow play whole tape",
      "Some decks read certain tapes better in slow play. The file still comes out at normal speed, picture and sound. "
      "Capturing takes 2 to 15 times as long, depending on the deck and the speed. \"Automatic rewind & capture\" "
      "plays the tape slowly by itself; for \"Manual capture\", choose a speed in the ... menu.",
      0, 1, 1 },
    { "Slow play whole tape, retry errors",
      "Plays the whole tape in slow play, and where the camera still reads a section with errors, winds back, reads the "
      "section again (slowly too) and keeps the best of every read. The file still comes out at normal speed, picture "
      "and sound. Capturing takes 2 to 15 times as long, plus the retries. Decks may not report every error in slow "
      "play; those are not retried. Works with \"Automatic rewind & capture\" only.",
      1, 1, 1 },
};

static int repair_ok(int mode)
{
    return mode >= 0 && mode < PIN_REPAIR_COUNT;
}

const char *pin_repair_mode_label(int mode) { return repair_ok(mode) ? REPAIR[mode].label : ""; }
const char *pin_repair_mode_text(pin_kind_t kind, int mode)
{
    if (kind == PIN_KIND_HDV && mode == PIN_REPAIR_RETRY) {
        static char hdv[768];
        snprintf(hdv, sizeof hdv, "%s Retry is the only option with HDV, switch to DV to see more options. To also re-encode the frames that "
                 "stay damaged, choose one of the formats that do (all but the raw transport stream).",
                 REPAIR[mode].text);
        return hdv;
    }
    return repair_ok(mode) ? REPAIR[mode].text : "";
}
int pin_repair_mode_retries(int mode) { return repair_ok(mode) && REPAIR[mode].retries; }
int pin_repair_mode_slow(int mode) { return repair_ok(mode) && REPAIR[mode].slow; }
int pin_repair_mode_slow_tape(int mode) { return repair_ok(mode) && REPAIR[mode].slow_tape; }

int pin_repair_mode_allowed(pin_kind_t kind, int mode, int deck_slow_play)
{
    if (!repair_ok(mode) || (kind != PIN_KIND_DV && kind != PIN_KIND_HDV))
        return 0;
    return !REPAIR[mode].slow || (kind == PIN_KIND_DV && deck_slow_play != 0);
}

int pin_repair_mode_effective(pin_kind_t kind, int mode, int deck_slow_play)
{
    return pin_repair_mode_allowed(kind, mode, deck_slow_play) ? mode : PIN_REPAIR_RETRY;
}

const char *pin_repair_mode_note(pin_kind_t kind, int deck_slow_play)
{
    if (kind == PIN_KIND_DV && deck_slow_play == 0)
        return "This deck has no slow play, so retrying errors at normal speed is the only option.";
    return "";
}

void pin_repair_apply(pin_capture_opts_t *o, pin_kind_t kind, int on, int mode, int speed, int deck_slow_play)
{
    if (!o)
        return;
    int m = on ? pin_repair_mode_effective(kind, mode, deck_slow_play) : -1;
    o->retry = pin_repair_mode_retries(m);
    o->slow_play = pin_repair_mode_slow_tape(m);
    o->retry_slow = pin_repair_mode_slow(m) && !o->slow_play;
    o->slow_play_speed = pin_repair_mode_slow(m) ? speed : 0;
}

int pin_slow_speed_count(void)
{
    return 1 + pin_deck_speeds_slow_count();
}

int pin_slow_speed_value(int item)
{
    return item > 0 && item < pin_slow_speed_count() ? pin_deck_speeds_slow_first() + item - 1 : 0;
}

int pin_slow_speed_item(int value)
{
    int item = value - pin_deck_speeds_slow_first() + 1;
    return item > 0 && item < pin_slow_speed_count() ? item : 0;
}

const char *pin_slow_speed_label(int item)
{
    return item == 0 ? "Auto" : pin_deck_speeds_label(item > 0 && item < pin_slow_speed_count()
                                                          ? pin_slow_speed_value(item) : -1);
}

int pin_slow_speed_allowed(int item, uint32_t missing)
{
    return item == 0 || (item > 0 && item < pin_slow_speed_count() && !(missing >> pin_slow_speed_value(item) & 1));
}

#define SLOW_SPEED_NOTES \
    "Note: the different speeds mean different things to different decks/cameras, and not all speeds will " \
    "actually work or be different.\n" \
    "Note: slow speed causes more tape and head wear, especially slow speeds such as 0.1x."

const char *pin_slow_speed_text(int item)
{
    return item == 0
        ? "Auto tries the deck's slow play speeds, fastest first, while it captures, and takes the one that reads "
          "the tape with the least errors, or the fastest of those that read it about equally well. This takes "
          "up to 90 seconds, once per session. If a retry at that speed does not mend a section with errors, the "
          "other speeds are tried on it too, one re-read each, and a better one is used from then on.\n\n"
          SLOW_SPEED_NOTES
        : "If the deck refuses the speed chosen, the best one is found as with Auto.\n\n"
          SLOW_SPEED_NOTES;
}

const char *pin_capture_action_help(pin_capture_action_t action)
{
    switch (action) {
    case PIN_CAPTURE_START_MANUAL:
        return "Captures what the camera or deck is sending, without controlling the tape. Sections with errors "
               "are not read again: that needs control of the tape.";
    case PIN_CAPTURE_START_AUTO: return "Rewinds the tape, plays and captures it, and stops the tape at the end.";
    case PIN_CAPTURE_STOP: return "Stops the capture; the tape keeps playing.";
    case PIN_CAPTURE_STOP_TAPE: return "Stops the capture and the tape.";
    }
    return "";
}

const char *pin_stop_minutes_label(int which, int slow_play)
{
    if (which == 0)
        return slow_play ? "Stop after (tape mins)" : "Stop after (mins)";
    return slow_play ? "St. no signal (tape mins)" : "Stop no signal (mins)";
}

const char *pin_stop_minutes_help(int which, int analog)
{
    if (which == 0)
        return analog ? "Stops the capture after this many minutes, whether or not there is a signal. 0 = never."
                      : "Stops the capture and the tape after this many minutes of capture, whether or not there is "
                        "a signal. Time spent winding back and re-reading does not count. 0 = never.";
    return analog ? "Stops the capture when there has been no signal for this many minutes, as after the end of the "
                    "recording. 0 = never."
                  : "Stops the capture when nothing has come from the tape for this many minutes: this is how the "
                    "end of the recording is found. Time spent winding back does not count. 0 = never.";
}

const char *pin_retry_setting_help(int which)
{
    switch (which) {
    case 0:
        return "How often a section with errors is read again at most. A section that comes out clean "
               "takes no more; one with errors left gets every attempt (dirt on the heads can take "
               "a few passes to come off).";
    case 1:
        return "The longest stretch of tape held for one retry (0 = automatic: up to 20 minutes, "
               "in a temporary file next to the output; DV and HDV need about 3.6 MB per second). A "
               "lone bad spot is re-read at once; the more damage follows, the more of it is re-read "
               "in one go.";
    case 2:
        return "How far before a section with errors the deck starts playing again, so it has locked onto "
               "the tape by then (0 = learned: just enough for how precisely this deck lands).";
    case 3:
        return "Any damage: also what the camera concealed (blocks it filled in from a neighbouring "
               "frame, muted audio). Uncorrected only: errors nobody concealed and lost frames; "
               "fewer rewinds, less tape wear.";
    case 4:
        return "When the camera reads a frame with errors (dirt, dropout), wind back a few seconds, "
               "read the section again and keep the best of every read: DV block by block, HDV "
               "GOP by GOP. What the error correction fixed completely does not count. Winding back "
               "uses the camera's reverse search where it has one (the tape stays threaded), and how "
               "far to wind is learned as it goes. Works with \"Automatic rewind & capture\" (deck "
               "control).";
    case 5:
        return "Each section with errors: rewinds as soon as it is over, quickest for a tape with a "
               "few bad spots. Whole tape: reads to the end of the recording, then rewinds once and "
               "re-reads it from the first error, pass after pass. Automatic: the same as each "
               "section.";
    case 6:
        return "Automatic: memory for the first minute of tape held, a temporary file next to the "
               "output beyond that. Memory: up to 600 s of tape held. Temporary file: everything held "
               "goes there, deleted afterwards. The whole tape always uses a temporary file.";
    case 7:
        return "Far fewer rewinds and stops: less wear on the deck and the tape. The file is written "
               "when the passes are done, and the output drive needs room for the tape twice.";
    case 8:
        return "Errors this close to the start or end of a recording, or to a scene change, are not "
               "re-read (default 5 s, 0 = off): partial frames are normal there, and a deck needs a "
               "moment to lock on after Play. They are still counted and kept as read.";
    case 9:
        return "Reverse search: the camera searches back with the tape still threaded, instead of "
               "stopping and rewinding (on most camcorders that unloads and reloads the tape, "
               "which wears the mechanism). It shows where it is while it searches, so it lands "
               "closer. The search speeds are tried fastest first, and those the camera does not "
               "have are left out; without one it rewinds. Automatic: search, rewind when that is "
               "much quicker (a long way back).";
    default:
        return "";
    }
}

pin_status_t pin_check_output(pin_session_t *s, const pin_capture_opts_t *o,
                               pin_output_check_t *out)
{
    pin_capture_opts_t buf;
    WATCHED(pin_status_t, pin_session_check_output(s, pin_capture_opts_import(o, &buf), out));
}

int pin_format_output_question(const pin_output_check_t *c, char *title, size_t title_cap,
                               char *text, size_t text_cap)
{
    if (!c || !title || !title_cap || !text || !text_cap)
        return 0;
    title[0] = text[0] = 0;
    /* a name that is taken has a question of its own (overwrite) */
    const char *msg = c->collision ? "" : c->message;
    if (!msg[0] && c->fat32)
        msg = "This is a FAT32 drive: files on it cannot be larger than 4 GB.";
    if (!msg[0] && !c->low_space)
        return 0;
    if (!c->free_bytes && !c->low_space) {      /* the free space could not be read */
        snprintf(title, title_cap, "Check the destination");
        snprintf(text, text_cap, "%s%s", msg, msg[strlen(msg) - 1] != '.' ? "." : "");
        return 1;
    }
    char size[32], room[48];
    pin_ui_format_bytes(c->free_bytes, size, sizeof(size));
    unsigned long long m = c->minutes_left;
    if (m >= 60)
        snprintf(room, sizeof(room), "about %llu h %02llu min", m / 60, m % 60);
    else if (m)
        snprintf(room, sizeof(room), "about %llu min", m);
    else
        snprintf(room, sizeof(room), "less than a minute");
    size_t len = strlen(msg);
    snprintf(title, title_cap, "%s", msg[0] ? "Check the destination" : "Low disk space");
    snprintf(text, text_cap, "%s%s%s%s%s free: room for %s at this format.", msg,
             len && msg[len - 1] != '.' ? "." : "", len ? "\n\n" : "", c->low_space ? "Only " : "", size, room);
    return 1;
}

pin_status_t pin_set_output_hint(pin_session_t *s, const pin_capture_opts_t *o)
{
    pin_capture_opts_t buf;
    WATCHED(pin_status_t, pin_session_set_output_hint(s, pin_capture_opts_import(o, &buf)));
}

pin_status_t pin_reset_counters(pin_session_t *s)
{
    WATCHED(pin_status_t, pin_session_reset_counters(s));
}

pin_status_t pin_capture_start(pin_session_t *s, const pin_capture_opts_t *o, int overwrite)
{
    pin_capture_opts_t buf;
    WATCHED(pin_status_t, pin_session_capture_start(s, pin_capture_opts_import(o, &buf), overwrite));
}

pin_status_t pin_capture_stop(pin_session_t *s)
{
    WATCHED(pin_status_t, pin_session_capture_stop(s, PIN_STOP_DECK_AS_STARTED));
}

pin_status_t pin_capture_stop_ex(pin_session_t *s, pin_stop_deck_t stop_deck)
{
    WATCHED(pin_status_t, pin_session_capture_stop(s, stop_deck));
}

/* ========================================================================
 * status / events
 * ==================================================================== */

pin_status_t pin_get_status(pin_session_t *s, pin_status_snapshot_t *out)
{
    WATCHED(pin_status_t, pin_session_get_status(s, out));
}

pin_status_t pin_get_capture_end_status(pin_session_t *s, pin_status_snapshot_t *out)
{
    return pin_session_get_capture_end_status(s, out);
}

void pin_format_remaining(double seconds, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    long n = seconds > 0 ? (long)(seconds + 0.999) : 0;
    if (n >= 3600)
        snprintf(out, cap, "%ldh%02ldm%02lds", n / 3600, (n / 60) % 60, n % 60);
    else if (n >= 60)
        snprintf(out, cap, "%ldm%02lds", n / 60, n % 60);
    else
        snprintf(out, cap, "%lds", n);
}

int pin_stop_reason_abnormal(pin_stop_reason_t reason)
{
    return pin_stop_abnormal(reason);
}

static double clamp01(double v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

pin_progress_mode_t pin_status_progress(const pin_status_snapshot_t *st, double idle_total_s,
                                        double duration_total_s, double *fraction)
{
    double f = 0;
    pin_progress_mode_t m = PIN_PROGRESS_NONE;
    if (st) {
        switch (st->state) {
        case PIN_STATE_ERROR:
            m = PIN_PROGRESS_ERROR;
            f = 1;
            break;
        case PIN_STATE_PREPARING:
            if (st->progress_percent >= 0) {
                m = PIN_PROGRESS_NORMAL;
                f = clamp01(st->progress_percent / 100.0);
            } else {
                m = PIN_PROGRESS_INDETERMINATE;
            }
            break;
        case PIN_STATE_STOPPING:
            m = PIN_PROGRESS_INDETERMINATE;
            break;
        case PIN_STATE_REWINDING:
            m = PIN_PROGRESS_PAUSED;
            f = 1;
            break;
        case PIN_STATE_CAPTURING:
            if (!st->signal && idle_total_s > 0 && st->idle_stop_remaining_s >= 0) {
                m = PIN_PROGRESS_NORMAL;
                f = clamp01(st->idle_stop_remaining_s / idle_total_s);
            } else if (duration_total_s > 0 && st->duration_remaining_s >= 0) {
                m = PIN_PROGRESS_NORMAL;
                f = clamp01(1.0 - st->duration_remaining_s / duration_total_s);
            } else if (!st->signal) {
                m = PIN_PROGRESS_PAUSED;
                f = 1;
            } else {
                m = PIN_PROGRESS_INDETERMINATE;
            }
            /* Low disk space turns the bar yellow, keeping the value a bar mode had
             * (a countdown or limit stays readable), else full. Only while writing. */
            if (st->disk_low) {
                if (m != PIN_PROGRESS_NORMAL)
                    f = 1;
                m = PIN_PROGRESS_PAUSED;
            }
            break;
        default:
            break;
        }
    }
    if (fraction)
        *fraction = f;
    return m;
}

static const char *state_name(pin_state_t st)
{
    switch (st) {
    case PIN_STATE_CLOSED: return "Closed";
    case PIN_STATE_PREPARING: return "Preparing";
    case PIN_STATE_READY: return "Ready";
    case PIN_STATE_CAPTURING: return "Capturing";
    case PIN_STATE_STOPPING: return "Stopping";
    case PIN_STATE_REWINDING: return "Rewinding";
    case PIN_STATE_ERROR: return "Error";
    }
    return "?";
}

static const char *deck_name(pin_deck_state_t d)
{
    switch (d) {
    case PIN_DECK_UNKNOWN: return "";
    case PIN_DECK_STOPPED: return "Stopped";
    case PIN_DECK_PLAYING: return "Playing";
    case PIN_DECK_PAUSED: return "Paused";
    case PIN_DECK_FAST_FORWARD: return "FF";
    case PIN_DECK_REWINDING: return "REW";
    case PIN_DECK_RECORDING: return "Recording";
    case PIN_DECK_NO_TAPE: return "No tape";
    }
    return "";
}

/* A caller's snapshot has this field (one built against an older, shorter struct does not). */
#define ST_HAS(st, f) ((st)->size >= offsetof(pin_status_snapshot_t, f) + sizeof((st)->f))

/* Analog frames that came while the decoder was unlocked (no signal, snow): the total, 0 for a
 * caller's struct without the field. */
static uint64_t st_unlocked(const pin_status_snapshot_t *st)
{
    return ST_HAS(st, frames_unlocked) ? st->frames_unlocked : 0;
}

static int st_retry_paused(const pin_status_snapshot_t *st)
{
    return ST_HAS(st, retry_paused) ? st->retry_paused : 0;
}

/* Frames of the tape a retry could not get back to. */
static uint64_t st_missing(const pin_status_snapshot_t *st)
{
    return ST_HAS(st, retry_missing) ? st->retry_missing : 0;
}

void pin_format_status_line(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char tc[32] = "";
    if (st->timecode[0])
        snprintf(tc, sizeof(tc), " %s", st->timecode);
    char deck[24] = "";
    if (st->deck != PIN_DECK_UNKNOWN)
        snprintf(deck, sizeof(deck), " [%s]", deck_name(st->deck));

    if (st->state == PIN_STATE_CAPTURING) {
        /* the capture's total, like the frame counts next to it (a new file restarts
         * bytes_written, not them) */
        double mb = st->total_bytes_written / (1024.0 * 1024.0);
        char retry[96] = "";
        if (st->retry_on && (st->retry_phase != PIN_RETRY_PHASE_IDLE || st_retry_paused(st))) {
            char r[80];
            pin_format_retry_status(st, r, sizeof(r));
            snprintf(retry, sizeof(retry), "  %s", r);
        }
        /* how long the signal has been gone (a no-signal wait or timeout is running); not while a
         * retry winds back and re-reads, which has no pictures on purpose */
        char nosig[40] = "";
        if (!st->signal && !(st->retry_on && st->retry_phase >= PIN_RETRY_PHASE_REWINDING)) {
            char t[24];
            pin_stop_format_duration(st->idle_s, t, sizeof(t));
            snprintf(nosig, sizeof(nosig), "  (no signal %s)", t);
        } else if (st->signal && ST_HAS(st, video_unlocked) && st->video_unlocked) {
            /* analog: a signal, but the decoder lost the vertical sync (tape snow, a rolling picture) */
            snprintf(nosig, sizeof(nosig), "  (sync lost)");
        }
        /* analog: the frames written without sync, once there are any */
        char unl[40] = "";
        if (st_unlocked(st))
            snprintf(unl, sizeof(unl), "  no sync %llu", (unsigned long long)st_unlocked(st));
        /* analog: the decoding behind the unit (catching up after a stall, or falling behind) */
        char behind[48] = "";
        if (ST_HAS(st, analog_behind) && st->analog_behind)
            snprintf(behind, sizeof(behind), "  behind %.1f s (buffer %d %%)", st->analog_buffer_lag_ms / 1000.0,
                     st->analog_buffer_percent);
        snprintf(out, cap, "REC%s%s%s  scene %d  %.1f MB  %.0f s  err %llu  missed %llu%s%s%s",
                 tc, deck, nosig, st->scene, mb, st->elapsed_s,
                 (unsigned long long)st->frames_error,
                 (unsigned long long)(st->frames_dropped + st->write_dropped), unl, retry, behind);
    } else if (st->state == PIN_STATE_ERROR) {
        snprintf(out, cap, "Error: %s", st->error_text);
        pin_utf8_trim_end(out);     /* a short buffer cuts the text: not inside a character */
    } else if (st->state == PIN_STATE_PREPARING && st->detail[0]) {
        snprintf(out, cap, "Preparing: %s", st->detail);
    } else if (st->state == PIN_STATE_STOPPING) {
        pin_format_state(st, out, cap);   /* the signal no longer matters */
    } else {
        snprintf(out, cap, "%s%s%s%s", state_name(st->state), deck, tc,
                 st->signal ? "" : "  (no signal)");
    }
}

void pin_format_window_title(const pin_status_snapshot_t *st, const char *device_name,
                              char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    /* "Capturing <timecode> - <device> - MarvinCapture"; each part is dropped when empty */
    char lead[48] = "";
    snprintf(lead, sizeof(lead), "%s%s%s",
             st->state == PIN_STATE_CAPTURING ? "Capturing" : "",
             (st->state == PIN_STATE_CAPTURING && st->timecode[0]) ? " " : "", st->timecode);
    const int dev = device_name && device_name[0];
    snprintf(out, cap, "%s%s%s%sMarvinCapture", lead, lead[0] ? " - " : "", dev ? device_name : "",
             dev ? " - " : "");
}

/* ========================================================================
 * ready-made texts and enable rules (pin_api.h "ready-made texts")
 * ==================================================================== */

#define ELLIPSIS "\xe2\x80\xa6"     /* U+2026 */
#define EM_DASH "\xe2\x80\x94"      /* U+2014 */
#ifndef MIDDOT
#define MIDDOT "\xc2\xb7"           /* U+00B7 */
#endif

void pin_format_bytes(uint64_t bytes, char *out, size_t cap) { pin_ui_format_bytes(bytes, out, cap); }

void pin_format_time_left(double seconds, char *out, size_t cap)
{
    pin_ui_format_time_left(seconds, out, cap);
}

void pin_format_play_time(double seconds, double total, char *out, size_t cap)
{
    pin_ui_format_play_time(seconds, total, out, cap);
}

int pin_validate_output_name(const char *name, char *reason, size_t cap)
{
    return pin_naming_validate_name(name, reason, cap);
}

int pin_check_text_lengths(const char *path, const char *title, char *reason, size_t cap)
{
    const char *what = NULL;
    if (path && strlen(path) >= PIN_PATH_MAX)
        what = "The output path";
    else if (title && strlen(title) >= PIN_TEXT_MAX)
        what = "The file name";
    if (!what)
        return 1;
    if (reason && cap)
        snprintf(reason, cap, "%s is too long. Choose a shorter folder or name.", what);
    return 0;
}

uint32_t pin_next_file_number(const char *path)
{
    char ext_buf[PIN_FMT_COUNT][sizeof(((pin_format_info_t *)0)->extension)];
    const char *exts[PIN_FMT_COUNT];
    int n = 0;
    for (int f = 0; f < PIN_FMT_COUNT; f++) {
        pin_format_info_t fi;
        if (pin_session_format_info((pin_format_t)f, &fi) == PIN_OK) {
            snprintf(ext_buf[n], sizeof(ext_buf[n]), "%s", fi.extension);
            exts[n] = ext_buf[n];
            n++;
        }
    }
    return pin_ui_next_file_number(path, exts, n);
}

const char *pin_deck_state_name(pin_deck_state_t s)
{
    switch (s) {
    case PIN_DECK_STOPPED: return "Stopped";
    case PIN_DECK_PLAYING: return "Playing";
    case PIN_DECK_PAUSED: return "Paused";
    case PIN_DECK_FAST_FORWARD: return "Fast forward";
    case PIN_DECK_REWINDING: return "Rewinding";
    case PIN_DECK_RECORDING: return "Camera recording";
    case PIN_DECK_NO_TAPE: return "No tape";
    case PIN_DECK_UNKNOWN: break;
    }
    return EM_DASH;
}

void pin_format_deck_state(pin_deck_state_t s, const char *camera_name, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (!camera_name || !camera_name[0])
        snprintf(out, cap, "%s", pin_deck_state_name(s));
    else if (!strcmp(pin_deck_state_name(s), EM_DASH))   /* no known state */
        snprintf(out, cap, "%s", camera_name);
    else
        snprintf(out, cap, "%s " EM_DASH " %s", camera_name, pin_deck_state_name(s));
}

void pin_format_deck_tip(pin_deck_state_t s, int busy, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    snprintf(out, cap, busy ? "Deck: %s " EM_DASH " waiting for the deck to respond" : "Deck: %s",
             pin_deck_state_name(s));
}

int pin_deck_cmd_allowed(pin_state_t state, int deck_available, pin_deck_state_t deck,
                         pin_deck_cmd_t cmd)
{
    return pin_ui_deck_cmd_allowed(state, deck_available, deck, cmd);
}

int pin_deck_eject_button(pin_state_t state, int deck_available, pin_deck_state_t deck,
                          int can_eject, int *enabled)
{
    int shown = deck_available && can_eject == 1;
    if (enabled)
        *enabled = shown && pin_ui_deck_cmd_allowed(state, deck_available, deck, PIN_DECK_CMD_EJECT);
    return shown;
}

int pin_deck_speed_button(pin_state_t state, int deck_available, pin_deck_state_t deck)
{
    return pin_ui_deck_speed_allowed(state, deck_available, deck);
}

int pin_deck_speed_allowed(pin_state_t state, int deck_available, pin_deck_state_t deck,
                           uint32_t missing, int i)
{
    return i >= 0 && i < pin_deck_speeds_count() && !(missing >> i & 1) &&
           pin_ui_deck_speed_allowed(state, deck_available, deck);
}

int pin_capture_action_allowed(pin_state_t state, int deck_available, pin_capture_action_t action)
{
    return pin_ui_capture_action_allowed(state, deck_available, action);
}

int pin_manual_capture_allowed(pin_state_t state, int deck_available, pin_deck_state_t deck,
                               int signal)
{
    return pin_ui_manual_capture_allowed(state, deck_available, deck, signal);
}

const char *pin_manual_capture_block_text(int deck_available, pin_deck_state_t deck, int signal)
{
    return pin_ui_manual_capture_block(deck_available, deck, signal);
}

const char *pin_counters_reset_hint(pin_state_t state, int signal)
{
    return pin_ui_counters_reset_allowed(state, signal) ? "Click to reset the counters" : "";
}

int pin_state_is_capturing(pin_state_t state)
{
    return state == PIN_STATE_CAPTURING || state == PIN_STATE_STOPPING || state == PIN_STATE_REWINDING;
}

void pin_format_state(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    switch (st->state) {
    case PIN_STATE_CLOSED: snprintf(out, cap, "Closed"); break;
    case PIN_STATE_PREPARING: snprintf(out, cap, "Preparing" ELLIPSIS); break;
    case PIN_STATE_READY: snprintf(out, cap, "Ready"); break;
    case PIN_STATE_CAPTURING: snprintf(out, cap, "Capturing"); break;
    case PIN_STATE_STOPPING: snprintf(out, cap, "Finishing the file" ELLIPSIS); break;
    case PIN_STATE_REWINDING: snprintf(out, cap, "Rewinding to the start"); break;
    case PIN_STATE_ERROR: snprintf(out, cap, "Error"); break;
    default: snprintf(out, cap, "?"); break;
    }
}

#define PIN_HUB_READY_TEXT "Ready (connection via USB hub detected, see readme)"

/* "slow 2 (0.33x)" with at in front, "trying slow 2" with sep in front, ", then slow 2"; "" at normal
 * speed, and for a caller's struct without the fields. */
static void slow_text(const pin_status_snapshot_t *st, const char *at, const char *sep, char *out, size_t cap)
{
    out[0] = 0;
    if (!ST_HAS(st, deck_slow_speed) || st->deck_slow_state == PIN_SLOW_STATE_NONE || st->deck_slow_mode <= 0)
        return;
    char speed[24] = "";
    if (st->deck_slow_speed > 0)
        snprintf(speed, sizeof(speed), " (%.2fx)", st->deck_slow_speed);
    if (st->deck_slow_state == PIN_SLOW_STATE_NEXT)
        snprintf(out, cap, "%sthen slow %d%s", sep, st->deck_slow_mode, speed);
    else if (st->deck_slow_state == PIN_SLOW_STATE_TRYING)
        snprintf(out, cap, "%strying slow %d%s", sep, st->deck_slow_mode, speed);
    else
        snprintf(out, cap, "%sslow %d%s", at, st->deck_slow_mode, speed);
}

int pin_format_saved_file(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!st || !ST_HAS(st, saved_file) || !st->saved_file[0])
        return 0;
    const char *file = st->saved_file;
    for (const char *p = file; *p; p++)
        if (*p == '/' || *p == '\\')
            file = p + 1;
    if (st->capture_files > 1) {
        char n[16];
        pin_ui_format_count(st->capture_files, n, sizeof(n));
        snprintf(out, cap, "Saved %s files (last: %s)", n, file);
    } else {
        snprintf(out, cap, "Saved %s", file);
    }
    pin_utf8_trim_end(out);
    return 1;
}

int pin_format_status_short(const pin_status_snapshot_t *st, int behind_hub, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return 0;
    const char *file = st->current_file;
    for (const char *p = st->current_file; *p; p++)
        if (*p == '/' || *p == '\\')
            file = p + 1;

    if (st->state == PIN_STATE_ERROR) {
        snprintf(out, cap, "Error: %s", st->error_text[0] ? st->error_text : pin_strerror(st->last_error));
        pin_utf8_trim_end(out);
    } else if (st->state == PIN_STATE_PREPARING && st->detail[0]) {
        snprintf(out, cap, "Preparing: %s", st->detail);
    } else if (st->state == PIN_STATE_READY && st->stop_text[0] &&
               pin_ui_stop_unasked(st->stop_reason, st->stop_no_video)) {
        /* why the last capture stopped (not after the user's own stop) and what it saved, or without
         * video what to do to see the picture, until the next one */
        pin_ui_stop_status_text(st->stop_text, st->stop_reason, st->stop_no_video, st->input, st->signal,
                                st->camera_present, st->deck, out, cap);
        char saved[PIN_TEXT_MAX];
        size_t n = strlen(out);
        if (pin_format_saved_file(st, saved, sizeof(saved)) && n + 2 < cap) {
            snprintf(out + n, cap - n, " %s", saved);
            pin_utf8_trim_end(out);
        }
    } else if (st->state == PIN_STATE_READY && ST_HAS(st, saved_file) && st->saved_file[0]) {
        pin_format_saved_file(st, out, cap);    /* after the user's own stop */
    } else if (st->state == PIN_STATE_STOPPING && file[0]) {
        /* the capture ended; the last file is being written out */
        snprintf(out, cap, "Finishing %s" ELLIPSIS, file);
    } else if (!file[0] || st->state != PIN_STATE_CAPTURING) {
        if (st->state == PIN_STATE_READY && behind_hub) {
            snprintf(out, cap, "%s", PIN_HUB_READY_TEXT);
            return 1;
        }
        pin_format_state(st, out, cap);
    } else if (st->retry_on && (st->retry_phase != PIN_RETRY_PHASE_IDLE || st_retry_paused(st))) {
        char r[PIN_TEXT_MAX];
        pin_format_retry_status(st, r, sizeof(r));
        /* first: a narrow bar cuts the end */
        snprintf(out, cap, "%s  " MIDDOT "  %s", r, file);
    } else {
        char slow[48];
        slow_text(st, "", "", slow, sizeof(slow));
        snprintf(out, cap, slow[0] ? "%s  " MIDDOT "  %s" : "%s%s", file, slow);
    }
    return 0;
}

/* A stretch of tape: "14s", "12m30s", to the nearest second. */
static void retry_length(double s, char *out, size_t cap)
{
    pin_stop_format_duration(s + 0.5, out, cap);
}

int pin_format_stop_countdown(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!st || st->state != PIN_STATE_CAPTURING || st->signal || st->idle_stop_remaining_s < 0)
        return 0;
    char t[32];
    pin_format_remaining(st->idle_stop_remaining_s, t, sizeof(t));
    snprintf(out, cap, "Stopping capture in %s", t);
    return 1;
}

int pin_format_stop_line(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!st || st->state != PIN_STATE_CAPTURING)
        return 0;
    int idle = !st->signal && st->idle_stop_remaining_s >= 0;
    if (!idle && st->duration_remaining_s < 0)
        return 0;
    char t[32];
    pin_format_remaining(idle ? st->idle_stop_remaining_s : st->duration_remaining_s, t, sizeof(t));
    snprintf(out, cap, "%s in %s%s", st->input == PIN_INPUT_DV && st->capture_with_deck
                                         ? "Stopping capture and tape" : "Stopping", t, idle ? ", no signal" : "");
    return 1;
}

void pin_format_retry_status(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!st)
        return;
    if (st->retry_on && st_retry_paused(st) == 2) {
        snprintf(out, cap, "Not recording: the camera did not go back to the right place, waiting for new tape");
        return;
    }
    if (st->retry_on && st_retry_paused(st)) {
        snprintf(out, cap, "Retry off for the rest of this capture: the camera did not follow");
        return;
    }
    char att[24] = "Retry";
    if (st->retry_attempt > 0)
        snprintf(att, sizeof(att), "Retry %d/%d", st->retry_attempt, st->retry_attempts);
    const unsigned bad = st->retry_bad;
    char held[32], section[32], slow[48], nbad[32] = "";
    /* DV counts frames, HDV GOPs: no word for those that a user would know */
    const char *what = st->stream_kind == PIN_KIND_HDV ? "" : bad == 1 ? " frame" : " frames";
    retry_length(st->retry_held_s, held, sizeof(held));
    retry_length(st->retry_section_s, section, sizeof(section));
    slow_text(st, " at ", ", ", slow, sizeof(slow));
    if (bad)
        snprintf(nbad, sizeof(nbad), ", %u bad%s", bad, what);
    switch (st->retry_phase) {
    case PIN_RETRY_PHASE_HOLDING:
        if (st->retry_whole_tape)
            snprintf(out, cap, "Errors found: keeping %s to re-read at the end%s", held, nbad);
        else
            snprintf(out, cap, "Errors found: keeping %s to re-read%s", held, nbad);
        return;
    case PIN_RETRY_PHASE_REWINDING:
        snprintf(out, cap, "%s: rewinding %s%s", att, section, nbad);
        return;
    case PIN_RETRY_PHASE_FORWARDING:
        snprintf(out, cap, "%s: winding forward%s", att, nbad);
        return;
    case PIN_RETRY_PHASE_SEEKING:
        snprintf(out, cap, "%s: finding the section%s", att, slow);
        return;
    case PIN_RETRY_PHASE_REREADING:
        snprintf(out, cap, "%s: re-reading %s%s, %u bad%s left", att, section, slow, bad, what);
        return;
    default:
        break;
    }
    if (!st->retry_on && !st->retry_sections)
        return;
    if (!st->retry_sections) {
        snprintf(out, cap, "Retry: no damage so far");
        return;
    }
    size_t n = (size_t)snprintf(out, cap, "Retry: %llu section%s", (unsigned long long)st->retry_sections,
                                st->retry_sections == 1 ? "" : "s");
    if (n < cap && st->retry_fixed)
        n += (size_t)snprintf(out + n, cap - n, ", %llu mended", (unsigned long long)st->retry_fixed);
    if (n < cap && st->retry_partly)
        n += (size_t)snprintf(out + n, cap - n, ", %llu partly", (unsigned long long)st->retry_partly);
    if (n < cap && st->retry_failed)
        n += (size_t)snprintf(out + n, cap - n, ", %llu not", (unsigned long long)st->retry_failed);
}

void pin_format_signal_tip(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char what[64];
    pin_format_signal(st, what, sizeof(what));
    if (!st->signal && st->input == PIN_INPUT_DV)
        snprintf(out, cap, "No signal from the camera or deck");
    else if (!st->signal)
        snprintf(out, cap, "No signal on the %s input", st->input == PIN_INPUT_SVIDEO ? "S-Video" : "composite");
    else
        snprintf(out, cap, "Receiving %s%s", what,
                 ST_HAS(st, video_unlocked) && st->video_unlocked ? " (no sync at the moment)" : "");
}

static size_t add_text(char *out, size_t cap, size_t n, const char *fmt, ...);

void pin_format_retry_tooltip(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!st)
        return;
    char speed[48] = "not measured yet";
    if (st->retry_wind_speed > 0)
        snprintf(speed, sizeof(speed), "%.0fx real time", st->retry_wind_speed);
    char search[64] = "none found yet";
    if (st->retry_search_op && st->retry_search_speed > 0)
        snprintf(search, sizeof(search), "PLAY %02X, %.0fx real time", st->retry_search_op,
                 st->retry_search_speed);
    else if (st->retry_search_op)
        snprintf(search, sizeof(search), "PLAY %02X", st->retry_search_op);
    unsigned long long rew = st->retry_rewinds >= st->retry_searches
                                 ? st->retry_rewinds - st->retry_searches : 0;
    snprintf(out, cap,
             "Bad sections retried: %llu\n"
             "  mended: %llu\n"
             "  better, not clean: %llu\n"
             "  unchanged (damage on the tape): %llu\n"
             "Frames / GOPs mended: %llu\n"
             "Wound back: %llu by reverse search, %llu by rewind\n"
             "Reverse search: %s\n"
             "Rewind speed: %s\n"
             "Camera: %s",
             (unsigned long long)st->retry_sections, (unsigned long long)st->retry_fixed,
             (unsigned long long)st->retry_partly, (unsigned long long)st->retry_failed,
             (unsigned long long)st->retry_mended, (unsigned long long)st->retry_searches, rew,
             search, speed, st->camera_name[0] ? st->camera_name : "unknown");
    size_t n = strlen(out);
    if (st_missing(st))
        n = add_text(out, cap, n, "\nFrames of the tape missing (the camera could not be brought back): %llu",
                     (unsigned long long)st_missing(st));
    if (st_retry_paused(st) == 1)
        add_text(out, cap, n, "\nRetry off for the rest of this capture: the camera did not follow");
}

void pin_format_signal(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    const char *type;
    switch (st->input) {
    case PIN_INPUT_SVIDEO: type = "S-Video"; break;
    case PIN_INPUT_COMPOSITE: type = "Composite"; break;
    default:
        type = st->stream_kind == PIN_KIND_HDV ? "HDV" : st->stream_kind == PIN_KIND_DV ? "DV" : "DV/HDV";
        break;
    }
    const char *fmt = "";
    if (st->signal) {
        if (st->input == PIN_INPUT_DV) {
            fmt = st->video_label;
        } else {
            switch (st->detected_std) {
            case PIN_STD_PAL: fmt = "PAL"; break;
            case PIN_STD_NTSC: fmt = "NTSC"; break;
            case PIN_STD_PAL_M: fmt = "PAL-M"; break;
            case PIN_STD_PAL_N: fmt = "PAL-N"; break;
            case PIN_STD_PAL_60: fmt = "PAL-60"; break;
            case PIN_STD_NTSC_443: fmt = "NTSC-4.43"; break;
            case PIN_STD_NTSC_J: fmt = "NTSC-J"; break;
            case PIN_STD_SECAM: fmt = "SECAM"; break;
            default: fmt = st->video_label; break;
            }
        }
    }
    if (fmt[0])
        snprintf(out, cap, "%s " MIDDOT " %s", type, fmt);
    else
        snprintf(out, cap, "%s", type);
}

int pin_preview_message(const pin_status_snapshot_t *st, int has_picture, int shown,
                        char *out, size_t cap)
{
    if (out && cap)
        out[0] = 0;
    if (!st)
        return 1;
    int show;
    if (!has_picture)
        show = 1;
    else if (st->signal)
        show = 0;
    else
        /* a picture without a signal: the analog decoder free-running. A box already up stays
         * (a device or input switch goes from "no picture" to this without it flashing away);
         * otherwise it waits 1 s, so a short dropout on a worn tape does not make it come and go. */
        show = shown || st->idle_s >= 1.0;
    if (!show || !out || cap == 0)
        return show;
    if (st->state == PIN_STATE_PREPARING)
        snprintf(out, cap, "%s", st->detail[0] ? st->detail : "Preparing device\xe2\x80\xa6");
    else if (st->state == PIN_STATE_ERROR)
        snprintf(out, cap, "%s", st->error_text[0] ? st->error_text : "Device error");
    else if (st->detail[0])
        snprintf(out, cap, "%s", st->detail);
    else if (st->signal)
        snprintf(out, cap, "Waiting for the picture\xe2\x80\xa6");
    else if (st->input == PIN_INPUT_DV)
        snprintf(out, cap, "No camera or deck signal.");
    else
        snprintf(out, cap, "No video signal on the %s input.",
                 st->input == PIN_INPUT_SVIDEO ? "S-Video" : "composite");
    return show;
}

/* The cause counters of an older caller's struct are 0 (st_has_causes() says whether it has them). */
static int st_has_causes(const pin_status_snapshot_t *st)
{
    return ST_HAS(st, capture_end_time);
}

static int st_is_analog(const pin_status_snapshot_t *st)
{
    return st->input != PIN_INPUT_DV;
}

void pin_format_frames(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char f[16], e[16], d[16];
    pin_ui_format_count_short(st->frames, f, sizeof(f));
    pin_ui_format_count_short(st->frames_error, e, sizeof(e));
    if (st_is_analog(st) && st_has_causes(st)) {
        /* every frame received is in the file once: only lost ones are left to tell */
        pin_ui_format_count_short(st->frames_dropped + st->write_dropped, d, sizeof(d));
        snprintf(out, cap, "%s " MIDDOT " %s missed", f, d);
        return;
    }
    pin_ui_format_count_short(st->frames_dropped + st->write_dropped, d, sizeof(d));
    snprintf(out, cap, "%s " MIDDOT " %s err " MIDDOT " %s missed", f, e, d);
}

void pin_format_capture_summary(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char f[32], e[32], d[32], w[96];
    pin_ui_format_count(st->frames, f, sizeof(f));
    pin_ui_format_count(st->frames_error, e, sizeof(e));
    pin_ui_format_count(st->frames_dropped + st->write_dropped, d, sizeof(d));
    /* lost_blocks is not shown: what a loss did is in the frame counts (pin_api.h) */
    if (st->capture_files > 0) {
        char b[32], n[32];
        pin_ui_format_bytes(st->total_bytes_written, b, sizeof(b));
        pin_ui_format_count(st->capture_files, n, sizeof(n));
        snprintf(w, sizeof(w), "%s in %s file%s", b, n, st->capture_files == 1 ? "" : "s");
    } else {
        snprintf(w, sizeof(w), "nothing written");
    }
    char u[48] = "";
    if (st_unlocked(st)) {
        char n[32];
        pin_ui_format_count(st_unlocked(st), n, sizeof(n));
        snprintf(u, sizeof(u), ", without sync %s", n);
    }
    snprintf(out, cap, "Frames %s, with errors %s, missed %s%s; %s", f, e, d, u, w);
}

static size_t add_text(char *out, size_t cap, size_t n, const char *fmt, ...);

/* why a capture ended normally, as a line of its own; NULL = nothing to say */
static const char *normal_end_text(pin_stop_reason_t why)
{
    switch (why) {
    case PIN_STOP_USER: return "Stopped by you";
    case PIN_STOP_NO_SIGNAL: return "No more video signal";
    case PIN_STOP_TIME_LIMIT: return "Time limit reached";
    case PIN_STOP_END_OF_TAPE: return "End of the tape";
    default: return NULL;
    }
}

static const char *status_verdict(const pin_status_snapshot_t *st);

void pin_format_capture_notification(const pin_status_snapshot_t *st, char *title, size_t title_cap,
                                     char *body, size_t body_cap)
{
    if (!st || !title || !title_cap || !body || !body_cap)
        return;
    const char *name = ST_HAS(st, capture_title) ? st->capture_title : "";
    const char *of = name[0] ? " for " : "";
    int abnormal = pin_stop_reason_abnormal(st->stop_reason);
    if (abnormal || st->stop_no_video) {
        snprintf(title, title_cap, "Capture%s%s%s", of, name, abnormal ? " stopped" : ": no video received");
        snprintf(body, body_cap, "%s", st->stop_text);
        return;
    }
    snprintf(title, title_cap, "Capture%s%s finished", of, name);

    char len[24], size[80] = "", bad[128] = "", n[32];
    pin_stop_format_duration(st->stop_captured_s, len, sizeof(len));
    if (st->capture_files > 0) {
        char b[32];
        pin_ui_format_bytes(st->total_bytes_written, b, sizeof(b));
        pin_ui_format_count(st->capture_files, n, sizeof(n));
        snprintf(size, sizeof(size), " " MIDDOT " %s in %s file%s", b, n, st->capture_files == 1 ? "" : "s");
    }
    size_t k = 0;
    uint64_t dropped = st->frames_dropped + st->write_dropped;
    if (st->frames_error) {
        pin_ui_format_count(st->frames_error, n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s frame%s with errors", n, st->frames_error == 1 ? "" : "s");
    }
    if (dropped) {
        pin_ui_format_count(dropped, n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s%s missed", k ? ", " : "", n,
                     k ? "" : dropped == 1 ? " frame" : " frames");
    }
    if (st_unlocked(st)) {
        pin_ui_format_count(st_unlocked(st), n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s%s without sync", k ? ", " : "", n,
                     k ? "" : st_unlocked(st) == 1 ? " frame" : " frames");
    }
    const char *verdict = status_verdict(st);
    if (!strcmp(verdict, "good"))   /* few enough not to matter: no counts */
        k = add_text(bad, sizeof(bad), 0, "%s", verdict);
    if (st_missing(st)) {
        pin_ui_format_count(st_missing(st), n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s frame%s of the tape missing", k ? ", " : "", n,
                     st_missing(st) == 1 ? "" : "s");
    }
    const char *why = normal_end_text(st->stop_reason);
    snprintf(body, body_cap, "%s%s " MIDDOT " %s%s%s", len, size, k ? bad : "no errors", why ? "\n" : "",
             why ? why : "");
}

/* n of total in percent, for reading, not for measuring: "0 %", "under 0.01 %", "0.07 %", "9.8 %", "15 %".
 * The limits are where the rounded number would get another digit. */
static void fmt_pct(uint64_t n, uint64_t total, char *out, size_t cap)
{
    double v = total ? 100.0 * (double)n / (double)total : 0.0;
    if (v > 0 && v < 0.01)
        snprintf(out, cap, "under 0.01 %%");
    else
        snprintf(out, cap, "%.*f %%", v == 0 ? 0 : v < 0.095 ? 2 : v < 9.95 ? 1 : 0, v);
}

static size_t add_text(char *out, size_t cap, size_t n, const char *fmt, ...)
{
    if (n >= cap)
        return n;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(out + n, cap - n, fmt, ap);
    va_end(ap);
    if (k > 0)
        n += (size_t)k;
    return n < cap ? n : cap;
}

/* one line of a group: "  <count> frame(s)<text>" */
static size_t add_frames(char *out, size_t cap, size_t n, uint64_t count, const char *text)
{
    char c[16];
    pin_ui_format_count_short(count, c, sizeof(c));
    return add_text(out, cap, n, "\n  %s frame%s%s", c, count == 1 ? "" : "s", text);
}

/* U+FE0E asks for the outline (text) form of the sign: without it Windows draws the yellow emoji */
#define WARN_SIGN "\xe2\x9a\xa0\xef\xb8\x8e"

/* The verdict in the tooltip's heading, from the share of bad frames (with errors; analog: without sync or
 * repaired): up to 0.1 % "good", up to 1 % "some problems", above that "many problems". Missed frames
 * (missed, or refused by the disk) weigh ten times as much: a good setup has none, so 0.01 % and 0.1 %.
 * Shares are of at least 5 minutes of frames, or the first bad frame of a capture would read as "many". */
#define VERDICT_MIN_FRAMES 7500
static const char *frames_verdict(uint64_t bad, uint64_t missed, int other, uint64_t frames)
{
    uint64_t base = frames < VERDICT_MIN_FRAMES ? VERDICT_MIN_FRAMES : frames;
    uint64_t worst = bad > missed * 10 ? bad : missed * 10;
    return worst * 100 > base    ? "many problems"
           : worst * 1000 > base ? "some problems"
           : worst || other      ? "good"
                                 : "no problems";
}

/* The verdict on a snapshot's counts, for the tooltip's heading and the notification. */
static const char *status_verdict(const pin_status_snapshot_t *st)
{
    int causes = st_has_causes(st), analog = st_is_analog(st);
    uint64_t bad = st->frames_error + (analog ? st_unlocked(st) + (causes ? st->frames_damaged : 0) : 0);
    uint64_t missed = analog ? (causes ? st->frames_lost_transfer : 0) : st->frames_dropped;
    return frames_verdict(bad, missed + st->write_dropped + st_missing(st),
                          analog && causes && (st->audio_fill_samples || st->audio_long_gaps), st->frames);
}

/* "11 of 10.8k frames have errors (0.1 %)" / "10.8k frames, none with errors" */
static size_t add_share(char *out, size_t cap, size_t n, uint64_t bad, uint64_t frames, const char *what)
{
    char b[16], f[16], p[24];
    pin_ui_format_count_short(bad, b, sizeof(b));
    pin_ui_format_count_short(frames, f, sizeof(f));
    fmt_pct(bad, frames, p, sizeof(p));
    if (!bad)
        return add_text(out, cap, n, "%s frame%s, none with %s", f, frames == 1 ? "" : "s", what);
    return add_text(out, cap, n, "%s of %s frame%s %s %s (%s)", b, f, frames == 1 ? "" : "s",
                    bad == 1 ? "has" : "have", what, p);
}

/* DV: what each drum head could not read, in % of the blocks it read ([video, audio][head A, head B]), and
 * a warning when the two differ by more than 1 percentage point. The picture's blocks, or the sound's when
 * only those differ that much. Nothing without DV blocks or when both heads read everything. */
static size_t add_heads(char *out, size_t cap, size_t n, const uint64_t blocks[2][2], const uint64_t bad[2][2])
{
    int differ[2] = { 0, 0 };
    for (int k = 0; k < 2; k++)
        if (blocks[k][0] && blocks[k][1])
            differ[k] = fabs(100.0 * (double)bad[k][0] / (double)blocks[k][0] -
                             100.0 * (double)bad[k][1] / (double)blocks[k][1]) > 1.0;
    int k = differ[1] && !differ[0];
    if (!blocks[k][0] || !blocks[k][1] || !(bad[k][0] || bad[k][1]))
        return n;
    char a[24], b[24];
    fmt_pct(bad[k][0], blocks[k][0], a, sizeof(a));
    fmt_pct(bad[k][1], blocks[k][1], b, sizeof(b));
    n = add_text(out, cap, n, "\n  Unreadable %s data: head A %s, head B %s", k ? "sound" : "picture", a, b);
    if (differ[k])
        n = add_text(out, cap, n, "\n  (" WARN_SIGN " Asymmetry: the original recording device or your playback "
                     "machine may have worn or damaged heads)");
    return n;
}

/* The group for the way from the unit to the file: missed and unwritten frames, sound lost, what to check
 * when more than 0.01 % was missed, then the unit's buffer and data rate, each when known. */
static size_t add_computer(const pin_status_snapshot_t *st, char *out, size_t cap, size_t n, uint64_t missed)
{
    const char *name = ST_HAS(st, device_name) && st->device_name[0] ? st->device_name : NULL;
    int analog = st_is_analog(st), causes = st_has_causes(st);
    double ms = analog && causes ? st->audio_fill_samples / 48.0 : 0;
    uint64_t gaps = analog && causes ? st->audio_long_gaps : 0;
    uint64_t mended = !analog && ST_HAS(st, frames_lost_mended) ? st->frames_lost_mended : 0;
    int retried = !analog && ST_HAS(st, frames_lost_retry) && st->frames_lost_retry;

    n = add_text(out, cap, n, "\n\nComputer and USB");
    if (name)
        n = add_text(out, cap, n, " (%s)", name);
    if (mended)
        n = add_frames(out, cap, n, mended, " missed and recovered by retry (computer didn't read from USB in time)");
    if (missed)
        n = add_frames(out, cap, n, missed, analog ? " missed, frozen instead (computer didn't read from USB in time)"
                                    : retried ? " missed, not recovered by retry (computer didn't read from USB in time)"
                                              : " missed (computer didn't read from USB in time)");
    if (missed + mended) {
        if ((double)(missed + mended) * 10000.0 > (double)st->frames)
            n = add_text(out, cap, n, "\n  (" WARN_SIGN " Check that the %s is not sharing USB bandwidth with another "
                         "device, try plugging it into a different port)", name ? name : "device");
    }
    if (st->write_dropped)
        n = add_frames(out, cap, n, st->write_dropped,
                       causes && st->counters_frozen && st->stop_reason != PIN_STOP_DISK_SLOW
                           ? " not written: the file could not be completed" : " not written: the disk was too slow");
    if (ms >= 1000.0)
        n = add_text(out, cap, n, "\n  %.1f s of sound lost, gaps concealed", ms / 1000.0);
    else if (ms > 0)
        n = add_text(out, cap, n, "\n  %.*f ms of sound lost, gaps concealed", ms < 10.0 ? 1 : 0, ms);
    if (gaps) {
        char c[16];
        pin_ui_format_count_short(gaps, c, sizeof(c));
        n = add_text(out, cap, n, "\n  %s sound gap%s longer than 0.68 s, not filled", c, gaps == 1 ? "" : "s");
    }
    if (!missed && !mended && !st->write_dropped && !(ms > 0) && !gaps)
        n = add_text(out, cap, n, "\n  Nothing missed");

    int buf = ST_HAS(st, device_buffer_avg) && st->device_buffer_peak >= 0;
    double rate = ST_HAS(st, usb_bytes_per_s) ? st->usb_bytes_per_s : -1;
    if (buf) {
        n = add_text(out, cap, n, "\n  Device buffer %d %% peak", st->device_buffer_peak);
        if (st->device_buffer_avg >= 0)
            n = add_text(out, cap, n, ", %d %% average", st->device_buffer_avg);
    }
    if (rate >= 0)
        n = add_text(out, cap, n, "%s%.1f MB/s", buf ? " " MIDDOT " " : "\n  ", rate / 1e6);
    if (buf || rate >= 0)
        n = add_text(out, cap, n, " (last 5 min)");
    return n;
}

void pin_format_frames_detail(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    out[0] = 0;
    int causes = st_has_causes(st), analog = st_is_analog(st);
    int frozen = causes && st->counters_frozen;
    int capturing = pin_state_is_capturing(st->state);
    size_t n = 0;
    char t[24];

    /* analog: each frame has one cause, so they add up */
    uint64_t unl = analog ? st_unlocked(st) : 0;
    uint64_t torn = analog && causes ? st->frames_damaged : 0;
    uint64_t bad = st->frames_error + unl + torn;
    uint64_t missed = causes ? st->frames_lost_transfer : analog ? 0 : st->frames_dropped;

    /* heading: whose totals these are, and the verdict */
    if (frozen) {
        char len[24], when[16] = "";
        pin_stop_format_duration(st->stop_captured_s, len, sizeof(len));
        time_t et = (time_t)st->capture_end_time;
        struct tm tm;
#ifdef _WIN32
        int ok = et > 0 && localtime_s(&tm, &et) == 0;
#else
        int ok = et > 0 && localtime_r(&et, &tm) != NULL;
#endif
        if (ok)
            snprintf(when, sizeof(when), "ended %02d:%02d, ", tm.tm_hour, tm.tm_min);
        n = add_text(out, cap, n, "Last capture (%s%s long", when, len);
        if (st->capture_files > 0)
            n = add_text(out, cap, n, ", %u file%s", st->capture_files, st->capture_files == 1 ? "" : "s");
        n = add_text(out, cap, n, ")");
    } else {
        pin_stop_format_duration(causes ? st->counters_age_s : st->elapsed_s, t, sizeof(t));
        n = add_text(out, cap, n, capturing ? "Since capture start (%s)"
                                  : ST_HAS(st, counters_reset) && st->counters_reset
                                      ? "Since the counters were reset (%s)"
                                      : "Since the input was selected (%s)", t);
    }
    if (st->frames || missed || st->frames_dropped || st->write_dropped)
        n = add_text(out, cap, n, ": %s", status_verdict(st));
    n = add_text(out, cap, n, "\n");
    n = add_share(out, cap, n, bad, st->frames, analog ? "problems" : "errors");

    if (analog) {
        uint64_t unl_rep = causes ? st->frames_unlocked_repeated : 0;
        uint64_t unl_pass = unl >= unl_rep ? unl - unl_rep : 0;
        n = add_text(out, cap, n, "\n\nSignal");
        if (unl_pass)
            n = add_frames(out, cap, n, unl_pass, " without sync, kept as they came");
        if (unl_rep)
            n = add_frames(out, cap, n, unl_rep, " without sync, frozen instead");
        if (!unl)
            n = add_text(out, cap, n, "\n  No frames without sync");
        if (causes && st->source_speed > 0) {
            double dev = (st->source_speed - 1.0) * 100.0;
            if (fabs(dev) < 0.0005)
                n = add_text(out, cap, n, "\n  Source speed: normal");
            else
                n = add_text(out, cap, n, "\n  Source speed: %.3f %% %s", fabs(dev), dev > 0 ? "fast" : "slow");
        }
        /* a group of its own: lines are missing because of the signal or of USB, the counters do not say which */
        n = add_text(out, cap, n, "\n\nIncomplete frames");
        if (torn)
            n = add_frames(out, cap, n, torn, " frozen instead (more than half of the lines missing)");
        if (st->frames_error)
            n = add_frames(out, cap, n, st->frames_error, " repaired with lines from the frame before");
        if (!torn && !st->frames_error)
            n = add_text(out, cap, n, "\n  None");
        add_computer(st, out, cap, n, missed);
        return;
    }

    /* DV / HDV: the last 5 minutes only while counting, and once they are not all there is */
    if (bad && ST_HAS(st, window_frames_error) && st->window_valid && !frozen && st->window_frames < st->frames) {
        char w[16], p[24];
        pin_ui_format_count_short(st->window_frames_error, w, sizeof(w));
        fmt_pct(st->window_frames_error, st->window_frames, p, sizeof(p));
        if (st->window_frames_error)
            n = add_text(out, cap, n, ", %s in the last 5 min (%s)", w, p);
        else
            n = add_text(out, cap, n, ", none in the last 5 min");
    }
    n = add_text(out, cap, n, "\n\nTape and deck");
    if (bad && ST_HAS(st, window_frames_error_audio)) {
        char v[16], a[16];
        pin_ui_format_count_short(st->frames_error_video, v, sizeof(v));
        pin_ui_format_count_short(st->frames_error_audio, a, sizeof(a));
        n = add_text(out, cap, n, "\n  Picture errors: %s frame%s " MIDDOT " Sound errors: %s frame%s", v,
                     st->frames_error_video == 1 ? "" : "s", a, st->frames_error_audio == 1 ? "" : "s");
    } else if (!bad) {
        n = add_text(out, cap, n, "\n  No errors");
    }
    if (st_missing(st))
        n = add_frames(out, cap, n, st_missing(st), " of the tape missing: the camera could not be brought back");
    if (ST_HAS(st, clip_head_bad))
        n = add_heads(out, cap, n, st->head_blocks, st->head_bad);
    if (causes) {
        uint64_t rep = ST_HAS(st, frames_repeated_lost) ? st->frames_repeated_lost : 0;
        uint64_t on_the_way = st->stream_kind == PIN_KIND_HDV ? 0 : missed;     /* HDV: not in frames_dropped */
        if (rep)
            n = add_frames(out, cap, n, rep, " without a readable picture, filled with the one next to it");
        if (st->frames_dropped > rep + on_the_way)
            n = add_frames(out, cap, n, st->frames_dropped - rep - on_the_way, " unreadable or incomplete, lost");
    }
    n = add_computer(st, out, cap, n, missed);

    /* the open file, once it is not all there is (a scene cut, a new pass) */
    if (capturing && !frozen && st->clip_frames > 0 && st->clip_frames != st->frames) {
        n = add_text(out, cap, n, "\n\nThis file");
        if (st->scene > 0)
            n = add_text(out, cap, n, " (scene %d)", st->scene);
        n = add_text(out, cap, n, "\n  ");
        n = add_share(out, cap, n, st->clip_frames_error, st->clip_frames, "errors");
        if (st->clip_frames_dropped) {
            char m[16];
            pin_ui_format_count_short(st->clip_frames_dropped, m, sizeof(m));
            add_text(out, cap, n, ", %s missed", m);
        }
    }
}

int pin_preview_capture_info(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (out && cap)
        out[0] = 0;
    if (!st || !st_has_causes(st) || !st->counters_frozen || st->state != PIN_STATE_READY || st->signal ||
        !(st->frames || st->frames_dropped || st->write_dropped))
        return 0;
    pin_format_frames_detail(st, out, cap);
    return 1;
}

void pin_format_sizes(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char total[32], clip[32];
    pin_ui_format_bytes(st->total_bytes_written, total, sizeof(total));
    pin_ui_format_bytes(st->clip_bytes_written, clip, sizeof(clip));
    if (st->clip_bytes_written == st->total_bytes_written || !st->clip_bytes_written)
        snprintf(out, cap, "%s", total);
    else
        snprintf(out, cap, "%s (%s this file)", total, clip);
}

void pin_format_storage_free(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char free_text[48] = "", left[48] = "";
    if (st->disk_free_bytes > 0) {
        char b[32];
        pin_ui_format_bytes(st->disk_free_bytes, b, sizeof(b));
        snprintf(free_text, sizeof(free_text), "%s free", b);
    }
    if (st->est_seconds_left >= 0)
        pin_ui_format_time_left(st->est_seconds_left, left, sizeof(left));
    snprintf(out, cap, "%s%s%s%s", free_text[0] ? MIDDOT " " : "", free_text,
             left[0] ? " " MIDDOT " " : "", left);
}

void pin_format_storage_detail(const pin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char total[32], clip[32], free_b[32], left[48] = "";
    pin_ui_format_bytes(st->total_bytes_written, total, sizeof(total));
    pin_ui_format_bytes(st->clip_bytes_written, clip, sizeof(clip));
    pin_ui_format_bytes(st->disk_free_bytes, free_b, sizeof(free_b));
    if (st->est_seconds_left >= 0)
        pin_ui_format_time_left(st->est_seconds_left, left, sizeof(left));
    int files = st->clip_bytes_written && st->clip_bytes_written != st->total_bytes_written;
    snprintf(out, cap, "Written in this capture: %s%s%s%s%s%s%s%s%s",
             total, files ? "\nWritten in the current file: " : "", files ? clip : "",
             st->disk_free_bytes > 0 ? "\nFree on the output volume: " : "",
             st->disk_free_bytes > 0 ? free_b : "",
             left[0] ? "\n" : "", left, left[0] ? " at this format" : "",
             st->disk_low ? "\n\nLow disk space: less than 1 hour or 50 GB left" : "");
}

void pin_device_display_name(const pin_device_info_t *d, char *out, size_t cap)
{
    if (!d || !out || cap == 0)
        return;
    snprintf(out, cap, "%s", d->name);
}

void pin_format_serial(const char *serial, char *out, size_t cap)
{
    pin_devsel_serial_text(serial, out, cap);
}

void pin_device_label_default(const char *serial, const char *id, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (serial && *serial) {
        pin_format_serial(serial, out, cap);
    } else {
        pin_utf8_copy(out, cap, id ? id : "");
    }
}

void pin_device_label_clean(const char *label, char *out, size_t cap)
{
    pin_ui_device_label_clean(label, PIN_DEVICE_LABEL_MAX, out, cap);
}

void pin_device_label(const char *serial, const char *id, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    char key[256], v[256] = "";
    if (pin_device_settings_key(serial, id, "label", key, sizeof(key)) == PIN_OK
        && pin_settings_get(key, v, sizeof(v)) == PIN_OK && v[0]) {
        pin_device_label_clean(v, out, cap);   /* the file may have been edited by hand */
        if (out[0])
            return;
    }
    pin_device_label_default(serial, id, out, cap);
}

pin_status_t pin_device_label_set(const char *serial, const char *id, const char *label)
{
    char key[256], clean[256], def[256];
    if (pin_device_settings_key(serial, id, "label", key, sizeof(key)) != PIN_OK)
        return PIN_ERR_ARG;
    pin_device_label_clean(label, clean, sizeof(clean));
    pin_device_label_default(serial, id, def, sizeof(def));
    if (strcasecmp(clean, def) == 0 || (serial && *serial && strcasecmp(clean, serial) == 0))
        clean[0] = 0;
    return pin_settings_set(key, clean);
}

const char *pin_device_label_title(void)
{
    return "Relabel device";
}

const char *pin_device_label_help(void)
{
    return "Relabel this device. Replaces the device serial number with this text in the device "
           "list, stored on this computer, not on the device. Use it for example to note what "
           "camera or deck you have attached to this device.";
}

const char *pin_device_label_reset_help(void)
{
    return "Reset to the device serial number";
}

void pin_device_status_text(const pin_device_info_t *d, int capturing_here, char *out, size_t cap)
{
    if (!d || !out || cap == 0)
        return;
    const char *t;
    if (capturing_here) {
        t = "Capturing";
    } else {
        switch (d->state) {
        case PIN_DEV_READY:
        case PIN_DEV_OPEN_HERE: t = "Ready"; break;
        case PIN_DEV_PREPARING: t = "Preparing" ELLIPSIS; break;
        case PIN_DEV_IN_USE: t = "In use"; break;
        case PIN_DEV_NO_DRIVER: t = "Driver missing"; break;
        case PIN_DEV_UNSUPPORTED: t = "Unsupported"; break;
        default: t = "Unknown"; break;
        }
    }
    snprintf(out, cap, "%s", t);
}

/* PIN_DEV_NO_DRIVER: on Windows no WinUSB driver is bound; on macOS / Linux it is what a
 * failed open with LIBUSB_ERROR_ACCESS maps to (pinnacle_enum.h, PINNACLE_ENUM_NO_PERMISSION):
 * on Linux a missing udev rule, on macOS another driver or program that holds the interface. */
#if defined(__ANDROID__)
/* Android: the app gets the device from UsbManager once the user allowed it; a refused or
 * expired permission is the only "cannot access" case, and there is no udev to configure. */
#define NO_DRIVER_REASON "No permission to use the USB device (allow access when Android asks, then reconnect)"
#define NO_DRIVER_PROBLEM "This app has no permission to use the USB device. Reconnect it and allow " \
                          "access when Android asks."
#define NO_DEVICES_HINT "No devices found. Connect the capture box with a USB OTG adapter."
#elif defined(_WIN32)
/* the MarvinCapture setup installs WinUSB for every supported model (packaging/windows, libwdi) */
#define NO_DRIVER_REASON "Needs the WinUSB driver (run the MarvinCapture setup again, then reconnect)"
#define NO_DRIVER_PROBLEM "This device needs the WinUSB driver. Run the MarvinCapture setup again (it " \
                          "installs the driver), then reconnect the device."
#define NO_DEVICES_HINT "No devices found. Connect the capture box (it uses the WinUSB driver the MarvinCapture " \
                        "setup installs)."
#elif defined(__APPLE__)
#define NO_DRIVER_REASON "The device could not be accessed (another driver or program holds it)"
#define NO_DRIVER_PROBLEM "This device could not be accessed: another driver or program holds it. " \
                          "Close programs that use it, then reconnect it."
#define NO_DEVICES_HINT "No devices found. Connect the capture box."
#else
#define NO_DRIVER_REASON "No permission to open the USB device (add a udev rule for vendor 2304, then reconnect)"
#define NO_DRIVER_PROBLEM "No permission to open this USB device. Add a udev rule for vendor 2304 " \
                          "(SUBSYSTEM==\"usb\", ATTR{idVendor}==\"2304\", MODE=\"0666\"), then reconnect it."
#define NO_DEVICES_HINT "No devices found. Connect the capture box and check that you may access it (udev rule)."
#endif

int pin_device_unavailable_reason(const pin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!d)
        return 0;
    switch (d->state) {
    case PIN_DEV_IN_USE:
        if (d->owner_pid)
            snprintf(out, cap, "In use by another window (pid %u)", (unsigned)d->owner_pid);
        else
            snprintf(out, cap, "In use by another program");
        return 1;
    case PIN_DEV_PREPARING:
        if (d->owner_pid)
            snprintf(out, cap, "Being prepared by another window (pid %u)", (unsigned)d->owner_pid);
        else
            snprintf(out, cap, "Being prepared by another program");
        return 1;
    case PIN_DEV_NO_DRIVER:
        snprintf(out, cap, "%s", NO_DRIVER_REASON);
        return 1;
    case PIN_DEV_UNSUPPORTED:
        snprintf(out, cap, "This model isn't supported yet");
        return 1;
    default:
        return 0;
    }
}

int pin_device_open_problem(const pin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!d || d->state == PIN_DEV_READY || d->state == PIN_DEV_OPEN_HERE)
        return 0;
    switch (d->state) {
    case PIN_DEV_IN_USE:
        if (d->owner_pid)
            snprintf(out, cap, "This device is in use by another program (process %u).", (unsigned)d->owner_pid);
        else
            snprintf(out, cap, "This device is in use by another program.");
        break;
    case PIN_DEV_PREPARING: snprintf(out, cap, "Another program is preparing this device."); break;
    case PIN_DEV_NO_DRIVER: snprintf(out, cap, "%s", NO_DRIVER_PROBLEM); break;
    case PIN_DEV_UNSUPPORTED: snprintf(out, cap, "This model is recognised but not supported yet."); break;
    default: snprintf(out, cap, "This device can't be opened right now."); break;
    }
    return 1;
}

const char *pin_no_devices_hint(void) { return NO_DEVICES_HINT; }

const char *pin_devices_list_text(int count)
{
    return count < 0 ? "Looking for devices\u2026" : count == 0 ? "No device connected" : "No device open";
}

/* "Pinnacle Studio 510-USB (NV-GS17E)": the name and the label, as the GUIs' lists show a unit. */
static void pick_unit_text(const pin_device_info_t *d, char *out, size_t cap)
{
    char label[256];
    pin_device_label(d->serial, d->id, label, sizeof(label));
    snprintf(out, cap, "%s (%s)", d->name, label);
}

/* The reason a listed unit can't be opened, starting in lower case to follow a colon. */
static void pick_reason_text(const pin_device_info_t *d, char *out, size_t cap)
{
    if (!pin_device_unavailable_reason(d, out, cap))
        snprintf(out, cap, "not available");
    if (out[0] >= 'A' && out[0] <= 'Z')
        out[0] = (char)(out[0] - 'A' + 'a');
}

static void note_add(char *note, size_t cap, const char *fmt, ...)
{
    size_t len = strlen(note);
    if (len >= cap)
        return;
    if (len > 0 && len + 1 < cap) {
        note[len++] = ' ';
        note[len] = 0;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(note + len, cap - len, fmt, ap);
    va_end(ap);
}

int pin_device_pick_initial(const pin_device_info_t *devs, int n, const char *wanted,
                            const char *remembered, char *note, size_t note_cap)
{
    char scratch[8];
    if (!note || note_cap == 0) {
        note = scratch;
        note_cap = sizeof(scratch);
    }
    note[0] = 0;
    /* copied with the caller's stride: a caller built against an older pin_device_info_t */
    pin_device_info_t list[16];
    if (!devs || n < 0)
        n = 0;
    if (n > 16)
        n = 16;
    size_t stride = n > 0 ? device_info_stride(devs) : sizeof(pin_device_info_t);
    for (int i = 0; i < n; i++) {
        memset(&list[i], 0, sizeof(list[i]));
        memcpy(&list[i], (const char *)devs + (size_t)i * stride, stride < sizeof(list[i]) ? stride : sizeof(list[i]));
        list[i].size = sizeof(list[i]);
        if (stride < sizeof(list[i]))
            list[i].hub_depth = -1;
        /* the strings must end inside their fields whatever the caller passed */
        list[i].id[sizeof(list[i].id) - 1] = 0;
        list[i].name[sizeof(list[i].name) - 1] = 0;
        list[i].serial[sizeof(list[i].serial) - 1] = 0;
    }

    pin_devsel_initial_t r;
    pin_devsel_pick_initial(list, n, wanted, remembered, &r);

    char unit[400], reason[300];
    int problem = 0;
    if (r.wanted == PIN_DEVSEL_ASK_ABSENT) {
        note_add(note, note_cap, "The device asked for on the command line (%s) is not connected.", wanted);
        problem = 1;
    } else if (r.wanted == PIN_DEVSEL_ASK_UNUSABLE) {
        pick_unit_text(&list[r.wanted_index], unit, sizeof(unit));
        pick_reason_text(&list[r.wanted_index], reason, sizeof(reason));
        note_add(note, note_cap, "The device asked for on the command line, %s, can't be opened: %s.", unit, reason);
        problem = 1;
    }
    if (r.remembered == PIN_DEVSEL_ASK_ABSENT) {
        char label[256];
        /* a serial shows its label (or "61702907"), an id as it is */
        if (strncmp(remembered, "usb:", 4) == 0)
            snprintf(label, sizeof(label), "%s", remembered);
        else
            pin_device_label(remembered, "", label, sizeof(label));
        note_add(note, note_cap, "The device used last time (%s) is not connected.", label);
        if (r.serial_unknown > 0)
            note_add(note, note_cap, "%d connected device%s could not be identified yet; it may be %s.",
                     r.serial_unknown, r.serial_unknown == 1 ? "" : "s", r.serial_unknown == 1 ? "that one" : "one of them");
        problem = 1;
    } else if (r.remembered == PIN_DEVSEL_ASK_UNUSABLE) {
        pick_unit_text(&list[r.remembered_index], unit, sizeof(unit));
        pick_reason_text(&list[r.remembered_index], reason, sizeof(reason));
        note_add(note, note_cap, "The device used last time, %s, can't be opened: %s.", unit, reason);
        problem = 1;
    }
    if (problem && r.index >= 0 && r.index != r.wanted_index && r.index != r.remembered_index) {
        pick_unit_text(&list[r.index], unit, sizeof(unit));
        note_add(note, note_cap, "Opened %s instead.", unit);
    } else if (problem && r.index >= 0 && r.index == r.remembered_index) {
        pick_unit_text(&list[r.index], unit, sizeof(unit));
        note_add(note, note_cap, "Opened the device used last time, %s, instead.", unit);
    }
    return r.index;
}

void pin_device_remember_value(const pin_device_info_t *d, char *out, size_t cap)
{
    pin_devsel_remember_value(d, out, cap);
}

#define RECENT_KEY "gui.recent_devices"
#define RECENT_CAP 1024

void pin_device_recent_add(const pin_device_info_t *d)
{
    if (!d)
        return;
    char value[PIN_NAME_MAX], old[RECENT_CAP] = "", list[RECENT_CAP];
    pin_devsel_remember_value(d, value, sizeof(value));
    if (!value[0])
        return;
    if (pin_settings_get(RECENT_KEY, old, sizeof(old)) != PIN_OK)
        old[0] = 0;
    pin_devsel_recent_add(old, value, d->id, d->name, list, sizeof(list));
    if (strcmp(list, old) != 0)
        pin_settings_set(RECENT_KEY, list);
}

int pin_device_recent(int index, char *value, size_t value_cap, char *text, size_t text_cap)
{
    if (!value || !value_cap || !text || !text_cap)
        return 0;
    value[0] = text[0] = 0;
    char list[RECENT_CAP] = "", v[PIN_NAME_MAX], name[PIN_NAME_MAX];
    if (pin_settings_get(RECENT_KEY, list, sizeof(list)) != PIN_OK)
        return 0;
    /* one device is not worth a menu */
    if (!pin_devsel_recent_get(list, 1, v, sizeof(v), name, sizeof(name)) ||
        !pin_devsel_recent_get(list, index, v, sizeof(v), name, sizeof(name)))
        return 0;
    int is_id = strncmp(v, "usb:", 4) == 0;
    char label[256];
    pin_device_label(is_id ? "" : v, is_id ? v : "", label, sizeof(label));
    snprintf(value, value_cap, "%s", v);
    if (name[0])
        snprintf(text, text_cap, "%s (%s)", name, label);
    else
        snprintf(text, text_cap, "%s", label);
    return 1;
}

const char *pin_device_recent_heading(void) { return "Recent devices"; }

uint32_t pin_device_holder_pid(const char *want)
{
    if (!want || !*want)
        return 0;
    pin_device_info_t devs[16];
    memset(devs, 0, sizeof(devs));
    for (int i = 0; i < 16; i++)
        devs[i].size = sizeof(devs[i]);
    int n = pin_enumerate(devs, 16);
    if (n > 16)
        n = 16;
    pin_devsel_initial_t r;
    pin_devsel_pick_initial(devs, n, want, NULL, &r);
    if (r.wanted_index < 0)
        return 0;
    const pin_device_info_t *d = &devs[r.wanted_index];
    return d->state == PIN_DEV_IN_USE || d->state == PIN_DEV_PREPARING ? d->owner_pid : 0;
}

int pin_device_fd_problem(const pin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!d || d->vid != PINNACLE_VID)
        return 0;
    const pinnacle_model_t *m = pinnacle_model_lookup(d->pid);
    if (!m || !m->supported || pinnacle_model_fd_ok(m))
        return 0;   /* fine, or not driven at all (pin_device_unavailable_reason says so) */
    snprintf(out, cap, "The %s is not supported on Android yet: after the app loads its USB "
             "controller firmware it reappears as a new USB device, which the app cannot follow yet.",
             m->name);
    return 1;
}

int pin_poll_event(pin_session_t *s, pin_event_t *out)
{
    WATCHED(int, pin_session_poll_event(s, out));
}

static const char *state_log_text(pin_state_t s)
{
    switch (s) {
    case PIN_STATE_CLOSED: return "closed";
    case PIN_STATE_PREPARING: return "preparing the device";
    case PIN_STATE_READY: return "ready";
    case PIN_STATE_CAPTURING: return "capturing";
    case PIN_STATE_STOPPING: return "finishing the files";
    case PIN_STATE_REWINDING: return "rewinding the tape before the capture";
    case PIN_STATE_ERROR: return "error";
    }
    return "unknown state";
}

int pin_format_event(const pin_event_t *e, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!e)
        return 0;
    const char *t = e->text;
    switch (e->kind) {
    case PIN_EVT_STATE:
        snprintf(out, cap, "Session: %s", state_log_text((pin_state_t)e->a));
        break;
    case PIN_EVT_FILE_OPENED:
        snprintf(out, cap, "File opened: %s", t);
        break;
    case PIN_EVT_FILE_CLOSED:
        if (e->a == PIN_OK)
            snprintf(out, cap, "File closed: %s", t);
        else
            snprintf(out, cap, "File closed with an error (%s): %s", pin_strerror((pin_status_t)e->a), t);
        break;
    case PIN_EVT_SCENE:
        snprintf(out, cap, "Scene %d started", (int)e->a);
        break;
    case PIN_EVT_RETRY:     /* the text says "Retry" itself */
        snprintf(out, cap, "%s", t[0] ? t : "Retry: idle");
        break;
    case PIN_EVT_DECK:
        snprintf(out, cap, "Deck: %s",
                 e->a == PIN_DECK_UNKNOWN ? "Unknown" : pin_deck_state_name((pin_deck_state_t)e->a));
        break;
    case PIN_EVT_INPUT_FORMAT:
        snprintf(out, cap, "Input signal or format changed");
        break;
    case PIN_EVT_LOG:
    case PIN_EVT_MESSAGE:
        snprintf(out, cap, "%s", t);
        break;
    case PIN_EVT_ERROR:
        snprintf(out, cap, "Error: %s", t[0] ? t : pin_strerror((pin_status_t)e->a));
        break;
    case PIN_EVT_DONE:
        snprintf(out, cap, "Script finished, exit code %d%s%s", (int)e->a, t[0] ? ": " : "", t);
        break;
    case PIN_EVT_DEVICES:
        snprintf(out, cap, "Device list changed");
        break;
    case PIN_EVT_CAPTURE_ENDED:
        snprintf(out, cap, "Capture ended: %s", t);
        break;
    case PIN_EVT_STEP:
        snprintf(out, cap, "Script step %d: %s", (int)e->a + 1, t);
        break;
    case PIN_EVT_NO_VIDEO:
        return 0;
    default:
        snprintf(out, cap, "Event %d (%d)%s%s", (int)e->kind, (int)e->a, t[0] ? ": " : "", t);
        break;
    }
    pin_utf8_trim_end(out);     /* a short buffer cuts the text: not inside a character */
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = 0;
    return 1;
}

static int g_log_level = 1;

void pin_set_log_level(int level)
{
    g_log_level = level;
    /* the log file gets info and up whatever the console shows, and debug lines with --debug */
    pin_diag_log_file_level(level < PIN_LOG_INFO ? level : PIN_LOG_INFO);
}

pin_status_t pin_log_file_start(const char *dir, const char *prefix, char *path_out, size_t cap)
{
    return pin_diag_log_file_start(dir, prefix, path_out, cap) == 0 ? PIN_OK : PIN_ERR_IO;
}

void pin_log_file_write(const char *line) { pin_diag_log_file_text(line); }
void pin_log_file_stop(void) { pin_diag_log_file_stop(); }

pin_status_t pin_log_file_path(char *out, size_t cap)
{
    if (!out || cap == 0)
        return PIN_ERR_ARG;
    if (pin_diag_log_file_path(out, cap) == 0)
        return PIN_OK;
    /* none, or a buffer too short for it */
    char probe[2048];
    return pin_diag_log_file_path(probe, sizeof(probe)) == 0 ? PIN_ERR_ARG : PIN_ERR_STATE;
}
void pin_ui_heartbeat(int alive) { pin_diag_heartbeat(alive); }

static void api_log_sink(pin_log_level_t level, const char *msg, void *user)
{
    (void)user;
    pin_diag_log_file_line((int)level, msg);
    if ((int)level < g_log_level)
        return;
    pin_session_push_event(NULL, PIN_EVT_LOG, (int32_t)level, msg);
}

__attribute__((constructor))
static void pin_api_init(void)
{
    pin_log_set_sink(api_log_sink, NULL);
    /* the analog inputs: our acap / araw images through pin_anacap (pin_asrc_anacap.h) */
    pin_session_set_analog_source(pin_asrc_anacap_ops());
}

/* ========================================================================
 * preview
 * ==================================================================== */

int pin_preview_wait(pin_session_t *s, uint64_t after_seq, int timeout_ms)
{
    return s ? pin_previewer_wait(s->preview, after_seq, timeout_ms) : -1;
}

pin_status_t pin_preview_lock(pin_session_t *s, pin_frame_t *out)
{
    if (!s || !out) return PIN_ERR_ARG;
    out->size = sizeof(*out);
    return pin_previewer_lock(s->preview, out);
}

void pin_preview_unlock(pin_session_t *s) { if (s) pin_previewer_unlock(s->preview); }

pin_status_t pin_preview_lock_due(pin_session_t *s, double now, pin_frame_t *out)
{
    if (!s || !out) return PIN_ERR_ARG;
    out->size = sizeof(*out);
    return pin_previewer_lock_due(s->preview, now, out);
}

int pin_preview_next_time(pin_session_t *s, double *t)
{
    return s && t ? pin_previewer_next_time(s->preview, t) : 0;
}

double pin_clock_now(void) { return pin_previewer_clock(); }

/* ========================================================================
 * playback of captured files (pin_playback.c)
 * ==================================================================== */

pin_status_t pin_media_probe(const char *utf8_path, pin_media_info_t *out)
{
    if (!out || out->size != sizeof(*out))
        return out ? PIN_ERR_ABI : PIN_ERR_ARG;
    return pin_playback_probe(utf8_path, out);
}

pin_status_t pin_media_thumbnail(const char *utf8_path, int max_w, int max_h, uint32_t *argb,
                                 int *out_w, int *out_h)
{
    return pin_playback_thumbnail(utf8_path, max_w, max_h, argb, out_w, out_h);
}

pin_status_t pin_player_open(const char *utf8_path, pin_player_t **out)
{
    WATCHED(pin_status_t, pin_playback_open(utf8_path, out));
}

void pin_player_close(pin_player_t *p) { WATCHED_VOID(pin_playback_close(p)); }

void pin_player_play(pin_player_t *p) { pin_playback_play(p); }
void pin_player_pause(pin_player_t *p) { pin_playback_pause(p); }
void pin_player_seek(pin_player_t *p, double seconds) { pin_playback_seek(p, seconds); }

pin_status_t pin_player_get_status(pin_player_t *p, pin_player_status_t *out)
{
    if (!p || !out)
        return PIN_ERR_ARG;
    if (out->size != sizeof(*out))
        return PIN_ERR_ABI;
    return pin_playback_status(p, out);
}

int pin_player_wait(pin_player_t *p, uint64_t after_seq, int timeout_ms)
{
    return pin_playback_wait(p, after_seq, timeout_ms);
}

pin_status_t pin_player_lock_due(pin_player_t *p, double now, pin_frame_t *out)
{
    if (!p || !out)
        return PIN_ERR_ARG;
    return pin_playback_lock_due(p, now, out);
}

void pin_player_unlock(pin_player_t *p) { pin_playback_unlock(p); }

int pin_player_next_time(pin_player_t *p, double *t) { return pin_playback_next_time(p, t); }

int pin_player_audio_read(pin_player_t *p, int16_t *out, int max_frames, double latency)
{
    return pin_playback_audio_read(p, out, max_frames, latency);
}

void pin_preview_enable(pin_session_t *s, int enabled) { if (s) pin_previewer_enable(s->preview, enabled); }

void pin_set_aspect(pin_session_t *s, pin_aspect_t aspect) { WATCHED_VOID(pin_session_set_aspect(s, aspect)); }

void pin_fit_rect(int dar_num, int dar_den, int w, int h, int *x, int *y, int *rw, int *rh)
{
    if (dar_num <= 0 || dar_den <= 0 || w <= 0 || h <= 0) {
        if (x) *x = 0;
        if (y) *y = 0;
        if (rw) *rw = w;
        if (rh) *rh = h;
        return;
    }
    double target = (double)dar_num / dar_den;
    double surface = (double)w / h;
    int out_w, out_h;
    if (surface > target) {
        out_h = h;
        out_w = (int)(h * target + 0.5);
    } else {
        out_w = w;
        out_h = (int)(w / target + 0.5);
    }
    if (x) *x = (w - out_w) / 2;
    if (y) *y = (h - out_h) / 2;
    if (rw) *rw = out_w;
    if (rh) *rh = out_h;
}

/* BT.601/BT.709 Y'CbCr -> R'G'B', limited or full range, as a 3x4
 * row-major matrix expecting 0..1 normalised Y'CbCr samples (Cb/Cr already
 * shifted so 0.5 is neutral). Standard ITU-R conversion constants. */
void pin_yuv_to_rgb_matrix(pin_matrix_t m, int full_range, float out[12])
{
    double kb, kr;
    if (m == PIN_MATRIX_BT709) { kb = 0.0722; kr = 0.2126; }
    else { kb = 0.114; kr = 0.299; } /* BT.601 */
    double kg = 1.0 - kb - kr;

    double y_scale = full_range ? 1.0 : 255.0 / 219.0;
    double y_off = full_range ? 0.0 : -16.0 / 255.0 * y_scale;
    double c_scale = full_range ? 1.0 : 255.0 / 224.0;

    double r_v = 2.0 * (1.0 - kr) * c_scale;
    double b_u = 2.0 * (1.0 - kb) * c_scale;
    double g_u = -2.0 * (1.0 - kb) * kb / kg * c_scale;
    double g_v = -2.0 * (1.0 - kr) * kr / kg * c_scale;

    /* rows: R, G, B; columns: Y, Cb, Cr, offset. The samples go in as they
     * are, 0..1 (pin_api.h), so centring the chroma on 0.5 is folded into
     * the offset column rather than left to each GUI's shader. */
    out[0] = (float)y_scale; out[1] = 0.0f;         out[2] = (float)r_v;
    out[3] = (float)(y_off - 0.5 * r_v);
    out[4] = (float)y_scale; out[5] = (float)g_u;    out[6] = (float)g_v;
    out[7] = (float)(y_off - 0.5 * (g_u + g_v));
    out[8] = (float)y_scale; out[9] = (float)b_u;    out[10] = 0.0f;
    out[11] = (float)(y_off - 0.5 * b_u);
}

/* ========================================================================
 * audio monitoring
 * ==================================================================== */

void pin_monitor_enable(pin_session_t *s, int enabled) { WATCHED_VOID(pin_session_monitor_enable(s, enabled)); }

int pin_monitor_read(pin_session_t *s, int16_t *out, int max_frames)
{
    return pin_session_monitor_read(s, out, max_frames);
}

int pin_monitor_available(pin_session_t *s)
{
    return pin_session_monitor_available(s);
}

/* ========================================================================
 * settings
 * ==================================================================== */

static pin_status_t pin_settings_get_impl(const char *key, char *out, size_t cap);

/* settings file I/O (a write syncs it to disk): watched */
pin_status_t pin_settings_get(const char *key, char *out, size_t cap) { WATCHED(pin_status_t, pin_settings_get_impl(key, out, cap)); }

static pin_status_t pin_settings_get_impl(const char *key, char *out, size_t cap)
{
    if (!key || !out || cap == 0)
        return PIN_ERR_ARG;
    out[0] = 0;
    char path[PIN_PATH_MAX];
    if (pin_settings_default_path(path, sizeof(path)) != 0)
        return PIN_ERR_IO;
    switch (pin_settings_read(path, key, out, cap)) {
    case 0: return PIN_OK;
    case PIN_SETTINGS_TRUNCATED: return PIN_ERR_ARG;   /* out holds the value cut at a character */
    case PIN_SETTINGS_IO: return PIN_ERR_IO;
    default: return PIN_ERR_ARG;                       /* a section name of 64+ characters */
    }
}

/* The settings of a unit kept under its USB port path (id) before its serial was known move to
 * the serial's key the first time both are given, so the key of a unit does not change under
 * it when the serial becomes known (a probe that failed at first, or the open session
 * publishing it). Once per pair and process; a failed move is tried again next time. */
static void device_settings_migrate(const char *serial, const char *id)
{
    enum { N = 8 };
    static struct { char serial[PIN_NAME_MAX], id[PIN_NAME_MAX]; } done[N];
    static unsigned next;
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < N; i++) {
        if (strcmp(done[i].serial, serial) == 0 && strcmp(done[i].id, id) == 0) {
            pthread_mutex_unlock(&mtx);
            return;
        }
    }
    char from[160], to[160], path[PIN_PATH_MAX];
    if (pin_settings_device_key("", id, NULL, from, sizeof(from)) == 0 &&
        pin_settings_device_key(serial, id, NULL, to, sizeof(to)) == 0 &&
        pin_settings_default_path(path, sizeof(path)) == 0) {
        /* both end in the '.' that splits a key: the section names are without it */
        from[strlen(from) - 1] = 0;
        to[strlen(to) - 1] = 0;
        if (pin_settings_migrate_section(path, from, to) == 0) {
            snprintf(done[next % N].serial, PIN_NAME_MAX, "%s", serial);
            snprintf(done[next % N].id, PIN_NAME_MAX, "%s", id);
            next++;
        }
    }
    pthread_mutex_unlock(&mtx);
}

pin_status_t pin_device_settings_key(const char *serial, const char *id, const char *key,
                                    char *out, size_t cap)
{
    if (!out || cap == 0)
        return PIN_ERR_ARG;
    if (serial && *serial && id && *id)
        device_settings_migrate(serial, id);
    return pin_settings_device_key(serial, id, key, out, cap) == 0 ? PIN_OK : PIN_ERR_ARG;
}

static pin_status_t pin_settings_set_impl(const char *key, const char *value);

/* settings file I/O (a write syncs it to disk): watched */
pin_status_t pin_settings_set(const char *key, const char *value) { WATCHED(pin_status_t, pin_settings_set_impl(key, value)); }

static pin_status_t pin_settings_set_impl(const char *key, const char *value)
{
    if (!key || !value)
        return PIN_ERR_ARG;
    char path[PIN_PATH_MAX];
    if (pin_settings_default_path(path, sizeof(path)) != 0)
        return PIN_ERR_IO;
    const pin_settings_kv_t kv = { key, value };
    switch (pin_settings_update(path, &kv, 1)) {
    case 0: return PIN_OK;
    case PIN_SETTINGS_BAD_KEY: return PIN_ERR_ARG;
    default: return PIN_ERR_IO;
    }
}

/* ========================================================================
 * command line: settings + actions (engine/pin_script*.c)
 * ==================================================================== */

pin_status_t pin_script_parse(int argc, const char *const *argv, pin_script_t **out, char *err,
                              size_t err_cap)
{
    return pin_script_parse_args(argc, argv, out, err, err_cap);
}

void pin_script_free(pin_script_t *sc) { pin_script_destroy(sc); }

const char *pin_script_help(void) { return pin_script_help_text(); }

int pin_script_help_requested(const pin_script_t *sc) { return sc && sc->help; }

int pin_script_version_requested(const pin_script_t *sc) { return sc && sc->version; }

int pin_script_list_devices_requested(const pin_script_t *sc) { return sc && sc->list_devices; }

const char *pin_script_device(const pin_script_t *sc)
{
    return sc && sc->has_device ? sc->device : NULL;
}

const char *pin_script_log_path(const pin_script_t *sc)
{
    return sc && sc->log_path[0] ? sc->log_path : NULL;
}

int pin_script_debug(const pin_script_t *sc) { return sc && sc->debug; }

int pin_script_exit_when_done(const pin_script_t *sc) { return sc && sc->exit_when_done; }

int pin_script_step_count(const pin_script_t *sc) { return sc ? sc->nsteps : 0; }

int pin_script_needs_session(const pin_script_t *sc) { return sc && sc->nsteps > 0; }

pin_status_t pin_script_settings(const pin_script_t *sc, pin_script_settings_t *out)
{
    if (!sc || !out)
        return PIN_ERR_ARG;
    /* a caller compiled before the format settings or the controls array were appended gets
     * the old layout */
    size_t n = out->size == sizeof(*out) ? sizeof(*out)
               : out->size == offsetof(pin_script_settings_t, has_pcm_audio) ||
                         out->size == offsetof(pin_script_settings_t, controls) ||
                         out->size == offsetof(pin_script_settings_t, has_deinterlace) ? out->size : 0;
    if (n == 0)
        return PIN_ERR_ABI;
    memcpy(out, &sc->initial, n);
    out->size = (uint32_t)n;
    return PIN_OK;
}

pin_status_t pin_script_run(pin_session_t *s, const pin_script_t *sc)
{
    /* for a deck error to name the other units attached (pin_script_run.c) */
    pin_session_devices_set_lister(pin_enumerate);
    return pin_session_script_run(s, sc);
}

pin_status_t pin_script_cancel(pin_session_t *s)
{
    return pin_session_script_cancel(s);
}
