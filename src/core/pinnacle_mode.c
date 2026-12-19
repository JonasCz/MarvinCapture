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

#include "pinnacle_mode.h"
#include "pin_fs.h"

#include <stdio.h>
#include <string.h>

/* Which image each mode takes. The same image on every model (one FPGA pinout on all boards:
 * handoff-2026-12-17 section 8.7 "The FPGA side is the same"); a model that ever needs another
 * image gets a model column here. Direct LLC (acap / araw) until the VCR comparison decides
 * between them and the _pll builds (handoff-2026-12-18 section 3.2-3.3). */
static const pinnacle_mode_row_t rows[] = {
    { PINNACLE_MODE_DV,    "dv",    "dv",    0, 0 },
    { PINNACLE_MODE_DVOUT, "dvout", "dvout", 0, 1 },   /* phase 3, being built (separate image) */
    { PINNACLE_MODE_ACAP,  "acap",  "acap",  0, 0 },
    { PINNACLE_MODE_ARAW,  "araw",  "araw",  0, 0 },
    { PINNACLE_MODE_APLAY, "aplay", "aplay", 1, 0 },
};

const pinnacle_mode_row_t *pinnacle_mode_row(pinnacle_mode_t mode)
{
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
        if (rows[i].mode == mode)
            return &rows[i];
    return NULL;
}

const char *pinnacle_mode_name(pinnacle_mode_t mode)
{
    const pinnacle_mode_row_t *r = pinnacle_mode_row(mode);
    return r ? r->name : "none";
}

static void say(char *why, size_t cap, const char *fmt, const char *a, const char *b)
{
    if (why && cap)
        snprintf(why, cap, fmt, a, b);
}

const pin_image_entry_t *pinnacle_mode_image(const pinnacle_model_t *model, pinnacle_mode_t mode, char *why,
                                             size_t cap)
{
    if (why && cap)
        why[0] = 0;
    const pinnacle_mode_row_t *r = pinnacle_mode_row(mode);
    if (!r) {
        say(why, cap, "no such mode%s%s", "", "");
        return NULL;
    }
    if (model && r->needs_analog_out && !model->analog_out) {
        say(why, cap, "the %s has no analog outputs (%s mode)", model->name, r->name);
        return NULL;
    }
    if (r->reserved) {
        say(why, cap, "the %s mode is not in this version of MarvinCapture yet (image %s)", r->name, r->image);
        return NULL;
    }
    const pin_image_entry_t *e = pin_image_find(PIN_IMAGE_FPGA, r->image);
    if (!e) {
        say(why, cap, "this build of MarvinCapture has no %s image (not in its image manifest; %s mode)", r->image,
            r->name);
        return NULL;
    }
    return e;
}

int pinnacle_mode_available(const pinnacle_model_t *model, pinnacle_mode_t mode)
{
    return pinnacle_mode_image(model, mode, NULL, 0) != NULL;
}

static int exists(const char *path)
{
    FILE *f = pin_fs_fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

int pinnacle_mode_find_file(const pin_image_entry_t *e, const char *const *dirs, unsigned ndirs,
                            const char *source_dir, char *out, size_t cap)
{
    if (!e || !e->file || !out || cap < 2)
        return -1;
    const char *base = strrchr(e->file, '/');
    base = base ? base + 1 : e->file;
    for (unsigned i = 0; i < ndirs; i++) {
        if (!dirs[i] || !dirs[i][0])
            continue;
        size_t dl = strlen(dirs[i]);
        int sep = dirs[i][dl - 1] == '/' || dirs[i][dl - 1] == '\\';
        if ((size_t)snprintf(out, cap, "%s%s%s", dirs[i], sep ? "" : "/", base) < cap && exists(out))
            return 0;
    }
    if (source_dir && source_dir[0] && (size_t)snprintf(out, cap, "%s/%s", source_dir, e->file) < cap &&
        exists(out))
        return 0;
    out[0] = 0;
    return -1;
}
