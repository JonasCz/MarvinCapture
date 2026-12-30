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
 * Every PLAY / WIND mode of the AV/C Tape Recorder/Player Subunit by name (marvin_api.h
 * marvin_deck_mode_t): the CLI's --play-mode and --list-play-modes. Hardware-free, so the script
 * parser (marvin_script.c) can use it; marvin_api.c exports it as marvin_deck_mode_*().
 */

#include "marvin_deck_modes.h"

#include <stddef.h>

/* ---- every PLAY / WIND mode (marvin_api.h marvin_deck_mode_t) ----------------------------------------
 * AV/C Tape Recorder/Player Subunit 2.4: PLAY 4.15 (Table 24), WIND 4.30. Speeds rise with the
 * operand: SLOWEST <= SLOW 6 <= .. <= SLOW 1 <= X1 <= FAST 1 <= .. <= FAST 6 <= FASTEST. */
#define PM(name, label, op, dir) { name, "PLAY " label, 0xc3, op, dir }
#define WM(name, label, op, dir) { name, "WIND " label, 0xc4, op, dir }
static const marvin_deck_mode_t MODES[] = {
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

int marvin_deck_modes_count(void)
{
    return (int)(sizeof(MODES) / sizeof(MODES[0]));
}

const marvin_deck_mode_t *marvin_deck_modes_at(int i)
{
    return i >= 0 && i < marvin_deck_modes_count() ? &MODES[i] : NULL;
}

const marvin_deck_mode_t *marvin_deck_modes_find(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < marvin_deck_modes_count(); i++) {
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

const marvin_deck_mode_t *marvin_deck_modes_by_code(uint8_t opcode, uint8_t operand)
{
    for (int i = 0; i < marvin_deck_modes_count(); i++)
        if (MODES[i].opcode == opcode && MODES[i].operand == operand)
            return &MODES[i];
    return NULL;
}

/* ---- the GUIs' playback speed menu (marvin_api.h marvin_deck_speed_*()) ------------------------------
 * PLAY operands: normal play, fast forward from slow to fast, slow play from fast to slow, then the
 * same in reverse. At most 32 (the bits of marvin_status_snapshot_t.deck_speed_missing); each one needs
 * its inquiry in marvin_deck.c PROBES. */
static const struct {
    const char *label;
    uint8_t operand;
    uint8_t group;
} SPEEDS[] = {
    { "Normal speed", 0x75, 0 },
    { "Fast forward 1 (slowest)", 0x39, 1 },
    { "Fast forward 2", 0x3a, 1 },
    { "Fast forward 3", 0x3b, 1 },
    { "Fast forward 4", 0x3c, 1 },
    { "Fast forward 5", 0x3d, 1 },
    { "Fast forward 6", 0x3e, 1 },
    { "Fast forward 7 (fastest)", 0x3f, 1 },
    { "Slow play 1 (fastest)", 0x37, 2 },
    { "Slow play 2", 0x36, 2 },
    { "Slow play 3", 0x35, 2 },
    { "Slow play 4", 0x34, 2 },
    { "Slow play 5", 0x33, 2 },
    { "Slow play 6", 0x32, 2 },
    { "Slow play 7 (slowest)", 0x31, 2 },
    { "Reverse, normal speed", 0x65, 3 },
    { "Fast reverse 1 (slowest)", 0x49, 3 },
    { "Fast reverse 2", 0x4a, 3 },
    { "Fast reverse 3", 0x4b, 3 },
    { "Fast reverse 4", 0x4c, 3 },
    { "Fast reverse 5", 0x4d, 3 },
    { "Fast reverse 6", 0x4e, 3 },
    { "Fast reverse 7 (fastest)", 0x4f, 3 },
    { "Slow reverse 1 (fastest)", 0x47, 4 },
    { "Slow reverse 2", 0x46, 4 },
    { "Slow reverse 3", 0x45, 4 },
    { "Slow reverse 4", 0x44, 4 },
    { "Slow reverse 5", 0x43, 4 },
    { "Slow reverse 6", 0x42, 4 },
    { "Slow reverse 7 (slowest)", 0x41, 4 },
};

int marvin_deck_speeds_count(void)
{
    return (int)(sizeof(SPEEDS) / sizeof(SPEEDS[0]));
}

const char *marvin_deck_speeds_label(int i)
{
    return i >= 0 && i < marvin_deck_speeds_count() ? SPEEDS[i].label : "";
}

int marvin_deck_speeds_starts_group(int i)
{
    return i > 0 && i < marvin_deck_speeds_count() && SPEEDS[i].group != SPEEDS[i - 1].group;
}

int marvin_deck_speeds_operand(int i)
{
    return i >= 0 && i < marvin_deck_speeds_count() ? SPEEDS[i].operand : -1;
}

#define GROUP_SLOW 2

int marvin_deck_speeds_slow_first(void)
{
    int i = 0;
    while (SPEEDS[i].group != GROUP_SLOW)
        i++;
    return i;
}

int marvin_deck_speeds_slow_count(void)
{
    int n = 0;
    for (int i = 0; i < marvin_deck_speeds_count(); i++)
        n += SPEEDS[i].group == GROUP_SLOW;
    return n;
}

uint32_t marvin_deck_speeds_answer(uint32_t missing, const uint8_t *cmd, const uint8_t *resp, int resp_len)
{
    if (!cmd || !resp || resp_len < 4 || cmd[0] != 0x02 || cmd[2] != 0xc3)
        return missing;
    for (int i = 0; i < marvin_deck_speeds_count(); i++) {
        /* normal play every deck has (mandatory), and it is the way back from the others: never
         * missing, whatever a deck that is busy answers */
        if (SPEEDS[i].operand != cmd[3] || SPEEDS[i].group == 0)
            continue;
        if (resp[0] == 0x08)
            missing |= UINT32_C(1) << i;
        else if (resp[0] == 0x0c)
            missing &= ~(UINT32_C(1) << i);
    }
    return missing;
}
