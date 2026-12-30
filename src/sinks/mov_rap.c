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
 * Makes a finished HDV MOV seekable in players that do not know QuickTime's 'stps' atom.
 *
 * HDV has open GOPs. FFmpeg's MOV muxer lists their I pictures in 'stps' (partial sync samples),
 * as QuickTime does, and only closed GOPs' in 'stss': in our files that is the first picture
 * alone. VLC reads only 'stss', so it decoded from the start of the file for every seek. The
 * muxer has no option for this. ISO files mark such pictures with the 'rap ' sample group
 * (ISO/IEC 14496-12, random access points that are not sync samples), which VLC and FFmpeg read:
 * mov_add_rap_group() adds that group for the 'stps' samples and leaves 'stss' and 'stps' as they
 * are, so a reader that knows them still sees that the leading B pictures need the GOP before.
 *
 * The new moov goes to the end of the file, and only then is the old one turned into a 'free'
 * atom: the file is playable at every moment, also if the drive is full or the power goes.
 */

/* before any header: 64-bit off_t (MinGW, 32-bit Linux) */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "sinks_internal.h"
#include "../core/marvin_fs.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOOV_MAX (512u * 1024 * 1024)

static uint32_t rb32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void wb32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* The first atom of this type in b[from, to): its offset, or 0 (no atom we look for is at 0). */
static size_t find_atom(const uint8_t *b, size_t from, size_t to, const char *type)
{
    while (from + 8 <= to) {
        uint32_t n = rb32(b + from);
        if (n < 8 || n > to - from)
            return 0;
        if (memcmp(b + from + 4, type, 4) == 0)
            return from;
        from += n;
    }
    return 0;
}

/* The moov atom b[0, len) with the 'rap ' group added to the track that has 'stps': a new buffer
 * (its length in *out_len), or NULL: *out_len 0 if there is nothing to add, else -1 (an error). */
static uint8_t *moov_with_rap(const uint8_t *b, size_t len, long long *out_len)
{
    static const char *const path[] = { "mdia", "minf", "stbl" };
    size_t at[5] = { 0 };   /* moov, trak, mdia, minf, stbl: the atoms that grow */
    size_t stps = 0;
    *out_len = 0;
    for (size_t t = 8; !stps && (t = find_atom(b, t, len, "trak")) != 0; t += rb32(b + t)) {
        at[1] = t;
        size_t p = t;
        for (int i = 0; i < 3 && p; i++)
            p = at[2 + i] = find_atom(b, p + 8, p + rb32(b + p), path[i]);
        if (p)
            stps = find_atom(b, p + 8, p + rb32(b + p), "stps");
    }
    if (!stps)
        return NULL;            /* closed GOPs only: 'stss' has them all */

    *out_len = -1;
    size_t stbl = at[4], stbl_end = stbl + rb32(b + stbl);
    size_t stsz = find_atom(b, stbl + 8, stbl_end, "stsz");
    if (!stsz || rb32(b + stsz) < 20 || rb32(b + stps) < 16)
        return NULL;
    uint32_t samples = rb32(b + stsz + 16), n = rb32(b + stps + 12);
    if (n > (rb32(b + stps) - 16) / 4)
        return NULL;

    /* sgpd (one description: number of leading pictures not given), then sbgp: runs of samples,
     * at most two per 'stps' entry and one at the end */
    size_t cap = len + 25 + 20 + ((size_t)n * 2 + 1) * 8;
    uint8_t *o = cap <= UINT32_MAX ? malloc(cap) : NULL;
    if (!o)
        return NULL;
    memcpy(o, b, stbl_end);
    uint8_t *w = o + stbl_end;
    wb32(w, 25);
    memcpy(w + 4, "sgpd", 4);
    wb32(w + 8, 1u << 24);      /* version 1 */
    memcpy(w + 12, "rap ", 4);
    wb32(w + 16, 1);            /* default_length */
    wb32(w + 20, 1);            /* entries */
    w[24] = 0;
    w += 25;

    uint8_t *sbgp = w;
    memcpy(w + 4, "sbgp", 4);
    wb32(w + 8, 0);
    memcpy(w + 12, "rap ", 4);
    w += 20;
    uint32_t runs = 0, next = 1;    /* samples count from 1 */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t s = rb32(b + stps + 16 + (size_t)i * 4);
        if (s < next || s > samples) {
            free(o);
            return NULL;
        }
        if (s > next) {
            wb32(w, s - next);
            wb32(w + 4, 0);
            w += 8;
            runs++;
        }
        wb32(w, 1);
        wb32(w + 4, 1);
        w += 8;
        runs++;
        next = s + 1;
    }
    if (next <= samples) {
        wb32(w, samples - next + 1);
        wb32(w + 4, 0);
        w += 8;
        runs++;
    }
    wb32(sbgp, (uint32_t)(w - sbgp));
    wb32(sbgp + 16, runs);

    uint32_t grown = (uint32_t)(w - (o + stbl_end));
    memcpy(w, b + stbl_end, len - stbl_end);
    for (int i = 0; i < 5; i++)
        wb32(o + at[i], rb32(b + at[i]) + grown);
    *out_len = (long long)(len + grown);
    return o;
}

long long mov_add_rap_group(const char *path)
{
    long long added = -1, size = marvin_fs_size(path), pos = 0, moov_at = -1, new_len = 0;
    uint8_t *moov = NULL, *out = NULL;
    size_t moov_len = 0;
    FILE *f = marvin_fs_fopen(path, "r+b");
    if (!f)
        return -1;

    /* the moov, after the mdat (we write no faststart files) */
    while (pos + 8 <= size) {
        uint8_t h[16];
        if (fseeko(f, (off_t)pos, SEEK_SET) != 0 || fread(h, 1, 8, f) != 8)
            goto out;
        long long n = rb32(h);
        if (n == 1) {
            if (fread(h + 8, 1, 8, f) != 8)
                goto out;
            n = (long long)((uint64_t)rb32(h + 8) << 32 | rb32(h + 12));
        }
        if (n < 8 || n > size - pos)
            goto out;
        if (memcmp(h + 4, "moov", 4) == 0) {
            moov_at = pos;
            moov_len = (size_t)n;
            break;
        }
        pos += n;
    }
    if (moov_at < 0 || moov_len > MOOV_MAX || !(moov = malloc(moov_len)) ||
        fseeko(f, (off_t)moov_at, SEEK_SET) != 0 || fread(moov, 1, moov_len, f) != moov_len)
        goto out;
    out = moov_with_rap(moov, moov_len, &new_len);
    if (!out) {
        added = new_len;        /* 0: nothing to add */
        goto out;
    }

    /* 'free' until all of it is written, then the new one counts, then the old one no longer */
    memcpy(out + 4, "free", 4);
    if (fseeko(f, (off_t)size, SEEK_SET) != 0 || fwrite(out, 1, (size_t)new_len, f) != (size_t)new_len ||
        fflush(f) != 0)
        goto out;
    if (fseeko(f, (off_t)(size + 4), SEEK_SET) != 0 || fwrite("moov", 1, 4, f) != 4 || fflush(f) != 0)
        goto out;
    if (fseeko(f, (off_t)(moov_at + 4), SEEK_SET) != 0 || fwrite("free", 1, 4, f) != 4 || fflush(f) != 0)
        goto out;
    added = new_len;
out:
    if (fclose(f) != 0)
        added = -1;
    free(moov);
    free(out);
    return added;
}
