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
 * marvin-core: the exported ABI (marvin_api.h). Every function here is a
 * thin wrapper over src/engine (mostly marvin_session.h) and the hardware-free
 * engine modules (marvin_settings.h, marvin_script.h) -- no logic of its own
 * beyond argument checking and translating between this library's frozen
 * public types and the engine's internal ones. See src/engine/marvin_session.h
 * for what actually happens.
 */

#include "marvin_api.h"
#include "../engine/marvin_session.h"
#include "../engine/marvin_session_priv.h" /* marvin_session_push_event(NULL, ...) and s->preview */
#include "../engine/marvin_deck.h"
#include "../engine/marvin_deck_modes.h"
#include "../engine/marvin_format_opts.h"
#include "../engine/marvin_playback.h"
#include "../engine/marvin_handover.h"
#include "../engine/marvin_diag.h"
#include "../engine/marvin_settings.h"
#include "../engine/marvin_script.h"
#include "../engine/marvin_stop.h"
#include "../engine/marvin_ui_text.h"
#include "../engine/marvin_controls.h"
#include "../engine/marvin_swdec.h"
#include "../engine/marvin_asrc_anacap.h"
#include "../engine/marvin_aplayout.h"
#include "../engine/marvin_dvplay.h"
#include "../engine/marvin_update.h"
#include "../engine/marvin_usb_topology.h"
#include "../engine/marvin_devsel.h"
#include "../engine/marvin_devbuf.h"
#include "../core/marvin_host_perf.h"
#include "../core/marvin_thread_boost.h"
#include "../core/marvin_hw_enum.h"
#include "../core/marvin_hw_lock.h"
#include "../core/marvin_hw_model.h"
#include "../core/marvin_hw_mode.h"
#include "../core/marvin_log.h"
#include "../core/marvin_str.h"
#include "../sinks/marvin_hwenc.h"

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

/* The calls a GUI makes from its UI thread are watched (marvin_diag.h): a slow one is logged when
 * it returns, a stuck one while it runs. */
#define WATCHED(type, expr)                                                                       \
    do {                                                                                          \
        marvin_diag_call_t cw_;                                                                   \
        marvin_diag_call_enter(&cw_, __func__);                                                   \
        type r_ = (expr);                                                                         \
        marvin_diag_call_leave(&cw_);                                                             \
        return r_;                                                                                \
    } while (0)
#define WATCHED_VOID(stmt)                                                                        \
    do {                                                                                          \
        marvin_diag_call_t cw_;                                                                   \
        marvin_diag_call_enter(&cw_, __func__);                                                   \
        stmt;                                                                                     \
        marvin_diag_call_leave(&cw_);                                                             \
    } while (0)

/* ========================================================================
 * version / errors
 * ==================================================================== */

uint32_t marvin_api_version(void) { return MARVIN_API_VERSION; }

const char *marvin_version_string(void)
{
    return "marvin-core " MARVIN_APP_VERSION;
}

const char *marvin_app_version(void) { return MARVIN_APP_VERSION; }

const char *marvin_app_about(void)
{
    return "Open-source driver and capture app for the Pinnacle MovieBox USB boxes (500-USB, 510-USB, "
           "700-USB, 710-USB, MovieBox Deluxe): DV and HDV over FireWire, S-Video and composite. "
           "It runs on its own USB controller firmware and FPGA images.";
}

void marvin_format_update(const marvin_update_info_t *info, char *out, size_t cap)
{
    marvin_update_format(info, out, cap);
}

#define UPDATE_KEY_LAST "update.last_check"
#define UPDATE_KEY_LATEST "update.latest"
#define UPDATE_KEY_URL "update.download_url"
#define UPDATE_KEY_NOTES "update.release_notes"   /* newlines as \n, see marvin_update_notes_encode */
#define UPDATE_NOTES_LINE 3000   /* the settings file reads lines of up to 4096 bytes */

const char *marvin_update_url(void) { return marvin_update_address(); }

int marvin_update_due(int64_t now)
{
    if (!marvin_update_address()[0])
        return 0;
    char v[64] = "";
    marvin_settings_get(UPDATE_KEY_LAST, v, sizeof(v));
    return marvin_update_interval_elapsed((int64_t)strtoll(v, NULL, 10), now);
}

/* Remembers a successful check: the result first, the time last (a check counts only once its
 * result is kept). */
static int update_remember(const marvin_update_info_t *info, int64_t now)
{
    char v[32];
    snprintf(v, sizeof(v), "%lld", (long long)now);
    char notes[UPDATE_NOTES_LINE];
    marvin_update_notes_encode(info->notes, notes, sizeof(notes));
    char path[MARVIN_PATH_MAX];
    if (marvin_settings_default_path(path, sizeof(path)) != 0)
        return -1;
    /* one load and one save, so a concurrent settings write cannot fall between the keys */
    const marvin_settings_kv_t kv[] = {
        { UPDATE_KEY_LATEST, info->latest },
        { UPDATE_KEY_URL, info->download_url },
        { UPDATE_KEY_NOTES, notes },
        { UPDATE_KEY_LAST, v },
    };
    int rc = marvin_settings_update(path, kv, sizeof(kv) / sizeof(kv[0]));
    if (rc != 0)
        marvin_logf(MARVIN_LOG_WARN, "settings: could not remember the update check (%s)\n",
                    rc == MARVIN_SETTINGS_BAD_KEY ? "a value cannot be stored" : "the file cannot be written");
    return rc;
}

marvin_status_t marvin_update_check_json(const char *json, size_t len, int64_t now, marvin_update_info_t *info)
{
    if (!json || !info)
        return MARVIN_ERR_ARG;
    if (info->size < sizeof(*info))
        return MARVIN_ERR_ABI;
    if (marvin_update_from_json(json, len, MARVIN_APP_VERSION, info) != 0)
        return MARVIN_ERR_IO;
    update_remember(info, now);
    return MARVIN_OK;
}

int marvin_update_refresh(marvin_update_info_t *info, uint32_t timeout_ms)
{
    if (!info || info->size < sizeof(*info))
        return 0;
    int64_t now = (int64_t)time(NULL);
    if (marvin_update_due(now)) {
        marvin_update_info_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        fresh.size = sizeof(fresh);
        if (marvin_update_net_check(&fresh, timeout_ms) == MARVIN_OK) {
            update_remember(&fresh, now);
            uint32_t size = info->size;
            memcpy(info, &fresh, sizeof(fresh));
            info->size = size;
            return info->available;
        }
    }
    return marvin_update_known(info);
}

int marvin_update_known(marvin_update_info_t *info)
{
    if (!info || info->size < sizeof(*info))
        return 0;
    uint32_t size = info->size;
    memset(info, 0, sizeof(*info));
    info->size = size;
    snprintf(info->current, sizeof(info->current), "%s", MARVIN_APP_VERSION);
    marvin_settings_get(UPDATE_KEY_LATEST, info->latest, sizeof(info->latest));
    marvin_settings_get(UPDATE_KEY_URL, info->download_url, sizeof(info->download_url));
    char notes[UPDATE_NOTES_LINE] = "";
    marvin_settings_get(UPDATE_KEY_NOTES, notes, sizeof(notes));
    marvin_update_notes_decode(notes, info->notes, sizeof(info->notes));
    info->available = info->latest[0] && marvin_update_compare(info->latest, info->current) > 0;
    return info->available;
}

const char *marvin_error_text(marvin_status_t s)
{
    switch (s) {
    case MARVIN_OK: return "";
    case MARVIN_ERR_ABI: return "The parts of MarvinCapture do not match. Install it again.";
    case MARVIN_ERR_ARG: return "One of the settings is not valid.";
    case MARVIN_ERR_STATE: return "This is not possible right now.";
    case MARVIN_ERR_NOT_FOUND: return "The device was not found. Check that it is plugged in.";
    case MARVIN_ERR_BUSY: return "Another program is using the device. Close it and try again.";
#ifdef _WIN32
    case MARVIN_ERR_NO_DRIVER: return "The device's driver is not installed. Run the MarvinCapture setup again.";
#else
    case MARVIN_ERR_NO_DRIVER: return "There is no driver for the device.";
#endif
    case MARVIN_ERR_USB: return "The USB connection to the device failed. Unplug the device and plug it back in.";
    case MARVIN_ERR_FIRMWARE: return "The device could not be started (firmware). Unplug it and plug it back in; "
                                  "if that does not help, install MarvinCapture again.";
    case MARVIN_ERR_NOT_READY: return "The device is not ready. Unplug it and plug it back in.";
    case MARVIN_ERR_NO_CAMERA: return "No camera or deck was found on the FireWire port.";
    case MARVIN_ERR_DECK: return "The camera or deck did not accept the command.";
    case MARVIN_ERR_IO: return "The file or folder could not be read or written.";
    case MARVIN_ERR_EXISTS: return "A file with this name already exists.";
    case MARVIN_ERR_DISK_FULL: return "The disk is full.";
    case MARVIN_ERR_CODEC: return "The file format or the video encoder failed.";
    case MARVIN_ERR_NOMEM: return "There is not enough memory.";
    case MARVIN_ERR_INTERNAL: return "Something went wrong inside MarvinCapture. The log file has the details.";
    case MARVIN_ERR_UNSUPPORTED: return "This is not available.";
    case MARVIN_ERR_UNPLUGGED: return "The device was disconnected.";
    }
    return "Unknown error.";
}

const char *marvin_strerror(marvin_status_t s)
{
    switch (s) {
    case MARVIN_OK: return "ok";
    case MARVIN_ERR_ABI: return "ABI/struct size mismatch";
    case MARVIN_ERR_ARG: return "invalid argument";
    case MARVIN_ERR_STATE: return "not allowed in the current state";
    case MARVIN_ERR_NOT_FOUND: return "device not found";
    case MARVIN_ERR_BUSY: return "device is in use by another process";
    case MARVIN_ERR_NO_DRIVER: return "no driver for the device (Windows: run the MarvinCapture setup again, it installs WinUSB)";
    case MARVIN_ERR_USB: return "USB error";
    case MARVIN_ERR_FIRMWARE: return "FPGA bitstream problem";
    case MARVIN_ERR_NOT_READY: return "the unit is not ready (replug it)";
    case MARVIN_ERR_NO_CAMERA: return "no camera/deck found on the 1394 bus";
    case MARVIN_ERR_DECK: return "deck command rejected or timed out";
    case MARVIN_ERR_IO: return "file system error";
    case MARVIN_ERR_EXISTS: return "output file already exists";
    case MARVIN_ERR_DISK_FULL: return "disk full";
    case MARVIN_ERR_CODEC: return "muxer/encoder error";
    case MARVIN_ERR_NOMEM: return "out of memory";
    case MARVIN_ERR_INTERNAL: return "internal error";
    case MARVIN_ERR_UNSUPPORTED: return "not available";
    case MARVIN_ERR_UNPLUGGED: return "the device was disconnected";
    }
    return "?";
}

marvin_status_t marvin_set_firmware_dir(const char *utf8_dir)
{
    return marvin_session_set_firmware_dir(utf8_dir);
}

marvin_status_t marvin_set_app_dirs(const char *config_dir, const char *runtime_dir, const char *temp_dir)
{
    return marvin_session_set_app_dirs(config_dir, runtime_dir, temp_dir);
}

/* ========================================================================
 * devices / enumeration
 * ==================================================================== */

/* The caller's array stride: its sizeof(marvin_device_info_t) as compiled
 * (out[0].size), so a caller built before an appended field still gets its
 * own layout; 0 or anything below the oldest layout means ours. */
static size_t device_info_stride(const marvin_device_info_t *out)
{
    size_t s = out->size;
    return s >= offsetof(marvin_device_info_t, hub_depth) ? s : sizeof(marvin_device_info_t);
}

/* Copies a filled entry into the caller's slot, no more than it has room for. */
static void device_info_store(marvin_device_info_t *out, int index, size_t stride, marvin_device_info_t *d)
{
    d->size = (uint32_t)stride;
    memcpy((char *)out + (size_t)index * stride, d, stride < sizeof(*d) ? stride : sizeof(*d));
}

const char *marvin_usb_hub_hint(void) { return marvin_usb_hub_hint_text(); }

int marvin_device_table_text(const marvin_device_info_t *devs, int n, int shown, char *out, size_t cap,
                             int *no_driver, int *behind_hub)
{
    if (!out || !cap)
        return 0;
    return marvin_devsel_table_text(out, cap, devs, n, shown, -1, no_driver, behind_hub);
}

int marvin_device_filter(marvin_device_info_t *devs, int n, const char *device_id)
{
    return marvin_devsel_filter(devs, n, device_id);
}

void marvin_device_no_match_text(const char *device_id, int connected, char *out, size_t cap)
{
    if (out && cap)
        marvin_devsel_no_match_text(device_id ? device_id : "", connected, out, cap);
}

int marvin_perf_check(void) { return marvin_host_perf_check(); }
const char *marvin_perf_text(int kind) { return marvin_host_perf_text(kind); }
const char *marvin_perf_fix(int kind) { return marvin_host_perf_fix(kind); }

void marvin_set_cpu_keep_busy(int mode)
{
    /* marvin_keep_busy_t and the core's MARVIN_THREAD_KEEP_BUSY_* are the same numbers */
    marvin_thread_set_keep_busy(mode);
}

marvin_status_t marvin_usb_model(uint16_t vid, uint16_t pid, marvin_device_info_t *out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    const marvin_hw_model_t *m = vid == MARVIN_HW_VID ? marvin_hw_model_lookup(pid) : NULL;
    if (!m)
        return MARVIN_ERR_NOT_FOUND;
    marvin_device_info_t d;
    memset(&d, 0, sizeof(d));
    snprintf(d.name, sizeof(d.name), "%s", m->name);
    d.vid = vid;
    d.pid = pid;
    d.state = m->supported ? MARVIN_DEV_READY : MARVIN_DEV_UNSUPPORTED;
    d.hub_depth = -1;   /* not known for a device the core did not enumerate */
    device_info_store(out, 0, device_info_stride(out), &d);
    return MARVIN_OK;
}

/* A unit that gets its USB controller firmware from the host (MovieBox Deluxe) leaves the bus
 * for a few seconds during its own bring-up and comes back on the same port. Without this, a
 * GUI saw its open device vanish, closed the session (which only ends once the bring-up step
 * finishes) and opened the unit again at once, which hit the still-held lock: "in use by another
 * process". So while this process's session is still preparing such a unit, the last listing of
 * it stands in for it. A unit really unplugged then fails the bring-up, the session goes to
 * ERROR, the lock leaves PREPARING and the entry goes. */
static pthread_mutex_t g_last_enum_mtx = PTHREAD_MUTEX_INITIALIZER;
static marvin_hw_enum_entry_t g_last_enum[16];
static int g_last_enum_n;

static int keep_reenumerating(marvin_hw_enum_entry_t *entries, int total)
{
    pthread_mutex_lock(&g_last_enum_mtx);
    for (int i = 0; i < g_last_enum_n && total < 16; i++) {
        const marvin_hw_enum_entry_t *prev = &g_last_enum[i];
        int present = 0;
        for (int j = 0; j < total && !present; j++)
            present = strcmp(entries[j].id, prev->id) == 0;
        const marvin_hw_model_t *m = marvin_hw_model_lookup(prev->pid);
        if (present || !m || m->fx2_board != MARVIN_HW_MODEL_FX2_DELUXE)
            continue;
        marvin_hw_lock_info_t li;
        if (marvin_hw_lock_query(prev->id, &li) == MARVIN_HW_OK && li.held &&
            li.owner_pid == (uint32_t)getpid() && li.state == MARVIN_HW_LOCK_PREPARING) {
            entries[total] = *prev;
            entries[total].state = MARVIN_HW_ENUM_IN_USE;
            entries[total].owner_pid = li.owner_pid;
            total++;
        }
    }
    memcpy(g_last_enum, entries, (size_t)total * sizeof(entries[0]));
    g_last_enum_n = total;
    pthread_mutex_unlock(&g_last_enum_mtx);
    return total;
}

int marvin_enumerate(marvin_device_info_t *out, int max)
{
    marvin_hw_enum_entry_t entries[16];
    int n = marvin_hw_enumerate(entries, 16);
    int total = keep_reenumerating(entries, n > 16 ? 16 : n);
    int written = 0;
    size_t stride = out && max > 0 ? device_info_stride(out) : sizeof(marvin_device_info_t);
    if (!out)
        max = 0;

    for (int i = 0; i < total && written < max; i++) {
        marvin_device_info_t dev_buf;
        marvin_device_info_t *d = &dev_buf;
        marvin_devsel_fill_info(&entries[i], d);
        device_info_store(out, written, stride, d);
        written++;
    }
    int total_out = total;

    /* Replay virtual device: MARVIN_REPLAY=<file>, or marvin_set_replay_file(),
     * shows up as one extra "replay:<basename>" entry in state READY -- see
     * the plan's "Replay/virtual device". */
    const char *replay = getenv("MARVIN_REPLAY");
    char global_replay[MARVIN_PATH_MAX] = { 0 };
    if ((!replay || !replay[0]) && marvin_session_get_replay_file(global_replay, sizeof(global_replay)) == 0)
        replay = global_replay;
    if (replay && replay[0]) {
        total_out++;
        if (written < max) {
            marvin_device_info_t dev_buf;
            marvin_device_info_t *d = &dev_buf;
            memset(d, 0, sizeof(*d));
            const char *base = strrchr(replay, '/');
            const char *base2 = strrchr(replay, '\\');
            if (base2 && (!base || base2 > base)) base = base2;
            base = base ? base + 1 : replay;
            /* Just the file name: the id field is short, and marvin_open()
             * maps it back to the configured full path. */
            snprintf(d->id, sizeof(d->id), "replay:%.55s", base);
            snprintf(d->name, sizeof(d->name), "Replay: %.55s", base);
            strncpy(d->serial, "REPLAY", sizeof(d->serial) - 1);
            d->state = MARVIN_DEV_READY;
            d->hub_depth = -1;   /* a file, not a USB device */
            device_info_store(out, written, stride, d);
            written++;
        }
    }
    return total_out;
}

int marvin_open_device_info(const char *device_id, marvin_device_info_t *out)
{
    if (!out)
        return 0;
    marvin_hw_enum_entry_t entries[16];
    int n;
    if (marvin_devsel_is_explicit_id(device_id)) {
        n = marvin_hw_enumerate_one(device_id, &entries[0]);  /* no other unit looked at */
    } else {
        n = marvin_hw_enumerate(entries, 16);
        n = keep_reenumerating(entries, n > 16 ? 16 : n);
    }
    marvin_device_info_t d;
    if (!marvin_devsel_open_unit_info(entries, n, device_id, &d))
        return 0;
    device_info_store(out, 0, device_info_stride(out), &d);
    return 1;
}

void marvin_set_replay_file(const char *path) { marvin_session_set_replay_file(path); }

static int devices_list(marvin_device_info_t *out, int max)
{
    marvin_session_devices_set_lister(marvin_enumerate);
    marvin_device_info_t list[16];
    int total = marvin_session_devices_list(list, 16);
    if (total < 0 || !out || max <= 0)
        return total;
    size_t stride = device_info_stride(out);
    int n = total < 16 ? total : 16;
    for (int i = 0; i < n && i < max; i++)
        device_info_store(out, i, stride, &list[i]);
    return total;
}

int marvin_devices_list(marvin_device_info_t *out, int max) { WATCHED(int, devices_list(out, max)); }

int marvin_devices_wait(int timeout_ms)
{
    marvin_session_devices_set_lister(marvin_enumerate);
    return marvin_session_devices_wait(timeout_ms);
}

void marvin_devices_wake(void) { marvin_session_devices_wake(); }

/* ========================================================================
 * sessions
 * ==================================================================== */

marvin_status_t marvin_open(const char *device_id, marvin_session_t **out)
{
    WATCHED(marvin_status_t, marvin_session_open(device_id, out));
}

/* not watched: it blocks by design (the CLI's close, Android's close thread) */
void marvin_close(marvin_session_t *s) { marvin_session_close(s); }
void marvin_close_async(marvin_session_t *s) { WATCHED_VOID(marvin_session_close_async(s)); }
int marvin_close_wait(int timeout_ms) { return marvin_session_close_wait(timeout_ms); }

int marvin_input_available(marvin_input_t input, char *why, size_t why_cap)
{
    if (why && why_cap)
        why[0] = 0;
    if (input == MARVIN_INPUT_DV)
        return 1;
    if (input != MARVIN_INPUT_SVIDEO && input != MARVIN_INPUT_COMPOSITE) {
        if (why && why_cap)
            snprintf(why, why_cap, "no such input");
        return 0;
    }
    if (marvin_session_analog_available())
        return 1;
    if (why && why_cap)
        snprintf(why, why_cap, "%s", marvin_session_analog_unavailable_text());
    return 0;
}

int marvin_capture_image_available(marvin_capture_image_t image, char *why, size_t why_cap)
{
    if (why && why_cap)
        why[0] = 0;
    marvin_hw_mode_t mode = image == MARVIN_CAPTURE_IMAGE_ACAP  ? MARVIN_HW_MODE_ACAP
                           : image == MARVIN_CAPTURE_IMAGE_ARAW ? MARVIN_HW_MODE_ARAW
                                                             : MARVIN_HW_MODE_NONE;
    /* the core's mode table holds the platform rule (marvin_hw_mode_image: araw not on phones) */
    return marvin_hw_mode_image(NULL, mode, why, why_cap) != NULL;
}

marvin_status_t marvin_get_analog_conceal(marvin_session_t *s, marvin_analog_conceal_t *out)
{
    WATCHED(marvin_status_t, marvin_session_get_analog_conceal(s, out));
}

marvin_status_t marvin_set_analog_conceal(marvin_session_t *s, const marvin_analog_conceal_t *p)
{
    WATCHED(marvin_status_t, marvin_session_set_analog_conceal(s, p));
}

void marvin_analog_conceal_defaults(marvin_analog_conceal_t *out)
{
    if (!out)
        return;
    marvin_anacap_policy_t p;
    marvin_anacap_policy_default(&p);
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->heavy_percent = (int)(p.heavy_frac * 100.0 + 0.5);
    out->light = (marvin_conceal_t)p.light;
    out->heavy = (marvin_conceal_t)p.heavy;
    out->missing = (marvin_conceal_t)p.missing;
    out->novideo = (marvin_conceal_t)p.novideo;
    out->unlocked = (marvin_conceal_t)p.unlocked;
}

marvin_status_t marvin_get_analog_stats(marvin_session_t *s, marvin_analog_stats_t *out)
{
    WATCHED(marvin_status_t, marvin_session_get_analog_stats(s, out));
}

marvin_status_t marvin_get_device_buffers(marvin_session_t *s, marvin_device_buffers_t *out)
{
    WATCHED(marvin_status_t, marvin_session_get_device_buffers(s, out));
}

#ifndef MIDDOT
#define MIDDOT "\xc2\xb7"           /* U+00B7 */
#endif
static int devbuf_line(char *out, size_t cap, int n, const char *name, const marvin_device_buffer_t *b, int since)
{
    if (n < 0 || (size_t)n >= cap)
        return n;
    char t[96] = "not measurable yet";
    if (b->known && b->peak_lo >= 0) {
        marvin_devbuf_obs_t o;
        marvin_devbuf_obs_none(&o);
        o.lo = b->peak_lo;
        o.hi = b->peak_hi;
        o.full = b->full;
        marvin_devbuf_peak_text(&o, t, sizeof(t));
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

void marvin_format_device_buffers(const marvin_device_buffers_t *d, char *out, size_t cap)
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

int marvin_playout_available(const char *device_id, char *why, size_t why_cap)
{
    return marvin_aplayout_available(device_id, why, why_cap);
}

marvin_status_t marvin_playout_start(const char *device_id, const marvin_playout_opts_t *o, marvin_playout_t **out)
{
    WATCHED(marvin_status_t, marvin_aplayout_start(device_id, o, out));
}

marvin_status_t marvin_playout_get_status(marvin_playout_t *p, marvin_playout_status_t *out)
{
    return marvin_aplayout_status(p, out);
}

void marvin_playout_stop(marvin_playout_t *p) { marvin_aplayout_stop(p); }

marvin_status_t marvin_playout_parse_args(int argc, const char *const *argv, marvin_playout_cmdline_t *out, char *err,
                                          size_t err_cap)
{
    return marvin_aplayout_cmdline_parse(argc, argv, out, err, err_cap);
}

const char *marvin_playout_help(void) { return marvin_aplayout_help_text(); }

int marvin_playout_exit_code(const marvin_playout_status_t *st, int cancelled)
{
    return marvin_aplayout_exit_code_of(st, cancelled);
}

marvin_status_t marvin_dvplay_start(const char *device_id, const marvin_dvplay_opts_t *o, marvin_dvplay_t **out)
{
    WATCHED(marvin_status_t, marvin_dvplay_engine_start(device_id, o, out));
}

marvin_status_t marvin_dvplay_get_status(marvin_dvplay_t *p, marvin_dvplay_status_t *out)
{
    return marvin_dvplay_engine_status(p, out);
}

void marvin_dvplay_request_stop(marvin_dvplay_t *p) { marvin_dvplay_engine_request_stop(p); }

void marvin_dvplay_stop(marvin_dvplay_t *p) { marvin_dvplay_engine_stop(p); }

marvin_status_t marvin_dvplay_parse_args(int argc, const char *const *argv, marvin_dvplay_cmdline_t *out, char *err,
                                         size_t err_cap)
{
    return marvin_dvplay_cmdline_parse(argc, argv, out, err, err_cap);
}

const char *marvin_dvplay_help(void) { return marvin_dvplay_help_text(); }

void marvin_format_dvplay_status(const marvin_dvplay_status_t *st, char *out, size_t cap)
{
    marvin_dvplay_format_status(st, out, cap);
}

int marvin_dvplay_exit_code(const marvin_dvplay_status_t *st, int cancelled)
{
    return marvin_dvplay_exit_code_of(st, cancelled);
}

void marvin_format_playout_status(const marvin_playout_status_t *st, char *out, size_t cap)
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
    const char *std = st->std != MARVIN_STD_AUTO && (unsigned)st->std < MARVIN_STD_COUNT ? marvin_aplayout_std_name(st->std)
                      : st->ntsc ? "NTSC" : "PAL";
    char counts[256];
    if (st->source == MARVIN_PLAYOUT_BARS)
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
    case MARVIN_PLAYOUT_PREPARING:
        snprintf(out, cap, "Preparing the playout");
        break;
    case MARVIN_PLAYOUT_PLAYING:
        if (st->source == MARVIN_PLAYOUT_BARS)
            snprintf(out, cap, "BARS  %s  %s", tm, counts);
        else
            snprintf(out, cap, "%s  %s  %s%s; lead %lld lines", st->holding ? "HOLD" : "PLAY", tm, counts, extra,
                     (long long)st->lead_lines);
        break;
    case MARVIN_PLAYOUT_ENDED:
        snprintf(out, cap, "Playout ended after %s: %s%s", tm, counts, extra);
        break;
    default:
        snprintf(out, cap, "Playout failed: %s", st->error_text[0] ? st->error_text : marvin_strerror(st->error));
        marvin_utf8_trim_end(out);
        break;
    }
}

marvin_status_t marvin_set_input(marvin_session_t *s, marvin_input_t input)
{
    WATCHED(marvin_status_t, marvin_session_set_input(s, input));
}

/* ========================================================================
 * analog controls
 * ==================================================================== */

const char *marvin_std_name(marvin_std_t std)
{
    static const char *names[MARVIN_STD_COUNT] = {
        "Auto", "PAL", "NTSC", "PAL-M", "PAL-N", "PAL-60", "NTSC 4.43", "NTSC-J", "SECAM",
    };
    return ((unsigned)std < MARVIN_STD_COUNT) ? names[std] : "?";
}

int marvin_std_list(marvin_std_t *out, int cap)
{
    static const marvin_std_t list[] = {
        MARVIN_STD_AUTO, MARVIN_STD_PAL, MARVIN_STD_NTSC, MARVIN_STD_NTSC_443, MARVIN_STD_PAL_60,
        MARVIN_STD_SECAM, MARVIN_STD_PAL_M, MARVIN_STD_PAL_N, MARVIN_STD_NTSC_J,  /* the hardware decoder only */
    };
    int n = (int)(sizeof(list) / sizeof(list[0]));
    for (int i = 0; i < n && out && i < cap; i++)
        out[i] = list[i];
    return n;
}

static int decoder_does(int software, marvin_std_t std)
{
    /* (marvin_std_t = marvin_hw_std_t + 1, 0 = Auto) */
    return !software || std == MARVIN_STD_AUTO || marvin_asrc_raw_standard((int)std - 1);
}

int marvin_format_std_item(marvin_std_t std, int software, char *out, size_t cap)
{
    int ok = decoder_does(software, std);
    if (out && cap)
        snprintf(out, cap, "%s%s", marvin_std_name(std), ok ? "" : " (not supported by s/w decoder)");
    return ok;
}

int marvin_format_decoder_item(int decoder, marvin_std_t std, char *out, size_t cap)
{
    int ok = decoder_does(decoder != 0, std);
    char name[64];
    marvin_controls_value_text(MARVIN_CTL_DECODER, decoder, name, sizeof(name));
    if (out && cap)
        snprintf(out, cap, "%s%s", name, ok ? "" : " (selected standard not supported)");
    return ok;
}

marvin_status_t marvin_set_standard(marvin_session_t *s, marvin_std_t std)
{
    WATCHED(marvin_status_t, marvin_session_set_standard(s, std));
}

marvin_status_t marvin_get_control(marvin_session_t *s, marvin_control_t c, marvin_control_info_t *out)
{
    WATCHED(marvin_status_t, marvin_session_get_control(s, c, out));
}

void marvin_control_live_text(marvin_session_t *s, marvin_control_t c, char *out, size_t cap)
{
    marvin_session_control_live_text(s, c, out, cap);
}

marvin_status_t marvin_set_control(marvin_session_t *s, marvin_control_t c, int32_t value)
{
    WATCHED(marvin_status_t, marvin_session_set_control(s, c, value));
}

marvin_control_kind_t marvin_control_kind(marvin_control_t c) { return marvin_controls_kind(c); }
int marvin_control_linked(marvin_control_t c, int32_t value, marvin_control_t *ctl, int32_t *val, int cap)
{
    return marvin_controls_linked(c, value, ctl, val, cap);
}

void marvin_format_control_value(marvin_control_t c, int32_t value, char *out, size_t cap)
{
    marvin_controls_value_text(c, value, out, cap);
}

const char *marvin_control_help(marvin_control_t c, int software) { return marvin_controls_help(c, software); }

const char *marvin_control_label(marvin_control_t c, int software) { return marvin_controls_label(c, software); }

int marvin_decoder_option_list(int software, marvin_control_t *out, int cap)
{
    /* without the araw image (phones) there is no decoder choice: the hardware decoder's options */
    if (!marvin_hw_mode_image(NULL, MARVIN_HW_MODE_ARAW, NULL, 0)) {
        marvin_control_t all[MARVIN_CTL_COUNT];
        int n = marvin_controls_option_list(0, all, MARVIN_CTL_COUNT), k = 0;
        for (int i = 0; i < n; i++)
            if (all[i] != MARVIN_CTL_DECODER) {
                if (out && k < cap)
                    out[k] = all[i];
                k++;
            }
        return k;
    }
    return marvin_controls_option_list(software, out, cap);
}

const char *marvin_control_group(marvin_control_t c, int software) { return marvin_controls_group(c, software); }

const char *marvin_control_note(marvin_control_t c) { return marvin_controls_note(c); }

const char *marvin_control_disabled_text(marvin_control_t c) { return marvin_controls_disabled_text(c); }

marvin_status_t marvin_control_defaults(marvin_control_t c, marvin_control_info_t *out)
{
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    if (!d || !out || out->size < sizeof(*out)) return MARVIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    snprintf(out->label, sizeof(out->label), "%s", d->label);
    out->min = d->min;
    out->max = d->max;
    out->step = d->step;
    out->def = d->def;
    out->value = d->def;
    out->enabled = 1;
    return MARVIN_OK;
}

/* ========================================================================
 * deck
 * ==================================================================== */

marvin_status_t marvin_deck(marvin_session_t *s, marvin_deck_cmd_t cmd)
{
    WATCHED(marvin_status_t, marvin_session_deck(s, cmd));
}

static marvin_status_t deck_send_mode(marvin_session_t *s, uint8_t opcode, uint8_t operand)
{
    if (opcode != 0xc3 && opcode != 0xc4)
        return MARVIN_ERR_ARG;
    const uint8_t b[4] = { 0x00, 0x20, opcode, operand };
    WATCHED(marvin_status_t, marvin_session_deck_bytes(s, b, sizeof(b), 0, NULL));
}

int marvin_deck_speed_count(void) { return marvin_deck_speeds_count(); }
const char *marvin_deck_speed_label(int i) { return marvin_deck_speeds_label(i); }
int marvin_deck_speed_starts_group(int i) { return marvin_deck_speeds_starts_group(i); }

marvin_status_t marvin_deck_speed(marvin_session_t *s, int i)
{
    int operand = marvin_deck_speeds_operand(i);
    return operand < 0 ? MARVIN_ERR_ARG : deck_send_mode(s, 0xc3, (uint8_t)operand);
}

/* ========================================================================
 * formats
 * ==================================================================== */

/* sizeof(marvin_format_info_t) before supports_aspect, and before scene_split_forced was appended. */
#define FORMAT_INFO_SIZE_V1 offsetof(marvin_format_info_t, supports_aspect)
#define FORMAT_INFO_SIZE_V2 offsetof(marvin_format_info_t, scene_split_forced)

/* The caller's entry size: an older caller's known size, else (0 or garbage too) ours. */
static size_t format_info_stride(const marvin_format_info_t *out)
{
    if (out->size == FORMAT_INFO_SIZE_V1 || out->size == FORMAT_INFO_SIZE_V2)
        return out->size;
    return sizeof(*out);
}

int marvin_formats(marvin_kind_t kind, marvin_format_info_t *out, int max)
{
    marvin_format_info_t all[MARVIN_FMT_COUNT];
    int n = marvin_session_formats(kind, all, MARVIN_FMT_COUNT);
    if (out && max > 0) {
        size_t stride = format_info_stride(out);
        for (int i = 0; i < n && i < max; i++) {
            all[i].size = (uint32_t)stride;
            memcpy((char *)out + (size_t)i * stride, &all[i], stride);
        }
    }
    return n;
}

marvin_status_t marvin_format_info(marvin_format_t f, marvin_format_info_t *out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    marvin_format_info_t fi;
    marvin_status_t st = marvin_session_format_info(f, &fi);
    if (st == MARVIN_OK) {
        size_t stride = format_info_stride(out);
        fi.size = (uint32_t)stride;
        memcpy(out, &fi, stride);
    }
    return st;
}

void marvin_format_warning(marvin_format_t f, char *out, size_t cap)
{
    marvin_session_format_warning(f, out, cap);
}

void marvin_format_title_help(marvin_input_t input, marvin_format_t format, marvin_format_t format_hdv,
                              char *out, size_t cap)
{
    marvin_session_format_title_help(input, format, format_hdv, out, cap);
}

void marvin_format_kind_help(marvin_kind_t kind, char *out, size_t cap)
{
    marvin_session_format_kind_help(kind, out, cap);
}

void marvin_format_scene_split_help(marvin_format_t f, char *out, size_t cap)
{
    marvin_session_format_scene_split_help(f, out, cap);
}

void marvin_format_aspect_help(marvin_format_t f, char *out, size_t cap)
{
    marvin_session_format_aspect_help(f, out, cap);
}

int marvin_encoders_probe(void)
{
    int m = marvin_hwenc_probe();
    return ((m >> MARVIN_HWENC_H264) & 1 ? MARVIN_ENC_H264 : 0) | ((m >> MARVIN_HWENC_HEVC) & 1 ? MARVIN_ENC_HEVC : 0);
}

marvin_status_t marvin_format_options(marvin_format_t f, marvin_format_options_t *out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    if (out->size != sizeof(*out))
        return MARVIN_ERR_ABI;
    return marvin_fmt_options(f, out);
}

void marvin_format_quality_hint(marvin_format_t f, int video_quality, int deinterlace, int is_60hz,
                                char *out, size_t cap)
{
    marvin_fmt_quality_hint(f, video_quality, deinterlace, is_60hz, out, cap);
}

/* ========================================================================
 * capture
 * ==================================================================== */

/* sizeof(marvin_capture_opts_t) before the format settings were appended, and before aspect_hdv:
 * what a front end compiled against those headers passes (the Windows GUI sets size itself). */
#define CAPTURE_OPTS_SIZE_V3 offsetof(marvin_capture_opts_t, deinterlace)
#define CAPTURE_OPTS_SIZE_V4 offsetof(marvin_capture_opts_t, aspect_hdv)
#define CAPTURE_OPTS_SIZE_V5 offsetof(marvin_capture_opts_t, retry_attempts)
#define CAPTURE_OPTS_SIZE_V6 offsetof(marvin_capture_opts_t, retry_ignore_s)
#define CAPTURE_OPTS_SIZE_V7 offsetof(marvin_capture_opts_t, slow_play)
#define CAPTURE_OPTS_SIZE_V8 offsetof(marvin_capture_opts_t, retry_slow)
#define CAPTURE_OPTS_SIZE_V9 offsetof(marvin_capture_opts_t, pcm_audio)

static void opts_full_defaults(marvin_capture_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
#if defined(__ANDROID__)
    o->format_analog = MARVIN_FMT_ANALOG_FFV1_MKV;  /* the Android default, see the format table */
#else
    o->format_analog = MARVIN_FMT_ANALOG_AVI;
#endif
    o->format_dv = MARVIN_FMT_DV_RAW;
    o->format_hdv = MARVIN_FMT_HDV_TS;
    o->aspect = MARVIN_ASPECT_AUTO;
    o->retry = 0;
    o->retry_attempts = MARVIN_RETRY_ATTEMPTS_AUTO_DEFAULT;
    o->retry_window_s = MARVIN_RETRY_WINDOW_DEFAULT;
    o->retry_trigger = MARVIN_RETRY_ON_ANY_DAMAGE;
    o->retry_preroll_s = MARVIN_RETRY_PREROLL_DEFAULT;
    o->retry_mode = MARVIN_RETRY_AUTO;
    o->retry_storage = MARVIN_RETRY_STORAGE_AUTO;
    o->retry_ignore_s = MARVIN_RETRY_IGNORE_DEFAULT;
    o->deinterlace = MARVIN_DEINTERLACE_DEFAULT;
    o->video_quality = MARVIN_QUALITY_DEFAULT;
    o->ffv1_compression = MARVIN_FFV1_DEFAULT;
    o->pcm_audio = -1;
    o->timecode_track = 1;
    o->aspect_hdv = MARVIN_ASPECT_AUTO;
}

/* How many bytes of the caller's struct are there: an older caller's known size, else (0 from
 * a zero-initialised struct, or garbage from an uninitialised one) the whole struct, as before
 * sizes were looked at. Only exact older sizes count, so stack garbage cannot shrink it. */
static size_t opts_caller_size(const marvin_capture_opts_t *o)
{
    return o->size == CAPTURE_OPTS_SIZE_V3 || o->size == CAPTURE_OPTS_SIZE_V4 ||
                   o->size == CAPTURE_OPTS_SIZE_V5 || o->size == CAPTURE_OPTS_SIZE_V6 ||
                   o->size == CAPTURE_OPTS_SIZE_V7 || o->size == CAPTURE_OPTS_SIZE_V8 ||
                   o->size == CAPTURE_OPTS_SIZE_V9
               ? o->size
               : sizeof(*o);
}

void marvin_capture_opts_defaults(marvin_capture_opts_t *o)
{
    if (!o)
        return;
    size_t n = opts_caller_size(o);
    marvin_capture_opts_t full;
    opts_full_defaults(&full);
    full.size = (uint32_t)n;
    memcpy(o, &full, n);
}

/* The caller's options as this library's struct: an older caller's fields over the defaults.
 * A caller from before aspect_hdv had one aspect for every file: HDV files keep getting it.
 * Not static: tests/engine/test_marvin_platform_api.c checks it (not in marvin_api.h). */
const marvin_capture_opts_t *marvin_capture_opts_import(const marvin_capture_opts_t *o, marvin_capture_opts_t *buf);
const marvin_capture_opts_t *marvin_capture_opts_import(const marvin_capture_opts_t *o, marvin_capture_opts_t *buf)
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

int marvin_capture_opts_normalize(marvin_capture_opts_t *o)
{
    if (!o)
        return 0;
    marvin_capture_opts_t before = *o;
    o->retry = o->retry ? 1 : 0;
    if (o->retry_attempts == MARVIN_RETRY_ATTEMPTS_NONE)
        o->retry = 0;
    else if (o->retry_attempts < MARVIN_RETRY_ATTEMPTS_AUTO(2) ||
             o->retry_attempts > MARVIN_RETRY_ATTEMPTS_AUTO(MARVIN_RETRY_ATTEMPTS_MAX))
        o->retry_attempts = clamp_or_default(o->retry_attempts, 1, MARVIN_RETRY_ATTEMPTS_MAX,
                                             MARVIN_RETRY_ATTEMPTS_AUTO_DEFAULT);
    /* 0: automatic */
    if (o->retry_window_s != 0)
        o->retry_window_s = clamp_or_default(o->retry_window_s, MARVIN_RETRY_WINDOW_MIN,
                                             MARVIN_RETRY_WINDOW_MAX, MARVIN_RETRY_WINDOW_DEFAULT);
    if (o->retry_trigger != MARVIN_RETRY_ON_UNCORRECTED)
        o->retry_trigger = MARVIN_RETRY_ON_ANY_DAMAGE;
    if (o->retry_preroll_s != 0)    /* 0: learned */
        o->retry_preroll_s = clamp_or_default(o->retry_preroll_s, 1, MARVIN_RETRY_PREROLL_MAX,
                                              MARVIN_RETRY_PREROLL_DEFAULT);
    if (o->retry_mode != MARVIN_RETRY_EACH_SECTION && o->retry_mode != MARVIN_RETRY_WHOLE_TAPE)
        o->retry_mode = MARVIN_RETRY_AUTO;
    if (o->retry_storage != MARVIN_RETRY_IN_FILE && o->retry_storage != MARVIN_RETRY_IN_MEMORY)
        o->retry_storage = MARVIN_RETRY_STORAGE_AUTO;
    if (o->retry_storage == MARVIN_RETRY_IN_MEMORY && o->retry_window_s > MARVIN_RETRY_WINDOW_MAX_RAM)
        o->retry_window_s = MARVIN_RETRY_WINDOW_MAX_RAM;
    o->retry_ignore_s = clamp_or_default(o->retry_ignore_s, 0, MARVIN_RETRY_IGNORE_MAX, MARVIN_RETRY_IGNORE_DEFAULT);
    if (o->retry_wind != MARVIN_RETRY_BACK_REWIND && o->retry_wind != MARVIN_RETRY_BACK_SEARCH)
        o->retry_wind = MARVIN_RETRY_BACK_AUTO;
    o->slow_play = o->slow_play ? 1 : 0;
    o->retry_slow = o->retry_slow && o->retry && !o->slow_play ? 1 : 0;
    if (marvin_slow_speed_item(o->slow_play_speed) == 0)
        o->slow_play_speed = 0;
    o->pcm_audio = o->pcm_audio < 0 ? -1 : o->pcm_audio ? 1 : 0;
    o->timecode_track = o->timecode_track ? 1 : 0;
    return memcmp(&before, o, sizeof(*o)) != 0;
}

static const struct {
    const char *label;
    int value;
} RETRY_ATTEMPTS[] = {
    { "None", MARVIN_RETRY_ATTEMPTS_NONE },
    { "Auto, up to 3", MARVIN_RETRY_ATTEMPTS_AUTO(3) },
    { "Auto, up to 5", MARVIN_RETRY_ATTEMPTS_AUTO(5) },
    { "1", 1 }, { "2", 2 }, { "3", 3 }, { "4", 4 }, { "5", 5 },
};

int marvin_retry_attempts_count(void)
{
    return (int)(sizeof(RETRY_ATTEMPTS) / sizeof(RETRY_ATTEMPTS[0]));
}

int marvin_retry_attempts_item(int value)
{
    int def = 0;
    for (int i = 0; i < marvin_retry_attempts_count(); i++) {
        if (RETRY_ATTEMPTS[i].value == value)
            return i;
        if (RETRY_ATTEMPTS[i].value == MARVIN_RETRY_ATTEMPTS_AUTO_DEFAULT)
            def = i;
    }
    return def;
}

static int retry_attempts_ok(int item)
{
    return item >= 0 && item < marvin_retry_attempts_count() ? item : marvin_retry_attempts_item(0);
}

const char *marvin_retry_attempts_label(int item)
{
    return RETRY_ATTEMPTS[retry_attempts_ok(item)].label;
}

int marvin_retry_attempts_value(int item)
{
    return RETRY_ATTEMPTS[retry_attempts_ok(item)].value;
}

void marvin_retry_setting_range(int which, int *min, int *max, int *def)
{
    int lo = 0, hi = 0, d = 0;
    switch (which) {
    case 0: lo = 1; hi = MARVIN_RETRY_ATTEMPTS_MAX; d = MARVIN_RETRY_ATTEMPTS_DEFAULT; break;
    case 1: lo = MARVIN_RETRY_WINDOW_MIN; hi = MARVIN_RETRY_WINDOW_MAX; d = MARVIN_RETRY_WINDOW_DEFAULT; break;
    case 2: lo = 1; hi = MARVIN_RETRY_PREROLL_MAX; d = MARVIN_RETRY_PREROLL_DEFAULT; break;
    case 8: lo = 0; hi = MARVIN_RETRY_IGNORE_MAX; d = MARVIN_RETRY_IGNORE_DEFAULT; break;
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
} REPAIR[MARVIN_REPAIR_COUNT] = {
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
    return mode >= 0 && mode < MARVIN_REPAIR_COUNT;
}

const char *marvin_repair_mode_label(int mode) { return repair_ok(mode) ? REPAIR[mode].label : ""; }
const char *marvin_repair_mode_text(marvin_kind_t kind, int mode)
{
    if (kind == MARVIN_KIND_HDV && mode == MARVIN_REPAIR_RETRY) {
        static char hdv[768];
        snprintf(hdv, sizeof hdv, "%s Retry is the only option with HDV, switch to DV to see more options. To also re-encode the frames that "
                 "stay damaged, choose one of the formats that do (all but the raw transport stream).",
                 REPAIR[mode].text);
        return hdv;
    }
    return repair_ok(mode) ? REPAIR[mode].text : "";
}
int marvin_repair_mode_retries(int mode) { return repair_ok(mode) && REPAIR[mode].retries; }
int marvin_repair_mode_slow(int mode) { return repair_ok(mode) && REPAIR[mode].slow; }
int marvin_repair_mode_slow_tape(int mode) { return repair_ok(mode) && REPAIR[mode].slow_tape; }

int marvin_repair_mode_allowed(marvin_kind_t kind, int mode, int deck_slow_play)
{
    if (!repair_ok(mode) || (kind != MARVIN_KIND_DV && kind != MARVIN_KIND_HDV))
        return 0;
    return !REPAIR[mode].slow || (kind == MARVIN_KIND_DV && deck_slow_play != 0);
}

int marvin_repair_mode_effective(marvin_kind_t kind, int mode, int deck_slow_play)
{
    return marvin_repair_mode_allowed(kind, mode, deck_slow_play) ? mode : MARVIN_REPAIR_RETRY;
}

const char *marvin_repair_mode_note(marvin_kind_t kind, int deck_slow_play)
{
    if (kind == MARVIN_KIND_DV && deck_slow_play == 0)
        return "This deck has no slow play, so retrying errors at normal speed is the only option.";
    return "";
}

void marvin_repair_apply(marvin_capture_opts_t *o, marvin_kind_t kind, int on, int mode, int speed, int deck_slow_play)
{
    if (!o)
        return;
    int m = on ? marvin_repair_mode_effective(kind, mode, deck_slow_play) : -1;
    o->retry = marvin_repair_mode_retries(m);
    o->slow_play = marvin_repair_mode_slow_tape(m);
    o->retry_slow = marvin_repair_mode_slow(m) && !o->slow_play;
    o->slow_play_speed = marvin_repair_mode_slow(m) ? speed : 0;
}

int marvin_slow_speed_count(void)
{
    return 1 + marvin_deck_speeds_slow_count();
}

int marvin_slow_speed_value(int item)
{
    return item > 0 && item < marvin_slow_speed_count() ? marvin_deck_speeds_slow_first() + item - 1 : 0;
}

int marvin_slow_speed_item(int value)
{
    int item = value - marvin_deck_speeds_slow_first() + 1;
    return item > 0 && item < marvin_slow_speed_count() ? item : 0;
}

const char *marvin_slow_speed_label(int item)
{
    return item == 0 ? "Auto" : marvin_deck_speeds_label(item > 0 && item < marvin_slow_speed_count()
                                                          ? marvin_slow_speed_value(item) : -1);
}

int marvin_slow_speed_allowed(int item, uint32_t missing)
{
    return item == 0 || (item > 0 && item < marvin_slow_speed_count() && !(missing >> marvin_slow_speed_value(item) & 1));
}

#define SLOW_SPEED_NOTES \
    "Note: the different speeds mean different things to different decks/cameras, and not all speeds will " \
    "actually work or be different.\n" \
    "Note: slow speed causes more tape and head wear, especially slow speeds such as 0.1x."

const char *marvin_slow_speed_text(int item)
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

const char *marvin_capture_action_help(marvin_capture_action_t action)
{
    switch (action) {
    case MARVIN_CAPTURE_START_MANUAL:
        return "Captures what the camera or deck is sending, without controlling the tape. Sections with errors "
               "are not read again: that needs control of the tape.";
    case MARVIN_CAPTURE_START_AUTO: return "Rewinds the tape, plays and captures it, and stops the tape at the end.";
    case MARVIN_CAPTURE_STOP: return "Stops the capture; the tape keeps playing.";
    case MARVIN_CAPTURE_STOP_TAPE: return "Stops the capture and the tape.";
    }
    return "";
}

const char *marvin_stop_minutes_label(int which, int slow_play)
{
    if (which == 0)
        return slow_play ? "Stop after (tape mins)" : "Stop after (mins)";
    return slow_play ? "St. no signal (tape mins)" : "Stop no signal (mins)";
}

const char *marvin_stop_minutes_help(int which, int analog)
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

const char *marvin_retry_setting_help(int which)
{
    switch (which) {
    case 0:
        return "How often a section with errors is read again at most. A section that comes out clean "
               "takes no more. Auto: reads it again only as long as the last attempt mended something. "
               "A number: a section with errors left gets every attempt (dirt on the heads can take "
               "a few passes to come off). None: errors stay as read.";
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

marvin_status_t marvin_check_output(marvin_session_t *s, const marvin_capture_opts_t *o,
                               marvin_output_check_t *out)
{
    marvin_capture_opts_t buf;
    WATCHED(marvin_status_t, marvin_session_check_output(s, marvin_capture_opts_import(o, &buf), out));
}

int marvin_format_output_question(const marvin_output_check_t *c, char *title, size_t title_cap,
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
    marvin_ui_format_bytes(c->free_bytes, size, sizeof(size));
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

marvin_status_t marvin_set_output_hint(marvin_session_t *s, const marvin_capture_opts_t *o)
{
    marvin_capture_opts_t buf;
    WATCHED(marvin_status_t, marvin_session_set_output_hint(s, marvin_capture_opts_import(o, &buf)));
}

marvin_status_t marvin_reset_counters(marvin_session_t *s)
{
    WATCHED(marvin_status_t, marvin_session_reset_counters(s));
}

marvin_status_t marvin_reset_deck_learned(marvin_session_t *s)
{
    WATCHED(marvin_status_t, marvin_session_reset_deck_learned(s));
}

marvin_status_t marvin_capture_start(marvin_session_t *s, const marvin_capture_opts_t *o, int overwrite)
{
    marvin_capture_opts_t buf;
    WATCHED(marvin_status_t, marvin_session_capture_start(s, marvin_capture_opts_import(o, &buf), overwrite));
}

marvin_status_t marvin_capture_stop(marvin_session_t *s)
{
    WATCHED(marvin_status_t, marvin_session_capture_stop(s, MARVIN_STOP_DECK_AS_STARTED));
}

marvin_status_t marvin_capture_stop_ex(marvin_session_t *s, marvin_stop_deck_t stop_deck)
{
    WATCHED(marvin_status_t, marvin_session_capture_stop(s, stop_deck));
}

/* ========================================================================
 * status / events
 * ==================================================================== */

marvin_status_t marvin_get_status(marvin_session_t *s, marvin_status_snapshot_t *out)
{
    WATCHED(marvin_status_t, marvin_session_get_status(s, out));
}

marvin_status_t marvin_get_capture_end_status(marvin_session_t *s, marvin_status_snapshot_t *out)
{
    return marvin_session_get_capture_end_status(s, out);
}

void marvin_format_remaining(double seconds, char *out, size_t cap)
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

int marvin_stop_reason_abnormal(marvin_stop_reason_t reason)
{
    return marvin_stop_abnormal(reason);
}

static double clamp01(double v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

marvin_progress_mode_t marvin_status_progress(const marvin_status_snapshot_t *st, double idle_total_s,
                                              double duration_total_s, double *fraction)
{
    double f = 0;
    marvin_progress_mode_t m = MARVIN_PROGRESS_NONE;
    if (st) {
        switch (st->state) {
        case MARVIN_STATE_ERROR:
            m = MARVIN_PROGRESS_ERROR;
            f = 1;
            break;
        case MARVIN_STATE_PREPARING:
            if (st->progress_percent >= 0) {
                m = MARVIN_PROGRESS_NORMAL;
                f = clamp01(st->progress_percent / 100.0);
            } else {
                m = MARVIN_PROGRESS_INDETERMINATE;
            }
            break;
        case MARVIN_STATE_STOPPING:
            m = MARVIN_PROGRESS_INDETERMINATE;
            break;
        case MARVIN_STATE_REWINDING:
            m = MARVIN_PROGRESS_PAUSED;
            f = 1;
            break;
        case MARVIN_STATE_CAPTURING:
            if (!st->signal && idle_total_s > 0 && st->idle_stop_remaining_s >= 0) {
                m = MARVIN_PROGRESS_NORMAL;
                f = clamp01(st->idle_stop_remaining_s / idle_total_s);
            } else if (duration_total_s > 0 && st->duration_remaining_s >= 0) {
                m = MARVIN_PROGRESS_NORMAL;
                f = clamp01(1.0 - st->duration_remaining_s / duration_total_s);
            } else if (!st->signal) {
                m = MARVIN_PROGRESS_PAUSED;
                f = 1;
            } else {
                m = MARVIN_PROGRESS_INDETERMINATE;
            }
            /* Low disk space turns the bar yellow, keeping the value a bar mode had
             * (a countdown or limit stays readable), else full. Only while writing. */
            if (st->disk_low) {
                if (m != MARVIN_PROGRESS_NORMAL)
                    f = 1;
                m = MARVIN_PROGRESS_PAUSED;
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

static const char *state_name(marvin_state_t st)
{
    switch (st) {
    case MARVIN_STATE_CLOSED: return "Closed";
    case MARVIN_STATE_PREPARING: return "Preparing";
    case MARVIN_STATE_READY: return "Ready";
    case MARVIN_STATE_CAPTURING: return "Capturing";
    case MARVIN_STATE_STOPPING: return "Stopping";
    case MARVIN_STATE_REWINDING: return "Rewinding";
    case MARVIN_STATE_ERROR: return "Error";
    }
    return "?";
}

static const char *deck_name(marvin_deck_state_t d)
{
    switch (d) {
    case MARVIN_DECK_UNKNOWN: return "";
    case MARVIN_DECK_STOPPED: return "Stopped";
    case MARVIN_DECK_PLAYING: return "Playing";
    case MARVIN_DECK_PAUSED: return "Paused";
    case MARVIN_DECK_FAST_FORWARD: return "FF";
    case MARVIN_DECK_REWINDING: return "REW";
    case MARVIN_DECK_RECORDING: return "Recording";
    case MARVIN_DECK_NO_TAPE: return "No tape";
    }
    return "";
}

/* A caller's snapshot has this field (one built against an older, shorter struct does not). */
#define ST_HAS(st, f) ((st)->size >= offsetof(marvin_status_snapshot_t, f) + sizeof((st)->f))

/* Analog frames that came while the decoder was unlocked (no signal, snow): the total, 0 for a
 * caller's struct without the field. */
static uint64_t st_unlocked(const marvin_status_snapshot_t *st)
{
    return ST_HAS(st, frames_unlocked) ? st->frames_unlocked : 0;
}

static int st_retry_paused(const marvin_status_snapshot_t *st)
{
    return ST_HAS(st, retry_paused) ? st->retry_paused : 0;
}

/* Frames of the tape a retry could not get back to. */
static uint64_t st_missing(const marvin_status_snapshot_t *st)
{
    return ST_HAS(st, retry_missing) ? st->retry_missing : 0;
}

/* Frames lost in dropouts that nothing in the file stands for. (Filled with the picture next to them they are frames with errors.) */
static uint64_t st_unread(const marvin_status_snapshot_t *st)
{
    const int filled = ST_HAS(st, frames_repeated_lost) && st->frames_repeated_lost;
    return ST_HAS(st, retry_unread) && !filled ? st->retry_unread : 0;
}

/* Of frames_dropped, those really missed: not the ones a dropout of the tape cost, which repeat the picture next to them and have
 * errors already. */
static uint64_t st_dropped(const marvin_status_snapshot_t *st)
{
    const uint64_t filled = ST_HAS(st, frames_repeated_lost) ? st->frames_repeated_lost : 0;
    return st->frames_dropped > filled ? st->frames_dropped - filled : 0;
}

void marvin_format_status_line(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char tc[32] = "";
    if (st->timecode[0])
        snprintf(tc, sizeof(tc), " %s", st->timecode);
    char deck[24] = "";
    if (st->deck != MARVIN_DECK_UNKNOWN)
        snprintf(deck, sizeof(deck), " [%s]", deck_name(st->deck));

    if (st->state == MARVIN_STATE_CAPTURING) {
        /* the capture's total, like the frame counts next to it (a new file restarts
         * bytes_written, not them) */
        double mb = st->total_bytes_written / (1024.0 * 1024.0);
        char retry[96] = "";
        if (st->retry_on && (st->retry_phase != MARVIN_RETRY_PHASE_IDLE || st_retry_paused(st))) {
            char r[80];
            marvin_format_retry_status(st, r, sizeof(r));
            snprintf(retry, sizeof(retry), "  %s", r);
        }
        /* how long the signal has been gone (a no-signal wait or timeout is running); not while a
         * retry winds back and re-reads, which has no pictures on purpose */
        char nosig[40] = "";
        if (!st->signal && !(st->retry_on && st->retry_phase >= MARVIN_RETRY_PHASE_REWINDING)) {
            char t[24];
            marvin_stop_format_duration(st->idle_s, t, sizeof(t));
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
    } else if (st->state == MARVIN_STATE_ERROR) {
        snprintf(out, cap, "Error: %s", st->error_text);
        marvin_utf8_trim_end(out);  /* a short buffer cuts the text: not inside a character */
    } else if (st->state == MARVIN_STATE_PREPARING && st->detail[0]) {
        snprintf(out, cap, "Preparing: %s", st->detail);
    } else if (st->state == MARVIN_STATE_STOPPING) {
        marvin_format_state(st, out, cap);  /* the signal no longer matters */
    } else {
        snprintf(out, cap, "%s%s%s%s", state_name(st->state), deck, tc,
                 st->signal ? "" : "  (no signal)");
    }
}

void marvin_format_window_title(const marvin_status_snapshot_t *st, const char *device_name,
                              char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    /* "Capturing <timecode> - <device> - MarvinCapture"; each part is dropped when empty */
    char lead[48] = "";
    snprintf(lead, sizeof(lead), "%s%s%s",
             st->state == MARVIN_STATE_CAPTURING ? "Capturing" : "",
             (st->state == MARVIN_STATE_CAPTURING && st->timecode[0]) ? " " : "", st->timecode);
    const int dev = device_name && device_name[0];
    snprintf(out, cap, "%s%s%s%sMarvinCapture", lead, lead[0] ? " - " : "", dev ? device_name : "",
             dev ? " - " : "");
}

/* ========================================================================
 * ready-made texts and enable rules (marvin_api.h "ready-made texts")
 * ==================================================================== */

#define ELLIPSIS "\xe2\x80\xa6"     /* U+2026 */
#define EM_DASH "\xe2\x80\x94"      /* U+2014 */
#ifndef MIDDOT
#define MIDDOT "\xc2\xb7"           /* U+00B7 */
#endif

void marvin_format_bytes(uint64_t bytes, char *out, size_t cap) { marvin_ui_format_bytes(bytes, out, cap); }

void marvin_format_time_left(double seconds, char *out, size_t cap)
{
    marvin_ui_format_time_left(seconds, out, cap);
}

void marvin_format_play_time(double seconds, double total, char *out, size_t cap)
{
    marvin_ui_format_play_time(seconds, total, out, cap);
}

int marvin_validate_output_name(const char *name, char *reason, size_t cap)
{
    return marvin_naming_validate_name(name, reason, cap);
}

int marvin_check_text_lengths(const char *path, const char *title, char *reason, size_t cap)
{
    const char *what = NULL;
    if (path && strlen(path) >= MARVIN_PATH_MAX)
        what = "The output path";
    else if (title && strlen(title) >= MARVIN_TEXT_MAX)
        what = "The file name";
    if (!what)
        return 1;
    if (reason && cap)
        snprintf(reason, cap, "%s is too long. Choose a shorter folder or name.", what);
    return 0;
}

uint32_t marvin_next_file_number(const char *path)
{
    char ext_buf[MARVIN_FMT_COUNT][sizeof(((marvin_format_info_t *)0)->extension)];
    const char *exts[MARVIN_FMT_COUNT];
    int n = 0;
    for (int f = 0; f < MARVIN_FMT_COUNT; f++) {
        marvin_format_info_t fi;
        if (marvin_session_format_info((marvin_format_t)f, &fi) == MARVIN_OK) {
            snprintf(ext_buf[n], sizeof(ext_buf[n]), "%s", fi.extension);
            exts[n] = ext_buf[n];
            n++;
        }
    }
    return marvin_ui_next_file_number(path, exts, n);
}

const char *marvin_deck_state_name(marvin_deck_state_t s)
{
    switch (s) {
    case MARVIN_DECK_STOPPED: return "Stopped";
    case MARVIN_DECK_PLAYING: return "Playing";
    case MARVIN_DECK_PAUSED: return "Paused";
    case MARVIN_DECK_FAST_FORWARD: return "Fast forward";
    case MARVIN_DECK_REWINDING: return "Rewinding";
    case MARVIN_DECK_RECORDING: return "Camera recording";
    case MARVIN_DECK_NO_TAPE: return "No tape";
    case MARVIN_DECK_UNKNOWN: break;
    }
    return EM_DASH;
}

void marvin_format_deck_state(marvin_deck_state_t s, const char *camera_name, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (!camera_name || !camera_name[0])
        snprintf(out, cap, "%s", marvin_deck_state_name(s));
    else if (!strcmp(marvin_deck_state_name(s), EM_DASH))  /* no known state */
        snprintf(out, cap, "%s", camera_name);
    else
        snprintf(out, cap, "%s " EM_DASH " %s", camera_name, marvin_deck_state_name(s));
}

void marvin_format_deck_tip(marvin_deck_state_t s, int busy, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    snprintf(out, cap, busy ? "Deck: %s\nWaiting for the deck to respond" : "Deck: %s\n ",
             marvin_deck_state_name(s));
}

void marvin_format_deck_speed_label(const marvin_status_snapshot_t *st, int i, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    const char *label = marvin_deck_speeds_label(i);
    const int k = i - marvin_deck_speeds_slow_first();
    snprintf(out, cap, "%s", label);
    if (!st || !ST_HAS(st, deck_slow_speeds) || st->camera_present != 1 || k < 0 || k >= marvin_deck_speeds_slow_count())
        return;
    const double v = st->deck_slow_speeds[k];
    const int none = (st->deck_speed_missing >> i & 1) || v < 0;
    char what[24];
    if (none)
        snprintf(what, sizeof(what), "not supported");
    else if (v > 0)
        snprintf(what, sizeof(what), "%.2gx", v);
    else
        snprintf(what, sizeof(what), "unknown");
    /* "Slow play 1 (fastest)": the name, and its own note where the deck has the speed */
    const char *note = strstr(label, " (");
    const int name = note ? (int)(note - label) : (int)strlen(label);
    if (note && !none)
        snprintf(out, cap, "%.*s, %s)", (int)strlen(label) - 1, label, what);
    else
        snprintf(out, cap, "%.*s (%s)", name, label, what);
}

void marvin_format_slow_speed_label(const marvin_status_snapshot_t *st, int item, char *out, size_t cap)
{
    if (item > 0 && item < marvin_slow_speed_count())
        marvin_format_deck_speed_label(st, marvin_slow_speed_value(item), out, cap);
    else if (out && cap)
        snprintf(out, cap, "%s", marvin_slow_speed_label(item));
}

int marvin_format_deck_learned(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (out && cap)
        out[0] = 0;
    if (!ST_HAS(st, deck_learned_reset) || !st->deck_learned[0])
        return 0;
    if (out && cap)
        snprintf(out, cap, "Deck performance parameters for error retry:\n%s%s", st->deck_learned, st->deck_learned_reset ? "\nClick to reset" : "");
    return st->deck_learned_reset != 0;
}

int marvin_deck_cmd_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                            marvin_deck_cmd_t cmd)
{
    return marvin_ui_deck_cmd_allowed(state, deck_available, deck, cmd);
}

int marvin_deck_eject_button(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                             int can_eject, int *enabled)
{
    int shown = deck_available && can_eject == 1;
    if (enabled)
        *enabled = shown && marvin_ui_deck_cmd_allowed(state, deck_available, deck, MARVIN_DECK_CMD_EJECT);
    return shown;
}

int marvin_deck_speed_button(marvin_state_t state, int deck_available, marvin_deck_state_t deck)
{
    return marvin_ui_deck_speed_allowed(state, deck_available, deck);
}

int marvin_deck_speed_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                              uint32_t missing, int i)
{
    return i >= 0 && i < marvin_deck_speeds_count() && !(missing >> i & 1) &&
           marvin_ui_deck_speed_allowed(state, deck_available, deck);
}

int marvin_capture_action_allowed(marvin_state_t state, int deck_available, marvin_capture_action_t action)
{
    return marvin_ui_capture_action_allowed(state, deck_available, action);
}

int marvin_manual_capture_allowed(marvin_state_t state, int deck_available, marvin_deck_state_t deck,
                                  int signal)
{
    return marvin_ui_manual_capture_allowed(state, deck_available, deck, signal);
}

const char *marvin_manual_capture_block_text(int deck_available, marvin_deck_state_t deck, int signal)
{
    return marvin_ui_manual_capture_block(deck_available, deck, signal);
}

const char *marvin_counters_reset_hint(marvin_state_t state, int signal)
{
    return marvin_ui_counters_reset_allowed(state, signal) ? "Click to reset the counters" : "";
}

int marvin_state_is_capturing(marvin_state_t state)
{
    return state == MARVIN_STATE_CAPTURING || state == MARVIN_STATE_STOPPING || state == MARVIN_STATE_REWINDING;
}

void marvin_format_state(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    switch (st->state) {
    case MARVIN_STATE_CLOSED: snprintf(out, cap, "Closed"); break;
    case MARVIN_STATE_PREPARING: snprintf(out, cap, "Preparing" ELLIPSIS); break;
    case MARVIN_STATE_READY: snprintf(out, cap, "Ready"); break;
    case MARVIN_STATE_CAPTURING: snprintf(out, cap, "Capturing"); break;
    case MARVIN_STATE_STOPPING: snprintf(out, cap, "Finishing the file" ELLIPSIS); break;
    case MARVIN_STATE_REWINDING: snprintf(out, cap, "Rewinding to the start"); break;
    case MARVIN_STATE_ERROR: snprintf(out, cap, "Error"); break;
    default: snprintf(out, cap, "?"); break;
    }
}

#define MARVIN_HUB_READY_TEXT "Ready (connection via USB hub detected, see readme)"

/* "slow 2 (0.33x)" with at in front, "trying slow 2" with sep in front, ", then slow 2"; "" at normal
 * speed, and for a caller's struct without the fields. */
static void slow_text(const marvin_status_snapshot_t *st, const char *at, const char *sep, char *out, size_t cap)
{
    out[0] = 0;
    if (!ST_HAS(st, deck_slow_speed) || st->deck_slow_state == MARVIN_SLOW_STATE_NONE || st->deck_slow_mode <= 0)
        return;
    char speed[24] = "";
    if (st->deck_slow_speed > 0)
        snprintf(speed, sizeof(speed), " (%.2fx)", st->deck_slow_speed);
    if (st->deck_slow_state == MARVIN_SLOW_STATE_NEXT)
        snprintf(out, cap, "%sthen slow %d%s", sep, st->deck_slow_mode, speed);
    else if (st->deck_slow_state == MARVIN_SLOW_STATE_TRYING)
        snprintf(out, cap, "%strying slow %d%s", sep, st->deck_slow_mode, speed);
    else
        snprintf(out, cap, "%sslow %d%s", at, st->deck_slow_mode, speed);
}

int marvin_format_saved_file(const marvin_status_snapshot_t *st, char *out, size_t cap)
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
        marvin_ui_format_count(st->capture_files, n, sizeof(n));
        snprintf(out, cap, "Saved %s files (last: %s)", n, file);
    } else {
        snprintf(out, cap, "Saved %s", file);
    }
    marvin_utf8_trim_end(out);
    return 1;
}

int marvin_format_status_short(const marvin_status_snapshot_t *st, int behind_hub, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return 0;
    const char *file = st->current_file;
    for (const char *p = st->current_file; *p; p++)
        if (*p == '/' || *p == '\\')
            file = p + 1;

    if (st->state == MARVIN_STATE_ERROR) {
        snprintf(out, cap, "Error: %s", st->error_text[0] ? st->error_text : marvin_strerror(st->last_error));
        marvin_utf8_trim_end(out);
    } else if (st->state == MARVIN_STATE_PREPARING && st->detail[0]) {
        snprintf(out, cap, "Preparing: %s", st->detail);
    } else if (st->state == MARVIN_STATE_READY && st->stop_text[0] &&
               marvin_ui_stop_unasked(st->stop_reason, st->stop_no_video)) {
        /* why the last capture stopped (not after the user's own stop) and what it saved, or without
         * video what to do to see the picture, until the next one */
        marvin_ui_stop_status_text(st->stop_text, st->stop_reason, st->stop_no_video, st->input, st->signal,
                                   st->camera_present, st->deck, out, cap);
        char saved[MARVIN_TEXT_MAX];
        size_t n = strlen(out);
        if (marvin_format_saved_file(st, saved, sizeof(saved)) && n + 2 < cap) {
            snprintf(out + n, cap - n, " %s", saved);
            marvin_utf8_trim_end(out);
        }
    } else if (st->state == MARVIN_STATE_READY && ST_HAS(st, saved_file) && st->saved_file[0]) {
        marvin_format_saved_file(st, out, cap);  /* after the user's own stop */
    } else if (st->state == MARVIN_STATE_STOPPING && file[0]) {
        /* the capture ended; the last file is being written out */
        snprintf(out, cap, "Finishing %s" ELLIPSIS, file);
    } else if (!file[0] || st->state != MARVIN_STATE_CAPTURING) {
        if (st->state == MARVIN_STATE_READY && behind_hub) {
            snprintf(out, cap, "%s", MARVIN_HUB_READY_TEXT);
            return 1;
        }
        marvin_format_state(st, out, cap);
    } else if (st->retry_on && (st->retry_phase != MARVIN_RETRY_PHASE_IDLE || st_retry_paused(st))) {
        char r[MARVIN_TEXT_MAX];
        marvin_format_retry_status(st, r, sizeof(r));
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
    marvin_stop_format_duration(s + 0.5, out, cap);
}

int marvin_format_stop_countdown(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!st || st->state != MARVIN_STATE_CAPTURING || st->signal || st->idle_stop_remaining_s < 0)
        return 0;
    char t[32];
    marvin_format_remaining(st->idle_stop_remaining_s, t, sizeof(t));
    snprintf(out, cap, "Stopping capture in %s", t);
    return 1;
}

int marvin_format_stop_line(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!st || st->state != MARVIN_STATE_CAPTURING)
        return 0;
    int idle = !st->signal && st->idle_stop_remaining_s >= 0;
    if (!idle && st->duration_remaining_s < 0)
        return 0;
    char t[32];
    marvin_format_remaining(idle ? st->idle_stop_remaining_s : st->duration_remaining_s, t, sizeof(t));
    snprintf(out, cap, "%s in %s%s", st->input == MARVIN_INPUT_DV && st->capture_with_deck
                                         ? "Stopping capture and tape" : "Stopping", t, idle ? ", no signal" : "");
    return 1;
}

void marvin_format_retry_status(const marvin_status_snapshot_t *st, char *out, size_t cap)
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
    const char *what = st->stream_kind == MARVIN_KIND_HDV ? "" : bad == 1 ? " frame" : " frames";
    retry_length(st->retry_held_s, held, sizeof(held));
    retry_length(st->retry_section_s, section, sizeof(section));
    slow_text(st, " at ", ", ", slow, sizeof(slow));
    if (bad)
        snprintf(nbad, sizeof(nbad), ", %u bad%s", bad, what);
    switch (st->retry_phase) {
    case MARVIN_RETRY_PHASE_HOLDING:
        if (st->retry_whole_tape)
            snprintf(out, cap, "Errors found: keeping %s to re-read at the end%s", held, nbad);
        else
            snprintf(out, cap, "Errors found: keeping %s to re-read%s", held, nbad);
        return;
    case MARVIN_RETRY_PHASE_REWINDING:
        snprintf(out, cap, "%s: rewinding %s%s", att, section, nbad);
        return;
    case MARVIN_RETRY_PHASE_FORWARDING:
        snprintf(out, cap, "%s: winding forward%s", att, nbad);
        return;
    case MARVIN_RETRY_PHASE_SEEKING:
        snprintf(out, cap, "%s: finding the section%s", att, slow);
        return;
    case MARVIN_RETRY_PHASE_REREADING:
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

void marvin_format_signal_tip(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char what[64];
    marvin_format_signal(st, what, sizeof(what));
    if (!st->signal && st->input == MARVIN_INPUT_DV)
        snprintf(out, cap, "No signal from the camera or deck");
    else if (!st->signal)
        snprintf(out, cap, "No signal on the %s input", st->input == MARVIN_INPUT_SVIDEO ? "S-Video" : "composite");
    else
        snprintf(out, cap, "Receiving %s%s", what,
                 ST_HAS(st, video_unlocked) && st->video_unlocked ? " (no sync at the moment)" : "");
}

static size_t add_text(char *out, size_t cap, size_t n, const char *fmt, ...);

void marvin_format_retry_tooltip(const marvin_status_snapshot_t *st, char *out, size_t cap)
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

void marvin_format_signal(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    const char *type;
    switch (st->input) {
    case MARVIN_INPUT_SVIDEO: type = "S-Video"; break;
    case MARVIN_INPUT_COMPOSITE: type = "Composite"; break;
    default:
        type = st->stream_kind == MARVIN_KIND_HDV ? "HDV" : st->stream_kind == MARVIN_KIND_DV ? "DV" : "DV/HDV";
        break;
    }
    const char *fmt = "";
    if (st->signal) {
        if (st->input == MARVIN_INPUT_DV) {
            fmt = st->video_label;
        } else {
            switch (st->detected_std) {
            case MARVIN_STD_PAL: fmt = "PAL"; break;
            case MARVIN_STD_NTSC: fmt = "NTSC"; break;
            case MARVIN_STD_PAL_M: fmt = "PAL-M"; break;
            case MARVIN_STD_PAL_N: fmt = "PAL-N"; break;
            case MARVIN_STD_PAL_60: fmt = "PAL-60"; break;
            case MARVIN_STD_NTSC_443: fmt = "NTSC-4.43"; break;
            case MARVIN_STD_NTSC_J: fmt = "NTSC-J"; break;
            case MARVIN_STD_SECAM: fmt = "SECAM"; break;
            default: fmt = st->video_label; break;
            }
        }
    }
    const char *speed = st->signal && st->input == MARVIN_INPUT_DV && st->stream_kind == MARVIN_KIND_DV && ST_HAS(st, dv_tape_speed)
                            ? marvin_tapespeed_name(st->dv_tape_speed) : "";
    if (fmt[0] && speed[0])
        snprintf(out, cap, "%s " MIDDOT " %s " MIDDOT " %s", type, speed, fmt);
    else if (fmt[0])
        snprintf(out, cap, "%s " MIDDOT " %s", type, fmt);
    else
        snprintf(out, cap, "%s", type);
}

int marvin_preview_message(const marvin_status_snapshot_t *st, int has_picture, int shown,
                           char *out, size_t cap)
{
    if (out && cap)
        out[0] = 0;
    if (!st)
        return 1;
    int show;
    if (has_picture <= 0)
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
    if (st->state == MARVIN_STATE_PREPARING)
        snprintf(out, cap, "%s", st->detail[0] ? st->detail : "Preparing device\xe2\x80\xa6");
    else if (st->state == MARVIN_STATE_ERROR)
        snprintf(out, cap, "%s", st->error_text[0] ? st->error_text : "Device error");
    else if (st->state == MARVIN_STATE_CAPTURING && st->retry_on && st->retry_phase >= MARVIN_RETRY_PHASE_REWINDING)
        /* on the way back to a bad section: what the status bar says, more than "the tape winds" */
        marvin_format_retry_status(st, out, cap);
    else if (st->detail[0])
        snprintf(out, cap, "%s", st->detail);
    else if (st->signal && has_picture < 0)
        snprintf(out, cap, "%s was an error previewing. Check your graphics driver, free memory, "
                           "and try restarting your computer.",
                 st->state == MARVIN_STATE_CAPTURING ? "Capturing, but there" : "There");
    else if (st->signal)
        snprintf(out, cap, "Waiting for the picture\xe2\x80\xa6");
    else if (st->input == MARVIN_INPUT_DV)
        snprintf(out, cap, "No camera or deck signal.");
    else
        snprintf(out, cap, "No video signal on the %s input.",
                 st->input == MARVIN_INPUT_SVIDEO ? "S-Video" : "composite");
    return show;
}

/* The cause counters of an older caller's struct are 0 (st_has_causes() says whether it has them). */
static int st_has_causes(const marvin_status_snapshot_t *st)
{
    return ST_HAS(st, capture_end_time);
}

static int st_is_analog(const marvin_status_snapshot_t *st)
{
    return st->input != MARVIN_INPUT_DV;
}

void marvin_format_frames(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char f[16], e[16], d[16];
    marvin_ui_format_count_short(st->frames, f, sizeof(f));
    marvin_ui_format_count_short(st->frames_error, e, sizeof(e));
    if (st_is_analog(st) && st_has_causes(st)) {
        /* every frame received is in the file once: only lost ones are left to tell */
        marvin_ui_format_count_short(st->frames_dropped + st->write_dropped, d, sizeof(d));
        snprintf(out, cap, "%s " MIDDOT " %s missed", f, d);
        return;
    }
    marvin_ui_format_count_short(st->frames_dropped + st->write_dropped, d, sizeof(d));
    snprintf(out, cap, "%s " MIDDOT " %s err " MIDDOT " %s missed", f, e, d);
}

void marvin_format_capture_summary(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char f[32], e[32], d[32], w[96];
    marvin_ui_format_count(st->frames, f, sizeof(f));
    marvin_ui_format_count(st->frames_error, e, sizeof(e));
    marvin_ui_format_count(st->frames_dropped + st->write_dropped, d, sizeof(d));
    /* lost_blocks is not shown: what a loss did is in the frame counts (marvin_api.h) */
    if (st->capture_files > 0) {
        char b[32], n[32];
        marvin_ui_format_bytes(st->total_bytes_written, b, sizeof(b));
        marvin_ui_format_count(st->capture_files, n, sizeof(n));
        snprintf(w, sizeof(w), "%s in %s file%s", b, n, st->capture_files == 1 ? "" : "s");
    } else {
        snprintf(w, sizeof(w), "nothing written");
    }
    char u[48] = "";
    if (st_unlocked(st)) {
        char n[32];
        marvin_ui_format_count(st_unlocked(st), n, sizeof(n));
        snprintf(u, sizeof(u), ", without sync %s", n);
    }
    snprintf(out, cap, "Frames %s, with errors %s, missed %s%s; %s", f, e, d, u, w);
}

static size_t add_text(char *out, size_t cap, size_t n, const char *fmt, ...);

/* why a capture ended normally, as a line of its own; NULL = nothing to say */
static const char *normal_end_text(marvin_stop_reason_t why)
{
    switch (why) {
    case MARVIN_STOP_USER: return "Stopped by you";
    case MARVIN_STOP_NO_SIGNAL: return "No more video signal";
    case MARVIN_STOP_TIME_LIMIT: return "Time limit reached";
    case MARVIN_STOP_END_OF_TAPE: return "End of the tape";
    default: return NULL;
    }
}

static const char *status_verdict(const marvin_status_snapshot_t *st);

void marvin_format_capture_notification(const marvin_status_snapshot_t *st, char *title, size_t title_cap,
                                        char *body, size_t body_cap)
{
    if (!st || !title || !title_cap || !body || !body_cap)
        return;
    const char *name = ST_HAS(st, capture_title) ? st->capture_title : "";
    const char *of = name[0] ? " for " : "";
    int abnormal = marvin_stop_reason_abnormal(st->stop_reason);
    if (abnormal || st->stop_no_video) {
        snprintf(title, title_cap, "Capture%s%s%s", of, name, abnormal ? " stopped" : ": no video received");
        snprintf(body, body_cap, "%s", st->stop_text);
        return;
    }
    snprintf(title, title_cap, "Capture%s%s finished", of, name);

    char len[24], size[80] = "", bad[128] = "", n[32];
    marvin_stop_format_duration(st->stop_captured_s, len, sizeof(len));
    if (st->capture_files > 0) {
        char b[32];
        marvin_ui_format_bytes(st->total_bytes_written, b, sizeof(b));
        marvin_ui_format_count(st->capture_files, n, sizeof(n));
        snprintf(size, sizeof(size), " " MIDDOT " %s in %s file%s", b, n, st->capture_files == 1 ? "" : "s");
    }
    size_t k = 0;
    uint64_t dropped = st_dropped(st) + st->write_dropped;
    if (st->frames_error) {
        marvin_ui_format_count(st->frames_error, n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s frame%s with errors", n, st->frames_error == 1 ? "" : "s");
    }
    if (dropped) {
        marvin_ui_format_count(dropped, n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s%s missed", k ? ", " : "", n,
                     k ? "" : dropped == 1 ? " frame" : " frames");
    }
    if (st_unlocked(st)) {
        marvin_ui_format_count(st_unlocked(st), n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s%s without sync", k ? ", " : "", n,
                     k ? "" : st_unlocked(st) == 1 ? " frame" : " frames");
    }
    const char *verdict = status_verdict(st);
    if (!strcmp(verdict, "good"))   /* few enough not to matter: no counts */
        k = add_text(bad, sizeof(bad), 0, "%s", verdict);
    if (st_missing(st)) {
        marvin_ui_format_count(st_missing(st), n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s frame%s of the tape missing", k ? ", " : "", n,
                     st_missing(st) == 1 ? "" : "s");
    }
    if (st_unread(st)) {
        marvin_ui_format_count(st_unread(st), n, sizeof(n));
        k = add_text(bad, sizeof(bad), k, "%s%s frame%s unreadable", k ? ", " : "", n, st_unread(st) == 1 ? "" : "s");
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
    marvin_ui_format_count_short(count, c, sizeof(c));
    return add_text(out, cap, n, "\n  %s frame%s%s", c, count == 1 ? "" : "s", text);
}

/* U+FE0E asks for the outline (text) form of the sign: without it Windows draws the yellow emoji */
#define WARN_SIGN "\xe2\x9a\xa0\xef\xb8\x8e"

/* The verdict in the tooltip's heading, from the share of bad frames (with errors; analog: without sync or
 * repaired): up to 0.1 % "good", up to 0.25 % "some problems", above that "many problems". Missed frames
 * (missed, or refused by the disk) weigh ten times as much: a good setup has none, so 0.01 % and 0.025 %.
 * Shares are of at least 5 minutes of frames, or the first bad frame of a capture would read as "many". */
#define VERDICT_MIN_FRAMES 7500
static const char *frames_verdict(uint64_t bad, uint64_t missed, int other, uint64_t frames)
{
    uint64_t base = frames < VERDICT_MIN_FRAMES ? VERDICT_MIN_FRAMES : frames;
    uint64_t worst = bad > missed * 10 ? bad : missed * 10;
    return worst * 400 > base    ? "many problems"
           : worst * 1000 > base ? "some problems"
           : worst || other      ? "good"
                                 : "no problems";
}

/* The verdict on a snapshot's counts, for the tooltip's heading and the notification. */
static const char *status_verdict(const marvin_status_snapshot_t *st)
{
    int causes = st_has_causes(st), analog = st_is_analog(st);
    uint64_t bad = st->frames_error + (analog ? st_unlocked(st) + (causes ? st->frames_damaged : 0) : st_unread(st));
    uint64_t missed = analog ? (causes ? st->frames_lost_transfer : 0) : st_dropped(st);
    return frames_verdict(bad, missed + st->write_dropped + st_missing(st),
                          analog && causes && (st->audio_fill_samples || st->audio_long_gaps), st->frames);
}

/* "11 of 10.8k frames have errors (0.1 %)" / "10.8k frames, none with errors" */
static size_t add_share(char *out, size_t cap, size_t n, uint64_t bad, uint64_t frames, const char *what)
{
    char b[16], f[16], p[24];
    marvin_ui_format_count_short(bad, b, sizeof(b));
    marvin_ui_format_count_short(frames, f, sizeof(f));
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
static size_t add_computer(const marvin_status_snapshot_t *st, char *out, size_t cap, size_t n, uint64_t missed)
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
                       causes && st->counters_frozen && st->stop_reason != MARVIN_STOP_DISK_SLOW
                           ? " not written: the file could not be completed" : " not written: the disk was too slow");
    if (ms >= 1000.0)
        n = add_text(out, cap, n, "\n  %.1f s of sound lost, gaps concealed", ms / 1000.0);
    else if (ms > 0)
        n = add_text(out, cap, n, "\n  %.*f ms of sound lost, gaps concealed", ms < 10.0 ? 1 : 0, ms);
    if (gaps) {
        char c[16];
        marvin_ui_format_count_short(gaps, c, sizeof(c));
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

void marvin_format_frames_detail(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    out[0] = 0;
    int causes = st_has_causes(st), analog = st_is_analog(st);
    int frozen = causes && st->counters_frozen;
    int capturing = marvin_state_is_capturing(st->state);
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
        marvin_stop_format_duration(st->stop_captured_s, len, sizeof(len));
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
        marvin_stop_format_duration(causes ? st->counters_age_s : st->elapsed_s, t, sizeof(t));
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
        marvin_ui_format_count_short(st->window_frames_error, w, sizeof(w));
        fmt_pct(st->window_frames_error, st->window_frames, p, sizeof(p));
        if (st->window_frames_error)
            n = add_text(out, cap, n, ", %s in the last 5 min (%s)", w, p);
        else
            n = add_text(out, cap, n, ", none in the last 5 min");
    }
    n = add_text(out, cap, n, "\n\nTape and deck");
    if (bad && ST_HAS(st, window_frames_error_audio)) {
        char v[16], a[16];
        marvin_ui_format_count_short(st->frames_error_video, v, sizeof(v));
        marvin_ui_format_count_short(st->frames_error_audio, a, sizeof(a));
        n = add_text(out, cap, n, "\n  Picture errors: %s frame%s " MIDDOT " Sound errors: %s frame%s", v,
                     st->frames_error_video == 1 ? "" : "s", a, st->frames_error_audio == 1 ? "" : "s");
    } else if (!bad) {
        n = add_text(out, cap, n, "\n  No errors");
    }
    if (st_missing(st))
        n = add_frames(out, cap, n, st_missing(st), " of the tape missing: the camera could not be brought back");
    if (st_unread(st))
        n = add_frames(out, cap, n, st_unread(st), " unreadable on the tape, not in the file");
    if (ST_HAS(st, clip_head_bad))
        n = add_heads(out, cap, n, st->head_blocks, st->head_bad);
    if (causes) {
        uint64_t rep = ST_HAS(st, frames_repeated_lost) ? st->frames_repeated_lost : 0;
        uint64_t on_the_way = st->stream_kind == MARVIN_KIND_HDV ? 0 : missed;  /* HDV: not in frames_dropped */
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
            marvin_ui_format_count_short(st->clip_frames_dropped, m, sizeof(m));
            add_text(out, cap, n, ", %s missed", m);
        }
    }
}

int marvin_preview_capture_info(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (out && cap)
        out[0] = 0;
    if (!st || !st_has_causes(st) || !st->counters_frozen || st->state != MARVIN_STATE_READY || st->signal ||
        !(st->frames || st->frames_dropped || st->write_dropped))
        return 0;
    marvin_format_frames_detail(st, out, cap);
    return 1;
}

void marvin_format_sizes(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char total[32], clip[32];
    marvin_ui_format_bytes(st->total_bytes_written, total, sizeof(total));
    marvin_ui_format_bytes(st->clip_bytes_written, clip, sizeof(clip));
    if (st->clip_bytes_written == st->total_bytes_written || !st->clip_bytes_written)
        snprintf(out, cap, "%s", total);
    else
        snprintf(out, cap, "%s (%s this file)", total, clip);
}

void marvin_format_storage_free(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char free_text[48] = "", left[48] = "";
    if (st->disk_free_bytes > 0) {
        char b[32];
        marvin_ui_format_bytes(st->disk_free_bytes, b, sizeof(b));
        snprintf(free_text, sizeof(free_text), "%s free", b);
    }
    if (st->est_seconds_left >= 0)
        marvin_ui_format_time_left(st->est_seconds_left, left, sizeof(left));
    snprintf(out, cap, "%s%s%s%s", free_text[0] ? MIDDOT " " : "", free_text,
             left[0] ? " " MIDDOT " " : "", left);
}

void marvin_format_storage_detail(const marvin_status_snapshot_t *st, char *out, size_t cap)
{
    if (!st || !out || cap == 0)
        return;
    char total[32], clip[32], free_b[32], left[48] = "";
    marvin_ui_format_bytes(st->total_bytes_written, total, sizeof(total));
    marvin_ui_format_bytes(st->clip_bytes_written, clip, sizeof(clip));
    marvin_ui_format_bytes(st->disk_free_bytes, free_b, sizeof(free_b));
    if (st->est_seconds_left >= 0)
        marvin_ui_format_time_left(st->est_seconds_left, left, sizeof(left));
    int files = st->clip_bytes_written && st->clip_bytes_written != st->total_bytes_written;
    snprintf(out, cap, "Written in this capture: %s%s%s%s%s%s%s%s%s",
             total, files ? "\nWritten in the current file: " : "", files ? clip : "",
             st->disk_free_bytes > 0 ? "\nFree on the output volume: " : "",
             st->disk_free_bytes > 0 ? free_b : "",
             left[0] ? "\n" : "", left, left[0] ? " at this format" : "",
             st->disk_low ? "\n\nLow disk space: less than 1 hour or 50 GB left" : "");
}

void marvin_device_display_name(const marvin_device_info_t *d, char *out, size_t cap)
{
    if (!d || !out || cap == 0)
        return;
    snprintf(out, cap, "%s", d->name);
}

void marvin_format_serial(const char *serial, char *out, size_t cap)
{
    marvin_devsel_serial_text(serial, out, cap);
}

void marvin_device_label_default(const char *serial, const char *id, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (serial && *serial) {
        marvin_format_serial(serial, out, cap);
    } else {
        marvin_utf8_copy(out, cap, id ? id : "");
    }
}

void marvin_device_label_clean(const char *label, char *out, size_t cap)
{
    marvin_ui_device_label_clean(label, MARVIN_DEVICE_LABEL_MAX, out, cap);
}

void marvin_device_label(const char *serial, const char *id, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    char key[256], v[256] = "";
    if (marvin_device_settings_key(serial, id, "label", key, sizeof(key)) == MARVIN_OK
        && marvin_settings_get(key, v, sizeof(v)) == MARVIN_OK && v[0]) {
        marvin_device_label_clean(v, out, cap);  /* the file may have been edited by hand */
        if (out[0])
            return;
    }
    marvin_device_label_default(serial, id, out, cap);
}

marvin_status_t marvin_device_label_set(const char *serial, const char *id, const char *label)
{
    char key[256], clean[256], def[256];
    if (marvin_device_settings_key(serial, id, "label", key, sizeof(key)) != MARVIN_OK)
        return MARVIN_ERR_ARG;
    marvin_device_label_clean(label, clean, sizeof(clean));
    marvin_device_label_default(serial, id, def, sizeof(def));
    if (strcasecmp(clean, def) == 0 || (serial && *serial && strcasecmp(clean, serial) == 0))
        clean[0] = 0;
    return marvin_settings_set(key, clean);
}

const char *marvin_device_label_title(void)
{
    return "Relabel device";
}

const char *marvin_device_label_help(void)
{
    return "Relabel this device. Replaces the device serial number with this text in the device "
           "list, stored on this computer, not on the device. Use it for example to note what "
           "camera or deck you have attached to this device.";
}

const char *marvin_device_label_reset_help(void)
{
    return "Reset to the device serial number";
}

void marvin_device_status_text(const marvin_device_info_t *d, int capturing_here, char *out, size_t cap)
{
    if (!d || !out || cap == 0)
        return;
    const char *t;
    if (capturing_here) {
        t = "Capturing";
    } else {
        switch (d->state) {
        case MARVIN_DEV_READY:
        case MARVIN_DEV_OPEN_HERE: t = "Ready"; break;
        case MARVIN_DEV_PREPARING: t = "Preparing" ELLIPSIS; break;
        case MARVIN_DEV_IN_USE: t = "In use"; break;
        case MARVIN_DEV_NO_DRIVER: t = "Driver missing"; break;
        case MARVIN_DEV_UNSUPPORTED: t = "Unsupported"; break;
        default: t = "Unknown"; break;
        }
    }
    snprintf(out, cap, "%s", t);
}

/* MARVIN_DEV_NO_DRIVER: on Windows no WinUSB driver is bound; on macOS / Linux it is what a
 * failed open with LIBUSB_ERROR_ACCESS maps to (marvin_hw_enum.h, MARVIN_HW_ENUM_NO_PERMISSION):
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

int marvin_device_unavailable_reason(const marvin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!d)
        return 0;
    switch (d->state) {
    case MARVIN_DEV_IN_USE:
        if (d->owner_pid)
            snprintf(out, cap, "In use by another window (pid %u)", (unsigned)d->owner_pid);
        else
            snprintf(out, cap, "In use by another program");
        return 1;
    case MARVIN_DEV_PREPARING:
        if (d->owner_pid)
            snprintf(out, cap, "Being prepared by another window (pid %u)", (unsigned)d->owner_pid);
        else
            snprintf(out, cap, "Being prepared by another program");
        return 1;
    case MARVIN_DEV_NO_DRIVER:
        snprintf(out, cap, "%s", NO_DRIVER_REASON);
        return 1;
    case MARVIN_DEV_UNSUPPORTED:
        snprintf(out, cap, "This model isn't supported yet");
        return 1;
    default:
        return 0;
    }
}

int marvin_device_open_problem(const marvin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!d || d->state == MARVIN_DEV_READY || d->state == MARVIN_DEV_OPEN_HERE)
        return 0;
    switch (d->state) {
    case MARVIN_DEV_IN_USE:
        if (d->owner_pid)
            snprintf(out, cap, "This device is in use by another program (process %u).", (unsigned)d->owner_pid);
        else
            snprintf(out, cap, "This device is in use by another program.");
        break;
    case MARVIN_DEV_PREPARING: snprintf(out, cap, "Another program is preparing this device."); break;
    case MARVIN_DEV_NO_DRIVER: snprintf(out, cap, "%s", NO_DRIVER_PROBLEM); break;
    case MARVIN_DEV_UNSUPPORTED: snprintf(out, cap, "This model is recognised but not supported yet."); break;
    default: snprintf(out, cap, "This device can't be opened right now."); break;
    }
    return 1;
}

const char *marvin_no_devices_hint(void) { return NO_DEVICES_HINT; }

const char *marvin_devices_list_text(int count)
{
    return count < 0 ? "Looking for devices\u2026" : count == 0 ? "No device connected" : "No device open";
}

/* "Pinnacle 510-USB (NV-GS17E)": the name and the label, as the GUIs' lists show a unit. */
static void pick_unit_text(const marvin_device_info_t *d, char *out, size_t cap)
{
    char label[256];
    marvin_device_label(d->serial, d->id, label, sizeof(label));
    snprintf(out, cap, "%s (%s)", d->name, label);
}

/* The reason a listed unit can't be opened, starting in lower case to follow a colon. */
static void pick_reason_text(const marvin_device_info_t *d, char *out, size_t cap)
{
    if (!marvin_device_unavailable_reason(d, out, cap))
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

int marvin_device_pick_initial(const marvin_device_info_t *devs, int n, const char *wanted,
                               const char *remembered, char *note, size_t note_cap)
{
    char scratch[8];
    if (!note || note_cap == 0) {
        note = scratch;
        note_cap = sizeof(scratch);
    }
    note[0] = 0;
    /* copied with the caller's stride: a caller built against an older marvin_device_info_t */
    marvin_device_info_t list[16];
    if (!devs || n < 0)
        n = 0;
    if (n > 16)
        n = 16;
    size_t stride = n > 0 ? device_info_stride(devs) : sizeof(marvin_device_info_t);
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

    marvin_devsel_initial_t r;
    marvin_devsel_pick_initial(list, n, wanted, remembered, &r);

    char unit[400], reason[300];
    int problem = 0;
    if (r.wanted == MARVIN_DEVSEL_ASK_ABSENT) {
        note_add(note, note_cap, "The device asked for on the command line (%s) is not connected.", wanted);
        problem = 1;
    } else if (r.wanted == MARVIN_DEVSEL_ASK_UNUSABLE) {
        pick_unit_text(&list[r.wanted_index], unit, sizeof(unit));
        pick_reason_text(&list[r.wanted_index], reason, sizeof(reason));
        note_add(note, note_cap, "The device asked for on the command line, %s, can't be opened: %s.", unit, reason);
        problem = 1;
    }
    if (r.remembered == MARVIN_DEVSEL_ASK_ABSENT) {
        char label[256];
        /* a serial shows its label (or "61702907"), an id as it is */
        if (strncmp(remembered, "usb:", 4) == 0)
            snprintf(label, sizeof(label), "%s", remembered);
        else
            marvin_device_label(remembered, "", label, sizeof(label));
        note_add(note, note_cap, "The device used last time (%s) is not connected.", label);
        if (r.serial_unknown > 0)
            note_add(note, note_cap, "%d connected device%s could not be identified yet; it may be %s.",
                     r.serial_unknown, r.serial_unknown == 1 ? "" : "s", r.serial_unknown == 1 ? "that one" : "one of them");
        problem = 1;
    } else if (r.remembered == MARVIN_DEVSEL_ASK_UNUSABLE) {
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

void marvin_device_remember_value(const marvin_device_info_t *d, char *out, size_t cap)
{
    marvin_devsel_remember_value(d, out, cap);
}

#define RECENT_KEY "gui.recent_devices"
#define RECENT_CAP 1024

void marvin_device_recent_add(const marvin_device_info_t *d)
{
    if (!d)
        return;
    char value[MARVIN_NAME_MAX], old[RECENT_CAP] = "", list[RECENT_CAP];
    marvin_devsel_remember_value(d, value, sizeof(value));
    if (!value[0])
        return;
    if (marvin_settings_get(RECENT_KEY, old, sizeof(old)) != MARVIN_OK)
        old[0] = 0;
    marvin_devsel_recent_add(old, value, d->id, d->name, list, sizeof(list));
    if (strcmp(list, old) != 0)
        marvin_settings_set(RECENT_KEY, list);
}

int marvin_device_recent(int index, char *value, size_t value_cap, char *text, size_t text_cap)
{
    if (!value || !value_cap || !text || !text_cap)
        return 0;
    value[0] = text[0] = 0;
    char list[RECENT_CAP] = "", v[MARVIN_NAME_MAX], name[MARVIN_NAME_MAX];
    if (marvin_settings_get(RECENT_KEY, list, sizeof(list)) != MARVIN_OK)
        return 0;
    /* one device is not worth a menu */
    if (!marvin_devsel_recent_get(list, 1, v, sizeof(v), name, sizeof(name)) ||
        !marvin_devsel_recent_get(list, index, v, sizeof(v), name, sizeof(name)))
        return 0;
    int is_id = strncmp(v, "usb:", 4) == 0;
    char label[256];
    marvin_device_label(is_id ? "" : v, is_id ? v : "", label, sizeof(label));
    snprintf(value, value_cap, "%s", v);
    /* the list keeps the names it was stored with: older versions wrote "Pinnacle Studio 500-USB" */
    static const char old_brand[] = "Pinnacle Studio ";
    if (strncmp(name, old_brand, sizeof(old_brand) - 1) == 0)
        snprintf(text, text_cap, "Pinnacle %s (%s)", name + sizeof(old_brand) - 1, label);
    else if (name[0])
        snprintf(text, text_cap, "%s (%s)", name, label);
    else
        snprintf(text, text_cap, "%s", label);
    return 1;
}

const char *marvin_device_recent_heading(void) { return "Recent devices"; }

uint32_t marvin_device_holder_pid(const char *want)
{
    if (!want || !*want)
        return 0;
    marvin_device_info_t devs[16];
    memset(devs, 0, sizeof(devs));
    for (int i = 0; i < 16; i++)
        devs[i].size = sizeof(devs[i]);
    int n = marvin_enumerate(devs, 16);
    if (n > 16)
        n = 16;
    marvin_devsel_initial_t r;
    marvin_devsel_pick_initial(devs, n, want, NULL, &r);
    if (r.wanted_index < 0)
        return 0;
    const marvin_device_info_t *d = &devs[r.wanted_index];
    return d->state == MARVIN_DEV_IN_USE || d->state == MARVIN_DEV_PREPARING ? d->owner_pid : 0;
}

int marvin_device_fd_problem(const marvin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!d || d->vid != MARVIN_HW_VID)
        return 0;
    const marvin_hw_model_t *m = marvin_hw_model_lookup(d->pid);
    if (!m || !m->supported || marvin_hw_model_fd_ok(m))
        return 0;   /* fine, or not driven at all (marvin_device_unavailable_reason says so) */
    snprintf(out, cap, "The %s is not supported on Android yet: after the app loads its USB "
             "controller firmware it reappears as a new USB device, which the app cannot follow yet.",
             m->name);
    return 1;
}

int marvin_poll_event(marvin_session_t *s, marvin_event_t *out)
{
    WATCHED(int, marvin_session_poll_event(s, out));
}

static const char *state_log_text(marvin_state_t s)
{
    switch (s) {
    case MARVIN_STATE_CLOSED: return "closed";
    case MARVIN_STATE_PREPARING: return "preparing the device";
    case MARVIN_STATE_READY: return "ready";
    case MARVIN_STATE_CAPTURING: return "capturing";
    case MARVIN_STATE_STOPPING: return "finishing the files";
    case MARVIN_STATE_REWINDING: return "rewinding the tape before the capture";
    case MARVIN_STATE_ERROR: return "error";
    }
    return "unknown state";
}

int marvin_format_event(const marvin_event_t *e, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!e)
        return 0;
    const char *t = e->text;
    switch (e->kind) {
    case MARVIN_EVT_STATE:
        snprintf(out, cap, "Session: %s", state_log_text((marvin_state_t)e->a));
        break;
    case MARVIN_EVT_FILE_OPENED:
        snprintf(out, cap, "File opened: %s", t);
        break;
    case MARVIN_EVT_FILE_CLOSED:
        if (e->a == MARVIN_OK)
            snprintf(out, cap, "File closed: %s", t);
        else
            snprintf(out, cap, "File closed with an error (%s): %s", marvin_strerror((marvin_status_t)e->a), t);
        break;
    case MARVIN_EVT_SCENE:
        snprintf(out, cap, "Scene %d started", (int)e->a);
        break;
    case MARVIN_EVT_RETRY:  /* the text says "Retry" itself */
        snprintf(out, cap, "%s", t[0] ? t : "Retry: idle");
        break;
    case MARVIN_EVT_DECK:
        snprintf(out, cap, "Deck: %s",
                 e->a == MARVIN_DECK_UNKNOWN ? "Unknown" : marvin_deck_state_name((marvin_deck_state_t)e->a));
        break;
    case MARVIN_EVT_INPUT_FORMAT:
        snprintf(out, cap, "Input signal or format changed");
        break;
    case MARVIN_EVT_LOG:
    case MARVIN_EVT_MESSAGE:
        snprintf(out, cap, "%s", t);
        break;
    case MARVIN_EVT_ERROR:
        snprintf(out, cap, "Error: %s", t[0] ? t : marvin_strerror((marvin_status_t)e->a));
        break;
    case MARVIN_EVT_DONE:
        snprintf(out, cap, "Script finished, exit code %d%s%s", (int)e->a, t[0] ? ": " : "", t);
        break;
    case MARVIN_EVT_DEVICES:
        snprintf(out, cap, "Device list changed");
        break;
    case MARVIN_EVT_CAPTURE_ENDED:
        snprintf(out, cap, "Capture ended: %s", t);
        break;
    case MARVIN_EVT_STEP:
        snprintf(out, cap, "Script step %d: %s", (int)e->a + 1, t);
        break;
    case MARVIN_EVT_NO_VIDEO:
        return 0;
    default:
        snprintf(out, cap, "Event %d (%d)%s%s", (int)e->kind, (int)e->a, t[0] ? ": " : "", t);
        break;
    }
    marvin_utf8_trim_end(out);  /* a short buffer cuts the text: not inside a character */
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = 0;
    return 1;
}

static int g_log_level = 1;

void marvin_set_log_level(int level)
{
    g_log_level = level;
    /* the log file gets info and up whatever the console shows, and debug lines with --debug */
    marvin_diag_log_file_level(level < MARVIN_LOG_INFO ? level : MARVIN_LOG_INFO);
}

marvin_status_t marvin_log_file_start(const char *dir, const char *prefix, char *path_out, size_t cap)
{
    return marvin_diag_log_file_start(dir, prefix, path_out, cap) == 0 ? MARVIN_OK : MARVIN_ERR_IO;
}

void marvin_log_file_write(const char *line) { marvin_diag_log_file_text(line); }
void marvin_log_file_stop(void) { marvin_diag_log_file_stop(); }

marvin_status_t marvin_log_file_path(char *out, size_t cap)
{
    if (!out || cap == 0)
        return MARVIN_ERR_ARG;
    if (marvin_diag_log_file_path(out, cap) == 0)
        return MARVIN_OK;
    /* none, or a buffer too short for it */
    char probe[2048];
    return marvin_diag_log_file_path(probe, sizeof(probe)) == 0 ? MARVIN_ERR_ARG : MARVIN_ERR_STATE;
}
void marvin_ui_heartbeat(int alive) { marvin_diag_heartbeat(alive); }

static void api_log_sink(marvin_log_level_t level, const char *msg, void *user)
{
    (void)user;
    marvin_diag_log_file_line((int)level, msg);
    if ((int)level < g_log_level)
        return;
    marvin_session_push_event(NULL, MARVIN_EVT_LOG, (int32_t)level, msg);
}

__attribute__((constructor))
static void marvin_api_init(void)
{
    marvin_log_set_sink(api_log_sink, NULL);
    /* the analog inputs: our acap / araw images through marvin_anacap (marvin_asrc_anacap.h) */
    marvin_session_set_analog_source(marvin_asrc_anacap_ops());
}

/* ========================================================================
 * preview
 * ==================================================================== */

int marvin_preview_wait(marvin_session_t *s, uint64_t after_seq, int timeout_ms)
{
    return s ? marvin_previewer_wait(s->preview, after_seq, timeout_ms) : -1;
}

marvin_status_t marvin_preview_lock(marvin_session_t *s, marvin_frame_t *out)
{
    if (!s || !out) return MARVIN_ERR_ARG;
    out->size = sizeof(*out);
    return marvin_previewer_lock(s->preview, out);
}

void marvin_preview_unlock(marvin_session_t *s) { if (s) marvin_previewer_unlock(s->preview); }

marvin_status_t marvin_preview_lock_due(marvin_session_t *s, double now, marvin_frame_t *out)
{
    if (!s || !out) return MARVIN_ERR_ARG;
    out->size = sizeof(*out);
    return marvin_previewer_lock_due(s->preview, now, out);
}

int marvin_preview_next_time(marvin_session_t *s, double *t)
{
    return s && t ? marvin_previewer_next_time(s->preview, t) : 0;
}

double marvin_clock_now(void) { return marvin_previewer_clock(); }

/* ========================================================================
 * playback of captured files (marvin_playback.c)
 * ==================================================================== */

marvin_status_t marvin_media_probe(const char *utf8_path, marvin_media_info_t *out)
{
    if (!out || out->size != sizeof(*out))
        return out ? MARVIN_ERR_ABI : MARVIN_ERR_ARG;
    return marvin_playback_probe(utf8_path, out);
}

marvin_status_t marvin_media_thumbnail(const char *utf8_path, int max_w, int max_h, uint32_t *argb,
                                       int *out_w, int *out_h)
{
    return marvin_playback_thumbnail(utf8_path, max_w, max_h, argb, out_w, out_h);
}

marvin_status_t marvin_player_open(const char *utf8_path, marvin_player_t **out)
{
    WATCHED(marvin_status_t, marvin_playback_open(utf8_path, out));
}

void marvin_player_close(marvin_player_t *p) { WATCHED_VOID(marvin_playback_close(p)); }

void marvin_player_play(marvin_player_t *p) { marvin_playback_play(p); }
void marvin_player_pause(marvin_player_t *p) { marvin_playback_pause(p); }
void marvin_player_seek(marvin_player_t *p, double seconds) { marvin_playback_seek(p, seconds); }

marvin_status_t marvin_player_get_status(marvin_player_t *p, marvin_player_status_t *out)
{
    if (!p || !out)
        return MARVIN_ERR_ARG;
    if (out->size != sizeof(*out))
        return MARVIN_ERR_ABI;
    return marvin_playback_status(p, out);
}

int marvin_player_wait(marvin_player_t *p, uint64_t after_seq, int timeout_ms)
{
    return marvin_playback_wait(p, after_seq, timeout_ms);
}

marvin_status_t marvin_player_lock_due(marvin_player_t *p, double now, marvin_frame_t *out)
{
    if (!p || !out)
        return MARVIN_ERR_ARG;
    return marvin_playback_lock_due(p, now, out);
}

void marvin_player_unlock(marvin_player_t *p) { marvin_playback_unlock(p); }

int marvin_player_next_time(marvin_player_t *p, double *t) { return marvin_playback_next_time(p, t); }

int marvin_player_audio_read(marvin_player_t *p, int16_t *out, int max_frames, double latency)
{
    return marvin_playback_audio_read(p, out, max_frames, latency);
}

void marvin_preview_enable(marvin_session_t *s, int enabled) { if (s) marvin_previewer_enable(s->preview, enabled); }

void marvin_set_aspect(marvin_session_t *s, marvin_aspect_t aspect) { WATCHED_VOID(marvin_session_set_aspect(s, aspect)); }

void marvin_fit_rect(int dar_num, int dar_den, int w, int h, int *x, int *y, int *rw, int *rh)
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
void marvin_yuv_to_rgb_matrix(marvin_matrix_t m, int full_range, float out[12])
{
    double kb, kr;
    if (m == MARVIN_MATRIX_BT709) { kb = 0.0722; kr = 0.2126; }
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
     * are, 0..1 (marvin_api.h), so centring the chroma on 0.5 is folded into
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

void marvin_monitor_enable(marvin_session_t *s, int enabled) { WATCHED_VOID(marvin_session_monitor_enable(s, enabled)); }

int marvin_monitor_read(marvin_session_t *s, int16_t *out, int max_frames)
{
    return marvin_session_monitor_read(s, out, max_frames);
}

int marvin_monitor_available(marvin_session_t *s)
{
    return marvin_session_monitor_available(s);
}

/* ========================================================================
 * settings
 * ==================================================================== */

static marvin_status_t marvin_settings_get_impl(const char *key, char *out, size_t cap);

/* settings file I/O (a write syncs it to disk): watched */
marvin_status_t marvin_settings_get(const char *key, char *out, size_t cap) { WATCHED(marvin_status_t, marvin_settings_get_impl(key, out, cap)); }

static marvin_status_t marvin_settings_get_impl(const char *key, char *out, size_t cap)
{
    if (!key || !out || cap == 0)
        return MARVIN_ERR_ARG;
    out[0] = 0;
    char path[MARVIN_PATH_MAX];
    if (marvin_settings_default_path(path, sizeof(path)) != 0)
        return MARVIN_ERR_IO;
    switch (marvin_settings_read(path, key, out, cap)) {
    case 0: return MARVIN_OK;
    case MARVIN_SETTINGS_TRUNCATED: return MARVIN_ERR_ARG;  /* out holds the value cut at a character */
    case MARVIN_SETTINGS_IO: return MARVIN_ERR_IO;
    default: return MARVIN_ERR_ARG;                    /* a section name of 64+ characters */
    }
}

/* The settings of a unit kept under its USB port path (id) before its serial was known move to
 * the serial's key the first time both are given, so the key of a unit does not change under
 * it when the serial becomes known (a probe that failed at first, or the open session
 * publishing it). Once per pair and process; a failed move is tried again next time. */
static void device_settings_migrate(const char *serial, const char *id)
{
    enum { N = 8 };
    static struct { char serial[MARVIN_NAME_MAX], id[MARVIN_NAME_MAX]; } done[N];
    static unsigned next;
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < N; i++) {
        if (strcmp(done[i].serial, serial) == 0 && strcmp(done[i].id, id) == 0) {
            pthread_mutex_unlock(&mtx);
            return;
        }
    }
    char from[160], to[160], path[MARVIN_PATH_MAX];
    if (marvin_settings_device_key("", id, NULL, from, sizeof(from)) == 0 &&
        marvin_settings_device_key(serial, id, NULL, to, sizeof(to)) == 0 &&
        marvin_settings_default_path(path, sizeof(path)) == 0) {
        /* both end in the '.' that splits a key: the section names are without it */
        from[strlen(from) - 1] = 0;
        to[strlen(to) - 1] = 0;
        if (marvin_settings_migrate_section(path, from, to) == 0) {
            snprintf(done[next % N].serial, MARVIN_NAME_MAX, "%s", serial);
            snprintf(done[next % N].id, MARVIN_NAME_MAX, "%s", id);
            next++;
        }
    }
    pthread_mutex_unlock(&mtx);
}

marvin_status_t marvin_device_settings_key(const char *serial, const char *id, const char *key,
                                    char *out, size_t cap)
{
    if (!out || cap == 0)
        return MARVIN_ERR_ARG;
    if (serial && *serial && id && *id)
        device_settings_migrate(serial, id);
    return marvin_settings_device_key(serial, id, key, out, cap) == 0 ? MARVIN_OK : MARVIN_ERR_ARG;
}

static marvin_status_t marvin_settings_set_impl(const char *key, const char *value);

/* settings file I/O (a write syncs it to disk): watched */
marvin_status_t marvin_settings_set(const char *key, const char *value) { WATCHED(marvin_status_t, marvin_settings_set_impl(key, value)); }

static marvin_status_t marvin_settings_set_impl(const char *key, const char *value)
{
    if (!key || !value)
        return MARVIN_ERR_ARG;
    char path[MARVIN_PATH_MAX];
    if (marvin_settings_default_path(path, sizeof(path)) != 0)
        return MARVIN_ERR_IO;
    const marvin_settings_kv_t kv = { key, value };
    switch (marvin_settings_update(path, &kv, 1)) {
    case 0: return MARVIN_OK;
    case MARVIN_SETTINGS_BAD_KEY: return MARVIN_ERR_ARG;
    default: return MARVIN_ERR_IO;
    }
}

/* ========================================================================
 * command line: settings + actions (engine/marvin_script*.c)
 * ==================================================================== */

marvin_status_t marvin_script_parse(int argc, const char *const *argv, marvin_script_t **out, char *err,
                                    size_t err_cap)
{
    return marvin_script_parse_args(argc, argv, out, err, err_cap);
}

void marvin_script_free(marvin_script_t *sc) { marvin_script_destroy(sc); }

const char *marvin_script_help(void) { return marvin_script_help_text(); }

int marvin_script_help_requested(const marvin_script_t *sc) { return sc && sc->help; }

int marvin_script_version_requested(const marvin_script_t *sc) { return sc && sc->version; }

int marvin_script_list_devices_requested(const marvin_script_t *sc) { return sc && sc->list_devices; }

const char *marvin_script_device(const marvin_script_t *sc)
{
    return sc && sc->has_device ? sc->device : NULL;
}

const char *marvin_script_log_path(const marvin_script_t *sc)
{
    return sc && sc->log_path[0] ? sc->log_path : NULL;
}

int marvin_script_debug(const marvin_script_t *sc) { return sc && sc->debug; }

int marvin_script_exit_when_done(const marvin_script_t *sc) { return sc && sc->exit_when_done; }

int marvin_script_step_count(const marvin_script_t *sc) { return sc ? sc->nsteps : 0; }

int marvin_script_needs_session(const marvin_script_t *sc) { return sc && sc->nsteps > 0; }

marvin_status_t marvin_script_settings(const marvin_script_t *sc, marvin_script_settings_t *out)
{
    if (!sc || !out)
        return MARVIN_ERR_ARG;
    /* a caller compiled before the format settings or the controls array were appended gets
     * the old layout */
    size_t n = out->size == sizeof(*out) ? sizeof(*out)
               : out->size == offsetof(marvin_script_settings_t, has_pcm_audio) ||
                         out->size == offsetof(marvin_script_settings_t, controls) ||
                         out->size == offsetof(marvin_script_settings_t, has_deinterlace) ? out->size : 0;
    if (n == 0)
        return MARVIN_ERR_ABI;
    memcpy(out, &sc->initial, n);
    out->size = (uint32_t)n;
    return MARVIN_OK;
}

marvin_status_t marvin_script_run(marvin_session_t *s, const marvin_script_t *sc)
{
    /* for a deck error to name the other units attached (marvin_script_run.c) */
    marvin_session_devices_set_lister(marvin_enumerate);
    return marvin_session_script_run(s, sc);
}

marvin_status_t marvin_script_cancel(marvin_session_t *s)
{
    return marvin_session_script_cancel(s);
}
