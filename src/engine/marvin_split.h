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
 * Split lookahead: a content-triggered file split (scene cut) is only
 * committed once the new segment is "real", i.e. has reached both
 * MARVIN_SPLIT_MIN_BYTES and MARVIN_SPLIT_MIN_SECONDS. Until then the new
 * segment's units are held in memory; if the capture ends, or another
 * split triggers, before that, the held units are written to the CURRENT
 * (previous) file and the pending split is dropped. This keeps a few odd
 * frames with a weird timecode at the end of a capture/scene/tape from
 * producing a tiny useless file.
 *
 * The other side of a cut is guarded too: a split is ignored while the
 * current file itself is still below both minimums (a file a capture, pass,
 * size cut or format change opened, that got only a few frames before the
 * cut, e.g. a stale frame the deck sends before the tape's own). Those units
 * then stay at the start of the file the new segment goes on in. The session
 * drops such a head instead when none of it was written yet (scene_cut()).
 *
 * Only content triggers go through here. The size cut (FAT32's 4 GiB,
 * size_cut_begin() in marvin_session.c) is a hard cut and does not: it cancels a
 * pending split first, like a format change.
 *
 * The module is pure (callbacks only), so it is unit tested without a
 * session.
 */

#ifndef MARVIN_SPLIT_H
#define MARVIN_SPLIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_SPLIT_MIN_BYTES (1024 * 1024)
#define MARVIN_SPLIT_MIN_SECONDS 1.0

typedef struct {
    uint8_t *data;
    size_t len;
    long frame_index;
    double unit_seconds;
} marvin_split_item_t;

typedef struct {
    /* write one unit to the file that is currently open */
    void (*commit)(void *user, const uint8_t *data, size_t len);
    /* close the current file and open the next one; commit() then writes to it */
    void (*split)(void *user);
    void *user;
    size_t min_bytes;
    double min_seconds;

    uint64_t file_units; /* units committed to the current file */
    size_t file_bytes;   /* their bytes */
    double file_seconds; /* and duration (distinct frame indexes) */
    long file_last_frame_index;
    int pending;
    marvin_split_item_t *items;
    size_t count, cap;
    size_t pend_bytes;
    double pend_seconds;
    long last_frame_index;
} marvin_split_t;

void marvin_split_init(marvin_split_t *h, void (*commit)(void *, const uint8_t *, size_t),
                       void (*split)(void *), void *user);

/* One unit, in stream order. frame_index identifies the frame/GOP (several
 * units may share one, e.g. PAT/PMT before a picture; pass -1 for units that
 * carry no time); unit_seconds is the duration of a NEW frame index. Writes
 * straight to the file, or holds it while a split is pending (and performs
 * the split once the segment is big and long enough). */
void marvin_split_push(marvin_split_t *h, const uint8_t *data, size_t len, long frame_index,
                       double unit_seconds);

/* Cancel a pending split: held units go to the current file. */
void marvin_split_cancel(marvin_split_t *h);

/* A content split triggers at the next unit pushed. Returns 1 if a split is
 * now pending, 0 if ignored: the current file is still below min_bytes or
 * min_seconds (empty, or a few frames a new file would leave behind as a tiny
 * one), so the new segment goes on in it. Cancel first if one may already be
 * pending. */
int marvin_split_begin(marvin_split_t *h);

/* End of capture/pass: same as cancel. */
void marvin_split_flush(marvin_split_t *h);

/* Drop everything held (session teardown). */
void marvin_split_free(marvin_split_t *h);

/* The current file has reached min_bytes and min_seconds (a split would not
 * leave a tiny one behind). */
int marvin_split_file_real(const marvin_split_t *h);

/* The caller opened a fresh file by other means (new pass): counters reset. */
void marvin_split_new_file(marvin_split_t *h);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SPLIT_H */
