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

/* The own-FX2-firmware images built into the core. The arrays are generated from fx2fw/ by
 * scripts/fx2fw-embed.sh into src/core/fx2fw_images/ and committed (owner, 2026-12-18);
 * cmake/fx2fw_images.cmake compiles them in and defines MARVIN_FX2FW_EMBED when all four are there.
 * The ctest fx2fw_images_current fails when they no longer match what fx2fw/ builds (sdcc 4.6). */

#include "marvin_hw_fx2fw.h"

#ifdef MARVIN_FX2FW_EMBED
#include "fx2fw_marvin56_full.h"
#include "fx2fw_marvin56_minimal.h"
#include "fx2fw_deluxe_full.h"
#include "fx2fw_deluxe_minimal.h"

static const marvin_hw_fx2fw_blob_t blobs[] = {
    { "marvin56-minimal", MARVIN_HW_FX2FW_BOARD_MARVIN56, MARVIN_HW_FX2FW_MINIMAL, fx2fw_marvin56_minimal_image,
      FX2FW_MARVIN56_MINIMAL_LEN },
    { "marvin56-full", MARVIN_HW_FX2FW_BOARD_MARVIN56, MARVIN_HW_FX2FW_FULL, fx2fw_marvin56_full_image,
      FX2FW_MARVIN56_FULL_LEN },
    { "deluxe-minimal", MARVIN_HW_FX2FW_BOARD_DELUXE, MARVIN_HW_FX2FW_MINIMAL, fx2fw_deluxe_minimal_image,
      FX2FW_DELUXE_MINIMAL_LEN },
    { "deluxe-full", MARVIN_HW_FX2FW_BOARD_DELUXE, MARVIN_HW_FX2FW_FULL, fx2fw_deluxe_full_image,
      FX2FW_DELUXE_FULL_LEN },
};
#define NBLOBS ((int)(sizeof(blobs) / sizeof(blobs[0])))
#else
static const marvin_hw_fx2fw_blob_t *const blobs = 0;
#define NBLOBS 0
#endif

const marvin_hw_fx2fw_blob_t *marvin_hw_fx2fw_embedded(int board, int variant)
{
    for (int i = 0; i < NBLOBS; i++)
        if (blobs[i].board == board && blobs[i].variant == variant)
            return &blobs[i];
    return 0;
}

int marvin_hw_fx2fw_embedded_count(void)
{
    return NBLOBS;
}
