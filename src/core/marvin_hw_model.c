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

#include "marvin_hw_model.h"

#include <stddef.h>

/* The supported models. Every one takes the same FPGA images (marvin_hw_mode.c); the 510-USB (0223)
 * is handled exactly like the 500-USB, the 710-USB (0224) like the 700-USB (0212). See
 * docs/reference/hardware.md, "Models". */
const marvin_hw_model_t marvin_hw_model_table[] = {
    /* pid     name                                 sup  FX2 board                    analog out */
    { 0x0213, "Pinnacle Studio 500-USB",          1, MARVIN_HW_MODEL_FX2_MARVIN56, 0 }, /* Marvin-Lite */
    { 0x0223, "Pinnacle Studio 510-USB",          1, MARVIN_HW_MODEL_FX2_MARVIN56, 0 }, /* Marvin-510 (first contact 2026-12-19, round 13; boot EEPROM = the 500's code) */
    { 0x0212, "Pinnacle Studio 700-USB",          1, MARVIN_HW_MODEL_FX2_MARVIN56, 1 }, /* Marvin-CR */
    { 0x0224, "Pinnacle MovieBox Plus / 710-USB", 1, MARVIN_HW_MODEL_FX2_MARVIN56, 1 }, /* Marvin-710: a 700 on another board layout (owner); untested, no EEPROM dump yet */
    { 0x0206, "Pinnacle MovieBox Deluxe",         1, MARVIN_HW_MODEL_FX2_DELUXE,  1 }, /* Marvin-classic */
};
const int marvin_hw_model_table_count =
    (int)(sizeof(marvin_hw_model_table) / sizeof(marvin_hw_model_table[0]));

const marvin_hw_model_t *marvin_hw_model_lookup(uint16_t pid)
{
    for (int i = 0; i < marvin_hw_model_table_count; i++) {
        if (marvin_hw_model_table[i].pid == pid)
            return &marvin_hw_model_table[i];
    }
    return NULL;
}

int marvin_hw_model_can_output(uint16_t pid, marvin_hw_output_t kind)
{
    const marvin_hw_model_t *m = marvin_hw_model_lookup(pid);
    if (!m || !m->supported)
        return 0;
    switch (kind) {
    case MARVIN_HW_OUT_DV: return 1;
    case MARVIN_HW_OUT_ANALOG: return m->analog_out;
    }
    return 0;
}

int marvin_hw_model_fd_ok(const marvin_hw_model_t *model)
{
    return model && model->supported && model->fx2_board != MARVIN_HW_MODEL_FX2_DELUXE;
}
