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

#include "marvin_split.h"
#include <stdlib.h>
#include <string.h>

void marvin_split_init(marvin_split_t *h, void (*commit)(void *, const uint8_t *, size_t),
                       void (*split)(void *), void *user)
{
    memset(h, 0, sizeof(*h));
    h->commit = commit;
    h->split = split;
    h->user = user;
    h->min_bytes = MARVIN_SPLIT_MIN_BYTES;
    h->min_seconds = MARVIN_SPLIT_MIN_SECONDS;
    h->last_frame_index = -1;
    h->file_last_frame_index = -1;
}

/* one unit written to the current file */
static void commit_one(marvin_split_t *h, const uint8_t *data, size_t len, long frame_index,
                       double unit_seconds)
{
    h->commit(h->user, data, len);
    h->file_units++;
    h->file_bytes += len;
    if (frame_index >= 0 && frame_index != h->file_last_frame_index) {
        h->file_seconds += unit_seconds;
        h->file_last_frame_index = frame_index;
    }
}

static void reset_file(marvin_split_t *h)
{
    h->file_units = 0;
    h->file_bytes = 0;
    h->file_seconds = 0;
    h->file_last_frame_index = -1;
}

static void drop_items(marvin_split_t *h)
{
    for (size_t i = 0; i < h->count; i++)
        free(h->items[i].data);
    h->count = 0;
    h->pend_bytes = 0;
    h->pend_seconds = 0;
    h->pending = 0;
    h->last_frame_index = -1;
}

static void flush_to_file(marvin_split_t *h)
{
    for (size_t i = 0; i < h->count; i++)
        commit_one(h, h->items[i].data, h->items[i].len, h->items[i].frame_index,
                   h->items[i].unit_seconds);
    drop_items(h);
}

void marvin_split_cancel(marvin_split_t *h)
{
    if (h->pending)
        flush_to_file(h);
}

void marvin_split_flush(marvin_split_t *h) { marvin_split_cancel(h); }

void marvin_split_free(marvin_split_t *h)
{
    drop_items(h);
    free(h->items);
    h->items = NULL;
    h->cap = 0;
}

void marvin_split_new_file(marvin_split_t *h) { reset_file(h); }

int marvin_split_file_real(const marvin_split_t *h)
{
    return h->file_bytes >= h->min_bytes && h->file_seconds >= h->min_seconds;
}

int marvin_split_begin(marvin_split_t *h)
{
    if (h->pending)
        return 1;
    if (h->file_units == 0 || !marvin_split_file_real(h))
        return 0;
    h->pending = 1;
    return 1;
}

void marvin_split_push(marvin_split_t *h, const uint8_t *data, size_t len, long frame_index,
                       double unit_seconds)
{
    if (!h->pending) {
        commit_one(h, data, len, frame_index, unit_seconds);
        return;
    }
    if (h->count == h->cap) {
        size_t ncap = h->cap ? h->cap * 2 : 64;
        marvin_split_item_t *n = realloc(h->items, ncap * sizeof(*n));
        if (!n) { /* out of memory: give up on the lookahead, keep the data */
            flush_to_file(h);
            commit_one(h, data, len, frame_index, unit_seconds);
            return;
        }
        h->items = n;
        h->cap = ncap;
    }
    uint8_t *copy = malloc(len ? len : 1);
    if (!copy) {
        flush_to_file(h);
        commit_one(h, data, len, frame_index, unit_seconds);
        return;
    }
    memcpy(copy, data, len);
    h->items[h->count].data = copy;
    h->items[h->count].len = len;
    h->items[h->count].frame_index = frame_index;
    h->items[h->count].unit_seconds = unit_seconds;
    h->count++;
    h->pend_bytes += len;
    if (frame_index >= 0 && frame_index != h->last_frame_index) {
        h->pend_seconds += unit_seconds;
        h->last_frame_index = frame_index;
    }
    if (h->pend_bytes >= h->min_bytes && h->pend_seconds >= h->min_seconds) {
        /* a real segment: commit the split, then the held units go to the new file */
        h->split(h->user);
        reset_file(h);
        flush_to_file(h);
    }
}
