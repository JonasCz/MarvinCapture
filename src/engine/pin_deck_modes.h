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

/* The slow play speeds among them (forward), in a row: the first one's index, and how many. */
int pin_deck_speeds_slow_first(void);
int pin_deck_speeds_slow_count(void);
/* The playback speed menu; pin_api.h's pin_deck_speed_*() wrap it. */
int pin_deck_speeds_count(void);
const char *pin_deck_speeds_label(int i);       /* "" out of range */
int pin_deck_speeds_starts_group(int i);
int pin_deck_speeds_operand(int i);             /* of PLAY (c3); -1 out of range */
/* The deck's answer to a SPECIFIC INQUIRY (cmd: 02 20 c3 xx): missing with the bit of that speed
 * set for NOT IMPLEMENTED, cleared for IMPLEMENTED, else (another command, no clear answer) as it was. */
uint32_t pin_deck_speeds_answer(uint32_t missing, const uint8_t *cmd, const uint8_t *resp, int resp_len);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DECK_MODES_H */
