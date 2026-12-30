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

#include "marvin_hw_bringup.h"
#include "marvin_hw_fx2ram.h"
#include "p1394_transport_i2c_fx2fw.h"
#include "p1394_transport.h"
#include "p1394_transport_tunnel.h"
#include "fx2fw_proto.h"
#include "marvin_fs.h"
#include "marvin_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FPGA_I2C 0xf0
#define IMG_MAGIC 0x4D
#define IMAGE_MAX (4u << 20)

static void msg(marvin_hw_bringup_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b->msg, sizeof(b->msg), fmt, ap);
    va_end(ap);
    marvin_logf(MARVIN_LOG_WARN, "bringup: %s\n", b->msg);
}

static int cancelled(const marvin_hw_bringup_t *b)
{
    return b->dev && b->dev->cancel && *b->dev->cancel;
}

void marvin_hw_bringup_init(marvin_hw_bringup_t *b, marvin_hw_device_t *dev, marvin_hw_lock_t *lock)
{
    memset(b, 0, sizeof(*b));
    b->dev = dev;
    b->lock = lock;
    b->guid_check = 1;
    b->guid_result = -1;
    b->mode = MARVIN_HW_MODE_NONE;
}

static int board_of(const marvin_hw_device_t *dev)
{
    return marvin_hw_fx2fw_board_for_model(dev->model);
}

unsigned marvin_hw_bringup_i2c_khz(const marvin_hw_model_t *m)
{
    /* The I2C bus speed per board. Every device on the buses is a 400 kHz part: SAA7113, ADV717x, the
     * FPGA slave, the 500/510/700/710 boot EEPROM 24LC64 (its loader sets 400 kHz itself: C2 config
     * 0x41) and the MovieBox Deluxe's ID EEPROM at 0xa0, an ST M24C01-W (part marking "ST 24C01W6",
     * DS9398: VCC 2.5-5.5 V, 400 kHz over the whole range, VIH 0.7 VCC, WC write-control pin; it holds
     * the C2 VID/PID header and the GUID). Owner's measurement 2026-12-19: the EEPROM runs at 3.3 V
     * with 2.7 kOhm pull-ups, so a high (3.3 V) is above VIH (2.31 V) and the rise time stays under
     * the 300 ns limit up to ~130 pF of bus capacitance (docs/reference/fx2-firmware.md#i2c-speed). Review B1's
     * 100 kHz rule for the Deluxe is therefore lifted; the fallback is the setting [USB]
     * deluxe_i2c_khz=100 (marvin_hw_bringup_t.deluxe_i2c_khz). */
    (void)m;
    return 400;
}

unsigned marvin_hw_bringup_i2c_khz_opt(const marvin_hw_model_t *m, unsigned deluxe_khz)
{
    if (m && m->fx2_board == MARVIN_HW_MODEL_FX2_DELUXE && (deluxe_khz == 100 || deluxe_khz == 400))
        return deluxe_khz;
    return marvin_hw_bringup_i2c_khz(m);
}

/* The bus speed of the policy above (with the Deluxe override), set and read back, before any I2C
 * transfer of this open (fw 0.7 starts at 400 kHz on every board: I2C_START_400K). 0, or -1 with b->msg. */
static int set_i2c_speed(marvin_hw_bringup_t *b)
{
    unsigned khz = marvin_hw_bringup_i2c_khz_opt(b->dev->model, b->deluxe_i2c_khz);
    int fast = khz >= 400;
    uint8_t i2ctl = 0xff;
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_i2c_speed(&b->fw, fast, &i2ctl);
    if (e != MARVIN_HW_FX2FW_OK || (i2ctl & 0x01) != (fast ? 0x01 : 0x00)) {
        msg(b, "the I2C bus could not be set to %u kHz (%s, I2CTL %02x)", khz,
            e ? marvin_hw_fx2fw_strerror(e) : "read back differs", i2ctl);
        return -1;
    }
    b->i2c_khz = khz;
    marvin_logf(MARVIN_LOG_INFO, "bringup: I2C %u kHz (I2CTL %02x, %s%s)\n", khz, i2ctl, b->dev->model->name,
                khz != marvin_hw_bringup_i2c_khz(b->dev->model) ? ", settings override" : "");
    return 0;
}

/* Our firmware answers already: PROBE (+ PA3 high). */
static marvin_hw_fx2fw_err_t try_open(marvin_hw_bringup_t *b, unsigned vendor_wait_ms)
{
    marvin_hw_fx2fw_attach(&b->fw, b->dev);
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_open(&b->fw, vendor_wait_ms, &b->probe);
    if (e == MARVIN_HW_FX2FW_OK && b->probe.board != board_of(b->dev)) {
        msg(b, "our firmware answers but reports the %s board on a %s", b->probe.board ? "Deluxe" : "500/700",
            b->dev->model ? b->dev->model->name : "unit");
        return MARVIN_HW_FX2FW_ERR_MODEL;
    }
    if (e == MARVIN_HW_FX2FW_OK && b->probe.variant != MARVIN_HW_FX2FW_FULL) {
        /* the minimal build (no FPGA loader, no ports): a MarvinFpgaTool session left it; load the full one */
        return MARVIN_HW_FX2FW_ERR_PROTO;
    }
    return e;
}

marvin_hw_status_t marvin_hw_bringup_open(marvin_hw_bringup_t *b)
{
    marvin_hw_device_t *dev = b->dev;
    b->msg[0] = 0;
    b->open = b->loaded_fw = b->vendor_before = b->reenumerated = 0;
    b->mode = MARVIN_HW_MODE_NONE;
    b->image = NULL;
    if (!dev || !dev->handle || !dev->model) {
        msg(b, "no device");
        return MARVIN_HW_ERR_NOT_FOUND;
    }
    int board = board_of(dev);
    marvin_hw_progress(dev, "Talking to the USB controller", -1);

    /* the firmware this build carries, and its identity (stamped into the INFO block at the load) */
    const marvin_hw_fx2fw_blob_t *blob = marvin_hw_fx2fw_embedded(board, MARVIN_HW_FX2FW_FULL);
    if (!blob) {
        msg(b, "this build has no FX2 firmware for the %s (scripts/fx2fw-embed.sh)", dev->model->name);
        return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
    }
    uint16_t code_end = board == MARVIN_HW_FX2FW_BOARD_DELUXE ? MARVIN_HW_FX2RAM_CODE_END_FX2
                                                              : MARVIN_HW_FX2RAM_CODE_END_LP;
    marvin_hw_fx2ram_image_t *img = marvin_hw_fx2ram_image_new();
    if (!img || marvin_hw_fx2fw_image_from_blob(blob, code_end, img) != MARVIN_HW_FX2FW_OK) {
        free(img);
        msg(b, "the embedded FX2 firmware %s does not fit this unit", blob->name);
        return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
    }
    uint8_t image_id[MARVIN_HW_FX2FW_IMAGE_ID_LEN];
    marvin_hw_fx2fw_image_id(img, image_id);

    /* 1. our firmware may run already (an earlier session since the plug-in); it is kept only when it
     * is exactly this build's (the image id in its INFO block), else ours is loaded over it */
    marvin_hw_fx2fw_err_t e = try_open(b, 150);
    int reload = 0;
    if (e == MARVIN_HW_FX2FW_OK) {
        uint8_t info[FX2FW_INFO_LEN];
        if (marvin_hw_fx2fw_info(&b->fw, info) == MARVIN_HW_FX2FW_OK && marvin_hw_fx2fw_info_has_image_id(info, image_id)) {
            b->open = 1;
            marvin_logf(MARVIN_LOG_INFO, "bringup: our FX2 firmware %u.%u (protocol %u.%u) already runs\n",
                        b->probe.fw_major, b->probe.fw_minor, b->probe.proto_major, b->probe.proto_minor);
        } else {
            reload = 1;
            marvin_logf(MARVIN_LOG_INFO, "bringup: our FX2 firmware %u.%u runs but is not this build's %s (image id "
                        "differs): loading it over\n", b->probe.fw_major, b->probe.fw_minor, blob->name);
        }
    } else if (e == MARVIN_HW_FX2FW_ERR_PROTO) {
        /* a build of ours this host does not speak, or the minimal build: load over it */
        reload = 1;
    } else if (e == MARVIN_HW_FX2FW_ERR_MODEL) {
        /* ours, built for the other board: never loaded over (a wrong model table entry, or a unit
         * that is not what its PID says) */
        free(img);
        return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
    }
    if (cancelled(b)) {
        free(img);
        return MARVIN_HW_ERR_CANCELLED;
    }

    if (!b->open) {
        /* 2. load it into RAM (section 8 of docs/reference/fx2-firmware.md; the EEPROM is never written) */
        char id[96] = "";
        int old_addr = -1;
        if (marvin_hw_device_port(dev, id, sizeof(id), &old_addr) != 0)
            id[0] = 0;
        if (board == MARVIN_HW_FX2FW_BOARD_DELUXE && dev->from_fd) {
            free(img);
            msg(b, "the MovieBox Deluxe re-enumerates after its firmware is loaded, which a borrowed file "
                   "descriptor cannot follow");
            return MARVIN_HW_ERR_FD_REENUMERATE;
        }
        marvin_hw_fx2ram_t ram;
        if (marvin_hw_fx2ram_attach(&ram, dev, b->lock) != MARVIN_HW_FX2RAM_OK) {
            free(img);
            msg(b, "the unit cannot be used for the firmware load (no lock)");
            return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
        }
        marvin_hw_fx2fw_host_io_t hio;
        marvin_hw_fx2fw_host_io(&hio, dev);
        marvin_hw_fx2fw_takeover_opts_t to;
        marvin_hw_fx2fw_takeover_defaults(&to);
        to.board = board;
        to.image_board = blob->board;
        to.pid = dev->model->pid;
        /* the Deluxe's GUID is its ID EEPROM's, read after the bus speed is set (step 4) */
        to.read_guid = board != MARVIN_HW_FX2FW_BOARD_DELUXE;
        to.require_guid = 1;
        to.stamp_image_id = 1;
        to.want_alt = 0;
        to.reload = reload;
        to.no_vendor_ok = board == MARVIN_HW_FX2FW_BOARD_DELUXE;
        marvin_hw_progress(dev, "Loading the USB controller's firmware", -1);
        marvin_hw_fx2fw_takeover_report_t rep;
        marvin_hw_fx2fw_attach(&b->fw, dev);
        e = marvin_hw_fx2fw_takeover(&b->fw, &ram, &hio, img, &to, &rep);
        free(img);
        img = NULL;
        b->vendor_before = rep.vendor_before;
        if (e != MARVIN_HW_FX2FW_OK) {
            msg(b, "loading our FX2 firmware failed: %s%s%s", marvin_hw_fx2fw_strerror(e), rep.msg[0] ? ": " : "",
                rep.msg);
            return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
        }
        b->loaded_fw = 1;
        if (rep.reenumerating) {
            /* the Deluxe: off USB and back as our firmware (~1.5 s); follow it by its port path */
            if (!id[0]) {
                msg(b, "the unit re-enumerated and cannot be found again (no port path)");
                return MARVIN_HW_ERR_NOT_FOUND;
            }
            marvin_hw_progress(dev, "Waiting for the unit to come back", -1);
            marvin_hw_fx2ram_back_t back;
            marvin_hw_fx2ram_err_t be =
                marvin_hw_fx2ram_wait_back_dev(dev, id, old_addr, MARVIN_HW_FX2RAM_BACK_TIMEOUT_MS, &back);
            if (be != MARVIN_HW_FX2RAM_OK || !dev->handle) {
                msg(b, "the unit did not come back after its firmware was loaded (%s); replug it",
                    marvin_hw_fx2ram_strerror(be));
                return MARVIN_HW_ERR_NOT_FOUND;
            }
            b->reenumerated = 1;
        }
        if (cancelled(b))
            return MARVIN_HW_ERR_CANCELLED;
        /* 3. ours answers (PROBE, PA3 high) */
        e = MARVIN_HW_FX2FW_ERR_TIMEOUT;
        for (int t = 0; t < 10 && e != MARVIN_HW_FX2FW_OK; t++) {
            e = try_open(b, 50);
            if (e != MARVIN_HW_FX2FW_OK)
                marvin_hw_fx2fw_drain(&b->fw, 100, 4);
        }
        if (e != MARVIN_HW_FX2FW_OK) {
            msg(b, "our FX2 firmware was loaded but does not answer (%s); replug the unit",
                marvin_hw_fx2fw_strerror(e));
            return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
        }
        b->open = 1;
        marvin_logf(MARVIN_LOG_INFO, "bringup: our FX2 firmware %u.%u loaded (%s%s)\n", b->probe.fw_major,
                    b->probe.fw_minor, rep.vendor_before ? "the vendor firmware ran before" : "the unit was blank",
                    b->reenumerated ? ", re-enumerated" : ", no re-enumeration");
    }
    free(img);

    /* 3b. the bus speed of the board's policy, before any I2C transfer (the GUID read below is the
     * first one) */
    if (set_i2c_speed(b) != 0) {
        b->open = 0;
        return MARVIN_HW_ERR_NO_FX2_FIRMWARE;
    }

    /* 4. the GUID (INFO block; the Deluxe: its ID EEPROM through our I2C read). None: the open is
     * refused (owner 2026-12-19): a fallback would be the same on every such unit (two on one
     * FireWire bus clash), and the lock record / device list need the unit's own */
    uint32_t hi = 0, lo = 0;
    if (marvin_hw_read_guid(dev, &hi, &lo) != MARVIN_HW_OK || !dev->have_guid) {
        b->open = 0;
        if (board == MARVIN_HW_FX2FW_BOARD_DELUXE)
            msg(b, "%s; the unit is not opened without its own GUID (no mode works until the EEPROM reads). "
                   "Unplug the box, plug it in again and retry", dev->guid_why[0] ? dev->guid_why
                                                                         : "the MovieBox Deluxe's ID EEPROM could not be read");
        else
            msg(b, "the unit's GUID could not be read from our firmware%s%s; replug the unit",
                dev->guid_why[0] ? ": " : "", dev->guid_why);
        return MARVIN_HW_ERR_NOT_READY;
    }
    return MARVIN_HW_OK;
}

int marvin_hw_bringup_reg_read(marvin_hw_bringup_t *b, uint8_t reg, uint8_t *buf, unsigned n)
{
    if (!b->open || n == 0 || n > 60)
        return -1;
    return marvin_hw_fx2fw_i2c_read(&b->fw, FPGA_I2C, &reg, 1, buf, (int)n) == MARVIN_HW_FX2FW_OK ? 0 : -1;
}

int marvin_hw_bringup_reg_write(marvin_hw_bringup_t *b, uint8_t reg, const uint8_t *buf, unsigned n)
{
    if (!b->open || n > 60)
        return -1;
    uint8_t d[61];
    d[0] = reg;
    if (n)
        memcpy(d + 1, buf, n);
    int acked = 0;
    marvin_hw_fx2fw_err_t e = marvin_hw_fx2fw_i2c_write(&b->fw, FPGA_I2C, d, (int)n + 1, &acked);
    return e == MARVIN_HW_FX2FW_OK && acked == (int)n + 1 ? 0 : -1;
}

int marvin_hw_bringup_quiesce(marvin_hw_bringup_t *b)
{
    if (!b->open)
        return 0;
    return marvin_hw_fx2fw_raise_pa3(&b->fw) < 0 ? -1 : 0;
}

const char *marvin_hw_guid_result_name(marvin_hw_guid_result_t r)
{
    switch (r) {
    case MARVIN_HW_GUID_OURS: return "ours";
    case MARVIN_HW_GUID_OURS_AFTER_CYCLE: return "ours after a power cycle";
    case MARVIN_HW_GUID_REPLUG: return "another GUID held: replug";
    case MARVIN_HW_GUID_STILL_DIFFERS: return "another GUID still held after a power cycle";
    case MARVIN_HW_GUID_CHECK_FAILED: return "check failed";
    case MARVIN_HW_GUID_RELOAD_FAILED: return "power cycle / reload failed";
    }
    return "?";
}

static void gsay(char *m, size_t cap, const char *fmt, ...)
{
    if (!m || !cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, cap, fmt, ap);
    va_end(ap);
}

marvin_hw_guid_result_t marvin_hw_bringup_guid_verify(const marvin_hw_bringup_guid_ops_t *ops, int has_power,
                                                      uint32_t want_hi, uint32_t want_lo, const char *model_name,
                                                      uint32_t *held_hi, uint32_t *held_lo, char *m, size_t cap)
{
    uint32_t hh = 0, hl = 0;
    const char *name = model_name ? model_name : "unit";
    if (m && cap)
        m[0] = 0;
    int r = ops && ops->check ? ops->check(ops->user, &hh, &hl) : -1;
    marvin_hw_guid_result_t res;
    if (r < 0) {
        gsay(m, cap, "the GUID of the %s's FireWire chip could not be checked (PCI config 70/74)", name);
        res = MARVIN_HW_GUID_CHECK_FAILED;
    } else if (r == 0) {
        res = MARVIN_HW_GUID_OURS;
    } else if (!has_power) {
        gsay(m, cap, "the %s's FireWire chip keeps the GUID %08x %08x from a driver that ran since the box was "
             "powered (ours is %08x %08x; the chip takes it only once per power-up and this box cannot switch it "
             "off): unplug the box, plug it in again and retry", name, hh, hl, want_hi, want_lo);
        res = MARVIN_HW_GUID_REPLUG;
    } else if (!ops->power_cycle_reload || ops->power_cycle_reload(ops->user) != 0) {
        gsay(m, cap, "the %s's FireWire chip keeps the GUID %08x %08x (ours %08x %08x), and the power cycle that "
             "clears it failed; replug the unit", name, hh, hl, want_hi, want_lo);
        res = MARVIN_HW_GUID_RELOAD_FAILED;
    } else {
        r = ops->check(ops->user, &hh, &hl);
        if (r < 0) {
            gsay(m, cap, "the GUID of the %s's FireWire chip could not be checked after the power cycle", name);
            res = MARVIN_HW_GUID_CHECK_FAILED;
        } else if (r > 0) {
            gsay(m, cap, "the %s's FireWire chip still keeps the GUID %08x %08x after a power cycle (ours %08x %08x); "
                 "unplug the unit, plug it in again and retry", name, hh, hl, want_hi, want_lo);
            res = MARVIN_HW_GUID_STILL_DIFFERS;
        } else {
            res = MARVIN_HW_GUID_OURS_AFTER_CYCLE;
        }
    }
    if (held_hi)
        *held_hi = hh;
    if (held_lo)
        *held_lo = hl;
    return res;
}

static void load_progress(void *user, uint32_t done, uint32_t total)
{
    marvin_hw_bringup_t *b = user;
    marvin_hw_progress(b->dev, "Loading the FPGA image", total ? (int)((uint64_t)done * 100 / total) : -1);
}

static long read_file(const char *path, uint8_t **out)
{
    FILE *f = marvin_fs_fopen(path, "rb");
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

/* The image's bytes into the FPGA with its own IFCLK / PRST# policy, then registers 00-03 read back. */
static marvin_hw_status_t load_bytes(marvin_hw_bringup_t *b, const marvin_image_entry_t *e, const char *path,
                                     const uint8_t *data, long n)
{
    marvin_hw_fx2fw_fpga_t st;
    memset(&st, 0, sizeof(st));
    marvin_logf(MARVIN_LOG_INFO, "bringup: loading %s (%s, IFCLK %u MHz, PRST# %s)\n", e->name, path,
                e->ifclk_mhz ? e->ifclk_mhz : 30, e->release_prst ? "released" : "held");
    marvin_hw_fx2fw_err_t le = marvin_hw_fx2fw_load_image(&b->fw, e->design, 0, data, (uint32_t)n, b->use_ep2, 50, 300,
                                                          load_progress, b, &st);
    if (le != MARVIN_HW_FX2FW_OK) {
        msg(b, "loading the FPGA image %s failed: %s (state %u, nSTATUS %u, CONF_DONE %u)", e->name,
            le == MARVIN_HW_FX2FW_ERR_STATUS ? marvin_hw_fx2fw_status_name(b->fw.last_status)
                                            : marvin_hw_fx2fw_strerror(le),
            st.state, st.nstatus, st.conf_done);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    int rd = marvin_hw_bringup_reg_read(b, 0x00, b->ident, 4) == 0;
    char why[200];
    if (marvin_image_running_check(1, rd, b->ident, e->design, why, sizeof(why)) != MARVIN_RUNNING_OK) {
        msg(b, "the FPGA image %s was loaded, but its identity check failed: %s", e->name, why);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    return MARVIN_HW_OK;
}

/* the hardware side of marvin_hw_bringup_guid_verify */
typedef struct {
    marvin_hw_bringup_t *b;
    const marvin_image_entry_t *e;
    const char *path;
    const uint8_t *data;
    long n;
    int alt;                    /* the mode's streaming alt (marvin_hw_mode_row_t.stream_alt) */
} guid_ctx_t;

static int set_alt(marvin_hw_bringup_t *b, int alt)
{
    int rc = libusb_set_interface_alt_setting(b->dev->handle, MARVIN_HW_INTERFACE_NUM, alt);
    if (rc)
        marvin_logf(MARVIN_LOG_WARN, "bringup: SET_INTERFACE %d: %s\n", alt, libusb_error_name(rc));
    return rc ? -1 : 0;
}

/* Review S1: the check runs in the state the link will run in: the mode's streaming alt (3 for dv,
 * 2 for dvout; on the Deluxe the firmware sets the mode lines PD5 / PD6 per alt, and alt 0 gives a
 * combination never used with the FireWire chip active), PA3 low (the dv / dvout PCI layer runs only
 * then: interlock ILOCK = 1). The tunnel's check waits (bounded) for the chip to answer config 00
 * after PRST#. Then PA3 high and alt 0 again (marvin_hw_fx2fw_open's state: a POWER cycle or an image
 * load needs alt 0; the link selects its alt itself later). */
static int guid_check_hw(void *user, uint32_t *held_hi, uint32_t *held_lo)
{
    guid_ctx_t *g = user;
    marvin_hw_bringup_t *b = g->b;
    if (set_alt(b, g->alt) != 0)
        return -1;
    int r = -1;
    if (marvin_hw_fx2fw_line(&b->fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == MARVIN_HW_FX2FW_OK) {
        p1394_tunnel_i2c_t bus;
        p1394_tunnel_i2c_io_t *tio = malloc(sizeof(*tio));   /* 75 KB: not on the stack */
        p1394_tunnel_io_t io;
        if (tio) {
            p1394_tunnel_i2c_fx2fw(&bus, &b->fw);
            p1394_tunnel_io_i2c(&io, tio, &bus);
            r = p1394_tunnel_guid_check(&io, NULL, b->guid_want_hi, b->guid_want_lo, held_hi, held_lo);
            free(tio);
        }
    }
    if (marvin_hw_fx2fw_raise_pa3(&b->fw) < 0)
        r = -1;
    if (set_alt(b, 0) != 0)
        r = -1;
    marvin_logf(MARVIN_LOG_INFO, "bringup: GUID check: want %08x %08x, held %08x %08x (%s)\n", b->guid_want_hi,
                b->guid_want_lo, *held_hi, *held_lo, r == 0 ? "ours" : r > 0 ? "another value" : "failed");
    return r;
}

static int guid_cycle_hw(void *user)
{
    guid_ctx_t *g = user;
    marvin_hw_bringup_t *b = g->b;
    marvin_hw_progress(b->dev, "Resetting the FireWire chip (power cycle)", -1);
    b->guid_power_cycles++;
    marvin_hw_fx2fw_err_t pe = marvin_hw_fx2fw_power_cycle(&b->fw, 0, NULL);
    if (pe != MARVIN_HW_FX2FW_OK) {
        marvin_logf(MARVIN_LOG_WARN, "bringup: power cycle failed (%s)\n", marvin_hw_fx2fw_strerror(pe));
        return -1;
    }
    return load_bytes(b, g->e, g->path, g->data, g->n) == MARVIN_HW_OK ? 0 : -1;
}

static marvin_hw_status_t guid_verify(marvin_hw_bringup_t *b, const marvin_image_entry_t *e, const char *path,
                                      const uint8_t *data, long n, int alt)
{
    marvin_hw_device_t *dev = b->dev;
    p1394_tunnel_guid(dev, &b->guid_want_hi, &b->guid_want_lo);
    guid_ctx_t g = { b, e, path, data, n, alt };
    marvin_hw_bringup_guid_ops_t ops = { guid_check_hw, guid_cycle_hw, &g };
    char m[sizeof(b->msg)];
    marvin_hw_guid_result_t r =
        marvin_hw_bringup_guid_verify(&ops, marvin_hw_fx2fw_has_power(&b->fw), b->guid_want_hi, b->guid_want_lo,
                                      dev->model ? dev->model->name : NULL, &b->guid_held_hi, &b->guid_held_lo, m,
                                      sizeof(m));
    b->guid_result = (int)r;
    marvin_logf(MARVIN_LOG_INFO, "bringup: GUID check %s (%s, %u power cycle(s))\n", marvin_hw_guid_result_name(r), e->name,
                b->guid_power_cycles);
    switch (r) {
    case MARVIN_HW_GUID_OURS:
    case MARVIN_HW_GUID_OURS_AFTER_CYCLE:
        return MARVIN_HW_OK;
    case MARVIN_HW_GUID_REPLUG:
    case MARVIN_HW_GUID_STILL_DIFFERS:
        msg(b, "%s", m);
        return MARVIN_HW_ERR_NOT_READY;
    default:
        if (!b->msg[0])
            msg(b, "%s", m);
        else
            marvin_logf(MARVIN_LOG_WARN, "bringup: %s\n", m);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
}

int marvin_hw_bringup_keep_running(const marvin_image_entry_t *loaded, const uint8_t *loaded_ident, int read_ok,
                                   const uint8_t *now, char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    if (!loaded) {
        if (why)
            snprintf(why, cap, "no image was loaded for this mode yet");
        return 0;
    }
    char r[200];
    if (marvin_image_running_check(-1, read_ok, now, loaded->design, r, sizeof(r)) != MARVIN_RUNNING_OK) {
        if (why)
            snprintf(why, cap, "%s (%s was loaded before)", r, loaded->name);
        return 0;
    }
    if (loaded_ident && (now[2] != loaded_ident[2] || now[3] != loaded_ident[3])) {
        if (why)
            snprintf(why, cap, "the running %s image has format %u, HDL revision %u, not %u / %u as %s after its "
                     "load: another image of the same design was loaded since", marvin_image_design_name(loaded->design)
                     ? marvin_image_design_name(loaded->design) : "FPGA", now[2], now[3], loaded_ident[2],
                     loaded_ident[3], loaded->name);
        return 0;
    }
    return 1;
}

int marvin_hw_bringup_keep_stamped(const marvin_image_entry_t *want, int stamp_valid, const uint8_t *stamp,
                                   int read_ok, const uint8_t *now, int ifclk_ok, char *why, size_t cap)
{
    uint8_t s[16];
    char r[200];
    if (why && cap)
        why[0] = 0;
    if (!want || marvin_image_stamp(want, s) != 0) {
        if (why)
            snprintf(why, cap, "the mode's image has no manifest hash");
        return 0;
    }
    if (!stamp_valid || !stamp) {
        if (why)
            snprintf(why, cap, "our firmware holds no stamp of a running image (none loaded since it started, "
                     "or reconfigured / powered since)");
        return 0;
    }
    if (memcmp(stamp, s, sizeof(s)) != 0) {
        if (why)
            snprintf(why, cap, "the running image's stamp %02x%02x%02x%02x... is not %s's %.8s...", stamp[0],
                     stamp[1], stamp[2], stamp[3], want->name, want->sha256);
        return 0;
    }
    if (marvin_image_running_check(-1, read_ok, now, want->design, r, sizeof(r)) != MARVIN_RUNNING_OK) {
        if (why)
            snprintf(why, cap, "%s (stamped as %s)", r, want->name);
        return 0;
    }
    if (!ifclk_ok) {
        if (why)
            snprintf(why, cap, "IFCLK is not %s's (%u MHz)", want->name, want->ifclk_mhz ? want->ifclk_mhz : 30);
        return 0;
    }
    return 1;
}

int marvin_hw_bringup_reset_seen(uint32_t up_before, uint32_t up_after, unsigned ifclk_mhz)
{
    uint32_t limit = (ifclk_mhz ? ifclk_mhz : 30) * 100000u;   /* 100 ms of IFCLK */
    return up_before >= limit && up_after < limit;
}

/* Registers 00-03 now. PA3 high (marvin_hw_bringup_quiesce) may hold the image's I2C block: read with it
 * low, then raise it again (the state the mode start expects). */
static int read_ident(marvin_hw_bringup_t *b, uint8_t now[4])
{
    int rd = marvin_hw_bringup_reg_read(b, 0x00, now, 4) == 0;
    uint8_t p[7];
    if (!rd && marvin_hw_fx2fw_port_read(&b->fw, p) == MARVIN_HW_FX2FW_OK && (p[2] & 0x08) && (p[0] & 0x08) &&
        marvin_hw_fx2fw_line(&b->fw, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == MARVIN_HW_FX2FW_OK) {
        rd = marvin_hw_bringup_reg_read(b, 0x00, now, 4) == 0;
        marvin_hw_fx2fw_raise_pa3(&b->fw);
    }
    return rd;
}

static int read_uptime(marvin_hw_bringup_t *b, uint32_t *up)
{
    uint8_t u[4];
    if (marvin_hw_bringup_reg_read(b, 0x14, u, 4) != 0)
        return -1;
    *up = (uint32_t)u[0] | (uint32_t)u[1] << 8 | (uint32_t)u[2] << 16 | (uint32_t)u[3] << 24;
    return 0;
}

/* A fresh bringup keeps the mode's image when an earlier one loaded it (marvin_hw_bringup_ensure): 1 =
 * kept (soft-reset, b->mode / image / ident set), 0 = load it (the reason logged). */
static int marvin_hw_bringup_adopt(marvin_hw_bringup_t *b, marvin_hw_mode_t mode)
{
    marvin_hw_device_t *dev = b->dev;
    const marvin_image_entry_t *e = marvin_hw_mode_image(dev ? dev->model : NULL, mode, NULL, 0);
    if (!e)
        return 0;
    uint8_t stamp[MARVIN_HW_FX2FW_STAMP_LEN];
    int valid = 0;
    if (marvin_hw_fx2fw_fpga_stamp(&b->fw, NULL, &valid, stamp) != MARVIN_HW_FX2FW_OK) {
        marvin_logf(MARVIN_LOG_INFO, "bringup: %s: loading %s\n", b->fw.last_status == FX2FW_ST_NOT_BUILT
                    ? "this firmware keeps no FPGA stamp (the Deluxe build: no code space)"
                    : "the FPGA stamp could not be read", e->name);
        return 0;
    }
    if (!valid) {
        /* the usual case after a plug-in: say it once, quietly */
        marvin_logf(MARVIN_LOG_INFO, "bringup: no stamped FPGA image runs: loading %s\n", e->name);
        return 0;
    }
    marvin_hw_progress(dev, "Checking the running FPGA image", -1);
    uint8_t now[4] = { 0 };
    int rd = read_ident(b, now);
    int rel = 0;
    int sel = marvin_hw_fx2fw_image_clock(e, e->design, &rel);
    uint8_t ifc = b->fw.ifc_known ? b->fw.ifc : b->probe.ifconfig;
    /* IFCONFIG as the load leaves it (0xA3 | 48 MHz 0x40 | inverted 0x10; marvin_hw_fx2fw_fpga_begin) */
    uint8_t want_ifc = (uint8_t)(0xA0 | ((sel & FX2FW_IFCLK_48MHZ) ? 0x40 : 0) |
                                 ((sel & FX2FW_IFCLK_INVERT) ? 0x10 : 0));
    char why[320];
    if (!marvin_hw_bringup_keep_stamped(e, valid, stamp, rd, now, (ifc & 0xF0) == want_ifc, why, sizeof(why))) {
        marvin_logf(MARVIN_LOG_INFO, "bringup: %s: loading %s\n", why, e->name);
        return 0;
    }
    /* alt 0 (as before a load), the FW3226 into reset (a load holds it during the bitstream), then the
     * image's power-on reset again: registers, counters, FIFOs and state machines as after a load */
    uint32_t up0 = 0, up1 = 0;
    const uint8_t sr = MARVIN_HW_FPGA_SOFT_RESET;
    if (set_alt(b, 0) != 0 || read_uptime(b, &up0) != 0 ||
        marvin_hw_fx2fw_line(&b->fw, FX2FW_LINE_PRST, FX2FW_LEVEL_LOW, NULL) != MARVIN_HW_FX2FW_OK ||
        marvin_hw_bringup_reg_write(b, 0x09, &sr, 1) != 0) {
        marvin_logf(MARVIN_LOG_WARN, "bringup: the soft reset of %s could not be sent: loading it\n", e->name);
        return 0;
    }
    p1394_sleep_ms(2);   /* the STOP, then 16 IFCLK of reset: microseconds */
    if (read_uptime(b, &up1) != 0 || !marvin_hw_bringup_reset_seen(up0, up1, e->ifclk_mhz)) {
        marvin_logf(MARVIN_LOG_INFO, "bringup: %s did not show its soft reset (uptime %u -> %u): loading it\n", e->name,
                    up0, up1);
        return 0;
    }
    if (rel && marvin_hw_fx2fw_line(&b->fw, FX2FW_LINE_PRST, FX2FW_LEVEL_HIGH, NULL) != MARVIN_HW_FX2FW_OK) {
        marvin_logf(MARVIN_LOG_WARN, "bringup: PRST# could not be released after the soft reset: loading %s\n", e->name);
        return 0;
    }
    if (marvin_hw_bringup_reg_read(b, 0x00, b->ident, 4) != 0 ||
        marvin_image_running_check(1, 1, b->ident, e->design, why, sizeof(why)) != MARVIN_RUNNING_OK) {
        marvin_logf(MARVIN_LOG_WARN, "bringup: %s after its soft reset: loading it\n", why);
        return 0;
    }
    const marvin_hw_mode_row_t *row = marvin_hw_mode_row(mode);
    if (row && row->fw1394 && b->guid_check) {
        /* our GUID must be held (no power cycle here: a mismatch goes through the load, which has it) */
        guid_ctx_t g = { b, e, NULL, NULL, 0, row->stream_alt };
        p1394_tunnel_guid(dev, &b->guid_want_hi, &b->guid_want_lo);
        if (guid_check_hw(&g, &b->guid_held_hi, &b->guid_held_lo) != 0) {
            marvin_logf(MARVIN_LOG_INFO, "bringup: the FireWire chip does not hold our GUID: loading %s\n", e->name);
            return 0;
        }
        b->guid_result = MARVIN_HW_GUID_OURS;
    }
    b->mode = mode;
    b->image = e;
    b->msg[0] = 0;
    marvin_logf(MARVIN_LOG_INFO, "bringup: %s runs already (stamped, format %u, HDL revision %u): kept, soft-reset, "
                "not loaded again\n", e->name, b->ident[2], b->ident[3]);
    return 1;
}

marvin_hw_status_t marvin_hw_bringup_ensure(marvin_hw_bringup_t *b, marvin_hw_mode_t mode, const char *const *dirs,
                                            unsigned ndirs, const char *source_dir)
{
    if (b->open && b->mode != MARVIN_HW_MODE_NONE) {
        uint8_t now[4] = { 0 };
        int rd = read_ident(b, now);
        char why[320];
        if (b->mode == mode &&
            marvin_hw_bringup_keep_running(b->image, b->ident, rd, now, why, sizeof(why))) {
            marvin_logf(MARVIN_LOG_DEBUG, "bringup: %s runs already (registers 00-03 %02x %02x %02x %02x)\n",
                        b->image->name, now[0], now[1], now[2], now[3]);
            b->msg[0] = 0;
            return MARVIN_HW_OK;
        }
        const marvin_image_entry_t *e = marvin_hw_mode_image(b->dev ? b->dev->model : NULL, mode, NULL, 0);
        if (b->mode != mode) {
            char found[48];
            if (rd && now[0] == IMG_MAGIC)
                marvin_image_design_text(now[1], found, sizeof(found));
            else
                snprintf(found, sizeof(found), "%s", b->image ? b->image->name : "?");
            snprintf(why, sizeof(why), "the running image is %s (mode %s)", found, marvin_hw_mode_name(b->mode));
        }
        marvin_logf(MARVIN_LOG_INFO, "bringup: %s; mode %s needs %s: loading it\n", why, marvin_hw_mode_name(mode),
                    e ? e->name : "its image");
    } else if (b->open && marvin_hw_bringup_adopt(b, mode)) {
        return MARVIN_HW_OK;
    }
    return marvin_hw_bringup_load(b, mode, dirs, ndirs, source_dir);
}

marvin_hw_status_t marvin_hw_bringup_load(marvin_hw_bringup_t *b, marvin_hw_mode_t mode, const char *const *dirs,
                                          unsigned ndirs, const char *source_dir)
{
    marvin_hw_device_t *dev = b->dev;
    b->msg[0] = 0;
    if (!b->open) {
        msg(b, "our FX2 firmware does not run (marvin_hw_bringup_open first)");
        return MARVIN_HW_ERR_NOT_READY;
    }
    char why[200];
    const marvin_image_entry_t *e = marvin_hw_mode_image(dev->model, mode, why, sizeof(why));
    if (!e) {
        msg(b, "%s", why);
        return MARVIN_HW_ERR_BITSTREAM_READ;
    }
    char path[1024];
    if (marvin_hw_mode_find_file(e, dirs, ndirs, source_dir, path, sizeof(path)) != 0) {
        const char *base = strrchr(e->file, '/');
        msg(b, "the FPGA image %s (%s) was not found next to the program (firmware/) or in the image folder set",
            e->name, base ? base + 1 : e->file);
        return MARVIN_HW_ERR_BITSTREAM_READ;
    }
    uint8_t *data = NULL;
    long n = read_file(path, &data);
    if (n < 0) {
        msg(b, "the FPGA image %s cannot be read", path);
        return MARVIN_HW_ERR_BITSTREAM_READ;
    }
    const marvin_image_entry_t *match = NULL;
    char vwhy[600];
    if (marvin_image_verify(path, e->design, data, (size_t)n, &match, vwhy, sizeof(vwhy)) != MARVIN_IMAGE_OK ||
        !match || strcmp(match->name, e->name) != 0) {
        free(data);
        msg(b, "%s", match && strcmp(match->name, e->name) ? "the file is another of our images" : vwhy);
        return MARVIN_HW_ERR_BITSTREAM_READ;
    }
    if (cancelled(b)) {
        free(data);
        return MARVIN_HW_ERR_CANCELLED;
    }
    /* The firmware's FPGA_BEGIN answers STATE outside alt 0 (the streaming alts hand EP2 / EP6 to the
     * slave FIFO, and the FPGA is about to be reset under them). A stream that ran on the image before
     * (the session switching acap -> araw for the software decoder) leaves its alt selected: back to
     * alt 0 first. Its transfers are gone by now (the source was closed before a load). */
    if (set_alt(b, 0) != 0) {
        free(data);
        msg(b, "the unit did not go back to its idle USB setting before the FPGA image %s", e->name);
        return MARVIN_HW_ERR_USB_TRANSFER;
    }
    /* no power cycle here (owner 2026-12-19): the GUID check below does one only on a mismatch */
    b->mode = MARVIN_HW_MODE_NONE;
    b->image = NULL;
    marvin_hw_status_t st = load_bytes(b, e, path, data, n);
    if (st == MARVIN_HW_OK) {
        const marvin_hw_mode_row_t *row = marvin_hw_mode_row(mode);
        if (row && row->fw1394 && b->guid_check)
            st = guid_verify(b, e, path, data, n, row->stream_alt);
    }
    free(data);
    if (st != MARVIN_HW_OK)
        return st;
    b->mode = mode;
    b->image = e;
    /* the stamp a later bringup keeps it by (marvin_hw_bringup_adopt); failing it only costs a reload */
    uint8_t stamp[MARVIN_HW_FX2FW_STAMP_LEN];
    if ((marvin_image_stamp(e, stamp) != 0 || marvin_hw_fx2fw_fpga_stamp(&b->fw, stamp, NULL, NULL) != MARVIN_HW_FX2FW_OK) &&
        b->fw.last_status != FX2FW_ST_NOT_BUILT)
        marvin_logf(MARVIN_LOG_WARN, "bringup: the FPGA stamp of %s could not be set (it is loaded again next time)\n",
                    e->name);
    marvin_logf(MARVIN_LOG_INFO, "bringup: %s runs (format %u, HDL revision %u)\n", e->name, b->ident[2], b->ident[3]);
    return MARVIN_HW_OK;
}
