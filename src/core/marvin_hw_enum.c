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

#include "marvin_hw_enum.h"
#include "marvin_hw_device.h"  /* MARVIN_HW_VID */
#include "marvin_hw_lock.h"
#include "marvin_log.h"

#if defined(_WIN32)
#include <windows.h>
#include <initguid.h>
#include <devpkey.h>
#include <cfgmgr32.h>
#include <wchar.h>
#endif

#include <pthread.h>
#include <stdlib.h>
#include <strings.h> /* strcasecmp */
#include <stdio.h>
#include <string.h>

void marvin_hw_enum_build_id(libusb_device *dev, char *out, size_t out_cap)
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

int marvin_hw_enum_location_ports(const char *path, uint8_t *ports, int max)
{
    const char *p = path ? strstr(path, "USBROOT(") : NULL;
    if (!p)
        return -1;
    p = strchr(p, ')');
    int n = 0;
    while (p && (p = strstr(p, "#USB(")) != NULL) {
        p += 5;
        unsigned v = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (unsigned)(*p++ - '0');
            digits++;
        }
        if (!digits || *p != ')' || v > 255)
            return -1;
        if (n < max)
            ports[n] = (uint8_t)v;
        n++;
    }
    return n;
}

marvin_hw_enum_state_t marvin_hw_enum_service_state(const char *service)
{
    static const char *const ok[] = { "WinUSB", "libusbK", "libusb0" };
    for (size_t i = 0; service && i < sizeof(ok) / sizeof(ok[0]); i++)
        if (strcasecmp(service, ok[i]) == 0)
            return MARVIN_HW_ENUM_READY;
    return MARVIN_HW_ENUM_NO_DRIVER;
}

#if defined(_WIN32)
/* Tells a driverless device from one libusb can open, without opening it: the driver Windows
 * bound to it (its Plug and Play "Service") must be WinUSB, libusbK or libusb-win32, on the
 * device itself or, for a composite device (usbccgp), on one of its interfaces. libusb gives a
 * device with any other driver, or none, its "unsupported" backend and every open fails with
 * NOT_SUPPORTED: that is NO_DRIVER. The device is found among the present USB devices with the
 * same VID/PID by its hub port chain (DEVPKEY_Device_LocationPaths "...#USBROOT(0)#USB(2)#USB(1)",
 * the same port numbers libusb_get_port_numbers() reports). Not found, or two devices of that
 * model on the same ports of different controllers that disagree: READY (an open will tell).
 * Whether another program has the device open cannot be seen this way (no Windows API says who
 * holds a device): such a unit is READY here and its open fails with "in use". */
static int devnode_string(DEVINST inst, const DEVPROPKEY *key, char *out, size_t cap)
{
    WCHAR buf[512];
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(buf);
    if (CM_Get_DevNode_PropertyW(inst, key, &type, (PBYTE)buf, &size, 0) != CR_SUCCESS ||
        (type != DEVPROP_TYPE_STRING && type != DEVPROP_TYPE_STRING_LIST) || size < sizeof(WCHAR))
        return 0;
    buf[sizeof(buf) / sizeof(buf[0]) - 1] = 0;
    size_t i = 0;
    for (; buf[i] && i + 1 < cap; i++)   /* the first string; these are plain ASCII */
        out[i] = buf[i] < 128 ? (char)buf[i] : '?';
    out[i] = 0;
    return 1;
}

static marvin_hw_enum_state_t devnode_driver_state(DEVINST inst)
{
    char svc[64];
    if (devnode_string(inst, &DEVPKEY_Device_Service, svc, sizeof(svc))) {
        if (marvin_hw_enum_service_state(svc) == MARVIN_HW_ENUM_READY)
            return MARVIN_HW_ENUM_READY;
        if (strcasecmp(svc, "usbccgp") == 0) {   /* composite: the interfaces' drivers */
            DEVINST child;
            if (CM_Get_Child(&child, inst, 0) == CR_SUCCESS) {
                do {
                    if (devnode_string(child, &DEVPKEY_Device_Service, svc, sizeof(svc)) &&
                        marvin_hw_enum_service_state(svc) == MARVIN_HW_ENUM_READY)
                        return MARVIN_HW_ENUM_READY;
                } while (CM_Get_Sibling(&child, child, 0) == CR_SUCCESS);
            }
        }
    }
    return MARVIN_HW_ENUM_NO_DRIVER;
}

static marvin_hw_enum_state_t classify_driver(const marvin_hw_enum_entry_t *e)
{
    if (e->port_count <= 0)
        return MARVIN_HW_ENUM_READY;
    ULONG len = 0;
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    if (CM_Get_Device_ID_List_SizeW(&len, L"USB", flags) != CR_SUCCESS || len == 0)
        return MARVIN_HW_ENUM_READY;
    WCHAR *ids = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!ids)
        return MARVIN_HW_ENUM_READY;
    if (CM_Get_Device_ID_ListW(L"USB", ids, len, flags) != CR_SUCCESS) {
        free(ids);
        return MARVIN_HW_ENUM_READY;
    }
    WCHAR prefix[40];
    _snwprintf(prefix, sizeof(prefix) / sizeof(prefix[0]), L"USB\\VID_%04X&PID_%04X\\", e->vid, e->pid);
    prefix[sizeof(prefix) / sizeof(prefix[0]) - 1] = 0;
    size_t plen = wcslen(prefix);
    int found = 0;
    marvin_hw_enum_state_t state = MARVIN_HW_ENUM_READY;
    for (WCHAR *id = ids; *id; id += wcslen(id) + 1) {
        if (_wcsnicmp(id, prefix, plen) != 0)   /* also skips the "&MI_xx" interface nodes */
            continue;
        DEVINST inst;
        if (CM_Locate_DevNodeW(&inst, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
            continue;
        char loc[512];
        uint8_t ports[8];
        if (!devnode_string(inst, &DEVPKEY_Device_LocationPaths, loc, sizeof(loc)))
            continue;
        int n = marvin_hw_enum_location_ports(loc, ports, (int)sizeof(ports));
        if (n != e->port_count || memcmp(ports, e->ports, (size_t)n) != 0)
            continue;
        marvin_hw_enum_state_t st = devnode_driver_state(inst);
        if (found && st != state) {
            state = MARVIN_HW_ENUM_READY;  /* ambiguous: not guessed */
            break;
        }
        state = st;
        found = 1;
    }
    free(ids);
    return state;
}
#else
/* POSIX: the lock record above is authoritative for "in use" (that's the whole point of
 * marvin_hw_lock.[ch]), and a permissions problem is only meaningful once something actually
 * tries to open the device -- see MARVIN_HW_ENUM_NO_PERMISSION's doc comment. */
static marvin_hw_enum_state_t classify_driver(const marvin_hw_enum_entry_t *e)
{
    (void)e;
    return MARVIN_HW_ENUM_READY;
}
#endif

/* One enumeration at a time per process, on one long-lived context: a GUI
 * thread and the marvin_devices_wait() watcher may both enumerate, and
 * concurrent libusb_init()/libusb_exit() churn on Windows crashed inside
 * libusb. The context is never exited (process lifetime, no device state). */
static pthread_mutex_t g_enum_mtx = PTHREAD_MUTEX_INITIALIZER;
static libusb_context *g_enum_ctx;

/* only_id NULL: every unit; else only the unit with that id. Opens no unit. */
static int enumerate_units(marvin_hw_enum_entry_t *out, int max, const char *only_id)
{
    pthread_mutex_lock(&g_enum_mtx);
    if (!g_enum_ctx && libusb_init(&g_enum_ctx) != 0) {
        g_enum_ctx = NULL;
        pthread_mutex_unlock(&g_enum_mtx);
#if defined(__ANDROID__)
        /* Expected there: an app (and Termux without root) may not list /dev/bus/usb; the
         * device comes as a file descriptor instead (marvin_open("fd:N")). Not worth a warning
         * on every call. */
        marvin_logf(MARVIN_LOG_DEBUG, "marvin_hw_enumerate: libusb_init failed\n");
#else
        marvin_logf(MARVIN_LOG_WARN, "marvin_hw_enumerate: libusb_init failed\n");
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
        if (desc.idVendor != MARVIN_HW_VID)
            continue;
        const marvin_hw_model_t *model = marvin_hw_model_lookup(desc.idProduct);
        if (!model)
            continue; /* our VID, but not a Marvin PID we know about at all */

        marvin_hw_enum_entry_t entry;
        memset(&entry, 0, sizeof(entry));
        marvin_hw_enum_build_id(list[i], entry.id, sizeof(entry.id));
        if (only_id && strcmp(entry.id, only_id) != 0)
            continue;
        snprintf(entry.name, sizeof(entry.name), "%s", model->name);
        entry.vid = desc.idVendor;
        entry.pid = desc.idProduct;
        entry.usb_address = libusb_get_device_address(list[i]);
        entry.port_count = libusb_get_port_numbers(list[i], entry.ports, (int)sizeof(entry.ports));

        if (!model->supported) {
            entry.state = MARVIN_HW_ENUM_UNSUPPORTED;
        } else {
            marvin_hw_lock_info_t linfo;
            if (marvin_hw_lock_query(entry.id, &linfo) == MARVIN_HW_OK && linfo.held) {
                entry.state = MARVIN_HW_ENUM_IN_USE;
                entry.owner_pid = linfo.owner_pid;
            } else {
                /* nothing is opened: the driver from Plug and Play (Windows), else READY */
                entry.state = classify_driver(&entry);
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

int marvin_hw_enumerate(marvin_hw_enum_entry_t *out, int max)
{
    return enumerate_units(out, max, NULL);
}

int marvin_hw_enumerate_one(const char *id, marvin_hw_enum_entry_t *out)
{
    if (!id || !id[0] || !out)
        return 0;
    return enumerate_units(out, 1, id) > 0 ? 1 : 0;
}
