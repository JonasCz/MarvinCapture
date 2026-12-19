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
 * Hardware modes and the one place that answers "which FPGA image does this mode take on this
 * model" (docs/handoff/app-integration.md). A data table: a new image (or a model that needs a
 * different one) is a row, nothing else. The image is named by its manifest name
 * (src/core/pin_images_manifest.c); its clock / reset policy (IFCLK, PRST#) comes from the
 * manifest entry, not from here. The image file is looked for by its file name in the image
 * directories the caller gives (firmware/ next to the core library, pin_set_firmware_dir()), and
 * in a development build in the source tree at the manifest path.
 */

#ifndef PINNACLE_MODE_H
#define PINNACLE_MODE_H

#include "pin_images.h"
#include "pinnacle_model.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PINNACLE_MODE_NONE = 0,
    PINNACLE_MODE_DV,       /* DV / HDV capture over FireWire (dv image) */
    PINNACLE_MODE_DVOUT,    /* DV / HDV playout + virtual deck (phase 3, dvout image): reserved */
    PINNACLE_MODE_ACAP,     /* analog capture, BT.656 + per-line audio (acap image) */
    PINNACLE_MODE_ARAW,     /* analog capture, raw samples + lossless coder (araw image) */
    PINNACLE_MODE_APLAY,    /* analog playout (aplay image): models with analog out only */
    PINNACLE_MODE_COUNT
} pinnacle_mode_t;

typedef struct {
    pinnacle_mode_t mode;
    const char *name;       /* "dv", "dvout", ... (for messages and the CLI) */
    const char *image;      /* manifest name of the image */
    int needs_analog_out;   /* 1: only models with analog_out (the ADV717x encoder) */
    int reserved;           /* 1: the mode exists in the plan but the app does not drive it yet */
} pinnacle_mode_row_t;

/* The table row of a mode, NULL for NONE / out of range. */
const pinnacle_mode_row_t *pinnacle_mode_row(pinnacle_mode_t mode);
const char *pinnacle_mode_name(pinnacle_mode_t mode);

/* The manifest entry of the image the mode takes on that model, or NULL with the reason in why
 * (may be NULL): the model lacks the hardware, the mode is reserved (not built yet), or this build's
 * manifest does not list the image. model may be NULL (no model check). */
const pin_image_entry_t *pinnacle_mode_image(const pinnacle_model_t *model, pinnacle_mode_t mode, char *why,
                                             size_t cap);

/* 1 if the mode can run on the model in this build (pinnacle_mode_image would give an entry). */
int pinnacle_mode_available(const pinnacle_model_t *model, pinnacle_mode_t mode);

/* Finds the file of a manifest entry: dirs[i]/<file name of e->file> for each directory in order,
 * then (source_dir != NULL) source_dir/<e->file>. 0 and the path in out, -1 if none exists. */
int pinnacle_mode_find_file(const pin_image_entry_t *e, const char *const *dirs, unsigned ndirs,
                            const char *source_dir, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_MODE_H */
