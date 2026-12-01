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

/* The AV/C PLAY / WIND mode table (pin_deck_modes.c); pin_api.h's pin_deck_mode_*() wrap it. */

#ifndef PIN_DECK_MODES_H
#define PIN_DECK_MODES_H

#include "../api/pin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

int pin_deck_modes_count(void);
const pin_deck_mode_t *pin_deck_modes_at(int i);
const pin_deck_mode_t *pin_deck_modes_find(const char *name);   /* case does not matter */
const pin_deck_mode_t *pin_deck_modes_by_code(uint8_t opcode, uint8_t operand);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DECK_MODES_H */
