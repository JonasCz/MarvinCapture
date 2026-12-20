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

/* Developer tool only: the vendor FX2 firmware back without a replug (MarvinFpgaTool fx2-restore-vendor,
 * pinnacle_fx2fw_restore.h). */

#include "pinnacle_fx2fw_restore.h"
#include "pin_log.h"
#include "fx2fw_proto.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void pinnacle_fx2fw_restore_defaults(pinnacle_fx2fw_restore_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->vendor_wait_ms = 150;
}

static pinnacle_fx2fw_err_t rfail(pinnacle_fx2fw_restore_report_t *r, pinnacle_fx2fw_err_t e, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
    va_end(ap);
    pin_logf(PIN_LOG_ERROR, "fx2fw: restore-vendor: %s\n", r->msg);
    return e;
}

pinnacle_fx2fw_err_t pinnacle_fx2fw_restore_vendor(pinnacle_fx2fw_t *c, pinnacle_fx2ram_t *ram,
                                                   const pinnacle_fx2ram_image_t *vendor,
                                                   const pinnacle_fx2fw_restore_opts_t *o,
                                                   pinnacle_fx2fw_restore_report_t *rep)
{
    pinnacle_fx2fw_restore_report_t dummy;
    pinnacle_fx2fw_restore_opts_t defaults;
    if (!rep)
        rep = &dummy;
    memset(rep, 0, sizeof(*rep));
    if (!o) {
        pinnacle_fx2fw_restore_defaults(&defaults);
        o = &defaults;
    }
    if (!c || !ram || !vendor)
        return rfail(rep, PINNACLE_FX2FW_ERR_ARG, "missing argument");
    /* the image: a vendor C2 EEPROM image for exactly this unit's PID (its descriptors carry the
     * PID; a 500 image on a 510 would enumerate as a 500): checked before anything is sent */
    if (!vendor->is_c2 || !vendor->has_cpucs || !vendor->used[0] || vendor->mem[0] != 0x02)
        return rfail(rep, PINNACLE_FX2FW_ERR_IMAGE, "not a C2 EEPROM image with code at 0000; nothing sent");
    if (vendor->pid != o->pid)
        return rfail(rep, PINNACLE_FX2FW_ERR_MODEL, "the image is for PID %04x, the unit is %04x; nothing sent",
                     vendor->pid, o->pid);

    /* 1: who runs now */
    pinnacle_fx2fw_drain(c, 20, 8);
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(c, o->vendor_wait_ms, &rep->probe);
    if (e == PINNACLE_FX2FW_OK) {
        rep->ours_before = 1;
    } else if (e == PINNACLE_FX2FW_ERR_PROTO && rep->probe.ours_other) {
        rep->ours_before = rep->ours_other = 1;   /* another build of ours: not spoken to */
        pin_logf(PIN_LOG_WARN, "fx2fw: restore-vendor: another build of our firmware runs (%u.%u): no POWER_DOWN "
                 "first (the vendor's start-up switches the power off itself)\n", rep->probe.fw_major,
                 rep->probe.fw_minor);
    } else if (e == PINNACLE_FX2FW_ERR_VENDOR) {
        rep->vendor_before = 1;
    } else if (!o->force) {
        return rfail(rep, e == PINNACLE_FX2FW_ERR_PROTO ? e : PINNACLE_FX2FW_ERR_TIMEOUT,
                     "no firmware answers the f8 probe (%s); nothing done (force to write the vendor image anyway)",
                     pinnacle_fx2fw_strerror(e));
    }

    /* 2: ours: the board's state as from cold before the CPU stops. POWER_DOWN = the vendor
     * `0c 00` (outputs safe, IFCLK off, the rail off: FPGA cleared, analog chips unpowered);
     * I2CTL as the EEPROM boot loader leaves it (C2 config bit 0 = 400 kHz), because the vendor
     * firmware never writes it. */
    if (rep->ours_before && !rep->ours_other) {
        if (pinnacle_fx2fw_has_power(c)) {
            e = pinnacle_fx2fw_power_down(c, &rep->power);
            if (e) {
                if (e == PINNACLE_FX2FW_ERR_STATUS && c->last_status == FX2FW_ST_STATE)
                    return rfail(rep, e, "our firmware refused POWER_DOWN (a streaming alt or an FPGA load is "
                                 "active): select alt 0 / abort the load first; nothing written");
                return rfail(rep, e, "POWER_DOWN failed (%s); nothing written", pinnacle_fx2fw_strerror(e));
            }
            rep->powered_down = 1;
        }
        if (c->features >= 0 && (c->features & FX2FW_FEAT_I2C)) {
            uint8_t i2ctl = 0;
            if (pinnacle_fx2fw_i2c_speed(c, vendor->config & 0x01, &i2ctl) == PINNACLE_FX2FW_OK)
                rep->i2ctl_set = 1;
            else
                pin_logf(PIN_LOG_WARN, "fx2fw: restore-vendor: I2C speed not set (I2CTL stays as ours left it)\n");
        }
    }

    /* 3: hold, the vendor's C2 records, read back, release (pinnacle_fx2ram_load: a failed write or
     * read-back leaves the 8051 held). The caller follows the re-enumeration (the vendor's start-up
     * re-enumerates by itself) and probes f8 on the new handle. */
    pinnacle_fx2ram_err_t le = pinnacle_fx2ram_load(ram, vendor, -1, &rep->load);
    if (le != PINNACLE_FX2RAM_OK) {
        if (ram->held)
            return rfail(rep, PINNACLE_FX2FW_ERR_LOAD, "writing the vendor image failed (%s): the 8051 stays held. "
                         "Replug the unit (the vendor firmware boots from its EEPROM).", pinnacle_fx2ram_strerror(le));
        if (!rep->load.released)
            return rfail(rep, PINNACLE_FX2FW_ERR_LOAD, "the CPU could not be held (%s); nothing written%s",
                         pinnacle_fx2ram_strerror(le), rep->powered_down ? " (the power is off: fw-power up)" : "");
        return rfail(rep, PINNACLE_FX2FW_ERR_LOAD, "the vendor image was released, but %s", pinnacle_fx2ram_strerror(le));
    }
    c->board = PINNACLE_FX2FW_BOARD_UNKNOWN;
    c->variant = -1;
    c->features = -1;
    c->power = -1;
    c->ifc_known = c->ports_known = 0;
    return PINNACLE_FX2FW_OK;
}
