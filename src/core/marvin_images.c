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

#include "marvin_images.h"

#include "marvin_fs.h"
#include "marvin_sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *marvin_image_design_name(unsigned design)
{
    switch (design) {
    case 0x1: return "dv";
    case 0x2: return "acap";
    case 0x3: return "aplay";
    case 0x4: return "araw";
    case 0x5: return "dvout";
    case 0x6: return "usbtest";
    }
    return NULL;
}

void marvin_image_design_text(unsigned design, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    const char *n = marvin_image_design_name(design);
    if (n)
        snprintf(out, cap, "%s (design %x)", n, design);
    else
        snprintf(out, cap, "design %x", design);
}

unsigned marvin_image_design_by_name(const char *name)
{
    if (!name || !*name)
        return 0;
    for (unsigned d = 1; d <= 0xf; d++) {
        const char *n = marvin_image_design_name(d);
        if (n && !strcmp(n, name))
            return d;
    }
    for (unsigned i = 0; i < marvin_images_manifest_count; i++)
        if (marvin_images_manifest[i].kind == MARVIN_IMAGE_FPGA && !strcmp(marvin_images_manifest[i].name, name))
            return marvin_images_manifest[i].design;
    const char *h = name;
    if (h[0] == '0' && (h[1] == 'x' || h[1] == 'X'))
        h += 2;
    if (!h[0] || h[1])
        return 0;
    unsigned v;
    if (*h >= '1' && *h <= '9')
        v = (unsigned)(*h - '0');
    else if (*h >= 'a' && *h <= 'f')
        v = (unsigned)(*h - 'a' + 10);
    else if (*h >= 'A' && *h <= 'F')
        v = (unsigned)(*h - 'A' + 10);
    else
        return 0;
    return v;
}

const marvin_image_entry_t *marvin_image_design_default(unsigned design)
{
    const char *n = marvin_image_design_name(design);
    const marvin_image_entry_t *first = NULL;
    for (unsigned i = 0; i < marvin_images_manifest_count; i++) {
        const marvin_image_entry_t *e = &marvin_images_manifest[i];
        if (e->kind != MARVIN_IMAGE_FPGA || e->design != design)
            continue;
        if (n && !strcmp(e->name, n))
            return e;
        if (!first)
            first = e;
    }
    return first;
}

int marvin_image_running_check(int conf_done, int read_ok, const uint8_t *id, unsigned want, char *why, size_t cap)
{
    char w[48], r[48];
    if (why && cap)
        why[0] = 0;
    if (want)
        marvin_image_design_text(want, w, sizeof(w));
    else
        snprintf(w, sizeof(w), "an image of ours");
    if (conf_done == 0) {
        if (why)
            snprintf(why, cap, "no FPGA image is loaded (CONF_DONE low); this needs %s", w);
        return MARVIN_RUNNING_UNCONFIGURED;
    }
    if (!read_ok || !id) {
        if (why)
            snprintf(why, cap, "the FPGA image does not answer at I2C 0xf0 (registers 00-01 unreadable: PA3 high, "
                     "or no image of ours loaded); this needs %s", w);
        return MARVIN_RUNNING_NO_ANSWER;
    }
    if (id[0] != 0x4d) {
        if (why)
            snprintf(why, cap, "the running FPGA image is not one of ours (register 00 = %02x, not 4d: a vendor "
                     "bitstream, or none); this needs %s", id[0], w);
        return MARVIN_RUNNING_NOT_OURS;
    }
    if (want && id[1] != (want & 0xff)) {
        marvin_image_design_text(id[1], r, sizeof(r));
        if (why)
            snprintf(why, cap, "the running image is %s; this needs %s", r, w);
        return MARVIN_RUNNING_OTHER_DESIGN;
    }
    return MARVIN_RUNNING_OK;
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
    const char *n = marvin_image_design_name(design);
    if (n)
        snprintf(out, cap, "%s", n);
    else
        snprintf(out, cap, "design %x", design);
}

int marvin_image_verify_in(const marvin_image_entry_t *tab, unsigned n, const char *label, unsigned design,
                           const uint8_t *data, size_t len, const marvin_image_entry_t **match, char *why, size_t cap)
{
    if (match)
        *match = NULL;
    if (why && cap)
        why[0] = 0;
    if (!label)
        label = "image";
    char hex[65];
    marvin_sha256_hex(data, len, hex);
    const marvin_image_entry_t *hit = NULL;
    unsigned of_design = 0;
    for (unsigned i = 0; i < n; i++) {
        if (tab[i].kind != MARVIN_IMAGE_FPGA)
            continue;
        if (design && tab[i].design == design)
            of_design++;
        if (!hit && tab[i].size == len && !strcmp(tab[i].sha256, hex) && (!design || tab[i].design == design))
            hit = &tab[i];
    }
    if (hit) {
        if (match)
            *match = hit;
        return MARVIN_IMAGE_OK;
    }
    char dn[32];
    design_text(design, dn, sizeof(dn));
    /* listed under another design? */
    for (unsigned i = 0; design && i < n; i++)
        if (tab[i].kind == MARVIN_IMAGE_FPGA && tab[i].size == len && !strcmp(tab[i].sha256, hex)) {
            char other[32];
            design_text(tab[i].design, other, sizeof(other));
            if (why)
                snprintf(why, cap, "%s: not the %s bitstream: it is the %s image %s (design %x), not design %x. "
                         "Load it as %s, or load the %s image.", label, dn, other, tab[i].name, tab[i].design, design,
                         other, dn);
            return MARVIN_IMAGE_OTHER_DESIGN;
        }
    if (design && !of_design) {
        if (why)
        {
            if (marvin_image_design_name(design))
                snprintf(why, cap, "%s: this build of MarvinCapture ships no %s bitstream (design %x)", label, dn,
                         design);
            else
                snprintf(why, cap, "%s: this build of MarvinCapture ships no bitstream for design %x", label, design);
        }
        return MARVIN_IMAGE_UNKNOWN_DESIGN;
    }
    if (!why)
        return MARVIN_IMAGE_NOT_LISTED;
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
        if (tab[i].kind != MARVIN_IMAGE_FPGA || tab[i].design != design)
            continue;
        w = snprintf(why + used, cap - used, "%s%.16s... (%s)", k++ ? (k == of_design ? " or " : ", ") : "",
                     tab[i].sha256, base_name(tab[i].file));
        used += w > 0 ? (size_t)w : 0;
    }
    if (used < cap)
        snprintf(why + used, cap - used, "). Rebuild or reinstall.");
    return MARVIN_IMAGE_NOT_LISTED;
}

int marvin_image_verify(const char *label, unsigned design, const uint8_t *data, size_t len,
                        const marvin_image_entry_t **match, char *why, size_t cap)
{
    return marvin_image_verify_in(marvin_images_manifest, marvin_images_manifest_count, label, design, data, len, match, why,
                                  cap);
}

int marvin_image_verify_file(const char *path, unsigned design, const marvin_image_entry_t **match, char *why,
                             size_t cap)
{
    enum { MAX = 4 << 20 };
    if (match)
        *match = NULL;
    FILE *fp = marvin_fs_fopen(path, "rb");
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
        return MARVIN_IMAGE_UNREADABLE;
    }
    int r = marvin_image_verify(path, design, buf, len, match, why, cap);
    free(buf);
    return r;
}

const marvin_image_entry_t *marvin_image_find(int kind, const char *name)
{
    for (unsigned i = 0; i < marvin_images_manifest_count; i++)
        if (marvin_images_manifest[i].kind == kind && !strcmp(marvin_images_manifest[i].name, name))
            return &marvin_images_manifest[i];
    return NULL;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int marvin_image_stamp(const marvin_image_entry_t *e, uint8_t out[16])
{
    if (!e || !e->sha256 || strlen(e->sha256) != 64 || !out)
        return -1;
    for (unsigned i = 0; i < 64; i++)
        if (hexval(e->sha256[i]) < 0)
            return -1;
    for (unsigned i = 0; i < 16; i++)
        out[i] = (uint8_t)(hexval(e->sha256[2 * i]) << 4 | hexval(e->sha256[2 * i + 1]));
    return 0;
}
