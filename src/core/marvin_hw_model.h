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
 * takes on which model: marvin_hw_mode.h). Nothing else in the core may hard-code a PID.
 *
 * Where the rows come from: marvinavs64.inf (docs/reference/analog.md, "Models") and
 * the PID branches in the vendor driver (docs/reference/hardware.md, "Models").
 */

#ifndef MARVIN_HW_MODEL_H
#define MARVIN_HW_MODEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The FX2 board family (marvin_hw_fx2fw.h MARVIN_HW_FX2FW_BOARD_* has the same values): which build of
 * our own FX2 firmware the unit takes and how it gets there. */
#define MARVIN_HW_MODEL_FX2_MARVIN56 0  /* 500 / 510 / 700 / 710: EEPROM-booted vendor firmware, ours
                                          * loaded into RAM without re-enumeration (the handle stays valid) */
#define MARVIN_HW_MODEL_FX2_DELUXE  1   /* MovieBox Deluxe: boots blank, ours loaded into RAM, it re-enumerates */

typedef struct {
    uint16_t pid;               /* under VID 0x2304 */
    const char *name;           /* "Pinnacle Studio 500-USB" */
    int supported;              /* 1 = the core opens and drives it */
    /* MARVIN_HW_MODEL_FX2_*. Also where the GUID comes from before our firmware runs: the 500/510/700/710
     * vendor firmware's "80 03 08", the Deluxe's ID EEPROM (marvin_hw_read_guid). */
    int fx2_board;
    /* 1 = has the ADV717x video encoder: analog video out (our aplay image). The 500-USB and
     * 510-USB have no analog outputs. */
    int analog_out;
} marvin_hw_model_t;

extern const marvin_hw_model_t marvin_hw_model_table[];
extern const int marvin_hw_model_table_count;

/* Looks up a PID (under VID 0x2304). NULL if it is not a known Marvin model. */
const marvin_hw_model_t *marvin_hw_model_lookup(uint16_t pid);

/* 1 if the model can be driven through a USB file descriptor someone else
 * opened (marvin_open("fd:N"): Android's UsbManager, termux-usb), 0 if not yet.
 * The one place that decides it, from the table: the MovieBox Deluxe boots blank,
 * and after our firmware is loaded into its RAM it comes back as a new USB device,
 * which needs a new descriptor from the app. */
int marvin_hw_model_fd_ok(const marvin_hw_model_t *model);

/* What a unit can send out (device selection of playout; the playout itself is phase 3 / the
 * aplay mode, not in the app yet). */
typedef enum {
    MARVIN_HW_OUT_DV = 0,       /* DV / HDV over FireWire (phase 3: the dvout image) */
    MARVIN_HW_OUT_ANALOG,       /* analog video and audio (the aplay image): models with analog_out */
} marvin_hw_output_t;

/* The one place that says which units can do an output: 1 if the model with this PID is driven
 * by the core and has what the output needs, 0 for a PID that is not in the table, a sibling the
 * core does not drive, or a model without it (analog out: not the 500-USB / 510-USB). */
int marvin_hw_model_can_output(uint16_t pid, marvin_hw_output_t kind);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_HW_MODEL_H */
