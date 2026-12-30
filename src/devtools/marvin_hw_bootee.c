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

/* Read-only boot-EEPROM dump through the vendor firmware's op 80 index 2 (marvin_hw_bootee.h). */

#include "marvin_hw_bootee.h"

#include "marvin_log.h"
#include "marvin_hw_cfg.h"
#include "marvin_hw_cfg_guard.h"
#include "marvin_hw_enum.h"
#include "marvin_hw_fx2fw.h"
#include "marvin_hw_fx2ram.h"
#include "marvin_hw_fx2ram_files.h"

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

int marvin_hw_bootee_model_ok(uint16_t pid)
{
    return pid == 0x0212 || pid == 0x0213 || pid == 0x0223 || pid == 0x0224;
}

int marvin_hw_bootee_req(uint16_t addr, unsigned n, uint8_t req[MARVIN_HW_BOOTEE_REQ_LEN])
{
    if (!req || n < 1 || n > MARVIN_HW_BOOTEE_CHUNK || (uint32_t)addr + n > MARVIN_HW_BOOTEE_SIZE)
        return -1;
    req[0] = 0x80;
    req[1] = 0x02;
    req[2] = (uint8_t)(addr >> 8);
    req[3] = (uint8_t)addr;
    req[4] = (uint8_t)n;
    return 0;
}

int marvin_hw_bootee_reply(const uint8_t req[MARVIN_HW_BOOTEE_REQ_LEN], const uint8_t *reply, int len,
                           uint8_t *out)
{
    if (!req || !reply || !out || len != MARVIN_HW_BOOTEE_REPLY_LEN || reply[0] != 0x80 || reply[1] != 0x02 ||
        reply[2] != 0x01 || reply[3] != 0x00 || req[4] < 1 || req[4] > MARVIN_HW_BOOTEE_CHUNK)
        return -1;
    memcpy(out, reply + 4, req[4]);
    return 0;
}

int marvin_hw_bootee_dump(marvin_hw_bootee_xfer_fn xfer, void *ctx, uint8_t ee[MARVIN_HW_BOOTEE_SIZE],
                          char *why, size_t why_cap)
{
    if (!xfer || !ee) {
        say(why, why_cap, "bad argument");
        return -1;
    }
    for (uint32_t a = 0; a < MARVIN_HW_BOOTEE_SIZE; a += MARVIN_HW_BOOTEE_CHUNK) {
        uint8_t req[MARVIN_HW_BOOTEE_REQ_LEN], reply[64];
        int n = 0;
        if (marvin_hw_bootee_req((uint16_t)a, MARVIN_HW_BOOTEE_CHUNK, req) != 0 ||
            marvin_hw_cfg_request_forbidden(req, sizeof(req))) {
            say(why, why_cap, "request for %04x refused (internal)", (unsigned)a);
            return -1;
        }
        if (xfer(ctx, req, sizeof(req), reply, sizeof(reply), &n) != 0) {
            say(why, why_cap, "op 80 02 at %04x: no reply", (unsigned)a);
            return -1;
        }
        if (marvin_hw_bootee_reply(req, reply, n, ee + a) != 0) {
            say(why, why_cap, "op 80 02 at %04x: bad reply (%d bytes, %02x %02x %02x %02x)", (unsigned)a, n,
                n > 0 ? reply[0] : 0, n > 1 ? reply[1] : 0, n > 2 ? reply[2] : 0, n > 3 ? reply[3] : 0);
            return -1;
        }
    }
    return 0;
}

int marvin_hw_bootee_check(const uint8_t *ee, size_t len, uint16_t pid, int have_guid, uint32_t guid_hi,
                           uint32_t guid_lo, char *why, size_t why_cap)
{
    if (!ee || len != MARVIN_HW_BOOTEE_SIZE) {
        say(why, why_cap, "not %u bytes", MARVIN_HW_BOOTEE_SIZE);
        return -1;
    }
    marvin_hw_fx2ram_image_t *img = marvin_hw_fx2ram_image_new();
    if (!img) {
        say(why, why_cap, "out of memory");
        return -1;
    }
    char pwhy[160] = "";
    int rc = -1;
    if (marvin_hw_fx2ram_parse_c2(ee, len, MARVIN_HW_FX2RAM_CODE_END_LP, img, pwhy, sizeof(pwhy)) !=
        MARVIN_HW_FX2RAM_OK)
        say(why, why_cap, "not a valid C2 image: %s", pwhy);
    else if (img->vid != 0x2304)
        say(why, why_cap, "C2 VID %04x, not 2304", img->vid);
    else if (img->pid != pid)
        say(why, why_cap, "C2 PID %04x, the unit is %04x", img->pid, pid);
    else if (!img->has_cpucs || img->cpucs_value != 0)
        say(why, why_cap, "C2 image does not end with CPUCS = 0");
    else {
        const uint8_t *g = ee + MARVIN_HW_BOOTEE_GUID;
        static const uint8_t ff[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, zero[8];
        uint8_t want[8] = {(uint8_t)(guid_hi >> 24), (uint8_t)(guid_hi >> 16), (uint8_t)(guid_hi >> 8),
                           (uint8_t)guid_hi,         (uint8_t)(guid_lo >> 24), (uint8_t)(guid_lo >> 16),
                           (uint8_t)(guid_lo >> 8),  (uint8_t)guid_lo};
        if (!memcmp(g, ff, 8) || !memcmp(g, zero, 8))
            say(why, why_cap, "no GUID at %04x (blank)", MARVIN_HW_BOOTEE_GUID);
        else if (have_guid && memcmp(g, want, 8))
            say(why, why_cap, "GUID at %04x %02x%02x%02x%02x%02x%02x%02x%02x differs from the unit's %08x%08x",
                MARVIN_HW_BOOTEE_GUID, g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], guid_hi, guid_lo);
        else
            rc = 0;
    }
    free(img);
    return rc;
}

const marvin_hw_bootee_range_t marvin_hw_bootee_code_ranges[] = {
    { 0x045E, 0x04F1 }, /* op 80 handler */
    { 0x05A6, 0x06AD }, /* I2C ISR */
    { 0x0F6A, 0x1054 }, /* EEPROM address phase (START, A2, hi, lo; BERR test only) */
    { 0x1299, 0x12CC }, /* read phase (Sr + A3) */
    { 0x1460, 0x1483 },
};
const unsigned marvin_hw_bootee_code_range_count =
    sizeof(marvin_hw_bootee_code_ranges) / sizeof(marvin_hw_bootee_code_ranges[0]);

int marvin_hw_bootee_needs_code_check(uint16_t pid)
{
    return pid == 0x0223 || pid == 0x0224;
}

/* one past the highest address of the ranges: the read buffer below is indexed by address */
#define BOOTEE_CODE_END 0x1484u

int marvin_hw_bootee_code_check(marvin_hw_fx2ram_t *s, const marvin_hw_fx2ram_image_t *ref, int *released,
                                char *why, size_t why_cap)
{
    if (released)
        *released = 0;
    if (!s || !ref) {
        say(why, why_cap, "no reference image (ee700.bin) for the code check");
        return -1;
    }
    for (unsigned r = 0; r < marvin_hw_bootee_code_range_count; r++) {
        unsigned first = marvin_hw_bootee_code_ranges[r].first, last = marvin_hw_bootee_code_ranges[r].last;
        if (last >= BOOTEE_CODE_END) {
            say(why, why_cap, "code range %04x-%04x past the buffer", first, last);
            return -1;
        }
        for (unsigned a = first; a <= last; a++)
            if (!ref->used[a]) {
                say(why, why_cap, "the reference image has no byte at %04x", a);
                return -1;
            }
    }
    uint8_t *ram = calloc(1, BOOTEE_CODE_END);
    if (!ram) {
        say(why, why_cap, "out of memory");
        return -1;
    }
    /* 0xA0 uploads are defined only with the 8051 held in reset (TRM 2.3 / 3.8): hold, read, release */
    int failed = 0;
    marvin_hw_fx2ram_err_t e = marvin_hw_fx2ram_hold(s);
    if (e != MARVIN_HW_FX2RAM_OK) {
        say(why, why_cap, "CPUCS = 1 (hold the 8051) failed: %s", marvin_hw_fx2ram_strerror(e));
        failed = 1;
    }
    for (unsigned r = 0; !failed && r < marvin_hw_bootee_code_range_count; r++) {
        unsigned start = marvin_hw_bootee_code_ranges[r].first & ~1u, last = marvin_hw_bootee_code_ranges[r].last;
        if ((e = marvin_hw_fx2ram_read(s, (uint16_t)start, ram + start, last + 1 - start)) != MARVIN_HW_FX2RAM_OK) {
            say(why, why_cap, "0xA0 read of %04x-%04x (8051 held) failed: %s", start, last,
                marvin_hw_fx2ram_strerror(e));
            failed = 1;
        }
    }
    /* always release once a hold was tried (the write may have landed even if it reported an error) */
    if (s->held) {
        e = marvin_hw_fx2ram_release(s);
        if (e != MARVIN_HW_FX2RAM_OK) {
            size_t n = why ? strlen(why) : 0;
            if (failed && why && n < why_cap)
                snprintf(why + n, why_cap - n, "; then CPUCS = 0 failed: the 8051 may still be held: replug the unit");
            else
                say(why, why_cap, "CPUCS = 0 (release the 8051) failed: it may still be held: replug the unit");
            free(ram);
            return -1;
        }
    }
    if (released)
        *released = 1;
    if (failed) {
        free(ram);
        return -1;
    }
    for (unsigned r = 0; r < marvin_hw_bootee_code_range_count; r++)
        for (unsigned a = marvin_hw_bootee_code_ranges[r].first; a <= marvin_hw_bootee_code_ranges[r].last; a++)
            if (ram[a] != ref->mem[a]) {
                say(why, why_cap, "the running code differs from ee700.bin at %04x (%02x, want %02x): its "
                    "op 80 is not the verified one: refused", a, ram[a], ref->mem[a]);
                free(ram);
                return -1;
            }
    free(ram);
    return 0;
}

static int dev_xfer(void *ctx, const uint8_t *req, int req_len, uint8_t *reply, int reply_cap, int *reply_len)
{
    return marvin_hw_cfg_xfer((marvin_hw_device_t *)ctx, req, req_len, reply, reply_cap, reply_len) == MARVIN_HW_OK
               ? 0
               : -1;
}

/* op 80 goes to the vendor's f8 65 firmware only: probes f8 on dev's current handle */
static marvin_hw_status_t vendor_probe(marvin_hw_device_t *dev, uint8_t *vendor_version, const char *when, char *why,
                                       size_t why_cap)
{
    marvin_hw_fx2fw_t fw;
    marvin_hw_fx2fw_attach(&fw, dev);
    marvin_hw_fx2fw_probe_t p;
    memset(&p, 0, sizeof(p));
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_probe(&fw, 20, &p);
    if (e != MARVIN_HW_FX2FW_OK && e != MARVIN_HW_FX2FW_ERR_VENDOR) {
        /* a vendor firmware not answering yet after a re-enumeration: one more try */
        memset(&p, 0, sizeof(p));
        e = marvin_hw_fx2fw_probe(&fw, 50, &p);
    }
    if (e != MARVIN_HW_FX2FW_ERR_VENDOR) {
        say(why, why_cap, e == MARVIN_HW_FX2FW_OK ? "%sour own FX2 firmware runs: replug the unit (the vendor "
                                                   "firmware boots from the EEPROM), then dump"
                                                 : "%sthe vendor firmware does not answer f8: refused", when);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    if (vendor_version)
        *vendor_version = p.vendor_version;
    if (p.vendor_version != MARVIN_HW_BOOTEE_VENDOR_VERSION) {
        say(why, why_cap, "%svendor firmware version %02x, not %02x: its op 80 is not verified: refused", when,
            p.vendor_version, MARVIN_HW_BOOTEE_VENDOR_VERSION);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    dev->fw_kind = 1;
    return MARVIN_HW_OK;
}

/* The code check on the device: hold / read / release over a marvin_hw_fx2ram session, then follow
 * the re-enumeration to the new handle. 0 ok (check passed, unit back); -1 with why. */
static int code_check_dev(marvin_hw_device_t *dev, marvin_hw_lock_t *lock, const marvin_hw_fx2ram_image_t *ref,
                          marvin_hw_fx2ram_back_t *back, char *why, size_t why_cap)
{
    char id[MARVIN_HW_ENUM_ID_MAX];
    int old_addr = -1;
    /* the release re-enumerates the unit: refuse before the hold unless it can be followed */
    if (marvin_hw_device_port(dev, id, sizeof(id), &old_addr) != 0 || !id[0]) {
        say(why, why_cap, "the code check restarts the vendor firmware, which re-enumerates the unit, and a unit "
            "opened from a file descriptor cannot be followed: refused");
        return -1;
    }
    marvin_hw_fx2ram_t s;
    if (marvin_hw_fx2ram_attach(&s, dev, lock) != MARVIN_HW_FX2RAM_OK) {
        say(why, why_cap, "cannot use the unit for FX2 RAM access (no device lock?): refused");
        return -1;
    }
    s.io.version = NULL; /* never f8 on the handle from before: dead once the unit re-enumerates */
    int released = 0;
    int rc = marvin_hw_bootee_code_check(&s, ref, &released, why, why_cap);
    if (!released)
        return -1; /* why says so (replug) */
    marvin_logf(MARVIN_LOG_INFO, "pinnacle: code check: 8051 released; following the re-enumeration\n");
    marvin_hw_fx2ram_back_t b;
    memset(&b, 0, sizeof(b));
    marvin_hw_fx2ram_err_t e = marvin_hw_fx2ram_wait_back_dev(dev, id, old_addr, MARVIN_HW_FX2RAM_BACK_TIMEOUT_MS, &b);
    if (back)
        *back = b;
    if (e != MARVIN_HW_FX2RAM_OK || !dev->handle) {
        size_t n = why ? strlen(why) : 0;
        if (rc != 0 && why && n < why_cap)
            snprintf(why + n, why_cap - n, "; and the unit did not come back after the release: replug it");
        else
            say(why, why_cap, "the unit did not come back within %u s after the code check (8051 released): "
                "replug it", MARVIN_HW_FX2RAM_BACK_TIMEOUT_MS / 1000u);
        return -1;
    }
    return rc;
}

marvin_hw_status_t marvin_hw_bootee_read_dev(marvin_hw_device_t *dev, marvin_hw_lock_t *lock,
                                             const marvin_hw_fx2ram_image_t *ref700,
                                             uint8_t ee[MARVIN_HW_BOOTEE_SIZE], uint8_t *vendor_version,
                                             int *code_checked, marvin_hw_fx2ram_back_t *back, char *why,
                                             size_t why_cap)
{
    if (vendor_version)
        *vendor_version = 0;
    if (code_checked)
        *code_checked = 0;
    if (back)
        memset(back, 0, sizeof(*back));
    if (!dev || !dev->handle || !dev->model || !ee) {
        say(why, why_cap, "no open unit");
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    if (!marvin_hw_bootee_model_ok(dev->model->pid)) {
        say(why, why_cap, "PID %04x (%s) has no 24LC64 boot EEPROM at 0x51: refused", dev->model->pid,
            dev->model->name);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    /* which firmware runs: op 80 goes to the vendor's f8 65 firmware only */
    if (vendor_probe(dev, vendor_version, "", why, why_cap) != MARVIN_HW_OK)
        return MARVIN_HW_ERR_USB_TRANSFER;
    if (marvin_hw_bootee_needs_code_check(dev->model->pid) && !ref700) {
        say(why, why_cap, "PID %04x has no known dump: the code check against ee700.bin is needed "
            "(docs/datasheets/fx2-eeprom): refused", dev->model->pid);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    if (ref700) {
        if (code_check_dev(dev, lock, ref700, back, why, why_cap) != 0)
            return MARVIN_HW_ERR_USB_TRANSFER;
        /* the vendor firmware started again from the EEPROM: the same f8 65 on the new handle */
        if (vendor_probe(dev, vendor_version, "after the code check: ", why, why_cap) != MARVIN_HW_OK)
            return MARVIN_HW_ERR_USB_TRANSFER;
        if (code_checked)
            *code_checked = 1;
    }
    marvin_logf(MARVIN_LOG_INFO, "pinnacle: boot EEPROM dump (read-only, op 80 02) of PID %04x\n", dev->model->pid);
    return marvin_hw_bootee_dump(dev_xfer, dev, ee, why, why_cap) == 0 ? MARVIN_HW_OK : MARVIN_HW_ERR_USB_TRANSFER;
}

/* ------------------------------------------------------------------ the Deluxe's ID EEPROM */

int marvin_hw_deluxe_ee_dump(marvin_hw_deluxe_ee_read_fn rd, void *ctx, uint8_t ee[MARVIN_HW_DELUXE_EE_SIZE],
                             char *why, size_t why_cap)
{
    if (!rd || !ee) {
        say(why, why_cap, "bad argument");
        return -1;
    }
    for (unsigned a = 0; a < MARVIN_HW_DELUXE_EE_SIZE; a += MARVIN_HW_DELUXE_EE_CHUNK) {
        if (rd(ctx, (uint8_t)a, ee + a, MARVIN_HW_DELUXE_EE_CHUNK) != 0) {
            say(why, why_cap, "ID EEPROM read at %02x failed", a);
            return -1;
        }
    }
    return 0;
}

int marvin_hw_deluxe_ee_check(const uint8_t *ee, size_t len, int have_guid, uint32_t guid_hi, uint32_t guid_lo,
                              char *why, size_t why_cap)
{
    if (!ee || len != MARVIN_HW_DELUXE_EE_SIZE) {
        say(why, why_cap, "not %u bytes", MARVIN_HW_DELUXE_EE_SIZE);
        return -1;
    }
    unsigned vid = ee[1] | (unsigned)ee[2] << 8, pid = ee[3] | (unsigned)ee[4] << 8;
    if (ee[0] != 0xc0 && ee[0] != 0xc2) {
        say(why, why_cap, "header byte %02x, not C0 / C2", ee[0]);
        return -1;
    }
    if (vid != 0x2304 || pid != MARVIN_HW_DELUXE_EE_PID) {
        say(why, why_cap, "header VID %04x PID %04x, not 2304 / %04x", vid, pid, MARVIN_HW_DELUXE_EE_PID);
        return -1;
    }
    uint32_t gh = 0, gl = 0;
    if (marvin_hw_deluxe_guid_parse(ee + MARVIN_HW_DELUXE_EE_GUID, &gh, &gl) != 0) {
        say(why, why_cap, "no valid GUID at %02x-7f (blank, or %02x-%02x differs from 7c-7f)", MARVIN_HW_DELUXE_EE_GUID,
            MARVIN_HW_DELUXE_EE_GUID, MARVIN_HW_DELUXE_EE_GUID + 3);
        return -1;
    }
    if (have_guid && (gh != guid_hi || gl != guid_lo)) {
        say(why, why_cap, "GUID %08x%08x in the dump differs from the unit's %08x%08x", gh, gl, guid_hi, guid_lo);
        return -1;
    }
    return 0;
}

static int fw_ee_read(void *ctx, uint8_t sub, uint8_t *buf, unsigned n)
{
    return marvin_hw_fx2fw_i2c_read((marvin_hw_fx2fw_t *)ctx, MARVIN_HW_DELUXE_EE_ADDR8, &sub, 1, buf, (int)n) ==
                   MARVIN_HW_FX2FW_OK
               ? 0
               : -1;
}

int marvin_hw_deluxe_ee_read_fw(marvin_hw_fx2fw_t *c, uint8_t ee[MARVIN_HW_DELUXE_EE_SIZE], uint8_t *i2ctl,
                                char *why, size_t why_cap)
{
    if (i2ctl)
        *i2ctl = 0;
    if (!c || !ee) {
        say(why, why_cap, "bad argument");
        return -1;
    }
    marvin_hw_fx2fw_probe_t p;
    memset(&p, 0, sizeof(p));
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_probe(c, 50, &p);
    if (e != MARVIN_HW_FX2FW_OK) {
        say(why, why_cap, "our firmware does not answer (%s): MarvinFpgaTool fw-load --full --yes first",
            marvin_hw_fx2fw_strerror(e));
        return -1;
    }
    if (p.board != MARVIN_HW_FX2FW_BOARD_DELUXE || p.variant != MARVIN_HW_FX2FW_FULL) {
        say(why, why_cap, "our firmware runs, but not the full Deluxe build (board %d, %s): fw-load --full --yes",
            p.board, p.variant == MARVIN_HW_FX2FW_FULL ? "full" : "minimal");
        return -1;
    }
    if (i2ctl)
        *i2ctl = p.i2ctl;
    marvin_logf(MARVIN_LOG_INFO, "pinnacle: Deluxe ID EEPROM dump (read-only, I2C_READ a0, one address byte) at %s kHz\n",
                (p.i2ctl & 1) ? "400" : "100");
    return marvin_hw_deluxe_ee_dump(fw_ee_read, c, ee, why, why_cap);
}
