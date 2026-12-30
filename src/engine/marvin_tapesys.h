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

/* A tape of the other television system in a DV camera: an NTSC tape in a PAL camera or a PAL tape in
 * an NTSC camera. The camera sends frames of its own system (size, DSF bit of the DIF header) and
 * fills them with the tape's blocks, scrambled and with some left out. The VAUX and AAUX source packs
 * come from the tape and still give its system, so the two disagree (docs/reference/deck-control.md,
 * "A tape of the other system"). Pure logic, no I/O. */
#ifndef MARVIN_TAPESYS_H
#define MARVIN_TAPESYS_H

#include "dv_subcode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Frames in a row (not counting those that do not say) before it counts, about 0.4 s: a damaged
 * pack never warns. */
#define MARVIN_TAPESYS_FRAMES 10

typedef struct {
    int run;      /* frames in a row that say the same */
    int differs;  /* what they say: 1 = the tape's system is not the camera's */
    int warned;   /* reported; again only after frames that agree, or a reset */
} marvin_tapesys_t;

/* Another tape or another input: may warn again. */
void marvin_tapesys_reset(marvin_tapesys_t *t);

/* One DV frame. Returns 1 when the user is to be told now (once per tape), else 0. */
int marvin_tapesys_feed(marvin_tapesys_t *t, const dv_frame_info_t *info);

/* The warning. camera_pal: the camera's system (dv_frame_info_t.is_pal). */
const char *marvin_tapesys_text(int camera_pal);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_TAPESYS_H */
