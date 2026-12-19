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
 * Model table: one row per Marvin-family unit (USB VID 0x2304), the single
 * place that says which PIDs exist, what they are called, whether this
 * driver drives them and how they differ in behaviour (which FPGA image a mode
 * takes on which model: pinnacle_mode.h). Nothing else in the core may hard-code a PID.
 *
 * Where the rows come from: marvinavs64.inf (docs/analog.md, "Models") and
 * the PID branches in the vendor driver (docs/hardware.md, "Models").
 */

#ifndef PINNACLE_MODEL_H
#define PINNACLE_MODEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The FX2 board family (pinnacle_fx2fw.h PINNACLE_FX2FW_BOARD_* has the same values): which build of
 * our own FX2 firmware the unit takes and how it gets there. */
#define PINNACLE_MODEL_FX2_MARVIN56 0   /* 500 / 510 / 700 / 710: EEPROM-booted vendor firmware, ours
                                          * loaded into RAM without re-enumeration (the handle stays valid) */
#define PINNACLE_MODEL_FX2_DELUXE   1   /* MovieBox Deluxe: boots blank, ours loaded into RAM, it re-enumerates */

typedef struct {
    uint16_t pid;               /* under VID 0x2304 */
    const char *name;           /* "Pinnacle Studio 500-USB" */
    int supported;              /* 1 = the core opens and drives it */
    uint8_t decoder_i2c;        /* 7-bit I2C address of the SAA7113-class video decoder */
    /* 1 = "Marvin-CR" EEPROM layout family (500/510/700/710): the vendor firmware answers the
     * 80 <idx> 08 configuration-memory reads (the GUID before our firmware takes over). 0 = the
     * MovieBox Deluxe: the GUID is in its ID EEPROM (pinnacle_read_guid). */
    int cr_config;
    int fx2_board;              /* PINNACLE_MODEL_FX2_* */
    /* 1 = has the ADV717x video encoder: analog video out (our aplay image). The 500-USB and
     * 510-USB have no analog outputs. */
    int analog_out;
} pinnacle_model_t;

extern const pinnacle_model_t pinnacle_model_table[];
extern const int pinnacle_model_table_count;

/* Looks up a PID (under VID 0x2304). NULL if it is not a known Marvin model. */
const pinnacle_model_t *pinnacle_model_lookup(uint16_t pid);

/* 1 if the model can be driven through a USB file descriptor someone else
 * opened (pin_open("fd:N"): Android's UsbManager, termux-usb), 0 if not yet.
 * The one place that decides it, from the table: the MovieBox Deluxe boots blank,
 * and after our firmware is loaded into its RAM it comes back as a new USB device,
 * which needs a new descriptor from the app. */
int pinnacle_model_fd_ok(const pinnacle_model_t *model);

/* What a unit can send out (device selection of playout; the playout itself is phase 3 / the
 * aplay mode, not in the app yet). */
typedef enum {
    PINNACLE_OUT_DV = 0,        /* DV / HDV over FireWire (phase 3: the dvout image) */
    PINNACLE_OUT_ANALOG,        /* analog video and audio (the aplay image): models with analog_out */
} pinnacle_output_t;

/* The one place that says which units can do an output: 1 if the model with this PID is driven
 * by the core and has what the output needs, 0 for a PID that is not in the table, a sibling the
 * core does not drive, or a model without it (analog out: not the 500-USB / 510-USB). */
int pinnacle_model_can_output(uint16_t pid, pinnacle_output_t kind);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_MODEL_H */
