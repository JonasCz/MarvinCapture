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

#include "marvin_holdback.h"
#include <stdlib.h>
#include <string.h>

void marvin_holdback_init(marvin_holdback_t *q, void (*commit)(void *, const uint8_t *, size_t, long),
                          void *user)
{
    memset(q, 0, sizeof(*q));
    q->commit = commit;
    q->user = user;
    q->max_bytes = MARVIN_HOLD_MAX_BYTES;
}

static marvin_hold_item_t *at(marvin_holdback_t *q, size_t i)
{
    return &q->items[(q->head + i) % q->cap];
}

/* Commits and frees the oldest unit. */
static void pop_commit(marvin_holdback_t *q)
{
    marvin_hold_item_t *it = at(q, 0);
    if (q->commit)
        q->commit(q->user, it->data, it->len, it->frame_index);
    free(it->data);
    it->data = NULL;
    q->bytes -= it->len;
    q->head = (q->head + 1) % q->cap;
    q->count--;
    if (q->count == 0)
        q->head = 0;
}

static int grow(marvin_holdback_t *q)
{
    size_t ncap = q->cap ? q->cap * 2 : 64;
    marvin_hold_item_t *n = malloc(ncap * sizeof(*n));
    if (!n)
        return -1;
    for (size_t i = 0; i < q->count; i++)
        n[i] = *at(q, i);
    free(q->items);
    q->items = n;
    q->cap = ncap;
    q->head = 0;
    return 0;
}

void marvin_holdback_push(marvin_holdback_t *q, const uint8_t *data, size_t len, long frame_index,
                          unsigned flags)
{
    uint8_t *copy = NULL;
    if (q->count < q->cap || grow(q) == 0)
        copy = malloc(len ? len : 1);
    if (!copy) { /* out of memory: give up holding, keep the data and its order */
        marvin_holdback_flush(q);
        if (q->commit)
            q->commit(q->user, data, len, frame_index);
        return;
    }
    memcpy(copy, data, len);
    marvin_hold_item_t *it = at(q, q->count);
    it->data = copy;
    it->len = len;
    it->frame_index = frame_index;
    it->flags = flags;
    q->count++;
    q->bytes += len;
    while (q->max_bytes && q->bytes > q->max_bytes && q->count > 1)
        pop_commit(q);
}

void marvin_holdback_release_before(marvin_holdback_t *q, long frame_index)
{
    while (q->count && at(q, 0)->frame_index < frame_index)
        pop_commit(q);
}

void marvin_holdback_cut(marvin_holdback_t *q, long frame_index, void (*at_cut)(void *user, long index),
                         void *user)
{
    /* the frame the new segment starts with: the first one a file may start on */
    long cut_frame = -1;
    for (size_t i = 0; i < q->count; i++) {
        const marvin_hold_item_t *it = at(q, i);
        if (it->frame_index >= frame_index && (it->flags & MARVIN_HOLD_CUT_OK)) {
            cut_frame = it->frame_index;
            break;
        }
    }
    if (cut_frame < 0) /* already released: as close to it as what is held allows */
        cut_frame = frame_index;
    while (q->count && at(q, 0)->frame_index < cut_frame)
        pop_commit(q);
    if (at_cut)
        at_cut(user, cut_frame);
    marvin_holdback_flush(q);
}

size_t marvin_holdback_before(const marvin_holdback_t *q, long frame_index, long *frames)
{
    size_t bytes = 0;
    long n = 0, last = -1;
    for (size_t i = 0; i < q->count; i++) {
        const marvin_hold_item_t *it = &q->items[(q->head + i) % q->cap];
        if (it->frame_index >= frame_index)
            break;
        bytes += it->len;
        if (it->frame_index >= 0 && it->frame_index != last) {
            n++;
            last = it->frame_index;
        }
    }
    if (frames)
        *frames = n;
    return bytes;
}

long marvin_holdback_drop_before(marvin_holdback_t *q, long frame_index)
{
    long frames = 0;
    marvin_holdback_before(q, frame_index, &frames);
    void (*commit)(void *, const uint8_t *, size_t, long) = q->commit;
    q->commit = NULL; /* pop_commit() without the commit */
    marvin_holdback_release_before(q, frame_index);
    q->commit = commit;
    return frames;
}

void marvin_holdback_flush(marvin_holdback_t *q)
{
    while (q->count)
        pop_commit(q);
}

void marvin_holdback_free(marvin_holdback_t *q)
{
    for (size_t i = 0; i < q->count; i++)
        free(at(q, i)->data);
    free(q->items);
    q->items = NULL;
    q->head = q->count = q->cap = 0;
    q->bytes = 0;
}
