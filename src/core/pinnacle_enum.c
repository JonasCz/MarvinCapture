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

#include "pinnacle_enum.h"
#include "pinnacle_device.h"  /* PINNACLE_VID */
#include "pinnacle_lock.h"
#include "pin_log.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

void pinnacle_enum_build_id(libusb_device *dev, char *out, size_t out_cap)
{
    uint8_t bus = libusb_get_bus_number(dev);
    uint8_t ports[8]; /* USB 3.x hub depth is capped at 7; 8 is generous */
    int n = libusb_get_port_numbers(dev, ports, (int)sizeof(ports));

    int off = snprintf(out, out_cap, "usb:%u", bus);
    if (off < 0)
        off = 0;

    if (n <= 0) {
        /* No hub path at all -- shouldn't happen for a real downstream
         * device, only a root hub. Fall back to the device address so
         * callers at least get *something* unique for this enumerate()
         * call; note it is NOT stable across replugs like the port path
         * is, unlike the normal case below. */
        snprintf(out + off, out_cap - (size_t)off, "-%u", libusb_get_device_address(dev));
        return;
    }

    for (int i = 0; i < n && (size_t)off < out_cap; i++) {
        int wrote = snprintf(out + off, out_cap - (size_t)off, "%s%u",
                              i == 0 ? "-" : ".", ports[i]);
        if (wrote < 0)
            break;
        off += wrote;
    }
}

#if defined(_WIN32)
/* A quick, throwaway libusb_open()/libusb_close() to tell a driverless
 * device from a genuinely openable one. Only called for a device the lock
 * already says nobody else holds (see pinnacle_enumerate() below), so an
 * ACCESS/BUSY here means something raced us between the lock query and
 * this probe (another process opening it right now) rather than the
 * common case -- IN_USE is still the right label for it.
 *
 * Research (2026-09-25): on Windows, libusb assigns a device with no
 * recognised driver (no WinUSB/libusbK/libusb-win32/HID) the internal
 * "unsupported" API backend, whose function table entries are NULL. Every
 * winusb_* entry point starts with CHECK_SUPPORTED_API(), which for a NULL
 * entry logs "unsupported API call ... (unrecognized device driver)" and
 * returns LIBUSB_ERROR_NOT_SUPPORTED -- see libusb/os/windows_winusb.h
 * (CHECK_SUPPORTED_API macro) and windows_winusb.c (winusb_open(), which
 * calls CHECK_SUPPORTED_API(priv->apib, open) before touching the device).
 * So libusb_open() on a driverless Windows device returns
 * LIBUSB_ERROR_NOT_SUPPORTED. Some real-world reports (e.g.
 * github.com/libusb/libusb issues #370, #1307) also see
 * LIBUSB_ERROR_NOT_FOUND for the same underlying "wrong/no driver"
 * condition (typically when Windows re-enumerates the device between
 * libusb's device list snapshot and the open call, which a missing driver
 * makes more likely to be observed); both are treated as NO_DRIVER here. */
static pinnacle_enum_state_t classify_openability(libusb_device *dev)
{
    libusb_device_handle *h = NULL;
    int rc = libusb_open(dev, &h);
    if (rc == 0) {
        libusb_close(h);
        return PINNACLE_ENUM_READY;
    }
    if (rc == LIBUSB_ERROR_NOT_SUPPORTED || rc == LIBUSB_ERROR_NOT_FOUND)
        return PINNACLE_ENUM_NO_DRIVER;
    if (rc == LIBUSB_ERROR_ACCESS || rc == LIBUSB_ERROR_BUSY)
        return PINNACLE_ENUM_IN_USE;
    /* Some other transient libusb error: don't report a wrong, scarier
     * state than we actually know. */
    return PINNACLE_ENUM_READY;
}
#else
/* POSIX: never open here. The lock record above is authoritative for "in
 * use" (that's the whole point of pinnacle_lock.[ch]), and a permissions
 * problem is only meaningful once something actually tries to open the
 * device -- see PINNACLE_ENUM_NO_PERMISSION's doc comment. */
static pinnacle_enum_state_t classify_openability(libusb_device *dev)
{
    (void)dev;
    return PINNACLE_ENUM_READY;
}
#endif

/* One enumeration at a time per process, on one long-lived context: a GUI
 * thread and the pin_devices_wait() watcher may both enumerate, and
 * concurrent libusb_init()/libusb_exit() churn on Windows crashed inside
 * libusb. The context is never exited (process lifetime, no device state). */
static pthread_mutex_t g_enum_mtx = PTHREAD_MUTEX_INITIALIZER;
static libusb_context *g_enum_ctx;

/* only_id NULL: every unit; else only the unit with that id (no other unit is classified, so
 * on Windows none is opened). classify 0: the state comes from the lock record alone (no
 * throwaway open on Windows). */
static int enumerate_units(pinnacle_enum_entry_t *out, int max, const char *only_id, int classify)
{
    pthread_mutex_lock(&g_enum_mtx);
    if (!g_enum_ctx && libusb_init(&g_enum_ctx) != 0) {
        g_enum_ctx = NULL;
        pthread_mutex_unlock(&g_enum_mtx);
#if defined(__ANDROID__)
        /* Expected there: an app (and Termux without root) may not list /dev/bus/usb; the
         * device comes as a file descriptor instead (pin_open("fd:N")). Not worth a warning
         * on every call. */
        pin_logf(PIN_LOG_DEBUG, "pinnacle_enumerate: libusb_init failed\n");
#else
        pin_logf(PIN_LOG_WARN, "pinnacle_enumerate: libusb_init failed\n");
#endif
        return 0;
    }
    libusb_context *ctx = g_enum_ctx;

    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    int count = 0;

    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if (desc.idVendor != PINNACLE_VID)
            continue;
        const pinnacle_model_t *model = pinnacle_model_lookup(desc.idProduct);
        if (!model)
            continue; /* our VID, but not a Marvin PID we know about at all */

        pinnacle_enum_entry_t entry;
        memset(&entry, 0, sizeof(entry));
        pinnacle_enum_build_id(list[i], entry.id, sizeof(entry.id));
        if (only_id && strcmp(entry.id, only_id) != 0)
            continue;
        snprintf(entry.name, sizeof(entry.name), "%s", model->name);
        entry.vid = desc.idVendor;
        entry.pid = desc.idProduct;
        entry.usb_address = libusb_get_device_address(list[i]);
        entry.port_count = libusb_get_port_numbers(list[i], entry.ports, (int)sizeof(entry.ports));

        if (!model->supported) {
            entry.state = PINNACLE_ENUM_UNSUPPORTED;
        } else {
            pinnacle_lock_info_t linfo;
            if (pinnacle_lock_query(entry.id, &linfo) == PINNACLE_OK && linfo.held) {
                entry.state = PINNACLE_ENUM_IN_USE;
                entry.owner_pid = linfo.owner_pid;
            } else if (!classify) {
                entry.state = PINNACLE_ENUM_READY;
            } else {
#if defined(_WIN32)
                /* The throwaway open happens under the device's lock: a WinUSB device opens
                 * in one process at a time, so an unlocked open here made another process's
                 * open of the unit fail with "in use" when both ran at the same moment (two
                 * CLIs started together, each listing the units after its own open). Held for
                 * the open/close only; a lock taken meanwhile means in use. */
                pinnacle_lock_t *lk = NULL;
                pinnacle_status_t lst = pinnacle_lock_acquire(entry.id, &lk);
                if (lst == PINNACLE_OK) {
                    entry.state = classify_openability(list[i]);
                    pinnacle_lock_release(lk);
                } else if (lst == PINNACLE_ERR_BUSY) {
                    entry.state = PINNACLE_ENUM_IN_USE;
                    if (pinnacle_lock_query(entry.id, &linfo) == PINNACLE_OK && linfo.held)
                        entry.owner_pid = linfo.owner_pid;
                } else {
                    entry.state = classify_openability(list[i]);
                }
#else
                entry.state = classify_openability(list[i]);
#endif
            }
        }

        if (count < max)
            out[count] = entry;
        count++;
    }

    if (list)
        libusb_free_device_list(list, 1);
    pthread_mutex_unlock(&g_enum_mtx);
    return count;
}

int pinnacle_enumerate(pinnacle_enum_entry_t *out, int max)
{
    return enumerate_units(out, max, NULL, 1);
}

int pinnacle_enumerate_quiet(pinnacle_enum_entry_t *out, int max)
{
    return enumerate_units(out, max, NULL, 0);
}

int pinnacle_enumerate_one(const char *id, pinnacle_enum_entry_t *out)
{
    if (!id || !id[0] || !out)
        return 0;
    return enumerate_units(out, 1, id, 1) > 0 ? 1 : 0;
}
