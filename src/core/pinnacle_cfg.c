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

#include "pinnacle_cfg.h"
#include "pinnacle_cfg_guard.h"
#include "pinnacle_analog.h"
#include "pin_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CFG_TIMEOUT_MS 2000

int pinnacle_cfg_reply_matches(const uint8_t *req, int req_len, const uint8_t *reply, int n)
{
    if (req_len < 1 || n < 1 || reply[0] != req[0])
        return 0;
    /* "80 idx 08": the 20-byte reply repeats the opcode and the index, then two bytes that are
     * not the request's (the 500-USB and 510-USB answer 80 03 08 with 80 03 01 00, seen
     * 2026-11-19), then the 8 bytes */
    if (req[0] == 0x80 && req_len >= 3)
        return n >= 12 && reply[1] == req[1];
    return 1;
}

/* Replies that belong to an earlier request (one whose reply came after its read had timed
 * out) are read past, so every later exchange is not one reply off. */
#define CFG_STALE_REPLIES 4

pinnacle_status_t pinnacle_cfg_xfer(pinnacle_device_t *dev, const uint8_t *req, int req_len,
                                    uint8_t *reply, int reply_cap, int *reply_len)
{
    uint8_t scratch[64];
    int n = 0;

    if (pinnacle_cfg_request_forbidden(req, req_len)) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: refused config request %02x %02x: it could write the "
                 "FX2 boot EEPROM\n", req[0], req_len > 1 ? req[1] : 0);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    int rc = libusb_bulk_transfer(dev->handle, PINNACLE_EP_CONFIG_OUT, (uint8_t *)req, req_len,
                                   &n, CFG_TIMEOUT_MS);
    if (rc != 0 || n != req_len) {
        pin_logf(PIN_LOG_ERROR, "pinnacle: config write %02x failed (%s)\n", req[0], libusb_error_name(rc));
        return PINNACLE_ERR_USB_TRANSFER;
    }
    if (!reply) {
        reply = scratch;
        reply_cap = sizeof(scratch);
    }
    for (int i = 0; i <= CFG_STALE_REPLIES; i++) {
        n = 0;
        rc = libusb_bulk_transfer(dev->handle, PINNACLE_EP_CONFIG_IN, reply, reply_cap, &n,
                                   CFG_TIMEOUT_MS);
        if (rc != 0) {
            pin_logf(PIN_LOG_ERROR, "pinnacle: config reply to %02x failed (%s)\n", req[0],
                    libusb_error_name(rc));
            return PINNACLE_ERR_USB_TRANSFER;
        }
        if (pinnacle_cfg_reply_matches(req, req_len, reply, n)) {
            if (reply_len)
                *reply_len = n;
            return PINNACLE_OK;
        }
        pin_logf(PIN_LOG_DEBUG, "pinnacle: config reply %02x (%d bytes) does not answer %02x, "
                 "reading on\n", n > 0 ? reply[0] : 0, n, req[0]);
    }
    pin_logf(PIN_LOG_ERROR, "pinnacle: no matching config reply to %02x\n", req[0]);
    return PINNACLE_ERR_USB_TRANSFER;
}

pinnacle_status_t pinnacle_cfg_op(pinnacle_device_t *dev, uint8_t op, uint8_t arg,
                                  uint8_t *result)
{
    uint8_t req[2] = { op, arg }, reply[64];
    int n = 0;
    pinnacle_status_t st = pinnacle_cfg_xfer(dev, req, 2, reply, sizeof(reply), &n);
    if (st != PINNACLE_OK)
        return st;
    if (result) {
        if (n < 2) {
            pin_logf(PIN_LOG_ERROR, "pinnacle: config reply to %02x %02x is %d byte(s) long\n",
                     op, arg, n);
            return PINNACLE_ERR_USB_TRANSFER;
        }
        *result = reply[1];
    }
    return PINNACLE_OK;
}
