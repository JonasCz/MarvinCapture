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
 * The normal open path: our own FX2 firmware and our own FPGA images, no vendor fallback (owner,
 * 2026-12-19; docs/handoff/app-integration.md). What MarvinFpgaTool proved on hardware
 * (fw-load, fw-power, fw-fpga-load) as one core module the session engine and the CLI use:
 *
 *   pinnacle_bringup_open   our firmware answers on EP1: if it already runs, nothing is loaded;
 *                           else it is loaded into the FX2's RAM (the boot EEPROM is never
 *                           written): 500/510/700/710 without re-enumeration (the handle stays
 *                           valid, the GUID read with the vendor firmware first and stashed in
 *                           the image), the Deluxe (boots blank) by RAM load + re-enumeration,
 *                           followed on its port path. Every open raises PA3 (the FPGA's I2C
 *                           block held, our images' outputs cleared: pinnacle_fx2fw_open).
 *                           A firmware of ours that already runs is kept only when its INFO
 *                           block carries this build's image id (pinnacle_fx2fw_image_id),
 *                           else ours is loaded over it. Then the I2C bus speed of the model
 *                           (pinnacle_bringup_i2c_khz) is set and read back before any I2C
 *                           transfer, then the GUID is read.
 *   pinnacle_bringup_load   the mode's image (pinnacle_mode.h) from the image directories,
 *                           checked against the hash manifest (refused otherwise), loaded with
 *                           its own IFCLK / PRST# policy (pinnacle_fx2fw_load_image: power on
 *                           first, PRST# held, IFCLK switched while nCONFIG is low, PRST#
 *                           released only for dv at 30 MHz), then the image's identity
 *                           registers read back (magic 4D, design id).
 *
 * The firmware is chosen by the model (pinnacle_model_t.fx2_board), the full build of it.
 */

#ifndef PINNACLE_BRINGUP_H
#define PINNACLE_BRINGUP_H

#include "pinnacle_device.h"
#include "pinnacle_fx2fw.h"
#include "pinnacle_lock.h"
#include "pinnacle_mode.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    pinnacle_device_t *dev;
    pinnacle_lock_t *lock;          /* the caller's lock of the unit (the RAM load needs it) */
    pinnacle_fx2fw_t fw;            /* the EP1 client of our firmware, attached to dev */
    pinnacle_fx2fw_probe_t probe;   /* our firmware's PROBE after the open */
    int open;                       /* our firmware answers */
    int loaded_fw;                  /* this open loaded it (0: it already ran) */
    int vendor_before;              /* the vendor firmware ran before (500/510/700/710) */
    int reenumerated;               /* the Deluxe: the unit was followed to its new handle */
    unsigned i2c_khz;               /* the I2C bus speed set at the open (pinnacle_bringup_i2c_khz) */
    /* the FPGA */
    pinnacle_mode_t mode;           /* whose image runs now (NONE: none loaded by us) */
    const pin_image_entry_t *image; /* its manifest entry */
    uint8_t ident[4];               /* registers 00-03 of the image after the load */
    /* options (pinnacle_bringup_init sets the defaults) */
    int power_cycle_first;          /* 1 (default): a POWER cycle before the first image load of an
                                     * open that loaded our firmware (the FW3226 then forgets a GUID a
                                     * vendor driver wrote, and the FPGA starts clean); boards without
                                     * the POWER op (the Deluxe) skip it */
    int use_ep2;                    /* 1: the bitstream over EP 0x02 (alt 0) instead of EP1 (default 0,
                                     * the path every hardware run used) */
    char msg[320];                  /* why the last call failed, for the user ("" on success) */
} pinnacle_bringup_t;

void pinnacle_bringup_init(pinnacle_bringup_t *b, pinnacle_device_t *dev, pinnacle_lock_t *lock);

/* The I2C bus speed (kHz) the open sets for the model, right after our firmware answers and before
 * any I2C transfer: 100 on the MovieBox Deluxe (its ID EEPROM, until the owner's measurement allows
 * 400), 400 on the others. */
unsigned pinnacle_bringup_i2c_khz(const pinnacle_model_t *m);

/* Our firmware on the unit (see above). PINNACLE_OK, or: ERR_NO_FX2_FIRMWARE (the build has no
 * image for this board, or the load / probe failed: b->msg), ERR_FD_REENUMERATE (a Deluxe opened
 * from a file descriptor: it cannot be followed), ERR_NOT_FOUND (the Deluxe did not come back),
 * ERR_CANCELLED (dev->cancel). Also reads the GUID (pinnacle_read_guid) into dev. */
pinnacle_status_t pinnacle_bringup_open(pinnacle_bringup_t *b);

/* The image of mode (dirs: the image directories, in order; source_dir: the source tree of a
 * development build, may be NULL). PINNACLE_OK when the image runs and answers with its design id;
 * ERR_BITSTREAM_READ (no image for the mode on this model, not found, or not the listed bytes:
 * b->msg), ERR_USB_TRANSFER (the load or the identity read failed: b->msg), ERR_CANCELLED. */
pinnacle_status_t pinnacle_bringup_load(pinnacle_bringup_t *b, pinnacle_mode_t mode, const char *const *dirs,
                                        unsigned ndirs, const char *source_dir);

/* Image register access at I2C 0xf0 through our firmware (n <= 60). 0 or -1. */
int pinnacle_bringup_reg_read(pinnacle_bringup_t *b, uint8_t reg, uint8_t *buf, unsigned n);
int pinnacle_bringup_reg_write(pinnacle_bringup_t *b, uint8_t reg, const uint8_t *buf, unsigned n);

/* Leaving a mode: PA3 high (outputs off; the image stays loaded). 0 or -1. */
int pinnacle_bringup_quiesce(pinnacle_bringup_t *b);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_BRINGUP_H */
