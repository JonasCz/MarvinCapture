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
 * Device enumeration: which Marvin-family (VID 0x2304) units are on the USB
 * bus right now, without opening any of them. Cheap enough to
 * call on every OS device-change notification or a 2 s GUI poll.
 *
 * Model support lives in one table (marvin_hw_model_table) so adding a
 * future Marvin model is a one-line change here, never something baked
 * into a specific unit's data path -- see docs/reference/analog.md, "Models
 * (from marvinavs64.inf)", for where the PID/name list comes from.
 */

#ifndef MARVIN_HW_ENUM_H
#define MARVIN_HW_ENUM_H

#include "marvin_hw_model.h"

#include <libusb-1.0/libusb.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_HW_ENUM_ID_MAX 64
#define MARVIN_HW_ENUM_NAME_MAX 64

typedef enum {
    /* Present, not held by another process (per marvin_hw_lock_query), and,
     * where we can tell (see below), openable. */
    MARVIN_HW_ENUM_READY = 0,
    /* marvin_hw_lock_query() says another process holds it; owner_pid is
     * that process's pid. The only "in use" signal: a unit another program
     * holds without the lock is READY until an open of it fails. */
    MARVIN_HW_ENUM_IN_USE,
    /* Windows only: the device has no WinUSB/libusbK/libusb-win32 driver
     * bound, so libusb_open() can't succeed until it's bound (the MarvinCapture
     * setup installs WinUSB). Detected from the driver Plug and Play bound to it,
     * without opening it -- see marvin_hw_enum.c.
     * Never produced on POSIX (there is no equivalent "wrong driver"
     * state there; a permissions problem is MARVIN_HW_ENUM_NO_PERMISSION
     * instead, and marvin_hw_enumerate() doesn't probe for it -- see that
     * value below). */
    MARVIN_HW_ENUM_NO_DRIVER,
    /* POSIX only, and not produced by marvin_hw_enumerate() itself: reserved
     * for a caller that made its own open attempt (e.g. marvin_hw_open_by_id
     * returning MARVIN_HW_ERR_USB_OPEN from a libusb_open() that failed with
     * LIBUSB_ERROR_ACCESS) to report, when the device's lock said nobody
     * else holds it -- so the ACCESS can't be "another process has it
     * open", only "we aren't allowed to". marvin_hw_enumerate() never opens
     * a device on POSIX (the lock record is authoritative for IN_USE), so
     * it always reports MARVIN_HW_ENUM_READY for an unlocked, supported
     * device there; a udev permissions problem only shows up once
     * something actually tries to open it. The hint to show alongside it
     * is "install the udev rule (see README) and replug, or run as root". */
    MARVIN_HW_ENUM_NO_PERMISSION,
    /* A recognised sibling model (see marvin_hw_model_table) this driver
     * doesn't talk to yet. */
    MARVIN_HW_ENUM_UNSUPPORTED,
} marvin_hw_enum_state_t;

typedef struct {
    char id[MARVIN_HW_ENUM_ID_MAX];    /* "usb:<bus>-<port>[.<port>...]"; stable while plugged into this port */
    char name[MARVIN_HW_ENUM_NAME_MAX]; /* "Pinnacle Studio 500-USB" */
    uint16_t vid, pid;
    marvin_hw_enum_state_t state;
    uint32_t owner_pid;                /* MARVIN_HW_ENUM_IN_USE: the other process; else 0 */
    uint8_t usb_address;               /* changes on every replug: with id, keys a per-plug cache */
    /* Hub port chain from the root hub (libusb_get_port_numbers): ports[0]
     * is the root hub port, one more entry per hub in between. port_count
     * <= 0 = the backend couldn't tell (error code or no chain). */
    uint8_t ports[8];
    int port_count;
} marvin_hw_enum_entry_t;


/* Builds the "usb:<bus>-<port>.<port>..." id marvin_hw_enumerate() reports
 * for this device, from its USB topology alone (bus number + hub port
 * path) -- never opens it. Exposed so marvin_hw_open_by_id() can match a
 * caller-supplied id against the live device list with the exact same
 * logic marvin_hw_enumerate() used to report it. out_cap should be at least
 * MARVIN_HW_ENUM_ID_MAX. */
void marvin_hw_enum_build_id(libusb_device *dev, char *out, size_t out_cap);

/* Lists Marvin-family devices (VID 0x2304, any PID in marvin_hw_model_table)
 * present on the bus right now. Uses its own long-lived libusb_context
 * (separate from any session's) and is serialised process-wide, so it may be
 * called from several threads. Never opens a device (Windows tells a unit
 * without driver from Plug and Play, see marvin_hw_enum.c; a unit another
 * program holds without MarvinCapture's lock is READY: only an open can tell).
 * Fills up to max entries in
 * out (each left untouched beyond that); returns how many devices exist,
 * which may be larger than max, or 0 if libusb itself couldn't be
 * initialised (indistinguishable here from "no devices": a GUI polling
 * this at 2 Hz has nothing useful to do with a transient libusb_init()
 * failure beyond trying again next poll). */
int marvin_hw_enumerate(marvin_hw_enum_entry_t *out, int max);

/* marvin_hw_enumerate() of the one unit with this id: 1 and *out filled when it is on the bus,
 * else 0. No other unit is looked at beyond its descriptor and port path. */
int marvin_hw_enumerate_one(const char *id, marvin_hw_enum_entry_t *out);

/* Windows driver check, hardware-free parts (exposed for the tests): the hub port chain in a
 * Plug and Play location path ("PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(2)#USB(1)" -> 2, 1) into
 * ports (up to max), returning how many (-1: not a USB device path); and the state a device
 * with that driver service gets: READY for WinUSB / libusbK / libusb0 (any case), else
 * NO_DRIVER (NULL / "": none). */
int marvin_hw_enum_location_ports(const char *path, uint8_t *ports, int max);
marvin_hw_enum_state_t marvin_hw_enum_service_state(const char *service);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_ENUM_H */
