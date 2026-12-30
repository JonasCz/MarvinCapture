/* Pinnacle Studio 500-USB open driver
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

/* The raw samples the software decoder gets, into files: marvin_rawsamples.h. */

#include "marvin_rawsamples.h"

#include "../core/marvin_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RS_PATH_MAX 1024
#define RS_BUF (1u << 20)   /* per file: the split S-Video bytes are collected before fwrite */

struct marvin_rawsamples {
    char base[RS_PATH_MAX - 16];  /* + ".ntsc.cvbs.u8": the paths fit RS_PATH_MAX */
    FILE *fy, *fc;           /* fc: S-Video only */
    uint8_t *by, *bc;
    size_t ny, nc;
    int writing;             /* this run is written */
    int have_y;              /* S-Video: the run's last byte was a Y, its C still to come */
    uint8_t y_pending;
    marvin_rawsamples_stats_t st;
};

void marvin_rawsamples_paths(const char *base, int svideo, int ntsc, char *y, char *c, size_t cap)
{
    const char *std = ntsc ? "ntsc" : "pal";
    if (y)
        snprintf(y, cap, "%s.%s.%s", base, std, svideo ? "y.u8" : "cvbs.u8");
    if (c) {
        if (svideo)
            snprintf(c, cap, "%s.%s.c.u8", base, std);
        else if (cap)
            c[0] = 0;
    }
}

int marvin_rawsamples_exists(const char *base, char *name, size_t cap)
{
    char p[6][RS_PATH_MAX];
    for (int ntsc = 0; ntsc < 2; ntsc++) {
        marvin_rawsamples_paths(base, 1, ntsc, p[3 * ntsc], p[3 * ntsc + 1], RS_PATH_MAX);
        marvin_rawsamples_paths(base, 0, ntsc, p[3 * ntsc + 2], NULL, RS_PATH_MAX);
    }
    for (int i = 0; i < 6; i++)
        if (marvin_fs_exists(p[i])) {
            if (name && cap)
                snprintf(name, cap, "%s", p[i]);
            return 1;
        }
    return 0;
}

marvin_rawsamples_t *marvin_rawsamples_new(const char *base)
{
    if (!base || !base[0] || strlen(base) + 16 >= RS_PATH_MAX)
        return NULL;
    marvin_rawsamples_t *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    snprintf(w->base, sizeof(w->base), "%s", base);
    return w;
}

static void say(char *why, size_t cap, const char *fmt, const char *a, const char *b)
{
    if (why && cap)
        snprintf(why, cap, fmt, a, b);
}

static void flush_bufs(marvin_rawsamples_t *w)
{
    if (w->ny && fwrite(w->by, 1, w->ny, w->fy) != w->ny)
        w->st.write_error = 1;
    if (w->nc && fwrite(w->bc, 1, w->nc, w->fc) != w->nc)
        w->st.write_error = 1;
    w->ny = w->nc = 0;
}

static void end_run(marvin_rawsamples_t *w)
{
    if (w->have_y)
        w->st.odd_byte = 1;   /* a Y without its C: dropped, so the two files stay in step */
    w->have_y = 0;
    if (w->fy)
        flush_bufs(w);
}

int marvin_rawsamples_start(marvin_rawsamples_t *w, int svideo, int ntsc, char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    if (!w)
        return 0;
    end_run(w);
    w->writing = 0;
    if (w->st.write_error)
        return -1;
    svideo = svideo != 0;
    ntsc = ntsc != 0;
    if (!w->st.started) {
        char py[RS_PATH_MAX], pc[RS_PATH_MAX], there[RS_PATH_MAX];
        if (marvin_rawsamples_exists(w->base, there, sizeof(there))) {
            say(why, cap, "%s is already there (raw samples are never written over it)%s", there, "");
            return 0;
        }
        marvin_rawsamples_paths(w->base, svideo, ntsc, py, pc, sizeof(py));
        w->by = malloc(RS_BUF);
        w->bc = svideo ? malloc(RS_BUF) : NULL;
        if (!w->by || (svideo && !w->bc)) {
            say(why, cap, "out of memory%s%s", "", "");
            return 0;
        }
        w->fy = marvin_fs_fopen(py, "wb");
        w->fc = svideo && w->fy ? marvin_fs_fopen(pc, "wb") : NULL;
        if (!w->fy || (svideo && !w->fc)) {
            say(why, cap, "cannot create %s%s", !w->fy ? py : pc, "");
            if (w->fy) {
                fclose(w->fy);
                marvin_fs_remove(py);
            }
            w->fy = w->fc = NULL;
            return 0;
        }
        setvbuf(w->fy, NULL, _IOFBF, 4 << 20);
        if (w->fc)
            setvbuf(w->fc, NULL, _IOFBF, 4 << 20);
        w->st.started = 1;
        w->st.svideo = svideo;
        w->st.ntsc = ntsc;
    } else if (svideo != w->st.svideo || ntsc != w->st.ntsc) {
        w->st.runs_skipped++;
        int in = svideo != w->st.svideo;
        say(why, cap, "this run is %s, the files hold %s: not written",
            in ? (svideo ? "S-Video" : "composite") : (ntsc ? "NTSC" : "PAL"),
            in ? (w->st.svideo ? "S-Video" : "composite") : (w->st.ntsc ? "NTSC" : "PAL"));
        return 0;
    }
    if (w->st.runs && why && cap)
        snprintf(why, cap, "run %u starts at sample %llu (%.3f s into the files): a break in the time base",
                 w->st.runs + 1, (unsigned long long)w->st.samples, (double)w->st.samples / 13.5e6);
    w->st.runs++;
    w->writing = 1;
    return 1;
}

void marvin_rawsamples_write(void *user, const uint8_t *p, size_t len)
{
    marvin_rawsamples_t *w = user;
    if (!w || !w->writing || w->st.write_error || !len)
        return;
    if (!w->st.svideo) {
        if (fwrite(p, 1, len, w->fy) != len)
            w->st.write_error = 1;
        w->st.samples += len;
        return;
    }
    size_t i = 0;
    if (w->have_y) {
        if (w->ny == RS_BUF)
            flush_bufs(w);
        w->by[w->ny++] = w->y_pending;
        w->bc[w->nc++] = p[0];
        w->have_y = 0;
        w->st.samples++;
        i = 1;
    }
    while (i + 1 < len) {
        if (w->ny == RS_BUF)
            flush_bufs(w);
        size_t room = RS_BUF - w->ny, pairs = (len - i) / 2;
        if (pairs > room)
            pairs = room;
        uint8_t *y = w->by + w->ny, *c = w->bc + w->nc;
        const uint8_t *s = p + i;
        for (size_t k = 0; k < pairs; k++) {
            y[k] = s[2 * k];
            c[k] = s[2 * k + 1];
        }
        w->ny += pairs;
        w->nc += pairs;
        w->st.samples += pairs;
        i += 2 * pairs;
    }
    if (i < len) {
        w->y_pending = p[i];
        w->have_y = 1;
    }
    if (w->ny == RS_BUF)
        flush_bufs(w);
}

const marvin_rawsamples_stats_t *marvin_rawsamples_stats(const marvin_rawsamples_t *w)
{
    return w ? &w->st : NULL;
}

int marvin_rawsamples_close(marvin_rawsamples_t *w)
{
    if (!w)
        return 0;
    end_run(w);
    if (w->fy && fclose(w->fy) != 0)
        w->st.write_error = 1;
    if (w->fc && fclose(w->fc) != 0)
        w->st.write_error = 1;
    int rc = w->st.write_error ? -1 : 0;
    free(w->by);
    free(w->bc);
    free(w);
    return rc;
}
