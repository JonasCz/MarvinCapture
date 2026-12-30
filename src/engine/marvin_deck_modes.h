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

/* The AV/C PLAY / WIND mode table (marvin_deck_modes.c); marvin_api.h's marvin_deck_mode_*() wrap it. */

#ifndef MARVIN_DECK_MODES_H
#define MARVIN_DECK_MODES_H

#include "../api/marvin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

int marvin_deck_modes_count(void);
const marvin_deck_mode_t *marvin_deck_modes_at(int i);
const marvin_deck_mode_t *marvin_deck_modes_find(const char *name);  /* case does not matter */
const marvin_deck_mode_t *marvin_deck_modes_by_code(uint8_t opcode, uint8_t operand);

/* The slow play speeds among them (forward), in a row: the first one's index, and how many. */
int marvin_deck_speeds_slow_first(void);
int marvin_deck_speeds_slow_count(void);
/* The playback speed menu; marvin_api.h's marvin_deck_speed_*() wrap it. */
int marvin_deck_speeds_count(void);
const char *marvin_deck_speeds_label(int i);    /* "" out of range */
int marvin_deck_speeds_starts_group(int i);
int marvin_deck_speeds_operand(int i);          /* of PLAY (c3); -1 out of range */
/* The deck's answer to a SPECIFIC INQUIRY (cmd: 02 20 c3 xx): missing with the bit of that speed
 * set for NOT IMPLEMENTED, cleared for IMPLEMENTED, else (another command, no clear answer) as it was. */
uint32_t marvin_deck_speeds_answer(uint32_t missing, const uint8_t *cmd, const uint8_t *resp, int resp_len);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DECK_MODES_H */
