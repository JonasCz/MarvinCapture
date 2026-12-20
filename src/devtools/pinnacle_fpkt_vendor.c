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

/* Our images loaded through the VENDOR FX2 firmware (developer tool only, pinnacle_fpkt_vendor.h):
 * register access over its EP1 I2C operations, the cold power-up, the load, attach and start/stop.
 * The app and the fw- commands use pinnacle_bringup over our own firmware instead. */

#include "pinnacle_fpkt_vendor.h"

#include "pin_fpkt.h"   /* the lint check and the register map (src/engine) */
#include "pin_images.h"
#include "pin_log.h"
#include "pinnacle_analog.h"      /* PINNACLE_ALT_SETTING_CAPTURE */
#include "pinnacle_cfg.h"
#include "pinnacle_cfg_vendor.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ registers */

/* "02 f0 n 01 reg": one byte written (the pointer), n read; reply "02 01 <n bytes>". The vendor
 * firmware sends no reply while its I2C engine is busy, so a failed exchange is tried again. */
pinnacle_status_t pinnacle_fpkt_read(pinnacle_fpkt_t *f, uint8_t reg, uint8_t *buf, unsigned n)
{
    if (n < 1 || n > PINNACLE_FPKT_MAX_IO)
        return PINNACLE_ERR_USB_TRANSFER;
    uint8_t req[5] = { 0x02, PINNACLE_FPKT_I2C, (uint8_t)n, 1, reg }, reply[64];
    pinnacle_status_t st = PINNACLE_ERR_USB_TRANSFER;
    for (int attempt = 0; attempt < 3; attempt++) {
        int len = 0;
        st = pinnacle_cfg_xfer(f->dev, req, sizeof(req), reply, sizeof(reply), &len);
        if (st != PINNACLE_OK)
            continue;
        if (len < (int)n + 2 || reply[1] != 0x01) {
            st = PINNACLE_ERR_USB_TRANSFER;   /* not acknowledged */
            continue;
        }
        memcpy(buf, reply + 2, n);
        return PINNACLE_OK;
    }
    pin_logf(PIN_LOG_ERROR, "fpkt: register read %02x (%u bytes) failed\n", reg, n);
    return st;
}

/* "01 f0 n+1 reg data..": reply "01 01 08" when acknowledged. */
pinnacle_status_t pinnacle_fpkt_write(pinnacle_fpkt_t *f, uint8_t reg, const uint8_t *buf, unsigned n)
{
    if (n < 1 || n > PINNACLE_FPKT_MAX_IO)
        return PINNACLE_ERR_USB_TRANSFER;
    uint8_t req[64], reply[64];
    req[0] = 0x01;
    req[1] = PINNACLE_FPKT_I2C;
    req[2] = (uint8_t)(n + 1);
    req[3] = reg;
    memcpy(req + 4, buf, n);
    pinnacle_status_t st = PINNACLE_ERR_USB_TRANSFER;
    for (int attempt = 0; attempt < 3; attempt++) {
        int len = 0;
        st = pinnacle_cfg_xfer(f->dev, req, (int)(4 + n), reply, sizeof(reply), &len);
        if (st != PINNACLE_OK)
            continue;
        if (len < 2 || reply[1] != 0x01) {
            st = PINNACLE_ERR_USB_TRANSFER;
            continue;
        }
        return PINNACLE_OK;
    }
    pin_logf(PIN_LOG_ERROR, "fpkt: register write %02x (%u bytes) failed\n", reg, n);
    return st;
}

pinnacle_status_t pinnacle_fpkt_write_reg(pinnacle_fpkt_t *f, uint8_t reg, uint8_t v)
{
    return pinnacle_fpkt_write(f, reg, &v, 1);
}

pinnacle_status_t pinnacle_fpkt_read_u32(pinnacle_fpkt_t *f, uint8_t reg, uint32_t *v)
{
    uint8_t b[4];
    pinnacle_status_t st = pinnacle_fpkt_read(f, reg, b, 4);
    if (st == PINNACLE_OK)
        *v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return st;
}

/* ------------------------------------------------------------------ bring-up */

/* the vendor firmware's power-up before a cold unit's first bitstream (op 0c only on the 500/510/700/710) */
static pinnacle_status_t power_up(pinnacle_device_t *dev)
{
    uint8_t v = 0;
    pinnacle_status_t st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, 0) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    if ((st = pinnacle_cfg_op(dev, 0x07, 0x00, &v)) != PINNACLE_OK)
        return st;
    if (!dev->model || dev->model->fx2_board == PINNACLE_MODEL_FX2_MARVIN56) {
        if ((st = pinnacle_cfg_op(dev, 0x0c, 0x01, &v)) != PINNACLE_OK)
            return st;
        sleep_ms(1250);
    }
    if ((st = pinnacle_cfg_chip_reset(dev, 0x00)) != PINNACLE_OK)
        return st;
    return pinnacle_cfg_chip_reset(dev, PINNACLE_FPKT_I2C);
}

static pinnacle_status_t read_ident(pinnacle_fpkt_t *f, unsigned expect_design, int *why)
{
    uint8_t id[4];
    pinnacle_status_t st = pinnacle_fpkt_read(f, PIN_FPKT_REG_MAGIC, id, 4);
    if (st != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "fpkt: the image does not answer at I2C 0x%02x\n", PINNACLE_FPKT_I2C);
        if (why)
            *why = PINNACLE_FPKT_OPEN_NOT_OWN;
        return st;
    }
    f->magic = id[0];
    f->design = id[1];
    f->version = id[2];
    f->revision = id[3];
    if (f->magic != PIN_FPKT_MAGIC) {
        pin_logf(PIN_LOG_ERROR, "fpkt: register 00 is %02x, not %02x: not one of our images\n", f->magic,
                 PIN_FPKT_MAGIC);
        if (why)
            *why = PINNACLE_FPKT_OPEN_NOT_OWN;
        return PINNACLE_ERR_NOT_READY;
    }
    if (expect_design && f->design != expect_design) {
        pin_logf(PIN_LOG_ERROR, "fpkt: design id %x, expected %x\n", f->design, expect_design);
        if (why)
            *why = PINNACLE_FPKT_OPEN_DESIGN;
        return PINNACLE_ERR_NOT_READY;
    }
    pin_logf(PIN_LOG_INFO, "fpkt: design %x, format %u, HDL revision %u\n", f->design, f->version, f->revision);
    if (why)
        *why = PINNACLE_FPKT_OPEN_OK;
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_fpkt_quiesce(pinnacle_device_t *dev, int *was_own)
{
    uint8_t up = 0, magic = 0;
    if (was_own)
        *was_own = 0;
    pinnacle_status_t st = pinnacle_cfg_op(dev, 0x06, 0x00, &up);
    if (st != PINNACLE_OK)
        return st;
    if (up != 0x01)
        return PINNACLE_OK;
    /* a design that does not answer at 0xf0, or answers with another register 00, is not ours */
    if (pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, PIN_FPKT_REG_MAGIC, &magic) != PINNACLE_OK ||
        magic != PIN_FPKT_MAGIC)
        return PINNACLE_OK;
    if (was_own)
        *was_own = 1;
    if ((st = pinnacle_i2c_write(dev, PINNACLE_FPKT_I2C, PIN_FPKT_REG_CTRL, 0)) != PINNACLE_OK) {
        pin_logf(PIN_LOG_ERROR, "fpkt: cannot switch the running image's streams off\n");
        return st;
    }
    pin_logf(PIN_LOG_DEBUG, "fpkt: an own image was running: streams off (register 04 = 0)\n");
    /* the pciprobe image (design e, registers 20/21 'PC'): its PCI layer off too, through its "off"
     * register 3b (fpga/pciprobe/README.md) */
    uint8_t design = 0, t0 = 0, t1 = 0;
    if (pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, PIN_FPKT_REG_DESIGN, &design) == PINNACLE_OK &&
        design == PIN_FPKT_DESIGN_TEST && pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, 0x20, &t0) == PINNACLE_OK &&
        pinnacle_i2c_read(dev, PINNACLE_FPKT_I2C, 0x21, &t1) == PINNACLE_OK && t0 == 'P' && t1 == 'C') {
        if ((st = pinnacle_i2c_write(dev, PINNACLE_FPKT_I2C, 0x3b, 0)) != PINNACLE_OK) {
            pin_logf(PIN_LOG_ERROR, "fpkt: cannot switch the pciprobe image's PCI layer off\n");
            return st;
        }
        pin_logf(PIN_LOG_DEBUG, "fpkt: pciprobe: PCI layer off (register 3b)\n");
    }
    return PINNACLE_OK;
}

pinnacle_status_t pinnacle_fpkt_open(pinnacle_fpkt_t *f, pinnacle_device_t *dev, const char *image,
                                     unsigned expect_design, unsigned flags, int *lint_result, int *why)
{
    memset(f, 0, sizeof(*f));
    f->dev = dev;
    if (why)
        *why = PINNACLE_FPKT_OPEN_FAILED;
    pin_fpkt_lint_t lt;
    int lint = pin_fpkt_lint_read(image, &lt);
    if (lint_result)
        *lint_result = lint;
    if (lint == PIN_FPKT_LINT_NO_IMAGE)
        return PINNACLE_ERR_BITSTREAM_READ;
    /* identity: one of the bitstreams this build ships, for this design (no revisions) */
    int force = (flags & PINNACLE_FPKT_FORCE) != 0;
    const pin_image_entry_t *listed = NULL;
    char idwhy[600];
    int idr = pin_image_verify_file(image, expect_design, &listed, idwhy, sizeof(idwhy));
    if (idr == PIN_IMAGE_OK) {
        if (!expect_design)
            expect_design = listed->design;
    } else if (!(flags & PINNACLE_FPKT_DEV_IMAGE) || idr == PIN_IMAGE_UNREADABLE) {
        pin_logf(PIN_LOG_ERROR, "fpkt: %s\n", idwhy);
        if (why)
            *why = PINNACLE_FPKT_OPEN_IMAGE;
        return PINNACLE_ERR_BITSTREAM_READ;
    } else if (lint != PIN_FPKT_LINT_OK) {
        pin_logf(PIN_LOG_ERROR, "fpkt: %s: not in the image manifest, and a development image needs a passing "
                 ".lint: %s; not loaded\n", image, pin_fpkt_lint_text(lint));
        if (why)
            *why = PINNACLE_FPKT_OPEN_LINT;
        return PINNACLE_ERR_BITSTREAM_READ;
    } else {
        pin_logf(PIN_LOG_WARN, "fpkt: %s: not in the image manifest; loaded as a development image (.lint ok)\n",
                 image);
    }
    if (lint != PIN_FPKT_LINT_OK) {
        if (!force) {
            pin_logf(PIN_LOG_ERROR, "fpkt: %s: %s; not loaded\n", image, pin_fpkt_lint_text(lint));
            if (why)
                *why = PINNACLE_FPKT_OPEN_LINT;
            return PINNACLE_ERR_BITSTREAM_READ;
        }
        pin_logf(PIN_LOG_WARN, "fpkt: %s: %s; loading anyway (forced)\n", image, pin_fpkt_lint_text(lint));
    }
    /* the pin monitor drives only the FX2 write side and SDA: a lint that allows more is refused,
     * forced or not; without lists only when forced */
    if (expect_design == PIN_FPKT_DESIGN_PINMON && lint == PIN_FPKT_LINT_OK && (lt.has_lists || !force)) {
        char whytext[200];
        if (!pin_fpkt_lint_pinmon_ok(&lt, whytext, sizeof(whytext))) {
            pin_logf(PIN_LOG_ERROR, "fpkt: %s: not loaded as the pin monitor: %s\n", image, whytext);
            if (why)
                *why = PINNACLE_FPKT_OPEN_ALLOW;
            return PINNACLE_ERR_BITSTREAM_READ;
        }
    }

    pinnacle_status_t st;
    uint8_t up = 0;
    pinnacle_progress(dev, "Checking the device", -1);
    /* an own image's streams off before any alt setting change (register 04 b0 only in alt 3) */
    if ((st = pinnacle_fpkt_quiesce(dev, NULL)) != PINNACLE_OK)
        return st;
    if ((st = pinnacle_cfg_op(dev, 0x06, 0x00, &up)) != PINNACLE_OK)
        return st;
    if (up != 0x01) {
        pinnacle_progress(dev, "Powering up the device", -1);
        if ((st = power_up(dev)) != PINNACLE_OK)
            return st;
    }
    if ((st = pinnacle_fpga_load(dev, image)) != PINNACLE_OK)
        return st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, PINNACLE_ALT_SETTING_CAPTURE) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    if ((st = read_ident(f, expect_design, why)) != PINNACLE_OK)
        return st;
    /* streams off until asked */
    return pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0);
}

pinnacle_status_t pinnacle_fpkt_attach(pinnacle_fpkt_t *f, pinnacle_device_t *dev, unsigned expect_design)
{
    memset(f, 0, sizeof(*f));
    f->dev = dev;
    uint8_t up = 0;
    pinnacle_status_t st = pinnacle_cfg_op(dev, 0x06, 0x00, &up);
    if (st != PINNACLE_OK)
        return st;
    if (up != 0x01) {
        pin_logf(PIN_LOG_ERROR, "fpkt: no FPGA design is running\n");
        return PINNACLE_ERR_NOT_READY;
    }
    if ((st = pinnacle_fpkt_quiesce(dev, NULL)) != PINNACLE_OK)
        return st;
    if (libusb_set_interface_alt_setting(dev->handle, PINNACLE_INTERFACE_NUM, PINNACLE_ALT_SETTING_CAPTURE) != 0)
        return PINNACLE_ERR_USB_TRANSFER;
    return read_ident(f, expect_design, NULL);
}

pinnacle_status_t pinnacle_fpkt_start(pinnacle_fpkt_t *f, uint8_t ctrl)
{
    pinnacle_status_t st;
    if ((st = pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0)) != PINNACLE_OK ||
        (st = pinnacle_cfg_op(f->dev, 0x08, 0x00, NULL)) != PINNACLE_OK)
        return st;
    return pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, ctrl);
}

pinnacle_status_t pinnacle_fpkt_stop(pinnacle_fpkt_t *f)
{
    return pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0);
}

