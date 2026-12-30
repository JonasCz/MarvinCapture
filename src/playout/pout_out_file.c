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

#include "pout_out.h"

#include "marvin_log.h"
#include "marvin_naming.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CIP_BYTES 8u
#define DV_BLOCK 480u           /* DV: one data block (DBS 0x78) per data packet: 6 DIF blocks */
#define SRC_PACKET 192u         /* HDV: 4-byte source packet header + 188-byte TS packet */
#define TS_PACKET 188u
#define DV_FRAME_MAX 144000u

typedef struct {
    pout_out_t base; /* first: pout_out_t * converts to file_out_t * */
    FILE *fp;
    int started, failed;
    /* DV: the frame being collected; written whole, from a frame start (DIF block 0) on */
    uint8_t frame[DV_FRAME_MAX];
    size_t frame_len, frame_size;
    int dv_synced;
    /* CIP continuity: DBC of the next data block, once a data packet has been seen */
    int have_dbc;
    unsigned dbc;
    unsigned long dbc_errors;
    /* the files written: names[0] is the path given, the others follow format switches */
    char **names;
    int nnames;
    int have_media;
    pout_media_t media;     /* the kind of the file being written */
} file_out_t;

static int file_start(pout_out_t *o)
{
    file_out_t *f = (file_out_t *)o;
    if (f->started)
        return -1;
    f->frame_len = 0;
    f->dv_synced = 0;
    f->have_dbc = 0;
    f->started = 1;
    return 0;
}

static int put(file_out_t *f, const uint8_t *p, size_t n)
{
    return fwrite(p, 1, n, f->fp) == n ? 0 : -1;
}

/* The first DIF block of a DV frame: the header section (SCT 0) of DIF sequence 0, DBN 0. */
static int dv_frame_start(const uint8_t *p)
{
    return (p[0] & 0xE0u) == 0 && (p[1] >> 4) == 0 && p[2] == 0;
}

static int dv_block(file_out_t *f, const uint8_t *cip, const uint8_t *p)
{
    if (dv_frame_start(p)) {
        if (f->frame_len)
            marvin_logf(MARVIN_LOG_DEBUG, "playout file output: dropping a DV frame cut short (%zu bytes)\n", f->frame_len);
        f->frame_len = 0;
        f->frame_size = (cip[5] & 0x80u) ? 144000u : 120000u; /* FDF 50/60 bit */
        f->dv_synced = 1;
    }
    if (!f->dv_synced)
        return 0;
    memcpy(f->frame + f->frame_len, p, DV_BLOCK);
    f->frame_len += DV_BLOCK;
    if (f->frame_len < f->frame_size)
        return 0;
    f->frame_len = 0;
    f->dv_synced = 0;       /* the next frame starts with its own DIF block 0 */
    return put(f, f->frame, f->frame_size);
}

/* One isochronous packet: the CIP header (IEC 61883-1, two quadlets) and its data blocks. DV
 * (FMT 0): 480 bytes of DIF. HDV (FMT 0x20, 61883-4): whole 192-byte source packets, whose TS
 * packets are written without the 4-byte source packet header. An empty packet carries no data. */
static int file_packet(pout_out_t *o, const uint8_t *pkt, unsigned len)
{
    file_out_t *f = (file_out_t *)o;
    if (!f->started || f->failed || len < CIP_BYTES || (len & 3u))
        goto fail;
    unsigned dbs = pkt[1];
    unsigned fn = pkt[2] >> 6;
    unsigned fmt = pkt[4] & 0x3Fu;
    unsigned payload = len - CIP_BYTES;
    if (payload == 0)
        return 0;
    unsigned blocks = dbs ? payload / (dbs * 4u) : 0;
    if (!blocks || payload % (dbs * 4u))
        goto fail;
    if (f->have_dbc && pkt[3] != f->dbc)
        f->dbc_errors++;
    f->have_dbc = 1;
    f->dbc = (pkt[3] + blocks) & 0xFFu;
    const uint8_t *p = pkt + CIP_BYTES;
    if (fmt == 0x00 && dbs * 4u == DV_BLOCK && fn == 0) {
        for (unsigned i = 0; i < blocks; i++)
            if (dv_block(f, pkt, p + i * DV_BLOCK))
                goto fail;
        return 0;
    }
    if (fmt == 0x20 && payload % SRC_PACKET == 0) {
        for (unsigned i = 0; i < payload / SRC_PACKET; i++)
            if (put(f, p + i * SRC_PACKET + 4u, TS_PACKET))
                goto fail;
        return 0;
    }
fail:
    f->failed = 1;
    return -1;
}

static void file_stop(pout_out_t *o)
{
    file_out_t *f = (file_out_t *)o;
    if (!f->started)
        return;
    f->frame_len = 0;   /* a DV frame cut short is dropped */
    f->dv_synced = 0;
    f->started = 0;
    if (f->dbc_errors)
        marvin_logf(MARVIN_LOG_INFO, "playout file output: %lu DBC discontinuities\n", f->dbc_errors);
    fflush(f->fp);
}

static void file_destroy(pout_out_t *o)
{
    file_out_t *f = (file_out_t *)o;
    file_stop(o);
    if (f->fp)
        fclose(f->fp);
    for (int i = 0; i < f->nnames; i++)
        free(f->names[i]);
    free(f->names);
    free(f);
}

static int name_add(file_out_t *f, const char *path)
{
    char **n = (char **)realloc(f->names, (size_t)(f->nnames + 1) * sizeof(*n));
    if (!n)
        return -1;
    f->names = n;
    size_t len = strlen(path) + 1;
    n[f->nnames] = (char *)malloc(len);
    if (!n[f->nnames])
        return -1;
    memcpy(n[f->nnames], path, len);
    f->nnames++;
    return 0;
}

/* NAME-000N.EXT: the path given without a .dv/.m2t/.ts extension, the number of the file (as a
 * capture numbers scenes, marvin_naming.c) and the extension of the kind. */
static int next_name(const file_out_t *f, pout_media_t media, char *out, size_t cap)
{
    char base[1024], tmp[1024];
    const char *first = f->names[0];
    if (marvin_naming_strip_extension(first, "dv", base, sizeof base) != 0 ||
        marvin_naming_strip_extension(base, "m2t", tmp, sizeof tmp) != 0 ||
        marvin_naming_strip_extension(tmp, "ts", base, sizeof base) != 0)
        return -1;
    marvin_naming_opts_t opts = { 0, 1, (unsigned)f->nnames + 1 };
    return marvin_naming_build(base, &opts, media == POUT_MEDIA_HDV ? "m2t" : "dv", out, cap);
}

static int file_format(pout_out_t *o, const pout_frame_fmt_t *fmt)
{
    file_out_t *f = (file_out_t *)o;
    if (!f->have_media) {
        f->have_media = 1;
        f->media = fmt->media;
        return 0;
    }
    if (fmt->media == f->media)
        return 0;       /* PAL <-> NTSC, 1080i <-> 720p: the same file */
    char path[1100];
    if (!f->started || next_name(f, fmt->media, path, sizeof path) != 0) {
        f->failed = 1;
        return -1;
    }
    /* finish the file of the old kind, start the next one */
    file_stop(o);
    fclose(f->fp);
    f->fp = fopen(path, "wb");
    if (!f->fp || name_add(f, path) != 0) {
        f->failed = 1;
        return -1;
    }
    f->media = fmt->media;
    marvin_logf(MARVIN_LOG_INFO, "playout: the format changes, continuing in %s\n", path);
    return file_start(o);
}

unsigned long pout_out_file_dbc_errors(const pout_out_t *o)
{
    return o && o->start == file_start ? ((const file_out_t *)o)->dbc_errors : 0;
}

int pout_out_file_count(const pout_out_t *o)
{
    return o && o->start == file_start ? ((const file_out_t *)o)->nnames : 0;
}

const char *pout_out_file_name(const pout_out_t *o, int i)
{
    if (!o || o->start != file_start)
        return NULL;
    const file_out_t *f = (const file_out_t *)o;
    return i >= 0 && i < f->nnames ? f->names[i] : NULL;
}

pout_out_t *pout_out_file_create(const char *path, char *err, size_t err_cap)
{
    file_out_t *f = (file_out_t *)calloc(1, sizeof *f);
    if (!f) {
        if (err && err_cap)
            snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    f->fp = fopen(path, "wb");
    if (!f->fp) {
        if (err && err_cap)
            snprintf(err, err_cap, "cannot create %s", path);
        free(f);
        return NULL;
    }
    f->base.start = file_start;
    f->base.packet = file_packet;
    f->base.stop = file_stop;
    f->base.destroy = file_destroy;
    f->base.format = file_format;
    f->base.priv = f;
    if (name_add(f, path) != 0) {
        fclose(f->fp);
        free(f);
        if (err && err_cap)
            snprintf(err, err_cap, "out of memory");
        return NULL;
    }
    return &f->base;
}
