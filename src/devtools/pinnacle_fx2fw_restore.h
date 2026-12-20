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

#ifndef PINNACLE_FX2FW_RESTORE_H
#define PINNACLE_FX2FW_RESTORE_H

#include "pinnacle_fx2fw.h"
#include "pinnacle_fx2ram.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Brings the vendor firmware back without a replug (MarvinFpgaTool fx2-restore-vendor;
 * fx2-own-firmware.md section 17). vendor: the unit's own EEPROM C2 image
 * (pinnacle_fx2ram_eeprom_name by PID, parsed with pinnacle_fx2ram_parse_c2); its PID must be
 * o->pid (else ERR_MODEL, nothing sent). Steps: drain + PROBE; if our firmware (this protocol)
 * runs: POWER_DOWN (rail off, FPGA cleared, as a cold box; refused while streaming / loading:
 * nothing written) and I2C speed as the EEPROM boot loader sets it (C2 config bit 0); then
 * pinnacle_fx2ram_load of the C2 records (hold, write, read back, release; a failed write or
 * read-back leaves the 8051 held: replug). Another build of ours (PROBE ours_other) is not spoken
 * to; the vendor firmware is simply restarted; nothing answering is refused unless o->force.
 * Returns after CPUCS = 0: the vendor's start-up then re-enumerates by itself, so the caller
 * follows it (pinnacle_fx2ram_wait_back_dev) and probes f8 on the new handle; ram's version
 * callback should be NULL (the old handle dies). c's cached state is cleared on success. */
typedef struct {
    uint16_t pid;              /* the unit's PID (must equal the image's) */
    int force;                 /* 1: write the image even if nothing answers the probe */
    unsigned vendor_wait_ms;   /* default 150 */
} pinnacle_fx2fw_restore_opts_t;

void pinnacle_fx2fw_restore_defaults(pinnacle_fx2fw_restore_opts_t *o);

typedef struct {
    int ours_before, ours_other, vendor_before;
    pinnacle_fx2fw_probe_t probe;  /* the probe before */
    int powered_down;              /* our POWER_DOWN ran (power state in power) */
    pinnacle_fx2fw_power_t power;
    int i2ctl_set;                 /* I2CTL set to the boot loader's value */
    pinnacle_fx2ram_report_t load; /* load.released: CPUCS = 0 written, the vendor firmware runs */
    char msg[320];                 /* one line on failure ("" on success) */
} pinnacle_fx2fw_restore_report_t;

pinnacle_fx2fw_err_t pinnacle_fx2fw_restore_vendor(pinnacle_fx2fw_t *c, pinnacle_fx2ram_t *ram,
                                                   const pinnacle_fx2ram_image_t *vendor,
                                                   const pinnacle_fx2fw_restore_opts_t *o,
                                                   pinnacle_fx2fw_restore_report_t *rep);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_FX2FW_RESTORE_H */
