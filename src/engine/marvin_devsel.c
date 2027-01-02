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

#include "marvin_devsel.h"
#include "marvin_handover.h"
#include "marvin_settings.h"
#include "marvin_ui_text.h"
#include "marvin_usb_topology.h"
#include "../core/marvin_str.h"
#include "../core/marvin_hw_device.h"
#include "../core/marvin_hw_lock.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* strcasecmp */
#include <time.h>
#include <unistd.h> /* getpid (MinGW provides it too) */

/* GUIDs of free devices, probed once per plug-in. The key includes the USB
 * device address, which the OS assigns anew on every plug-in, so a cached
 * GUID can't end up on a different unit moved to the same port. */
typedef struct {
    char id[MARVIN_HW_ENUM_ID_MAX];
    uint8_t usb_address;
    int probed;             /* the device was opened and asked, whether or not it answered */
    time_t last_try;        /* when it was last tried without getting that far (0: never) */
    uint32_t guid_hi, guid_lo;
    int guid_known;
} guid_cache_entry_t;

static guid_cache_entry_t g_guid_cache[16];
static pthread_mutex_t g_guid_cache_mtx = PTHREAD_MUTEX_INITIALIZER;

static guid_cache_entry_t *guid_cache_slot(const marvin_hw_enum_entry_t *e)
{
    guid_cache_entry_t *free_slot = NULL;
    for (int i = 0; i < 16; i++) {
        guid_cache_entry_t *c = &g_guid_cache[i];
        if (c->id[0] && strcmp(c->id, e->id) == 0) {
            if (c->usb_address != e->usb_address) { /* replugged: forget it */
                memset(c, 0, sizeof(*c));
                marvin_str_copy(c->id, sizeof(c->id), e->id);
                c->usb_address = e->usb_address;
            }
            return c;
        }
        if (!c->id[0] && !free_slot)
            free_slot = c;
    }
    if (!free_slot)
        free_slot = &g_guid_cache[0];
    memset(free_slot, 0, sizeof(*free_slot));
    marvin_str_copy(free_slot->id, sizeof(free_slot->id), e->id);
    free_slot->usb_address = e->usb_address;
    return free_slot;
}

/* Reads a free device's GUID under the cross-process lock, so it can never
 * run while another window is bringing the device up or capturing. Takes
 * a few milliseconds; a device that doesn't answer is just left without a
 * serial. */
static marvin_devsel_prober_fn g_prober;  /* tests: stands in for the open below */

void marvin_devsel_set_prober(marvin_devsel_prober_fn fn)
{
    pthread_mutex_lock(&g_guid_cache_mtx);
    g_prober = fn;
    memset(g_guid_cache, 0, sizeof(g_guid_cache));
    pthread_mutex_unlock(&g_guid_cache_mtx);
}

/* Asks a free unit for its GUID, passively (marvin_hw_read_guid: no SET_CONFIGURATION to a
 * configured unit, no PA3 or port change, no SET_INTERFACE: a unit another process left running,
 * e.g. an aplay image playing bars, keeps running). 1 GUID read, 0 asked but no GUID, -1 not
 * asked: its lock or its USB interface is held elsewhere, -2 not asked: the open failed. */
static int identify_unit(const char *id, uint32_t *ghi, uint32_t *glo)
{
    if (g_prober) {
        int r = g_prober(id, ghi, glo);
        return r > 0 ? 1 : r == 0 ? 0 : -1;
    }
    marvin_hw_lock_t *lock = NULL;
    /* Registered as a hand-over, so a marvin_open() of the unit during the probe does not fail
     * with "in use": its worker takes the unit once the probe let it go (marvin_handover.h). */
    marvin_handover_begin(id);
    marvin_hw_status_t lst = marvin_hw_lock_acquire(id, &lock);
    if (lst != MARVIN_HW_OK) {
        marvin_handover_end(id);
        return lst == MARVIN_HW_ERR_BUSY ? -1 : -2;
    }
    /* The steps, apart so a failed open (not asked) is told from a unit
     * that answered without a GUID */
    marvin_hw_device_t dev;
    int r;
    marvin_hw_status_t st = marvin_hw_open_by_id_passive(&dev, id);
    if (st == MARVIN_HW_OK) {
        r = marvin_hw_read_guid(&dev, ghi, glo) == MARVIN_HW_OK ? 1 : 0;
        marvin_hw_close(&dev);
    } else {
        r = st == MARVIN_HW_ERR_BUSY || st == MARVIN_HW_ERR_USB_CLAIM ? -1 : -2;
    }
    marvin_hw_lock_release(lock);
    marvin_handover_end(id);
    return r;
}

static void probe_guid(guid_cache_entry_t *c)
{
    /* probed stays 0 until the device was really asked: a lock held by another window or a
     * failed open is not "no serial", and is tried again at the next enumeration */
    uint32_t hi = 0, lo = 0;
    int r = identify_unit(c->id, &hi, &lo);
    c->probed = r >= 0;
    if (r > 0) {
        c->guid_hi = hi;
        c->guid_lo = lo;
        c->guid_known = 1;
    }
}

int marvin_devsel_probe_serial(const marvin_hw_enum_entry_t *e, char serial[17])
{
    serial[0] = 0;
    pthread_mutex_lock(&g_guid_cache_mtx);
    guid_cache_entry_t *c = guid_cache_slot(e);
    int r;
    if (c->guid_known) {
        r = 0;              /* read before in this process, same plug-in: the unit is not touched */
    } else {
        uint32_t hi = 0, lo = 0;
        int k = identify_unit(e->id, &hi, &lo);
        c->probed = c->probed || k >= 0;
        if (k > 0) {
            c->guid_hi = hi;
            c->guid_lo = lo;
            c->guid_known = 1;
        }
        r = k > 0 ? 0 : k == -1 ? 1 : -1;
    }
    if (c->guid_known)
        snprintf(serial, 17, "%08X%08X", (unsigned)c->guid_hi, (unsigned)c->guid_lo);
    pthread_mutex_unlock(&g_guid_cache_mtx);
    return r;
}

void marvin_devsel_fill_info(const marvin_hw_enum_entry_t *e, marvin_device_info_t *d)
{
    marvin_devsel_fill_info_probe(e, d, 1);
}

void marvin_devsel_fill_info_probe(const marvin_hw_enum_entry_t *e, marvin_device_info_t *d, int probe)
{
    memset(d, 0, sizeof(*d));
    d->size = sizeof(*d);
    marvin_str_copy(d->id, sizeof(d->id), e->id);
    marvin_str_copy(d->name, sizeof(d->name), e->name);
    d->vid = e->vid;
    d->pid = e->pid;
    d->owner_pid = e->owner_pid;
    d->hub_depth = marvin_usb_hub_depth(e->ports, e->port_count);
    switch (e->state) {
    case MARVIN_HW_ENUM_READY: d->state = MARVIN_DEV_READY; break;
    case MARVIN_HW_ENUM_IN_USE: d->state = MARVIN_DEV_IN_USE; break;
    case MARVIN_HW_ENUM_NO_DRIVER: d->state = MARVIN_DEV_NO_DRIVER; break;
    case MARVIN_HW_ENUM_NO_PERMISSION: d->state = MARVIN_DEV_NO_DRIVER; break;
    case MARVIN_HW_ENUM_UNSUPPORTED: d->state = MARVIN_DEV_UNSUPPORTED; break;
    }

    /* Serial: the owner publishes the GUID in the lock record; a free
     * unit is probed once per plug-in. */
    uint32_t ghi = 0, glo = 0;
    int gknown = 0;
    marvin_hw_lock_info_t li;
    if (e->state == MARVIN_HW_ENUM_IN_USE && marvin_hw_lock_query(e->id, &li) == MARVIN_HW_OK && li.held) {
        if (li.owner_pid == (uint32_t)getpid())
            d->state = MARVIN_DEV_OPEN_HERE;
        else if (li.state == MARVIN_HW_LOCK_PREPARING)
            d->state = MARVIN_DEV_PREPARING;
        if (li.guid_known) { ghi = li.guid_hi; glo = li.guid_lo; gknown = 1; }
    }
    if (!gknown && e->state != MARVIN_HW_ENUM_UNSUPPORTED && e->state != MARVIN_HW_ENUM_NO_DRIVER) {
        pthread_mutex_lock(&g_guid_cache_mtx);
        guid_cache_entry_t *c = guid_cache_slot(e);
        /* Not for a unit that needs its USB controller firmware downloaded first (MovieBox
         * Deluxe): the probe would hold the device lock through slow failing transfers, so a
         * window opening the unit at that moment got "in use". Its GUID is published by the
         * bring-up. */
        const marvin_hw_model_t *pm = marvin_hw_model_lookup(e->pid);
        /* A probe that did not get through is tried again after a while, not at every
         * rescan of the device watcher (each opens the unit and flips its lock). */
        time_t now = time(NULL);
        if (probe && !c->probed && e->state == MARVIN_HW_ENUM_READY && !(pm && pm->fx2_board == MARVIN_HW_MODEL_FX2_DELUXE) &&
            (c->last_try == 0 || now - c->last_try >= 30 || now < c->last_try)) {
            c->last_try = now;
            probe_guid(c);
        }
        if (c->guid_known) { ghi = c->guid_hi; glo = c->guid_lo; gknown = 1; }
        pthread_mutex_unlock(&g_guid_cache_mtx);
    }
    if (gknown)
        snprintf(d->serial, sizeof(d->serial), "%08X%08X", (unsigned)ghi, (unsigned)glo);
}

int marvin_devsel_list(marvin_device_info_t *out, int max)
{
    marvin_hw_enum_entry_t entries[16];
    int n = marvin_hw_enumerate(entries, 16);
    int total = n > 16 ? 16 : n;
    for (int i = 0; i < total && i < max; i++)
        marvin_devsel_fill_info(&entries[i], &out[i]);
    return n;
}

int marvin_devsel_is_explicit_id(const char *want)
{
    return want && strncmp(want, "usb:", 4) == 0;
}

int marvin_devsel_open_unit_info(const marvin_hw_enum_entry_t *entries, int n, const char *want,
                                 marvin_device_info_t *out)
{
    int probe = !marvin_devsel_is_explicit_id(want);
    int found = 0;
    for (int i = 0; i < n; i++) {
        marvin_device_info_t d;
        /* by id: that unit only (the open one: its serial is in its lock record) */
        if (!probe && strcmp(entries[i].id, want) != 0)
            continue;
        marvin_devsel_fill_info_probe(&entries[i], &d, probe);
        if (d.state == MARVIN_DEV_OPEN_HERE && !found) {
            *out = d;
            found = 1;
        }
    }
    return found;
}

int marvin_devsel_list_quiet(marvin_device_info_t *out, int max)
{
    marvin_hw_enum_entry_t entries[16];
    int n = marvin_hw_enumerate(entries, 16);
    int total = n > 16 ? 16 : n;
    for (int i = 0; i < total && i < max; i++)
        marvin_devsel_fill_info_probe(&entries[i], &out[i], 0);
    return n;
}

int marvin_devsel_can_output(const marvin_device_info_t *d, marvin_hw_output_t kind)
{
    return d && d->vid == MARVIN_HW_VID && marvin_hw_model_can_output(d->pid, kind);
}

const char *marvin_devsel_state_name(marvin_dev_state_t s)
{
    switch (s) {
    case MARVIN_DEV_READY: return "ready";
    case MARVIN_DEV_PREPARING: return "preparing";
    case MARVIN_DEV_IN_USE: return "in use";
    case MARVIN_DEV_OPEN_HERE: return "open here";
    case MARVIN_DEV_NO_DRIVER: return "no driver";
    case MARVIN_DEV_UNSUPPORTED: return "unsupported";
    }
    return "?";
}

static const char *output_column(int kind)
{
    return kind == MARVIN_HW_OUT_ANALOG ? "analog out" : "DV out";
}

/* "state (pid N) (behind USB hub)" */
static void state_text(const marvin_device_info_t *d, char *state, size_t cap)
{
    snprintf(state, cap, "%s", marvin_devsel_state_name(d->state));
    if (d->state == MARVIN_DEV_IN_USE || d->state == MARVIN_DEV_PREPARING) {
        size_t l = strlen(state);
        snprintf(state + l, cap - l, " (pid %u)", (unsigned)d->owner_pid);
    }
    if (d->hub_depth > 0) {
        size_t l = strlen(state);
        snprintf(state + l, cap - l, " (behind USB hub)");
    }
}

/* snprintf appended at *len (the text so far), never past cap */
static void put(char *out, size_t cap, size_t *len, const char *fmt, ...)
{
    if (*len >= cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(out + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (w > 0)
        *len += (size_t)w < cap - *len ? (size_t)w : cap - *len - 1;
}

static int utf8_chars(const char *s)
{
    int n = 0;
    for (; *s; s++)
        n += ((unsigned char)*s & 0xC0) != 0x80;
    return n;
}

int marvin_devsel_table_text(char *out, size_t cap, const marvin_device_info_t *devs, int n, int shown,
                             int kind, int *no_driver, int *behind_hub)
{
    size_t len = 0;
    if (cap)
        out[0] = 0;
    if (no_driver) *no_driver = 0;
    if (behind_hub) *behind_hub = 0;
    if (n <= 0) {
        put(out, cap, &len, "No devices found.\n");
        return 0;
    }
    if (shown > n) shown = n;
    /* the serial as on the box label (marvin_devsel_serial_text()); the column as wide as its longest */
    int sw = 8;
    for (int i = 0; i < shown; i++) {
        char st[MARVIN_NAME_MAX];
        marvin_devsel_serial_text(devs[i].serial, st, sizeof(st));
        if ((int)strlen(st) > sw)
            sw = (int)strlen(st);
    }
    /* the GUIs' "Relabel device" names, when a unit has one (widths in characters, not bytes) */
    int lw = 0;
    for (int i = 0; i < shown; i++) {
        char label[256];
        marvin_devsel_label(devs[i].serial, devs[i].id, label, sizeof(label));
        if (utf8_chars(label) > lw)
            lw = utf8_chars(label);
    }
    if (lw && lw < 5)
        lw = 5;
    put(out, cap, &len, "Devices:\n  %-14s %-26s %-9s %-*s ", "id", "name", "vid:pid", sw, "serial");
    if (lw)
        put(out, cap, &len, "%-*s ", lw, "label");
    if (kind >= 0)
        put(out, cap, &len, "%-10s ", output_column(kind));
    put(out, cap, &len, "%s\n", "state");
    for (int i = 0; i < shown; i++) {
        const marvin_device_info_t *d = &devs[i];
        char state[96];
        state_text(d, state, sizeof(state));
        if (d->state == MARVIN_DEV_NO_DRIVER && no_driver)
            *no_driver = 1;
        if (d->hub_depth > 0 && behind_hub)
            *behind_hub = 1;
        char sn[MARVIN_NAME_MAX];
        marvin_devsel_serial_text(d->serial, sn, sizeof(sn));
        put(out, cap, &len, "  %-14s %-26s %04x:%04x %-*s ", d->id, d->name, d->vid, d->pid, sw,
            sn[0] ? sn : "-");
        if (lw) {
            char label[256];
            if (!marvin_devsel_label(d->serial, d->id, label, sizeof(label)))
                snprintf(label, sizeof(label), "-");
            put(out, cap, &len, "%s%*s ", label, lw - utf8_chars(label), "");
        }
        if (kind >= 0)
            put(out, cap, &len, "%-10s ", marvin_devsel_can_output(d, (marvin_hw_output_t)kind) ? "yes" : "no");
        put(out, cap, &len, "%s\n", state);
    }
    if (n > shown)
        put(out, cap, &len, "  (%d more device(s) not shown)\n", n - shown);
    return shown;
}

/* ", usb:2-1 (Pinnacle ...)" for every unit that can do the output, for an error message */
static void append_capable(char *out, size_t cap, const marvin_device_info_t *devs, int n,
                           marvin_hw_output_t kind)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!marvin_devsel_can_output(&devs[i], kind))
            continue;
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s (%s)", k ? ", " : " Units that can: ", devs[i].id, devs[i].name);
        k++;
    }
    if (!k) {
        size_t l = strlen(out);
        snprintf(out + l, cap - l, " None of the connected units can.");
    }
}

static const char *output_what(marvin_hw_output_t kind)
{
    return kind == MARVIN_HW_OUT_ANALOG ? "analog video out (700-USB, 710-USB, MovieBox Deluxe)"
                                       : "DV out";
}

static int is_hex16(const char *s)
{
    if (!s || strlen(s) != 16)
        return 0;
    for (int i = 0; i < 16; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F')))
            return 0;
    return 1;
}

/* The digits of a label serial as typed: "61702907" or the whole 18-digit label
 * number; NULL if s is not one (8 to 10 digits: the GUID's low word in decimal; 18: the label). */
static const char *label_digits(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strlen(s);
    if (!((n >= 8 && n <= 10) || n == 18))
        return NULL;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return NULL;
    return s;
}

int marvin_devsel_looks_like_serial(const char *s)
{
    return is_hex16(s) || label_digits(s) != NULL;
}

/* The decimal digits shown for a 16-hex serial: the GUID's low word, at least 8 digits. 0 if
 * serial is not 16 hex digits.
 * Devices enumerate the GUID in stored (EEPROM) byte order, low byte first: the 500 reports
 * "FB82AD03128D3000" for GUID 00308d12:03ad82fb, so the low word is bytes 0-3 read little-endian.
 * A string in IEEE order (starting with the Pinnacle OUI "00308D") is read big-endian instead. */
static int serial_digits(const char *serial, char *out, size_t cap)
{
    if (!is_hex16(serial))
        return 0;
    uint32_t lo;
    if (strncasecmp(serial, "00308d", 6) == 0) {
        char l[9];
        memcpy(l, serial + 8, 8);
        l[8] = 0;
        lo = (uint32_t)strtoul(l, NULL, 16);
    } else {
        lo = 0;
        for (int i = 3; i >= 0; i--) {
            char b[3] = { serial[2 * i], serial[2 * i + 1], 0 };
            lo = (lo << 8) | (uint32_t)strtoul(b, NULL, 16);
        }
    }
    snprintf(out, cap, "%08lu", (unsigned long)lo);
    return 1;
}

int marvin_devsel_serial_unique(const char *serial)
{
    return !(is_hex16(serial) && strcasecmp(serial, MARVIN_DEVSEL_DELUXE_GUID) == 0);
}

void marvin_devsel_serial_text(const char *serial, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    char dig[16];
    if (!serial_digits(serial, dig, sizeof(dig))) {
        snprintf(out, cap, "%s", serial ? serial : "");
        return;
    }
    snprintf(out, cap, "%s%s", dig, marvin_devsel_serial_unique(serial) ? "" : " (not unique)");
}

int marvin_devsel_serial_matches(const char *serial, const char *want)
{
    if (!serial || !serial[0] || !want)
        return 0;
    if (is_hex16(want))
        return strcasecmp(serial, want) == 0;
    const char *w = label_digits(want);
    char dig[16];
    if (!w || !serial_digits(serial, dig, sizeof(dig)))
        return 0;
    size_t wn = strlen(w), dn = strlen(dig);
    if (wn < dn || (wn != dn && wn != 18))
        return 0;
    return strcmp(w + wn - dn, dig) == 0;
}

int marvin_devsel_label(const char *serial, const char *id, char *out, size_t cap)
{
    char key[256], path[4096], v[256] = "";
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (marvin_settings_device_key(serial, id, "label", key, sizeof(key)) != 0 ||
        marvin_settings_default_path(path, sizeof(path)) != 0 ||
        marvin_settings_read(path, key, v, sizeof(v)) != 0)
        return 0;
    marvin_ui_device_label_clean(v, MARVIN_DEVICE_LABEL_MAX, out, cap);  /* may have been edited by hand */
    return out[0] != 0;
}

int marvin_devsel_label_matches(const char *serial, const char *id, const char *want)
{
    char label[256];
    return want && marvin_devsel_label(serial, id, label, sizeof(label)) && strcasecmp(label, want) == 0;
}

int marvin_devsel_unit_matches(const char *serial, const char *id, const char *want)
{
    if (marvin_devsel_looks_like_serial(want))
        return serial && serial[0] && marvin_devsel_serial_matches(serial, want);
    return marvin_devsel_label_matches(serial, id, want);
}

void marvin_devsel_no_match_text_for(const char *want, int connected, const char *package, char *out, size_t cap)
{
    int label = !marvin_devsel_is_explicit_id(want) && !marvin_devsel_looks_like_serial(want);
    int n = snprintf(out, cap, "no connected device has the %s \"%.120s\" (%d connected)",
                     label ? "serial or label" : marvin_devsel_is_explicit_id(want) ? "id" : "serial", want, connected);
    if (label && package && package[0] && n > 0 && (size_t)n < cap)
        snprintf(out + n, cap - (size_t)n, "; started from the packaged app %s, this program sees that app's "
                 "private copy of the settings", package);
}

void marvin_devsel_no_match_text(const char *want, int connected, char *out, size_t cap)
{
    char path[4096], opened[4096], package[128] = "";
    if (marvin_settings_default_path(path, sizeof(path)) == 0 &&
        marvin_settings_opened_path(path, opened, sizeof(opened)) == 0)
        marvin_settings_private_copy(path, opened, package, sizeof(package));
    marvin_devsel_no_match_text_for(want, connected, package, out, cap);
}

/* The entry want names: a serial, else a label; from entry `from` on. */
static int find_from(const marvin_device_info_t *devs, int n, const char *want, int from)
{
    for (int i = from; i < n; i++)
        if (marvin_devsel_unit_matches(devs[i].serial, devs[i].id, want))
            return i;
    return -1;
}

static int find_unit(const marvin_device_info_t *devs, int n, const char *want)
{
    for (int i = 0; i < n; i++)
        if (strcmp(devs[i].id, want) == 0)
            return i;
    return find_from(devs, n, want, 0);
}

int marvin_devsel_pick(const marvin_device_info_t *devs, int n, marvin_hw_output_t kind, const char *want,
                       int *index, char *err, size_t err_cap)
{
    int first = !want || !want[0] || strcmp(want, "first") == 0;
    if (first) {
        int capable = 0;
        for (int i = 0; i < n; i++) {
            if (!marvin_devsel_can_output(&devs[i], kind))
                continue;
            capable++;
            if (devs[i].state == MARVIN_DEV_READY) {
                *index = i;
                return 0;
            }
        }
        if (capable)
            snprintf(err, err_cap, "no free device for %s: every unit that can is in use or has no "
                     "driver (see --list-devices)", output_what(kind));
        else
            snprintf(err, err_cap, "no device for %s found (see --list-devices)", output_what(kind));
        return -1;
    }

    int hit = find_unit(devs, n, want), serial_unknown = 0;
    if (hit < 0) {
        int usb_id = strncmp(want, "usb:", 4) == 0;
        for (int i = 0; !usb_id && i < n; i++)
            if (!devs[i].serial[0] && devs[i].state != MARVIN_DEV_UNSUPPORTED)
                serial_unknown++;
        snprintf(err, err_cap, "no device %s %s", marvin_devsel_looks_like_serial(want) ? "with serial" :
                 usb_id ? "with id" : "with id or label", want);
        if (serial_unknown) {
            size_t l = strlen(err);
            snprintf(err + l, err_cap - l, " (%d unit(s) did not tell their serial, e.g. because they are "
                     "in use: try their id)", serial_unknown);
        }
        size_t l = strlen(err);
        snprintf(err + l, err_cap - l, "; see --list-devices");
        return -1;
    }
    const marvin_device_info_t *d = &devs[hit];
    if (!marvin_devsel_can_output(d, kind)) {
        snprintf(err, err_cap, "the %s (%s) cannot do %s.", d->name, d->id, output_what(kind));
        append_capable(err, err_cap, devs, n, kind);
        return -1;
    }
    if (d->state == MARVIN_DEV_IN_USE || d->state == MARVIN_DEV_PREPARING || d->state == MARVIN_DEV_OPEN_HERE) {
        snprintf(err, err_cap, "the %s (%s) is in use by another process", d->name, d->id);
        if (d->owner_pid)
            snprintf(err + strlen(err), err_cap - strlen(err), " (pid %u)", (unsigned)d->owner_pid);
        return -1;
    }
    if (d->state == MARVIN_DEV_NO_DRIVER) {
#ifdef _WIN32
        snprintf(err, err_cap, "the %s (%s) has no WinUSB driver: run the MarvinCapture setup again (it installs "
                 "the driver), then reconnect it", d->name, d->id);
#else
        snprintf(err, err_cap, "the %s (%s) cannot be opened (no access: on Linux the udev rule, see "
                 "docs/usage.md)", d->name, d->id);
#endif
        return -1;
    }
    if (d->state == MARVIN_DEV_UNSUPPORTED) {
        snprintf(err, err_cap, "the %s (%s) is not supported", d->name, d->id);
        return -1;
    }
    *index = hit;
    return 0;
}

int marvin_devsel_filter(marvin_device_info_t *devs, int n, const char *want)
{
    if (!devs || n <= 0)
        return 0;
    if (!want || !want[0] || strcmp(want, "first") == 0)
        return n;
    int k = 0;
    for (int i = 0; i < n; i++)
        if (strcmp(devs[i].id, want) == 0)
            devs[k++] = devs[i];
    if (k == 0)
        for (int i = find_from(devs, n, want, 0); i >= 0; i = find_from(devs, n, want, i + 1))
            devs[k++] = devs[i];
    return k;
}

static int usable_state(marvin_dev_state_t s)
{
    return s == MARVIN_DEV_READY || s == MARVIN_DEV_OPEN_HERE;
}

static marvin_devsel_ask_t ask_state(const marvin_device_info_t *devs, int idx)
{
    return idx < 0 ? MARVIN_DEVSEL_ASK_ABSENT : usable_state(devs[idx].state) ? MARVIN_DEVSEL_ASK_OK
                                                                           : MARVIN_DEVSEL_ASK_UNUSABLE;
}

void marvin_devsel_pick_initial(const marvin_device_info_t *devs, int n, const char *wanted,
                                const char *remembered, marvin_devsel_initial_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->index = out->wanted_index = out->remembered_index = -1;
    if (!devs || n < 0)
        n = 0;
    int first_only = wanted && strcmp(wanted, "first") == 0;

    if (wanted && wanted[0] && !first_only) {
        out->wanted_index = find_unit(devs, n, wanted);
        out->wanted = ask_state(devs, out->wanted_index);
        if (out->wanted == MARVIN_DEVSEL_ASK_OK) {
            out->index = out->wanted_index;
            return;
        }
    }
    /* Only this version's own forms: a 16-hex serial or a USB port id. Anything else (an older
     * version's key, "REPLAY", a hand-edited value) is no remembered unit. */
    if (!first_only && remembered && (is_hex16(remembered) || strncmp(remembered, "usb:", 4) == 0)) {
        out->remembered_index = -1;
        for (int i = 0; i < n && out->remembered_index < 0; i++)
            if (strcmp(devs[i].id, remembered) == 0 ||
                (is_hex16(remembered) && devs[i].serial[0] && strcasecmp(devs[i].serial, remembered) == 0))
                out->remembered_index = i;
        out->remembered = ask_state(devs, out->remembered_index);
        if (out->remembered == MARVIN_DEVSEL_ASK_OK) {
            out->index = out->remembered_index;
            return;
        }
        if (out->remembered == MARVIN_DEVSEL_ASK_ABSENT && is_hex16(remembered))
            for (int i = 0; i < n; i++)
                if (!devs[i].serial[0] && devs[i].state != MARVIN_DEV_UNSUPPORTED &&
                    strncmp(devs[i].id, "replay:", 7) != 0)
                    out->serial_unknown++;
    }
    for (int i = 0; i < n; i++)
        if (usable_state(devs[i].state)) {
            out->index = i;
            return;
        }
}

void marvin_devsel_remember_value(const marvin_device_info_t *d, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!d || strncmp(d->id, "replay:", 7) == 0)
        return;
    marvin_str_copy(out, cap, d->serial[0] ? d->serial : d->id);
}

int marvin_devsel_recent_get(const char *list, int index, char *value, size_t value_cap,
                             char *name, size_t name_cap)
{
    if (!list || index < 0 || !value || !value_cap || !name || !name_cap)
        return 0;
    const char *p = list;
    while (*p) {
        size_t len = strcspn(p, ";");
        const char *bar = memchr(p, '|', len);
        size_t vlen = bar ? (size_t)(bar - p) : len;
        if (vlen > 0 && index-- == 0) {
            snprintf(value, value_cap, "%.*s", (int)vlen, p);
            snprintf(name, name_cap, "%.*s", bar ? (int)(len - vlen - 1) : 0, bar ? bar + 1 : "");
            return 1;
        }
        p += len;
        if (*p == ';')
            p++;
    }
    return 0;
}

/* Appends "value|name" (the separators and control characters of name become spaces); an entry
 * that does not fit whole is left out. */
static void recent_append(char *out, size_t cap, const char *value, const char *name)
{
    char clean[128], entry[320];
    marvin_str_copy(clean, sizeof(clean), name ? name : "");
    for (char *c = clean; *c; c++)
        if (*c == ';' || *c == '|' || (unsigned char)*c < 0x20)
            *c = ' ';
    size_t used = strlen(out);
    int n = snprintf(entry, sizeof(entry), "%s%s|%s", used ? ";" : "", value, clean);
    if (n > 0 && (size_t)n < sizeof(entry) && used + (size_t)n < cap)
        memcpy(out + used, entry, (size_t)n + 1);
}

void marvin_devsel_recent_add(const char *list, const char *value, const char *alias, const char *name,
                              char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!value || !*value || strpbrk(value, ";|")) {
        marvin_str_copy(out, cap, list ? list : "");
        return;
    }
    recent_append(out, cap, value, name);
    char v[128], nm[128];
    int kept = 1;
    for (int i = 0; kept < MARVIN_DEVSEL_RECENT_MAX &&
                    marvin_devsel_recent_get(list, i, v, sizeof(v), nm, sizeof(nm)); i++) {
        if (strcasecmp(v, value) == 0 || (alias && *alias && strcmp(v, alias) == 0))
            continue;
        recent_append(out, cap, v, nm);
        kept++;
    }
}

int marvin_devsel_choose(marvin_hw_output_t kind, const char *want, char *id, size_t id_cap,
                         marvin_device_info_t *info, char *err, size_t err_cap)
{
    marvin_device_info_t devs[16];
    int n = marvin_devsel_list(devs, 16);
    if (n > 16) n = 16;
    int idx = -1;
    if (marvin_devsel_pick(devs, n, kind, want, &idx, err, err_cap) != 0)
        return -1;
    marvin_str_copy(id, id_cap, devs[idx].id);
    if (info)
        *info = devs[idx];
    return 0;
}
