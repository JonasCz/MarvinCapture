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

#include "pinnacle_bringup.h"
#include "pinnacle_fx2ram.h"
#include "fx2fw_proto.h"
#include "pin_fs.h"
#include "pin_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FPGA_I2C 0xf0
#define IMG_MAGIC 0x4D
#define IMAGE_MAX (4u << 20)

static void msg(pinnacle_bringup_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b->msg, sizeof(b->msg), fmt, ap);
    va_end(ap);
    pin_logf(PIN_LOG_WARN, "bringup: %s\n", b->msg);
}

static int cancelled(const pinnacle_bringup_t *b)
{
    return b->dev && b->dev->cancel && *b->dev->cancel;
}

void pinnacle_bringup_init(pinnacle_bringup_t *b, pinnacle_device_t *dev, pinnacle_lock_t *lock)
{
    memset(b, 0, sizeof(*b));
    b->dev = dev;
    b->lock = lock;
    b->power_cycle_first = 1;
    b->mode = PINNACLE_MODE_NONE;
}

static int board_of(const pinnacle_device_t *dev)
{
    return pinnacle_fx2fw_board_for_model(dev->model);
}

unsigned pinnacle_bringup_i2c_khz(const pinnacle_model_t *m)
{
    /* The I2C bus speed per board (handoff 2026-12-18 section 6, review B1): the MovieBox Deluxe's
     * ID EEPROM (24C01-class at 0xa0, probably a Microchip 24C01C: VCC 4.5-5.5 V, VIH 0.7 VCC, no
     * WP pin; it holds the C0 VID/PID header and the GUID) shares the bus with the SAA7113, the
     * ADV717x and the FPGA. Until the owner has measured its VCC and the pull-ups, the Deluxe runs
     * the whole bus at 100 kHz as the vendor did. Change this line once the measurement allows
     * 400 kHz (fx2-own-firmware.md section 19). The 500/510/700/710 boot EEPROM loader sets 400 kHz
     * itself (C2 config 0x41). */
    if (m && m->fx2_board == PINNACLE_MODEL_FX2_DELUXE)
        return 100;
    return 400;
}

/* The bus speed of the policy above, set and read back, before any I2C transfer of this open
 * (fw 0.5 starts at 400 kHz on every board: I2C_START_400K). 0, or -1 with b->msg. */
static int set_i2c_speed(pinnacle_bringup_t *b)
{
    unsigned khz = pinnacle_bringup_i2c_khz(b->dev->model);
    int fast = khz >= 400;
    uint8_t i2ctl = 0xff;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_i2c_speed(&b->fw, fast, &i2ctl);
    if (e != PINNACLE_FX2FW_OK || (i2ctl & 0x01) != (fast ? 0x01 : 0x00)) {
        msg(b, "the I2C bus could not be set to %u kHz (%s, I2CTL %02x)", khz,
            e ? pinnacle_fx2fw_strerror(e) : "read back differs", i2ctl);
        return -1;
    }
    b->i2c_khz = khz;
    pin_logf(PIN_LOG_INFO, "bringup: I2C %u kHz (I2CTL %02x, %s)\n", khz, i2ctl, b->dev->model->name);
    return 0;
}

/* Our firmware answers already: PROBE (+ PA3 high). */
static pinnacle_fx2fw_err_t try_open(pinnacle_bringup_t *b, unsigned vendor_wait_ms)
{
    pinnacle_fx2fw_attach(&b->fw, b->dev);
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_open(&b->fw, vendor_wait_ms, &b->probe);
    if (e == PINNACLE_FX2FW_OK && b->probe.board != board_of(b->dev)) {
        msg(b, "our firmware answers but reports the %s board on a %s", b->probe.board ? "Deluxe" : "500/700",
            b->dev->model ? b->dev->model->name : "unit");
        return PINNACLE_FX2FW_ERR_MODEL;
    }
    if (e == PINNACLE_FX2FW_OK && b->probe.variant != PINNACLE_FX2FW_FULL) {
        /* the minimal build (no FPGA loader, no ports): a MarvinFpgaTool session left it; load the full one */
        return PINNACLE_FX2FW_ERR_PROTO;
    }
    return e;
}

pinnacle_status_t pinnacle_bringup_open(pinnacle_bringup_t *b)
{
    pinnacle_device_t *dev = b->dev;
    b->msg[0] = 0;
    b->open = b->loaded_fw = b->vendor_before = b->reenumerated = 0;
    b->mode = PINNACLE_MODE_NONE;
    b->image = NULL;
    if (!dev || !dev->handle || !dev->model) {
        msg(b, "no device");
        return PINNACLE_ERR_NOT_FOUND;
    }
    int board = board_of(dev);
    pinnacle_progress(dev, "Talking to the USB controller", -1);

    /* the firmware this build carries, and its identity (stamped into the INFO block at the load) */
    const pinnacle_fx2fw_blob_t *blob = pinnacle_fx2fw_embedded(board, PINNACLE_FX2FW_FULL);
    if (!blob) {
        msg(b, "this build has no FX2 firmware for the %s (scripts/fx2fw-embed.sh)", dev->model->name);
        return PINNACLE_ERR_NO_FX2_FIRMWARE;
    }
    uint16_t code_end = board == PINNACLE_FX2FW_BOARD_DELUXE ? PINNACLE_FX2RAM_CODE_END_FX2
                                                              : PINNACLE_FX2RAM_CODE_END_LP;
    pinnacle_fx2ram_image_t *img = pinnacle_fx2ram_image_new();
    if (!img || pinnacle_fx2fw_image_from_blob(blob, code_end, img) != PINNACLE_FX2FW_OK) {
        free(img);
        msg(b, "the embedded FX2 firmware %s does not fit this unit", blob->name);
        return PINNACLE_ERR_NO_FX2_FIRMWARE;
    }
    uint8_t image_id[PINNACLE_FX2FW_IMAGE_ID_LEN];
    pinnacle_fx2fw_image_id(img, image_id);

    /* 1. our firmware may run already (an earlier session since the plug-in); it is kept only when it
     * is exactly this build's (the image id in its INFO block), else ours is loaded over it */
    pinnacle_fx2fw_err_t e = try_open(b, 150);
    int reload = 0;
    if (e == PINNACLE_FX2FW_OK) {
        uint8_t info[FX2FW_INFO_LEN];
        if (pinnacle_fx2fw_info(&b->fw, info) == PINNACLE_FX2FW_OK && pinnacle_fx2fw_info_has_image_id(info, image_id)) {
            b->open = 1;
            pin_logf(PIN_LOG_INFO, "bringup: our FX2 firmware %u.%u (protocol %u.%u) already runs\n",
                     b->probe.fw_major, b->probe.fw_minor, b->probe.proto_major, b->probe.proto_minor);
        } else {
            reload = 1;
            pin_logf(PIN_LOG_INFO, "bringup: our FX2 firmware %u.%u runs but is not this build's %s (image id "
                     "differs): loading it over\n", b->probe.fw_major, b->probe.fw_minor, blob->name);
        }
    } else if (e == PINNACLE_FX2FW_ERR_PROTO) {
        /* a build of ours this host does not speak, or the minimal build: load over it */
        reload = 1;
    } else if (e == PINNACLE_FX2FW_ERR_MODEL) {
        /* ours, built for the other board: never loaded over (a wrong model table entry, or a unit
         * that is not what its PID says) */
        free(img);
        return PINNACLE_ERR_NO_FX2_FIRMWARE;
    }
    if (cancelled(b)) {
        free(img);
        return PINNACLE_ERR_CANCELLED;
    }

    if (!b->open) {
        /* 2. load it into RAM (section 8 of fx2-own-firmware.md; the EEPROM is never written) */
        char id[96] = "";
        int old_addr = -1;
        if (pinnacle_device_port(dev, id, sizeof(id), &old_addr) != 0)
            id[0] = 0;
        if (board == PINNACLE_FX2FW_BOARD_DELUXE && dev->from_fd) {
            free(img);
            msg(b, "the MovieBox Deluxe re-enumerates after its firmware is loaded, which a borrowed file "
                   "descriptor cannot follow");
            return PINNACLE_ERR_FD_REENUMERATE;
        }
        pinnacle_fx2ram_t ram;
        if (pinnacle_fx2ram_attach(&ram, dev, b->lock) != PINNACLE_FX2RAM_OK) {
            free(img);
            msg(b, "the unit cannot be used for the firmware load (no lock)");
            return PINNACLE_ERR_NO_FX2_FIRMWARE;
        }
        pinnacle_fx2fw_host_io_t hio;
        pinnacle_fx2fw_host_io(&hio, dev);
        pinnacle_fx2fw_takeover_opts_t to;
        pinnacle_fx2fw_takeover_defaults(&to);
        to.board = board;
        to.image_board = blob->board;
        to.pid = dev->model->pid;
        /* the Deluxe's GUID is its ID EEPROM's, read after the bus speed is set (step 4) */
        to.read_guid = board != PINNACLE_FX2FW_BOARD_DELUXE;
        to.require_guid = 1;
        to.stamp_image_id = 1;
        to.want_alt = 0;
        to.reload = reload;
        to.no_vendor_ok = board == PINNACLE_FX2FW_BOARD_DELUXE;
        pinnacle_progress(dev, "Loading the USB controller's firmware", -1);
        pinnacle_fx2fw_takeover_report_t rep;
        pinnacle_fx2fw_attach(&b->fw, dev);
        e = pinnacle_fx2fw_takeover(&b->fw, &ram, &hio, img, &to, &rep);
        free(img);
        img = NULL;
        b->vendor_before = rep.vendor_before;
        if (e != PINNACLE_FX2FW_OK) {
            msg(b, "loading our FX2 firmware failed: %s%s%s", pinnacle_fx2fw_strerror(e), rep.msg[0] ? ": " : "",
                rep.msg);
            return PINNACLE_ERR_NO_FX2_FIRMWARE;
        }
        b->loaded_fw = 1;
        if (rep.reenumerating) {
            /* the Deluxe: off USB and back as our firmware (~1.5 s); follow it by its port path */
            if (!id[0]) {
                msg(b, "the unit re-enumerated and cannot be found again (no port path)");
                return PINNACLE_ERR_NOT_FOUND;
            }
            pinnacle_progress(dev, "Waiting for the unit to come back", -1);
            pinnacle_fx2ram_back_t back;
            pinnacle_fx2ram_err_t be =
                pinnacle_fx2ram_wait_back_dev(dev, id, old_addr, PINNACLE_FX2RAM_BACK_TIMEOUT_MS, &back);
            if (be != PINNACLE_FX2RAM_OK || !dev->handle) {
                msg(b, "the unit did not come back after its firmware was loaded (%s); replug it",
                    pinnacle_fx2ram_strerror(be));
                return PINNACLE_ERR_NOT_FOUND;
            }
            b->reenumerated = 1;
        }
        if (cancelled(b))
            return PINNACLE_ERR_CANCELLED;
        /* 3. ours answers (PROBE, PA3 high) */
        e = PINNACLE_FX2FW_ERR_TIMEOUT;
        for (int t = 0; t < 10 && e != PINNACLE_FX2FW_OK; t++) {
            e = try_open(b, 50);
            if (e != PINNACLE_FX2FW_OK)
                pinnacle_fx2fw_drain(&b->fw, 100, 4);
        }
        if (e != PINNACLE_FX2FW_OK) {
            msg(b, "our FX2 firmware was loaded but does not answer (%s); replug the unit",
                pinnacle_fx2fw_strerror(e));
            return PINNACLE_ERR_NO_FX2_FIRMWARE;
        }
        b->open = 1;
        pin_logf(PIN_LOG_INFO, "bringup: our FX2 firmware %u.%u loaded (%s%s)\n", b->probe.fw_major,
                 b->probe.fw_minor, rep.vendor_before ? "the vendor firmware ran before" : "the unit was blank",
                 b->reenumerated ? ", re-enumerated" : ", no re-enumeration");
    }
    free(img);

    /* 3b. the bus speed of the board's policy, before any I2C transfer (the GUID read below is the
     * first one) */
    if (set_i2c_speed(b) != 0) {
        b->open = 0;
        return PINNACLE_ERR_NO_FX2_FIRMWARE;
    }

    /* 4. the GUID (INFO block; the Deluxe: its ID EEPROM through our I2C read) */
    uint32_t hi = 0, lo = 0;
    if (pinnacle_read_guid(dev, &hi, &lo) != PINNACLE_OK)
        pin_logf(PIN_LOG_WARN, "bringup: no GUID from the unit (the FireWire side uses a fallback)\n");
    return PINNACLE_OK;
}

int pinnacle_bringup_reg_read(pinnacle_bringup_t *b, uint8_t reg, uint8_t *buf, unsigned n)
{
    if (!b->open || n == 0 || n > 60)
        return -1;
    return pinnacle_fx2fw_i2c_read(&b->fw, FPGA_I2C, &reg, 1, buf, (int)n) == PINNACLE_FX2FW_OK ? 0 : -1;
}

int pinnacle_bringup_reg_write(pinnacle_bringup_t *b, uint8_t reg, const uint8_t *buf, unsigned n)
{
    if (!b->open || n > 60)
        return -1;
    uint8_t d[61];
    d[0] = reg;
    if (n)
        memcpy(d + 1, buf, n);
    int acked = 0;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_i2c_write(&b->fw, FPGA_I2C, d, (int)n + 1, &acked);
    return e == PINNACLE_FX2FW_OK && acked == (int)n + 1 ? 0 : -1;
}

int pinnacle_bringup_quiesce(pinnacle_bringup_t *b)
{
    if (!b->open)
        return 0;
    return pinnacle_fx2fw_raise_pa3(&b->fw) < 0 ? -1 : 0;
}

static void load_progress(void *user, uint32_t done, uint32_t total)
{
    pinnacle_bringup_t *b = user;
    pinnacle_progress(b->dev, "Loading the FPGA image", total ? (int)((uint64_t)done * 100 / total) : -1);
}

static long read_file(const char *path, uint8_t **out)
{
    FILE *f = pin_fs_fopen(path, "rb");
    if (!f)
        return -1;
    uint8_t *buf = malloc(IMAGE_MAX);
    size_t n = buf ? fread(buf, 1, IMAGE_MAX, f) : 0;
    int more = buf && fgetc(f) != EOF;
    fclose(f);
    if (!buf || n == 0 || more) {
        free(buf);
        return -1;
    }
    *out = buf;
    return (long)n;
}

pinnacle_status_t pinnacle_bringup_load(pinnacle_bringup_t *b, pinnacle_mode_t mode, const char *const *dirs,
                                        unsigned ndirs, const char *source_dir)
{
    pinnacle_device_t *dev = b->dev;
    b->msg[0] = 0;
    if (!b->open) {
        msg(b, "our FX2 firmware does not run (pinnacle_bringup_open first)");
        return PINNACLE_ERR_NOT_READY;
    }
    char why[200];
    const pin_image_entry_t *e = pinnacle_mode_image(dev->model, mode, why, sizeof(why));
    if (!e) {
        msg(b, "%s", why);
        return PINNACLE_ERR_BITSTREAM_READ;
    }
    char path[1024];
    if (pinnacle_mode_find_file(e, dirs, ndirs, source_dir, path, sizeof(path)) != 0) {
        const char *base = strrchr(e->file, '/');
        msg(b, "the FPGA image %s (%s) was not found next to the program (firmware/) or in the image folder set",
            e->name, base ? base + 1 : e->file);
        return PINNACLE_ERR_BITSTREAM_READ;
    }
    uint8_t *data = NULL;
    long n = read_file(path, &data);
    if (n < 0) {
        msg(b, "the FPGA image %s cannot be read", path);
        return PINNACLE_ERR_BITSTREAM_READ;
    }
    const pin_image_entry_t *match = NULL;
    char vwhy[600];
    if (pin_image_verify(path, e->design, data, (size_t)n, &match, vwhy, sizeof(vwhy)) != PIN_IMAGE_OK ||
        !match || strcmp(match->name, e->name) != 0) {
        free(data);
        msg(b, "%s", match && strcmp(match->name, e->name) ? "the file is another of our images" : vwhy);
        return PINNACLE_ERR_BITSTREAM_READ;
    }
    if (cancelled(b)) {
        free(data);
        return PINNACLE_ERR_CANCELLED;
    }
    /* a fresh FPGA / FW3226 after our firmware took over (a vendor driver may have left a GUID in the
     * FW3226 that only a power loss clears, handoff-2026-12-18 section 3.7) */
    if (b->power_cycle_first && b->loaded_fw && b->mode == PINNACLE_MODE_NONE && pinnacle_fx2fw_has_power(&b->fw)) {
        pinnacle_progress(dev, "Resetting the FPGA (power cycle)", -1);
        pinnacle_fx2fw_err_t pe = pinnacle_fx2fw_power_cycle(&b->fw, 0, NULL);
        if (pe != PINNACLE_FX2FW_OK)
            pin_logf(PIN_LOG_WARN, "bringup: power cycle failed (%s); loading anyway\n", pinnacle_fx2fw_strerror(pe));
    }
    b->mode = PINNACLE_MODE_NONE;
    b->image = NULL;
    pinnacle_fx2fw_fpga_t st;
    memset(&st, 0, sizeof(st));
    pin_logf(PIN_LOG_INFO, "bringup: loading %s (%s, IFCLK %u MHz, PRST# %s)\n", e->name, path,
             e->ifclk_mhz ? e->ifclk_mhz : 30, e->release_prst ? "released" : "held");
    pinnacle_fx2fw_err_t le = pinnacle_fx2fw_load_image(&b->fw, e->design, 0, data, (uint32_t)n, b->use_ep2, 50, 300,
                                                        load_progress, b, &st);
    free(data);
    if (le != PINNACLE_FX2FW_OK) {
        msg(b, "loading the FPGA image %s failed: %s (state %u, nSTATUS %u, CONF_DONE %u)", e->name,
            le == PINNACLE_FX2FW_ERR_STATUS ? pinnacle_fx2fw_status_name(b->fw.last_status)
                                            : pinnacle_fx2fw_strerror(le),
            st.state, st.nstatus, st.conf_done);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    if (pinnacle_bringup_reg_read(b, 0x00, b->ident, 4) != 0 || b->ident[0] != IMG_MAGIC ||
        b->ident[1] != (e->design & 0xff)) {
        msg(b, "the FPGA image %s was loaded but does not answer as design %u (registers %02x %02x)", e->name,
            e->design, b->ident[0], b->ident[1]);
        return PINNACLE_ERR_USB_TRANSFER;
    }
    b->mode = mode;
    b->image = e;
    pin_logf(PIN_LOG_INFO, "bringup: %s runs (format %u, HDL revision %u)\n", e->name, b->ident[2], b->ident[3]);
    return PINNACLE_OK;
}
