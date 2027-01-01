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

/* The speed a DV tape was recorded at (SP, LP, DVCAM): no pack tells it, but the track numbers of its frames do. From one frame
 * to the next they go on by 12 in SP, 8 in LP and 18 in DVCAM (PAL; NTSC 10, 6.7 and 15).
 * Pure logic, no I/O. */
#ifndef MARVIN_TAPESPEED_H
#define MARVIN_TAPESPEED_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { MARVIN_TAPESPEED_UNKNOWN = 0, MARVIN_TAPESPEED_SP, MARVIN_TAPESPEED_LP, MARVIN_TAPESPEED_DVCAM } marvin_tapespeed_kind_t;

/* So many frames have to say the same, about half a second: search pictures and damage never do. */
#define MARVIN_TAPESPEED_FRAMES 12

typedef struct {
    int have;       /* there is a last number, */
    int32_t atn;    /* this one, */
    int gap;        /* ... so many frames ago */
    int run_kind;   /* what the last frames said, and how many of them */
    int run;
    int kind;       /* what is known: stays until so many frames say another */
} marvin_tapespeed_t;

/* Another tape or another input. */
void marvin_tapespeed_reset(marvin_tapespeed_t *t);
/* One DV frame, with its track number (dv_subcode_track()) if it has one. Returns what is known now, a marvin_tapespeed_kind_t. */
int marvin_tapespeed_feed(marvin_tapespeed_t *t, int atn_valid, int32_t atn, int pal);
/* "SP", "LP", "DVCAM", "" */
const char *marvin_tapespeed_name(int kind);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_TAPESPEED_H */
