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

#include "pinnacle_model.h"

#include <stddef.h>

/* Every PID but the Pro (0x211) takes the same three embedded bitstreams
 * (vendor FUN_0002c280). The 510-USB (0223) is handled exactly like the
 * 500-USB, the 700-USB (0212) and 710-USB (0224) like each other. See
 * docs/hardware.md, "Models". */
const pinnacle_model_t pinnacle_model_table[] = {
    /* pid     name                                 sup  dec   cr  FX2 board                    analog out */
    { 0x0213, "Pinnacle Studio 500-USB",          1, 0x4a, 1, PINNACLE_MODEL_FX2_MARVIN56, 0 }, /* Marvin-Lite */
    { 0x0223, "Pinnacle Studio 510-USB",          1, 0x4a, 1, PINNACLE_MODEL_FX2_MARVIN56, 0 }, /* Marvin-510 (first contact 2026-12-19, round 13; boot EEPROM = the 500's code) */
    { 0x0212, "Pinnacle Studio 700-USB",          1, 0x4a, 1, PINNACLE_MODEL_FX2_MARVIN56, 1 }, /* Marvin-CR */
    { 0x0224, "Pinnacle MovieBox Plus / 710-USB", 1, 0x4a, 1, PINNACLE_MODEL_FX2_MARVIN56, 1 }, /* Marvin-710: a 700 on another board layout (owner); untested, no EEPROM dump yet */
    { 0x0206, "Pinnacle MovieBox Deluxe",         1, 0x4a, 0, PINNACLE_MODEL_FX2_DELUXE,   1 }, /* Marvin-classic */
};
const int pinnacle_model_table_count =
    (int)(sizeof(pinnacle_model_table) / sizeof(pinnacle_model_table[0]));

const pinnacle_model_t *pinnacle_model_lookup(uint16_t pid)
{
    for (int i = 0; i < pinnacle_model_table_count; i++) {
        if (pinnacle_model_table[i].pid == pid)
            return &pinnacle_model_table[i];
    }
    return NULL;
}

int pinnacle_model_can_output(uint16_t pid, pinnacle_output_t kind)
{
    const pinnacle_model_t *m = pinnacle_model_lookup(pid);
    if (!m || !m->supported)
        return 0;
    switch (kind) {
    case PINNACLE_OUT_DV: return 1;
    case PINNACLE_OUT_ANALOG: return m->analog_out;
    }
    return 0;
}

int pinnacle_model_fd_ok(const pinnacle_model_t *model)
{
    return model && model->supported && model->fx2_board != PINNACLE_MODEL_FX2_DELUXE;
}
