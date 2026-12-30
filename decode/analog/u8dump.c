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

/* u8dump: a rawcap capture's samples (fw-acap-capture's .u8: composite one byte a sample, S-Video
 * Y/C pairs, Y first) as an araw image's USB stream, written as a MarvinFpgaTool
 * fw-acap-capture --raw dump (anacap_synth.h: 432-pair records, uncoded, with the audio
 * pattern; 512-byte packets on both endpoints). The app's replay (MARVIN_REPLAY=FILE
 * MarvinCaptureCLI ...) then runs the real software decoder on a real picture without a unit: the
 * replay pacing, the decoder's speed in the session, the host ring. A developer tool.
 *
 * Usage: u8dump IN.u8 OUT.bin [--svideo] [--ntsc] [--skip SECONDS] [--seconds S (10)] */

#include "anacap_synth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE *f;
    int svideo;
    uint8_t *buf;          /* the file's bytes from pair base on */
    int64_t base, n;       /* pairs in buf */
    int64_t pairs;         /* pairs to give */
} src_t;

static void raw_pair(void *user, int64_t p, uint8_t *y, uint8_t *c)
{
    src_t *s = user;
    int64_t bpp = s->svideo ? 2 : 1;
    if (p < s->base || p >= s->base + s->n) {
        /* the stream asks in order: refill from p on */
        size_t want = (size_t)(1 << 20);
        s->base = p;
        size_t got = fread(s->buf, (size_t)bpp, want, s->f);
        s->n = (int64_t)got;
        if (!got) {
            *y = 0x40;
            *c = 0x80;
            return;
        }
    }
    const uint8_t *q = s->buf + (p - s->base) * bpp;
    *y = q[0];
    *c = s->svideo ? q[1] : 0x80;
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL;
    int svideo = 0, ntsc = 0;
    double skip = 0, secs = 10;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--svideo"))
            svideo = 1;
        else if (!strcmp(argv[i], "--ntsc"))
            ntsc = 1;
        else if (!strcmp(argv[i], "--skip") && i + 1 < argc)
            skip = atof(argv[++i]);
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
            secs = atof(argv[++i]);
        else if (!in)
            in = argv[i];
        else if (!out)
            out = argv[i];
        else
            in = NULL;
    }
    if (!in || !out) {
        fprintf(stderr, "usage: u8dump IN.u8 OUT.bin [--svideo] [--ntsc] [--skip SECONDS] [--seconds S (10)]\n");
        return 2;
    }
    src_t s;
    memset(&s, 0, sizeof(s));
    s.svideo = svideo;
    s.f = fopen(in, "rb");
    s.buf = malloc((size_t)2 << 20);
    FILE *o = fopen(out, "wb");
    if (!s.f || !o || !s.buf) {
        fprintf(stderr, "u8dump: cannot open %s / %s\n", in, out);
        return 1;
    }
    double rate = 13.5e6;   /* pairs a second */
    long long off = (long long)(skip * rate) * (svideo ? 2 : 1);
    if (off && fseek(s.f, (long)off, SEEK_SET) != 0) {
        fprintf(stderr, "u8dump: cannot skip to %lld\n", off);
        return 1;
    }
    s.base = -1;
    asyn_t a;
    asyn_init(&a, ntsc, 1);
    a.decimated = !svideo;
    a.phase = 0;
    a.start_line = 1;
    a.raw_pair = raw_pair;
    a.cuser = &s;
    a.on_packet = asyn_dump_packet;
    a.user = o;
    asyn_start(&a);
    asyn_run(&a, (int64_t)(secs * rate));
    asyn_pad(&a);
    fclose(o);
    fclose(s.f);
    printf("%s: %.1f s of %s %s, %llu records, %llu packets\n", out, secs, ntsc ? "NTSC" : "PAL",
           svideo ? "S-Video" : "composite", (unsigned long long)a.records, (unsigned long long)a.packets);
    free(s.buf);
    return 0;
}
