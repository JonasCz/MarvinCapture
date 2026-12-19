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

#include "pinnacle_device.h"
#include "pin_fs.h"
#include "pin_log.h"
#include "pinnacle_cfg.h"
#include "pinnacle_enum.h"
#include "pinnacle_fx2fw.h"
#include "pinnacle_1394.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__linux__)
#include <fcntl.h>
#endif

/* Opening a device from a file descriptor ("fd:N"): libusb_wrap_sys_device()
 * exists since libusb 1.0.23 and the option that keeps libusb from scanning
 * /dev/bus/usb (which an Android app may not read) since 1.0.24, where it is
 * called LIBUSB_OPTION_WEAK_AUTHORITY (renamed NO_DEVICE_DISCOVERY in 1.0.25,
 * the old name kept as an alias). Only the Linux backend (Android included)
 * implements wrapping a usbfs descriptor. */
#if defined(__linux__) && defined(LIBUSB_API_VERSION) && LIBUSB_API_VERSION >= 0x01000108
#define PIN_HAVE_FD_OPEN 1
#else
#define PIN_HAVE_FD_OPEN 0
#endif

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void pinnacle_progress(pinnacle_device_t *dev, const char *step, int percent)
{
    if (!dev)
        return;
    if (strcmp(dev->progress_last, step) != 0) {
        uint64_t now = mono_ms();
        if (dev->progress_last[0])
            pin_logf(PIN_LOG_DEBUG, "pinnacle: step \"%s\" (the previous step took %u ms)\n", step,
                     (unsigned)(now - dev->progress_ms));
        else
            pin_logf(PIN_LOG_DEBUG, "pinnacle: step \"%s\"\n", step);
        snprintf(dev->progress_last, sizeof(dev->progress_last), "%s", step);
        dev->progress_ms = now;
    }
    if (dev->progress)
        dev->progress(dev->progress_user, step, percent);
}

#define BULK_TIMEOUT_MS 2000

const char *pinnacle_strerror(pinnacle_status_t status)
{
    switch (status) {
    case PINNACLE_OK: return "ok";
    case PINNACLE_ERR_USB_INIT: return "libusb initialisation failed";
    case PINNACLE_ERR_NOT_FOUND: return "no supported Pinnacle USB capture device (2304:xxxx) found";
    case PINNACLE_ERR_USB_OPEN: return "failed to open device (check permissions, try sudo)";
    case PINNACLE_ERR_USB_CONFIG: return "failed to set USB configuration";
    case PINNACLE_ERR_USB_CLAIM: return "failed to claim interface (another driver/process attached?)";
    case PINNACLE_ERR_USB_TRANSFER: return "USB bulk transfer failed";
    case PINNACLE_ERR_BITSTREAM_READ: return "failed to read FPGA bitstream file";
    case PINNACLE_ERR_NOT_READY: return "device reports not ready (FPGA did not come up; needs a physical USB power cycle)";
    case PINNACLE_ERR_BUSY: return "device already open in another process";
    case PINNACLE_ERR_LOCK: return "internal locking error";
    case PINNACLE_ERR_NO_FX2_FIRMWARE:
        return "the device's USB controller has no firmware loaded and the host-side download failed (is firmware/fx2-marvin.bin present?)";
    case PINNACLE_ERR_BAD_FD:
        return "the file descriptor is not an open USB device of a supported model";
    case PINNACLE_ERR_FD_UNSUPPORTED:
        return "opening a USB device from a file descriptor is not supported on this platform";
    case PINNACLE_ERR_FD_REENUMERATE:
        return "this model needs its USB controller firmware loaded and then reappears as a new USB "
               "device; reopening it from a file descriptor (Android) is not supported yet";
    case PINNACLE_ERR_CANCELLED: return "the bring-up was cancelled";
    }
    return "unknown error";
}

/* Finds the libusb_device matching device_id (NULL/"first" = first
 * supported-PID device) in ctx's current device list, without opening it.
 * Returns PINNACLE_OK with *match set (ref'd; caller must
 * libusb_unref_device() it) or PINNACLE_ERR_NOT_FOUND. list_out receives
 * the device list so the caller can free it after it's done with *match
 * (libusb_device* pointers from the list are only valid while it's alive,
 * or until individually ref'd, which we do here). */
static pinnacle_status_t find_device(libusb_context *ctx, const char *device_id,
                                      libusb_device **match_out,
                                      const pinnacle_model_t **model_out)
{
    int use_first = (!device_id || strcmp(device_id, "first") == 0);

    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    pinnacle_status_t status = PINNACLE_ERR_NOT_FOUND;

    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if (desc.idVendor != PINNACLE_VID)
            continue;
        const pinnacle_model_t *model = pinnacle_model_lookup(desc.idProduct);
        if (!model || !model->supported)
            continue; /* not a model in pinnacle_model_table that we drive */

        if (use_first) {
            *match_out = libusb_ref_device(list[i]);
            *model_out = model;
            status = PINNACLE_OK;
            break;
        }

        char id[PINNACLE_ENUM_ID_MAX];
        pinnacle_enum_build_id(list[i], id, sizeof(id));
        if (strcmp(id, device_id) == 0) {
            *match_out = libusb_ref_device(list[i]);
            *model_out = model;
            status = PINNACLE_OK;
            break;
        }
    }

    if (list)
        libusb_free_device_list(list, 1);
    return status;
}

int pinnacle_parse_fd_id(const char *device_id, int *fd)
{
    if (!device_id || strncmp(device_id, "fd:", 3) != 0)
        return 0;
    const char *num = device_id + 3;
    if (*num < '0' || *num > '9')
        return -1;          /* "fd:", "fd:-1", "fd: 3", "fd:abc" */
    errno = 0;
    char *end = NULL;
    long v = strtol(num, &end, 10);
    if (errno != 0 || !end || *end != 0 || v < 0 || v > INT_MAX)
        return -1;
    if (fd)
        *fd = (int)v;
    return 1;
}

pinnacle_status_t pinnacle_check_fd_id(const char *device_id)
{
    int fd = -1;
    int form = pinnacle_parse_fd_id(device_id, &fd);
    if (form == 0)
        return PINNACLE_OK;
    if (form < 0)
        return PINNACLE_ERR_BAD_FD;
#if PIN_HAVE_FD_OPEN
    return fcntl(fd, F_GETFD) == -1 ? PINNACLE_ERR_BAD_FD : PINNACLE_OK;
#else
    return PINNACLE_ERR_FD_UNSUPPORTED;
#endif
}

static int ops_get_configuration(void *user, int *config)
{
    return libusb_get_configuration(((pinnacle_device_t *)user)->handle, config);
}

static int ops_set_configuration(void *user, int config)
{
    return libusb_set_configuration(((pinnacle_device_t *)user)->handle, config);
}

static int ops_claim_interface(void *user, int ifc)
{
    return libusb_claim_interface(((pinnacle_device_t *)user)->handle, ifc);
}

pinnacle_status_t pinnacle_claim_steps(const pinnacle_claim_ops_t *ops, void *user, int passive)
{
    /* libusb_reset_device() was tried here to clear bad state without a
     * physical replug, but is suspect: a wedge reproduced even right after
     * a fresh physical replug, with byte-exact cold-boot commands, and a
     * soft USB reset on this device is one of the few remaining variables.
     * Disabled pending investigation -- see git history if reintroducing. */

    /* Passive (identify only): no SET_CONFIGURATION to a unit that is configured already. Linux
     * (usbfs: usb_reset_configuration) and Windows (WinUSB) send it on the wire even when the
     * value does not change, and our firmware answers every SET_CONFIGURATION with PA3 high
     * (fx2fw/src/usb.c pa3_hold): the running image's interlock, so an aplay image playing bars
     * stopped when another process merely listed the unit (hardware, Linux, 2026-12-19). An
     * unconfigured unit is configured: it had a bus reset since, which raised PA3 already. When
     * the configuration cannot be read, nothing is sent (the claim below tells whether it works). */
    int send_config = 1;
    if (passive) {
        int cur = -1;
        int grc = ops->get_configuration ? ops->get_configuration(user, &cur) : -1;
        send_config = grc == 0 && cur == 0;
    }

    /* On Linux a second process gets as far as libusb_open(); it's setting
     * the configuration of an interface someone else has claimed that fails,
     * with LIBUSB_ERROR_BUSY. Report that as "in use", not as a USB fault. */
    if (send_config) {
        int rc = ops->set_configuration(user, 1);
        if (rc != 0)
            return rc == LIBUSB_ERROR_BUSY ? PINNACLE_ERR_BUSY : PINNACLE_ERR_USB_CONFIG;
    }
    /* claiming sends nothing to the unit (no SET_INTERFACE: the alt stays as it is) */
    int rc = ops->claim_interface(user, PINNACLE_INTERFACE_NUM);
    if (rc != 0)
        return rc == LIBUSB_ERROR_BUSY ? PINNACLE_ERR_BUSY : PINNACLE_ERR_USB_CLAIM;
    return PINNACLE_OK;
}

/* The tail every open shares: configuration 1, then the vendor interface. On
 * failure the handle and context are gone and dev is zeroed. */
static pinnacle_status_t claim_device(pinnacle_device_t *dev, int passive)
{
    libusb_set_auto_detach_kernel_driver(dev->handle, 1);
    static const pinnacle_claim_ops_t ops = { ops_get_configuration, ops_set_configuration, ops_claim_interface };
    pinnacle_status_t st = pinnacle_claim_steps(&ops, dev, passive);
    if (st != PINNACLE_OK) {
        libusb_close(dev->handle);
        libusb_exit(dev->usb_ctx);
        memset(dev, 0, sizeof(*dev));
        return st;
    }
    dev->interface_claimed = 1;
    return PINNACLE_OK;
}

/* "fd:N": the device behind a usbfs descriptor someone else opened. An app on
 * Android cannot list or open /dev/bus/usb itself; UsbManager opens the device
 * after the user allowed it and hands the app the descriptor. The context is
 * created without device discovery (it would find nothing there anyway, and
 * fail trying), the handle wraps the descriptor, and everything after that --
 * the event loops in pinnacle_stream.c / pinnacle_analog.c that run on
 * dev->usb_ctx, the transfers, release and close -- works on it unchanged.
 * libusb_close() leaves the descriptor open: the caller owns it. */
static pinnacle_status_t open_fd(pinnacle_device_t *dev, int fd, int passive)
{
#if PIN_HAVE_FD_OPEN
    /* A closed descriptor (or garbage) must fail here, not inside libusb. */
    if (fcntl(fd, F_GETFD) == -1) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: fd:%d is not an open file descriptor\n", fd);
        return PINNACLE_ERR_BAD_FD;
    }
    int rc;
#if LIBUSB_API_VERSION >= 0x0100010A
    struct libusb_init_option opt[1];
    memset(opt, 0, sizeof(opt));
    opt[0].option = LIBUSB_OPTION_NO_DEVICE_DISCOVERY;
    rc = libusb_init_context(&dev->usb_ctx, opt, 1);
#else
    /* Before 1.0.27 the option can only be set as a default for contexts created
     * afterwards (and the Linux backend kept it process-wide): later contexts in
     * this process, e.g. pinnacle_enumerate()'s, then find no devices either. A
     * process that is handed its device as a descriptor cannot list any anyway. */
    libusb_set_option(NULL, LIBUSB_OPTION_WEAK_AUTHORITY);
    rc = libusb_init(&dev->usb_ctx);
#endif
    if (rc != 0) {
        dev->usb_ctx = NULL;
        return PINNACLE_ERR_USB_INIT;
    }
    rc = libusb_wrap_sys_device(dev->usb_ctx, (intptr_t)fd, &dev->handle);
    if (rc != 0 || !dev->handle) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: fd:%d is not a USB device libusb can use (%s)\n", fd,
                 libusb_error_name(rc));
        dev->handle = NULL;
        libusb_exit(dev->usb_ctx);
        dev->usb_ctx = NULL;
        return PINNACLE_ERR_BAD_FD;
    }
    struct libusb_device_descriptor desc;
    const pinnacle_model_t *model = NULL;
    int drc = libusb_get_device_descriptor(libusb_get_device(dev->handle), &desc);
    if (drc == 0 && desc.idVendor == PINNACLE_VID)
        model = pinnacle_model_lookup(desc.idProduct);
    if (!model || !model->supported) {
        if (drc != 0)
            pin_logf(PIN_LOG_ERROR, "pinnacle: fd:%d: reading the USB device descriptor failed (%s)\n",
                     fd, libusb_error_name(drc));
        else
            pin_logf(PIN_LOG_ERROR, "pinnacle: fd:%d is USB device %04x:%04x, not a supported "
                     "Pinnacle model\n", fd, desc.idVendor, desc.idProduct);
        libusb_close(dev->handle);
        libusb_exit(dev->usb_ctx);
        memset(dev, 0, sizeof(*dev));
        return PINNACLE_ERR_BAD_FD;
    }
    dev->model = model;
    dev->from_fd = 1;
    dev->sys_fd = fd;
    pinnacle_status_t st = claim_device(dev, passive);
    if (st != PINNACLE_OK)
        return st;
    pin_logf(PIN_LOG_DEBUG, "pinnacle: opened %s (%04x:%04x, fd:%d), interface %d claimed\n",
             model->name, PINNACLE_VID, model->pid, fd, PINNACLE_INTERFACE_NUM);
    return PINNACLE_OK;
#else
    (void)dev;
    (void)passive;
    pin_logf(PIN_LOG_ERROR, "pinnacle: fd:%d: %s\n", fd, pinnacle_strerror(PINNACLE_ERR_FD_UNSUPPORTED));
    return PINNACLE_ERR_FD_UNSUPPORTED;
#endif
}

static pinnacle_status_t open_by_id(pinnacle_device_t *dev, const char *device_id, int passive)
{
    memset(dev, 0, sizeof(*dev));

    int fd = -1;
    int fd_form = pinnacle_parse_fd_id(device_id, &fd);
    if (fd_form < 0)
        return PINNACLE_ERR_BAD_FD;
    if (fd_form > 0)
        return open_fd(dev, fd, passive);

    if (libusb_init(&dev->usb_ctx) != 0)
        return PINNACLE_ERR_USB_INIT;

    libusb_device *match = NULL;
    const pinnacle_model_t *model = NULL;
    pinnacle_status_t status = find_device(dev->usb_ctx, device_id, &match, &model);
    if (status != PINNACLE_OK) {
        libusb_exit(dev->usb_ctx);
        dev->usb_ctx = NULL;
        return status;
    }

    int rc = libusb_open(match, &dev->handle);
    libusb_unref_device(match);
    if (rc != 0) {
        dev->handle = NULL;
        libusb_exit(dev->usb_ctx);
        dev->usb_ctx = NULL;
        /* ACCESS/BUSY here means some other opener (another process without
         * our lock, or -- on POSIX -- a permissions problem) got there
         * first or blocks us outright; pinnacle_lock.[ch] is the primary
         * way callers should avoid racing this in the first place. */
        return (rc == LIBUSB_ERROR_ACCESS || rc == LIBUSB_ERROR_BUSY)
                   ? PINNACLE_ERR_BUSY : PINNACLE_ERR_USB_OPEN;
    }

    dev->model = model;
    pinnacle_status_t st = claim_device(dev, passive);
    if (st != PINNACLE_OK)
        return st;

    {
        char id[PINNACLE_ENUM_ID_MAX];
        pinnacle_enum_build_id(libusb_get_device(dev->handle), id, sizeof(id));
        pin_logf(PIN_LOG_DEBUG, "pinnacle: opened %s (%04x:%04x, %s), interface %d claimed%s\n",
                 model->name, PINNACLE_VID, model->pid, id, PINNACLE_INTERFACE_NUM,
                 passive ? " (passive: to identify it)" : "");
    }
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_open_by_id(pinnacle_device_t *dev, const char *device_id)
{
    return open_by_id(dev, device_id, 0);
}

pinnacle_status_t pinnacle_open_by_id_passive(pinnacle_device_t *dev, const char *device_id)
{
    return open_by_id(dev, device_id, 1);
}

pinnacle_status_t pinnacle_open(pinnacle_device_t *dev)
{
    return pinnacle_open_by_id(dev, NULL);
}

int pinnacle_device_responds(pinnacle_device_t *dev)
{
    if (!dev || !dev->handle)
        return 0;
    uint8_t st[2];
    int rc = libusb_control_transfer(dev->handle, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD |
                                     LIBUSB_RECIPIENT_DEVICE, LIBUSB_REQUEST_GET_STATUS, 0, 0,
                                     st, sizeof(st), 500);
    if (rc != (int)sizeof(st))
        pin_logf(PIN_LOG_WARN, "pinnacle: device does not answer GET_STATUS: %s\n",
                 rc < 0 ? libusb_error_name(rc) : "short reply");
    return rc == (int)sizeof(st);
}

void pinnacle_close(pinnacle_device_t *dev)
{
    if (!dev)
        return;
    if (dev->handle) {
        if (dev->interface_claimed)
            libusb_release_interface(dev->handle, PINNACLE_INTERFACE_NUM);
        libusb_close(dev->handle);
    }
    if (dev->usb_ctx)
        libusb_exit(dev->usb_ctx);
    memset(dev, 0, sizeof(*dev));
}

static pinnacle_status_t config_exchange(pinnacle_device_t *dev,
                                          const uint8_t *req, int req_len)
{
    uint8_t reply[64];
    int transferred = 0;

    pinnacle_status_t st = pinnacle_cfg_xfer(dev, req, req_len, reply, sizeof(reply), &transferred);
    if (st != PINNACLE_OK)
        return st;

    /* "80 <index> 08 00..." reads 8 bytes of the device's configuration
     * memory; the reply echoes the opcode and index in bytes 0..1, bytes 2..3
     * are not the request's (80 03 01 00 on the 500/510-USB; see
     * pinnacle_cfg_reply_matches). Index 3 is the 1394 GUID that MarvinBus64
     * publishes in the node's config ROM (byte-identical in the cold-boot
     * trace). Index 0 is another 8-byte ID (fb82ad03 8d615d0e on the
     * development unit; meaning unknown). */
    if (req_len >= 3 && req[0] == 0x80 && req[2] == 0x08) {
        if (req[1] == 0x03) {
            dev->guid_hi = ((uint32_t)reply[4] << 24) | ((uint32_t)reply[5] << 16) |
                           ((uint32_t)reply[6] << 8) | reply[7];
            dev->guid_lo = ((uint32_t)reply[8] << 24) | ((uint32_t)reply[9] << 16) |
                           ((uint32_t)reply[10] << 8) | reply[11];
            dev->have_guid = 1;
            pin_logf(PIN_LOG_DEBUG, "pinnacle: device GUID %08x%08x\n", dev->guid_hi, dev->guid_lo);
        } else if (req[1] == 0x00) {
            memcpy(dev->id0, reply + 4, 8);
        }
    }

    /* The 2-byte 05/06 exchanges bracketing the bitstream upload are status
     * reads: the device answers "<cmd> 01" when it is ready and "<cmd> 00"
     * when it is not. A device that never came up would otherwise look
     * identical to a healthy one until the command channel silently refused
     * to answer much later, so anything but "<cmd> 01" (a short reply too) is
     * reported. */
    if (req_len == 2 && (req[0] == 0x05 || req[0] == 0x06)) {
        if (transferred < 2 || reply[1] != 0x01) {
            pin_logf(PIN_LOG_WARN,
                    "pinnacle: WARNING: device reports NOT READY to status read %02x "
                    "(replied %d byte(s): %02x %02x, expected %02x 01).\n"
                    "pinnacle: the FPGA has not come up; this normally needs a physical "
                    "power cycle (unplug/replug USB) -- a warm reboot or a USB controller "
                    "reset does not clear it.\n",
                    req[0], transferred, reply[0], transferred >= 2 ? reply[1] : 0, req[0]);
            return PINNACLE_ERR_NOT_READY;
        }
    }

    return PINNACLE_OK;
}

/* "Classic" firmware (no 80 <idx> 08 command): the vendor driver reads the
 * same 8 bytes as eight single-byte FX2 vendor requests, bRequest 0xA0 (the
 * Cypress "internal RAM" request), wValue 0x78 + i (MarvinAVS64.sys
 * FUN_0002cb5c, else branch). Verified on a MovieBox Deluxe. */
static pinnacle_status_t read_guid_a0(pinnacle_device_t *dev)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        int rc = libusb_control_transfer(dev->handle, 0xC0, 0xA0, (uint16_t)(0x78 + i), 0,
                                          &b[i], 1, BULK_TIMEOUT_MS);
        if (rc != 1)
            return PINNACLE_ERR_USB_TRANSFER;
    }
    dev->guid_hi = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    dev->guid_lo = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) | ((uint32_t)b[6] << 8) | b[7];
    dev->have_guid = 1;
    return PINNACLE_OK;
}

static uint32_t be32(const uint8_t *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

static uint32_t le32(const uint8_t *b)
{
    return ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) | ((uint32_t)b[1] << 8) | b[0];
}

int pinnacle_deluxe_guid_parse(const uint8_t ee[PINNACLE_DELUXE_EE_LEN], uint32_t *guid_hi, uint32_t *guid_lo)
{
    if (!ee || !guid_hi || !guid_lo)
        return -1;
    uint32_t lo = be32(ee), hi = be32(ee + 4), lo2 = be32(ee + 8);
    if (lo != lo2 || lo == 0 || lo == 0xffffffffu || hi == 0 || hi == 0xffffffffu)
        return -1;
    /* stored order (pinnacle_device.h): the low word's bytes first, little-endian */
    *guid_hi = le32(ee);
    *guid_lo = le32(ee + 4);
    return 0;
}

/* The Deluxe's ID EEPROM through the vendor firmware's I2C op 02 (`02 a0 08 01 sub`: one
 * sub-address byte, then 8 bytes read; the guard in pinnacle_cfg_xfer allows nothing more
 * to 0xA0). Two reads, 0x74 (low, high) and 0x78 (high, low again): each holds both words, so
 * a late reply of the first taken for the second (op 02 has no tag) fails the cross-check
 * instead of giving a wrong GUID. The firmware answers nothing while its I2C engine is busy:
 * one retry. */
static int deluxe_ee_vendor(pinnacle_device_t *dev, uint8_t ee[PINNACLE_DELUXE_EE_LEN])
{
    uint8_t a[8], b[8];
    for (int k = 0; k < 2; k++) {
        uint8_t req[5] = { 0x02, PINNACLE_DELUXE_EE_ADDR8, 0x08, 0x01,
                           (uint8_t)(PINNACLE_DELUXE_EE_GUID + 4 * k) }, rep[64];
        int ok = 0;
        for (int t = 0; t < 2 && !ok; t++) {
            int n = 0;
            ok = pinnacle_cfg_xfer(dev, req, sizeof(req), rep, sizeof(rep), &n) == PINNACLE_OK &&
                 n >= 10 && rep[0] == 0x02 && rep[1] == 0x01;
        }
        if (!ok)
            return -1;
        memcpy(k ? b : a, rep + 2, 8);
    }
    if (memcmp(a + 4, b, 4) != 0)
        return -1;
    memcpy(ee, a, 8);
    memcpy(ee + 8, b + 4, 4);
    return 0;
}

int pinnacle_deluxe_guid_from_ee(int read_ok, const uint8_t ee[PINNACLE_DELUXE_EE_LEN], uint32_t *guid_hi,
                                 uint32_t *guid_lo, char *why, size_t why_cap)
{
    if (why && why_cap)
        why[0] = 0;
    if (!read_ok || !ee) {
        if (why && why_cap)
            snprintf(why, why_cap, "the MovieBox Deluxe's ID EEPROM (I2C 0xa0, bytes 74-7f) could not be read");
        return -1;
    }
    if (pinnacle_deluxe_guid_parse(ee, guid_hi, guid_lo) != 0) {
        if (why && why_cap)
            snprintf(why, why_cap, "the MovieBox Deluxe's ID EEPROM holds no valid GUID (bytes 74-7f: "
                     "%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x)", ee[0], ee[1], ee[2], ee[3], ee[4],
                     ee[5], ee[6], ee[7], ee[8], ee[9], ee[10], ee[11]);
        return -1;
    }
    return 0;
}

/* MovieBox Deluxe: the GUID from its ID EEPROM (pinnacle_device.h). No fallback (owner 2026-12-19):
 * neither the constant every Deluxe reports (FX2 RAM 0x78) nor a GUID left in our firmware's INFO
 * block; without the EEPROM the open is refused. */
static pinnacle_status_t read_guid_deluxe(pinnacle_device_t *dev)
{
    uint8_t ee[PINNACLE_DELUXE_EE_LEN], info_guid[8];
    memset(ee, 0, sizeof(ee));
    pinnacle_fx2fw_t fw;
    pinnacle_fx2fw_attach(&fw, dev);
    /* which firmware runs: one cheap probe (none on a blank FX2: kind stays 0) */
    pinnacle_fx2fw_guid(&fw, &dev->fw_kind, info_guid);
    int got = -1;
    const char *how = "no firmware runs";
    if (dev->fw_kind == 2) {
        /* ours: the Deluxe full build reads the EEPROM (older or minimal builds refuse);
         * the host guard needs the board from a PROBE */
        pinnacle_fx2fw_probe_t p;
        if (fw.board != PINNACLE_FX2FW_BOARD_DELUXE)
            pinnacle_fx2fw_probe(&fw, 20, &p);
        const uint8_t sub = PINNACLE_DELUXE_EE_GUID;
        if (fw.board == PINNACLE_FX2FW_BOARD_DELUXE &&
            pinnacle_fx2fw_i2c_read(&fw, PINNACLE_DELUXE_EE_ADDR8, &sub, 1, ee, PINNACLE_DELUXE_EE_LEN) ==
                PINNACLE_FX2FW_OK)
            got = 0;
        how = "own firmware";
    } else if (dev->fw_kind == 1) {
        got = deluxe_ee_vendor(dev, ee);
        how = "vendor firmware";
    }
    char why[sizeof(dev->guid_why) - 40];
    if (pinnacle_deluxe_guid_from_ee(got == 0, ee, &dev->guid_hi, &dev->guid_lo, why, sizeof(why)) == 0) {
        dev->have_guid = 1;
        pin_logf(PIN_LOG_DEBUG, "pinnacle: Deluxe GUID %08x%08x from the ID EEPROM (%s)\n", be32(ee + 4), be32(ee),
                 how);
        return PINNACLE_OK;
    }
    snprintf(dev->guid_why, sizeof(dev->guid_why), "%s (%s)", why, how);
    pin_logf(PIN_LOG_WARN, "pinnacle: %s: no GUID (no fallback)\n", dev->guid_why);
    return PINNACLE_ERR_USB_TRANSFER;
}

pinnacle_status_t pinnacle_read_guid(pinnacle_device_t *dev, uint32_t *guid_hi, uint32_t *guid_lo)
{
    static const uint8_t req[10] = { 0x80, 0x03, 0x08 };
    dev->have_guid = 0;
    dev->guid_why[0] = 0;
    if (dev->model && !dev->model->cr_config) {
        pinnacle_status_t st = dev->model->fx2_board == PINNACLE_MODEL_FX2_DELUXE ? read_guid_deluxe(dev) : read_guid_a0(dev);
        if (st != PINNACLE_OK)
            return st;
        *guid_hi = dev->guid_hi;
        *guid_lo = dev->guid_lo;
        return PINNACLE_OK;
    }
    /* Our own FX2 firmware refuses the vendor op (and the host would wait ~8 s): ask it for the
     * GUID its INFO block carries instead. The vendor firmware keeps the op below. */
    {
        pinnacle_fx2fw_t fw;
        uint8_t g[8];
        pinnacle_fx2fw_attach(&fw, dev);
        int r = pinnacle_fx2fw_guid(&fw, &dev->fw_kind, g);
        if (r < 0)
            return PINNACLE_ERR_USB_TRANSFER;
        if (r > 0) {
            dev->guid_hi = ((uint32_t)g[0] << 24) | ((uint32_t)g[1] << 16) | ((uint32_t)g[2] << 8) | g[3];
            dev->guid_lo = ((uint32_t)g[4] << 24) | ((uint32_t)g[5] << 16) | ((uint32_t)g[6] << 8) | g[7];
            dev->have_guid = 1;
            *guid_hi = dev->guid_hi;
            *guid_lo = dev->guid_lo;
            return PINNACLE_OK;
        }
    }
    pinnacle_status_t st = config_exchange(dev, req, sizeof(req));
    if (st != PINNACLE_OK)
        return st;
    if (!dev->have_guid)
        return PINNACLE_ERR_USB_TRANSFER; /* short or malformed reply */
    *guid_hi = dev->guid_hi;
    *guid_lo = dev->guid_lo;
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_identify_guid(const char *device_id, uint32_t *guid_hi, uint32_t *guid_lo)
{
    pinnacle_device_t dev;
    pinnacle_status_t st = pinnacle_open_by_id_passive(&dev, device_id);
    if (st != PINNACLE_OK)
        return st;
    st = pinnacle_read_guid(&dev, guid_hi, guid_lo);
    pinnacle_close(&dev);
    return st;
}

static void fx2_drop_handle(pinnacle_device_t *dev)
{
    if (!dev->handle)
        return;
    if (dev->interface_claimed)
        libusb_release_interface(dev->handle, PINNACLE_INTERFACE_NUM);
    libusb_close(dev->handle);
    dev->handle = NULL;
    dev->interface_claimed = 0;
}

/* Re-opens the unit at the USB port path `id` after it re-enumerated:
 * same steps as the tail of pinnacle_open_by_id. */
static pinnacle_status_t fx2_reopen(pinnacle_device_t *dev, const char *id)
{
    libusb_device *match = NULL;
    const pinnacle_model_t *model = NULL;
    if (find_device(dev->usb_ctx, id, &match, &model) != PINNACLE_OK)
        return PINNACLE_ERR_NOT_FOUND;
    int rc = libusb_open(match, &dev->handle);
    libusb_unref_device(match);
    if (rc != 0) {
        dev->handle = NULL;
        return PINNACLE_ERR_USB_OPEN;
    }
    dev->model = model;
    libusb_set_auto_detach_kernel_driver(dev->handle, 1);
    if (libusb_set_configuration(dev->handle, 1) != 0)
        return PINNACLE_ERR_USB_CONFIG;
    if (libusb_claim_interface(dev->handle, PINNACLE_INTERFACE_NUM) != 0)
        return PINNACLE_ERR_USB_CLAIM;
    dev->interface_claimed = 1;
    return PINNACLE_OK;
}

int pinnacle_device_port(pinnacle_device_t *dev, char *id, size_t cap, int *usb_address)
{
    if (!dev || !dev->handle || dev->from_fd || !id || cap < 2)
        return -1;
    libusb_device *ud = libusb_get_device(dev->handle);
    pinnacle_enum_build_id(ud, id, cap);
    if (usb_address)
        *usb_address = libusb_get_device_address(ud);
    return 0;
}

int pinnacle_port_present(pinnacle_device_t *dev, const char *id, int *usb_address)
{
    libusb_device *match = NULL;
    const pinnacle_model_t *model = NULL;
    if (!dev || !dev->usb_ctx || !id || find_device(dev->usb_ctx, id, &match, &model) != PINNACLE_OK)
        return 0;
    if (usb_address)
        *usb_address = libusb_get_device_address(match);
    libusb_unref_device(match);
    return 1;
}

pinnacle_status_t pinnacle_reopen_at_port(pinnacle_device_t *dev, const char *id)
{
    if (!dev || !dev->usb_ctx || !id || dev->from_fd)
        return PINNACLE_ERR_NOT_FOUND;
    fx2_drop_handle(dev);
    dev->fw_kind = 0;
    pinnacle_status_t st = fx2_reopen(dev, id);
    if (st != PINNACLE_OK)
        fx2_drop_handle(dev);
    return st;
}
