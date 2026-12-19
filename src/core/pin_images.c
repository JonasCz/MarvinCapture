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

#include "pin_images.h"

#include "pin_fs.h"
#include "pin_sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *pin_image_design_name(unsigned design)
{
    switch (design) {
    case 0x1: return "dv";
    case 0x2: return "acap";
    case 0x3: return "aplay";
    case 0x4: return "araw";
    case 0x5: return "dvout";
    case 0xd: return "pinmon";
    case 0xe: return "pciprobe";
    }
    return NULL;
}

static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *q = path; *q; q++)
        if (*q == '/' || *q == '\\')
            b = q + 1;
    return b;
}

/* "the dv" / "the design 7" */
static void design_text(unsigned design, char *out, size_t cap)
{
    const char *n = pin_image_design_name(design);
    if (n)
        snprintf(out, cap, "%s", n);
    else
        snprintf(out, cap, "design %x", design);
}

int pin_image_verify_in(const pin_image_entry_t *tab, unsigned n, const char *label, unsigned design,
                        const uint8_t *data, size_t len, const pin_image_entry_t **match, char *why, size_t cap)
{
    if (match)
        *match = NULL;
    if (why && cap)
        why[0] = 0;
    if (!label)
        label = "image";
    char hex[65];
    pin_sha256_hex(data, len, hex);
    const pin_image_entry_t *hit = NULL;
    unsigned of_design = 0;
    for (unsigned i = 0; i < n; i++) {
        if (tab[i].kind != PIN_IMAGE_FPGA)
            continue;
        if (design && tab[i].design == design)
            of_design++;
        if (!hit && tab[i].size == len && !strcmp(tab[i].sha256, hex) && (!design || tab[i].design == design))
            hit = &tab[i];
    }
    if (hit) {
        if (match)
            *match = hit;
        return PIN_IMAGE_OK;
    }
    char dn[32];
    design_text(design, dn, sizeof(dn));
    /* listed under another design? */
    for (unsigned i = 0; design && i < n; i++)
        if (tab[i].kind == PIN_IMAGE_FPGA && tab[i].size == len && !strcmp(tab[i].sha256, hex)) {
            char other[32];
            design_text(tab[i].design, other, sizeof(other));
            if (why)
                snprintf(why, cap, "%s: not the %s bitstream: it is the %s image %s (design %x), not design %x. "
                         "Load it as %s, or load the %s image.", label, dn, other, tab[i].name, tab[i].design, design,
                         other, dn);
            return PIN_IMAGE_OTHER_DESIGN;
        }
    if (design && !of_design) {
        if (why)
        {
            if (pin_image_design_name(design))
                snprintf(why, cap, "%s: this build of MarvinCapture ships no %s bitstream (design %x)", label, dn,
                         design);
            else
                snprintf(why, cap, "%s: this build of MarvinCapture ships no bitstream for design %x", label, design);
        }
        return PIN_IMAGE_UNKNOWN_DESIGN;
    }
    if (!why)
        return PIN_IMAGE_NOT_LISTED;
    int w;
    if (design)
        w = snprintf(why, cap, "%s: not the %s bitstream this build of MarvinCapture ships (sha256 %.16s..., expected ",
                     label, dn, hex);
    else
        w = snprintf(why, cap, "%s: not a bitstream this build of MarvinCapture ships (sha256 %.16s..., expected one of "
                     "the listed images", label, hex);
    size_t used = w > 0 ? (size_t)w : 0;
    unsigned k = 0;
    for (unsigned i = 0; design && i < n && used < cap; i++) {
        if (tab[i].kind != PIN_IMAGE_FPGA || tab[i].design != design)
            continue;
        w = snprintf(why + used, cap - used, "%s%.16s... (%s)", k++ ? (k == of_design ? " or " : ", ") : "",
                     tab[i].sha256, base_name(tab[i].file));
        used += w > 0 ? (size_t)w : 0;
    }
    if (used < cap)
        snprintf(why + used, cap - used, "). Rebuild or reinstall.");
    return PIN_IMAGE_NOT_LISTED;
}

int pin_image_verify(const char *label, unsigned design, const uint8_t *data, size_t len,
                     const pin_image_entry_t **match, char *why, size_t cap)
{
    return pin_image_verify_in(pin_images_manifest, pin_images_manifest_count, label, design, data, len, match, why,
                               cap);
}

int pin_image_verify_file(const char *path, unsigned design, const pin_image_entry_t **match, char *why,
                          size_t cap)
{
    enum { MAX = 4 << 20 };
    if (match)
        *match = NULL;
    FILE *fp = pin_fs_fopen(path, "rb");
    uint8_t *buf = fp ? malloc(MAX) : NULL;
    size_t len = 0;
    int bad = !fp || !buf;
    if (!bad) {
        len = fread(buf, 1, MAX, fp);
        bad = ferror(fp) || fgetc(fp) != EOF;
    }
    if (fp)
        fclose(fp);
    if (bad) {
        free(buf);
        if (why)
            snprintf(why, cap, "%s: cannot read the image (or larger than 4 MB)", path);
        return PIN_IMAGE_UNREADABLE;
    }
    int r = pin_image_verify(path, design, buf, len, match, why, cap);
    free(buf);
    return r;
}

const pin_image_entry_t *pin_image_find(int kind, const char *name)
{
    for (unsigned i = 0; i < pin_images_manifest_count; i++)
        if (pin_images_manifest[i].kind == kind && !strcmp(pin_images_manifest[i].name, name))
            return &pin_images_manifest[i];
    return NULL;
}
