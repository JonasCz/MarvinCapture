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

/* The raw samples the software decoder gets (araw), into files: MarvinCaptureCLI
 * --write-raw-samples BASE (docs/reference/analog-engine.md#raw-samples). Hardware-free.
 *
 * The bytes are marvin_anacap's on_raw stream (marvin_anacap_raw_fn): exactly what goes to the decoder,
 * in stream order, lost records filled with the last pair, S-Video Y first once the Y / C phase is
 * known. Written as one byte per sample at the line-locked 13.5 MHz, one file per signal; the
 * names carry the format, everything else follows from it (864 samples a line PAL, 858 NTSC; the
 * length from the file size):
 *
 *   S-Video    BASE.pal.y.u8 (luma) and BASE.pal.c.u8 (chroma), the same length, sample i of one is
 *              sample i of the other (NTSC: BASE.ntsc.y.u8, BASE.ntsc.c.u8)
 *   composite  BASE.pal.cvbs.u8 / BASE.ntsc.cvbs.u8
 *
 * The format (input and standard) is fixed by the first run; a later run with another one is not
 * written. Runs one after another are appended: each start after the first is a break in the time
 * base, which marvin_rawsamples_start reports (the session logs it). Not thread-safe: one thread at a
 * time (the analog run thread; close after it ended). */

#ifndef MARVIN_RAWSAMPLES_H
#define MARVIN_RAWSAMPLES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct marvin_rawsamples marvin_rawsamples_t;

/* The file names for BASE: y / c (S-Video) or cvbs (composite, in y; c gets ""). */
void marvin_rawsamples_paths(const char *base, int svideo, int ntsc, char *y, char *c, size_t cap);

/* 1 if any file BASE could write (any input and standard) is already there; name gets the first one. */
int marvin_rawsamples_exists(const char *base, char *name, size_t cap);

/* Nothing is created yet: the files are made by the first marvin_rawsamples_start. NULL when out of
 * memory or base is empty / too long. */
marvin_rawsamples_t *marvin_rawsamples_new(const char *base);

/* A run begins with this input and standard (svideo 0 = composite: one byte per sample; ntsc 0 =
 * PAL). The first call creates the files (refused when one is there: never overwritten). Returns 1
 * when this run's bytes are written, 0 when not (another format than the first run's, or the
 * files could not be made: why says so), -1 after a write error. A run after the first is written
 * too (1) and why then says where it starts in the files (a break in the time base). */
int marvin_rawsamples_start(marvin_rawsamples_t *w, int svideo, int ntsc, char *why, size_t cap);

/* The run's bytes (marvin_anacap_raw_fn: user = w). Ignored when the run is not written. */
void marvin_rawsamples_write(void *w, const uint8_t *data, size_t len);

typedef struct {
    int started;              /* the files exist */
    int svideo, ntsc;
    unsigned runs;            /* runs written */
    unsigned runs_skipped;    /* runs with another format */
    uint64_t samples;         /* per file */
    int odd_byte;             /* S-Video: a run ended after a Y without its C (dropped) */
    int write_error;
} marvin_rawsamples_stats_t;

const marvin_rawsamples_stats_t *marvin_rawsamples_stats(const marvin_rawsamples_t *w);

/* Closes the files and frees w. 0, or -1 when any write failed. */
int marvin_rawsamples_close(marvin_rawsamples_t *w);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_RAWSAMPLES_H */
