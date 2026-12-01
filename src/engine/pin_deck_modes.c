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
 * Every PLAY / WIND mode of the AV/C Tape Recorder/Player Subunit by name (pin_api.h
 * pin_deck_mode_t): the CLI's --play-mode and --list-play-modes. Hardware-free, so the script
 * parser (pin_script.c) can use it; pin_api.c exports it as pin_deck_mode_*().
 */

#include "pin_deck_modes.h"

#include <stddef.h>

/* ---- every PLAY / WIND mode (pin_api.h pin_deck_mode_t) ----------------------------------------
 * AV/C Tape Recorder/Player Subunit 2.4: PLAY 4.15 (Table 24), WIND 4.30. Speeds rise with the
 * operand: SLOWEST <= SLOW 6 <= .. <= SLOW 1 <= X1 <= FAST 1 <= .. <= FAST 6 <= FASTEST. */
#define PM(name, label, op, dir) { name, "PLAY " label, 0xc3, op, dir }
#define WM(name, label, op, dir) { name, "WIND " label, 0xc4, op, dir }
static const pin_deck_mode_t MODES[] = {
    PM("next-frame", "next frame", 0x30, 1),
    PM("slowest-fwd", "slowest forward", 0x31, 1),
    PM("slow-fwd-6", "slow forward 6", 0x32, 1),
    PM("slow-fwd-5", "slow forward 5", 0x33, 1),
    PM("slow-fwd-4", "slow forward 4", 0x34, 1),
    PM("slow-fwd-3", "slow forward 3", 0x35, 1),
    PM("slow-fwd-2", "slow forward 2", 0x36, 1),
    PM("slow-fwd-1", "slow forward 1", 0x37, 1),
    PM("x1", "x1 forward", 0x38, 1),
    PM("ff-1", "fast forward 1", 0x39, 1),
    PM("ff-2", "fast forward 2", 0x3a, 1),
    PM("ff-3", "fast forward 3", 0x3b, 1),
    PM("ff-4", "fast forward 4", 0x3c, 1),
    PM("ff-5", "fast forward 5", 0x3d, 1),
    PM("ff-6", "fast forward 6", 0x3e, 1),
    PM("fastest-fwd", "fastest forward", 0x3f, 1),
    PM("prev-frame", "previous frame", 0x40, -1),
    PM("slowest-rev", "slowest reverse", 0x41, -1),
    PM("slow-rev-6", "slow reverse 6", 0x42, -1),
    PM("slow-rev-5", "slow reverse 5", 0x43, -1),
    PM("slow-rev-4", "slow reverse 4", 0x44, -1),
    PM("slow-rev-3", "slow reverse 3", 0x45, -1),
    PM("slow-rev-2", "slow reverse 2", 0x46, -1),
    PM("slow-rev-1", "slow reverse 1", 0x47, -1),
    PM("x1-rev", "x1 reverse", 0x48, -1),
    PM("fr-1", "fast reverse 1", 0x49, -1),
    PM("fr-2", "fast reverse 2", 0x4a, -1),
    PM("fr-3", "fast reverse 3", 0x4b, -1),
    PM("fr-4", "fast reverse 4", 0x4c, -1),
    PM("fr-5", "fast reverse 5", 0x4d, -1),
    PM("fr-6", "fast reverse 6", 0x4e, -1),
    PM("fastest-rev", "fastest reverse", 0x4f, -1),
    PM("reverse", "reverse", 0x65, -1),
    PM("reverse-pause", "reverse pause", 0x6d, 0),
    PM("forward", "forward", 0x75, 1),
    PM("forward-pause", "forward pause", 0x7d, 0),
    WM("wind-hs-rew", "high speed rewind", 0x45, -1),
    WM("wind-stop", "stop", 0x60, 0),
    WM("wind-rew", "rewind", 0x65, -1),
    WM("wind-ff", "fast forward", 0x75, 1),
};
#undef PM
#undef WM

int pin_deck_modes_count(void)
{
    return (int)(sizeof(MODES) / sizeof(MODES[0]));
}

const pin_deck_mode_t *pin_deck_modes_at(int i)
{
    return i >= 0 && i < pin_deck_modes_count() ? &MODES[i] : NULL;
}

const pin_deck_mode_t *pin_deck_modes_find(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < pin_deck_modes_count(); i++) {
        const char *a = MODES[i].name, *b = name;
        while (*a && *b && (*a == *b || (*b >= 'A' && *b <= 'Z' && *a == *b - 'A' + 'a'))) {
            a++;
            b++;
        }
        if (!*a && !*b)
            return &MODES[i];
    }
    return NULL;
}

const pin_deck_mode_t *pin_deck_modes_by_code(uint8_t opcode, uint8_t operand)
{
    for (int i = 0; i < pin_deck_modes_count(); i++)
        if (MODES[i].opcode == opcode && MODES[i].operand == operand)
            return &MODES[i];
    return NULL;
}

