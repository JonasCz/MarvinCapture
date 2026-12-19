/* Pinnacle Studio 500-USB open driver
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

/* Read-only boot-EEPROM dump through the vendor firmware's op 80 index 2 (pinnacle_bootee.h). */

#include "pinnacle_bootee.h"

#include "pin_log.h"
#include "pinnacle_cfg.h"
#include "pinnacle_cfg_guard.h"
#include "pinnacle_fx2fw.h"
#include "pinnacle_fx2ram.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void say(char *why, size_t cap, const char *fmt, ...)
{
    if (!why || !cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

int pinnacle_bootee_model_ok(uint16_t pid)
{
    return pid == 0x0212 || pid == 0x0213 || pid == 0x0223 || pid == 0x0224;
}

int pinnacle_bootee_req(uint16_t addr, unsigned n, uint8_t req[PINNACLE_BOOTEE_REQ_LEN])
{
    if (!req || n < 1 || n > PINNACLE_BOOTEE_CHUNK || (uint32_t)addr + n > PINNACLE_BOOTEE_SIZE)
        return -1;
    req[0] = 0x80;
    req[1] = 0x02;
    req[2] = (uint8_t)(addr >> 8);
    req[3] = (uint8_t)addr;
    req[4] = (uint8_t)n;
    return 0;
}

int pinnacle_bootee_reply(const uint8_t req[PINNACLE_BOOTEE_REQ_LEN], const uint8_t *reply, int len,
                          uint8_t *out)
{
    if (!req || !reply || !out || len != PINNACLE_BOOTEE_REPLY_LEN || reply[0] != 0x80 || reply[1] != 0x02 ||
        reply[2] != 0x01 || reply[3] != 0x00 || req[4] < 1 || req[4] > PINNACLE_BOOTEE_CHUNK)
        return -1;
    memcpy(out, reply + 4, req[4]);
    return 0;
}

int pinnacle_bootee_dump(pinnacle_bootee_xfer_fn xfer, void *ctx, uint8_t ee[PINNACLE_BOOTEE_SIZE],
                         char *why, size_t why_cap)
{
    if (!xfer || !ee) {
        say(why, why_cap, "bad argument");
        return -1;
    }
    for (uint32_t a = 0; a < PINNACLE_BOOTEE_SIZE; a += PINNACLE_BOOTEE_CHUNK) {
        uint8_t req[PINNACLE_BOOTEE_REQ_LEN], reply[64];
        int n = 0;
        if (pinnacle_bootee_req((uint16_t)a, PINNACLE_BOOTEE_CHUNK, req) != 0 ||
            pinnacle_cfg_request_forbidden(req, sizeof(req))) {
            say(why, why_cap, "request for %04x refused (internal)", (unsigned)a);
            return -1;
        }
        if (xfer(ctx, req, sizeof(req), reply, sizeof(reply), &n) != 0) {
            say(why, why_cap, "op 80 02 at %04x: no reply", (unsigned)a);
            return -1;
        }
        if (pinnacle_bootee_reply(req, reply, n, ee + a) != 0) {
            say(why, why_cap, "op 80 02 at %04x: bad reply (%d bytes, %02x %02x %02x %02x)", (unsigned)a, n,
                n > 0 ? reply[0] : 0, n > 1 ? reply[1] : 0, n > 2 ? reply[2] : 0, n > 3 ? reply[3] : 0);
            return -1;
        }
    }
    return 0;
}

int pinnacle_bootee_check(const uint8_t *ee, size_t len, uint16_t pid, int have_guid, uint32_t guid_hi,
                          uint32_t guid_lo, char *why, size_t why_cap)
{
    if (!ee || len != PINNACLE_BOOTEE_SIZE) {
        say(why, why_cap, "not %u bytes", PINNACLE_BOOTEE_SIZE);
        return -1;
    }
    pinnacle_fx2ram_image_t *img = pinnacle_fx2ram_image_new();
    if (!img) {
        say(why, why_cap, "out of memory");
        return -1;
    }
    char pwhy[160] = "";
    int rc = -1;
    if (pinnacle_fx2ram_parse_c2(ee, len, PINNACLE_FX2RAM_CODE_END_LP, img, pwhy, sizeof(pwhy)) !=
        PINNACLE_FX2RAM_OK)
        say(why, why_cap, "not a valid C2 image: %s", pwhy);
    else if (img->vid != 0x2304)
        say(why, why_cap, "C2 VID %04x, not 2304", img->vid);
    else if (img->pid != pid)
        say(why, why_cap, "C2 PID %04x, the unit is %04x", img->pid, pid);
    else if (!img->has_cpucs || img->cpucs_value != 0)
        say(why, why_cap, "C2 image does not end with CPUCS = 0");
    else {
        const uint8_t *g = ee + PINNACLE_BOOTEE_GUID;
        static const uint8_t ff[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, zero[8];
        uint8_t want[8] = {(uint8_t)(guid_hi >> 24), (uint8_t)(guid_hi >> 16), (uint8_t)(guid_hi >> 8),
                           (uint8_t)guid_hi,         (uint8_t)(guid_lo >> 24), (uint8_t)(guid_lo >> 16),
                           (uint8_t)(guid_lo >> 8),  (uint8_t)guid_lo};
        if (!memcmp(g, ff, 8) || !memcmp(g, zero, 8))
            say(why, why_cap, "no GUID at %04x (blank)", PINNACLE_BOOTEE_GUID);
        else if (have_guid && memcmp(g, want, 8))
            say(why, why_cap, "GUID at %04x %02x%02x%02x%02x%02x%02x%02x%02x differs from the unit's %08x%08x",
                PINNACLE_BOOTEE_GUID, g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], guid_hi, guid_lo);
        else
            rc = 0;
    }
    free(img);
    return rc;
}

static int dev_xfer(void *ctx, const uint8_t *req, int req_len, uint8_t *reply, int reply_cap, int *reply_len)
{
    return pinnacle_cfg_xfer((pinnacle_device_t *)ctx, req, req_len, reply, reply_cap, reply_len) == PINNACLE_OK
               ? 0
               : -1;
}

pinnacle_status_t pinnacle_bootee_read_dev(pinnacle_device_t *dev, uint8_t ee[PINNACLE_BOOTEE_SIZE],
                                           uint8_t *vendor_version, char *why, size_t why_cap)
{
    if (vendor_version)
        *vendor_version = 0;
    if (!dev || !dev->handle || !dev->model || !ee) {
        say(why, why_cap, "no open unit");
        return PINNACLE_ERR_USB_TRANSFER;
    }
    if (!pinnacle_bootee_model_ok(dev->model->pid)) {
        say(why, why_cap, "PID %04x (%s) has no 24LC64 boot EEPROM at 0x51: refused", dev->model->pid,
            dev->model->name);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    /* which firmware runs: op 80 goes to the vendor's f8 65 firmware only */
    pinnacle_fx2fw_t fw;
    pinnacle_fx2fw_attach(&fw, dev);
    pinnacle_fx2fw_probe_t p;
    memset(&p, 0, sizeof(p));
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(&fw, 20, &p);
    if (e != PINNACLE_FX2FW_ERR_VENDOR) {
        say(why, why_cap, e == PINNACLE_FX2FW_OK ? "our own FX2 firmware runs: replug the unit (the vendor "
                                                   "firmware boots from the EEPROM), then dump"
                                                 : "the vendor firmware does not answer f8: refused");
        return PINNACLE_ERR_USB_TRANSFER;
    }
    if (vendor_version)
        *vendor_version = p.vendor_version;
    if (p.vendor_version != PINNACLE_BOOTEE_VENDOR_VERSION) {
        say(why, why_cap, "vendor firmware version %02x, not %02x: its op 80 is not verified: refused",
            p.vendor_version, PINNACLE_BOOTEE_VENDOR_VERSION);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    dev->fw_kind = 1;
    pin_logf(PIN_LOG_INFO, "pinnacle: boot EEPROM dump (read-only, op 80 02) of PID %04x\n", dev->model->pid);
    return pinnacle_bootee_dump(dev_xfer, dev, ee, why, why_cap) == 0 ? PINNACLE_OK : PINNACLE_ERR_USB_TRANSFER;
}
