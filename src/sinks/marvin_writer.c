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

#include "marvin_writer.h"
#include "marvin_thread_boost.h"
#include "../core/marvin_log.h"
#include "marvin_stdout.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    marvin_unit_kind_t kind;
    uint64_t index;
    size_t off;      /* into byte ring, mod capacity */
    size_t len;
    uint32_t repeat; /* > 0: that many copies of the last video unit, no bytes of its own */
    size_t rep_len;  /* the size of each copy */
} unit_hdr_t;

struct marvin_writer {
    uint8_t *buf;
    size_t capacity;
    size_t byte_head, byte_tail;      /* monotonic counters */

    unit_hdr_t units[MARVIN_WRITER_MAX_QUEUED_UNITS];
    size_t unit_head, unit_tail;      /* monotonic counters, mod array size */

    marvin_writer_stats_t stats;
    int closed, failed, overflowed, aborted;
    unsigned flags;
    int have_video;                   /* a video unit was pushed (a repeat has a source) */
    uint64_t rep_bytes;               /* bytes the queued repeats will write: in backlog_bytes */
    size_t last_video_len;

    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t thread;

    marvin_writer_consume_fn consume;
    void *user;
};

static void *writer_thread(void *arg)
{
    marvin_writer_t *w = arg;
    /* Scratch buffer for units that wrap the ring; sized once we see the
     * largest unit pushed (grown lazily, freed at thread exit). Most units
     * (a single DV frame, one video/audio block) don't wrap, so the common
     * path below copies nothing extra. */
    uint8_t *scratch = NULL;
    size_t scratch_cap = 0;
    /* MARVIN_WRITER_REPEATS: the last video unit taken, the source of the repeats after it */
    uint8_t *last = NULL;
    size_t last_len = 0, last_cap = 0;

    pthread_mutex_lock(&w->lock);
    for (;;) {
        while (w->unit_head == w->unit_tail && !w->closed && !w->aborted)
            pthread_cond_wait(&w->wake, &w->lock);
        if (w->aborted || w->unit_head == w->unit_tail)
            break;                              /* closed and fully drained */

        unit_hdr_t u = w->units[w->unit_tail % MARVIN_WRITER_MAX_QUEUED_UNITS];
        pthread_mutex_unlock(&w->lock);

        if (u.repeat) {
            int rc = 0;
            for (uint32_t k = 0; k < u.repeat && !rc; k++) {
                pthread_mutex_lock(&w->lock);
                int stop = w->aborted;
                pthread_mutex_unlock(&w->lock);
                if (stop)
                    break;
                rc = w->consume(u.kind, u.index + k, last, last_len, w->user);
                pthread_mutex_lock(&w->lock);
                w->rep_bytes -= u.rep_len;
                w->stats.backlog_bytes = w->byte_head - w->byte_tail + w->rep_bytes;
                pthread_mutex_unlock(&w->lock);
            }
            pthread_mutex_lock(&w->lock);
            w->unit_tail++;
            w->stats.units_consumed += u.repeat;
            if (rc != 0) {
                w->failed = 1;
                break;
            }
            continue;
        }

        const uint8_t *ptr;
        if (u.off + u.len <= w->capacity) {
            ptr = w->buf + u.off;
        } else {
            if (u.len > scratch_cap) {
                free(scratch);
                scratch = malloc(u.len);
                scratch_cap = scratch ? u.len : 0;
            }
            if (!scratch) {
                marvin_logf(MARVIN_LOG_ERROR, "marvin_writer: out of memory reassembling a wrapped unit\n");
                pthread_mutex_lock(&w->lock);
                w->failed = 1;
                break;
            }
            size_t first = w->capacity - u.off;
            memcpy(scratch, w->buf + u.off, first);
            memcpy(scratch + first, w->buf, u.len - first);
            ptr = scratch;
        }

        int rc = w->consume(u.kind, u.index, ptr, u.len, w->user);
        if ((w->flags & MARVIN_WRITER_REPEATS) && u.kind == MARVIN_UNIT_VIDEO) {
            if (u.len > last_cap) {
                free(last);
                last = malloc(u.len);
                last_cap = last ? u.len : 0;
            }
            if (!last) {
                marvin_logf(MARVIN_LOG_ERROR, "marvin_writer: out of memory keeping the last frame\n");
                pthread_mutex_lock(&w->lock);
                w->failed = 1;
                break;
            }
            memcpy(last, ptr, u.len);
            last_len = u.len;
        }

        pthread_mutex_lock(&w->lock);
        w->byte_tail += u.len;
        w->unit_tail++;
        w->stats.backlog_bytes = w->byte_head - w->byte_tail + w->rep_bytes;
        w->stats.units_consumed++;
        if (rc != 0) {
            w->failed = 1;
            break;
        }
    }
    pthread_mutex_unlock(&w->lock);
    free(scratch);
    free(last);
    return NULL;
}

marvin_writer_t *marvin_writer_start(size_t capacity_bytes, marvin_writer_consume_fn consume, void *user)
{
    return marvin_writer_start_ex(capacity_bytes, consume, user, 0);
}

marvin_writer_t *marvin_writer_start_ex(size_t capacity_bytes, marvin_writer_consume_fn consume, void *user,
                                        unsigned flags)
{
    if (!capacity_bytes)
        capacity_bytes = MARVIN_WRITER_DEFAULT_CAPACITY;
    marvin_writer_t *w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->buf = malloc(capacity_bytes);
    if (!w->buf) {
        free(w);
        return NULL;
    }
    w->capacity = capacity_bytes;
    w->consume = consume;
    w->flags = flags;
    w->user = user;
    pthread_mutex_init(&w->lock, NULL);
    pthread_cond_init(&w->wake, NULL);
    if (marvin_thread_create_normal(&w->thread, writer_thread, w) != 0) {
        free(w->buf);
        free(w);
        return NULL;
    }
    return w;
}

int marvin_writer_push(marvin_writer_t *w, marvin_unit_kind_t kind, uint64_t index,
                       const uint8_t *data, size_t len)
{
    if (!w)
        return 0;
    pthread_mutex_lock(&w->lock);
    if (w->closed || w->failed || w->overflowed || w->aborted) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }
    size_t fill = w->byte_head - w->byte_tail;
    size_t units_fill = w->unit_head - w->unit_tail;
    if (len > w->capacity - fill || units_fill >= MARVIN_WRITER_MAX_QUEUED_UNITS) {
        w->stats.overflow_count++;
        if (w->flags & MARVIN_WRITER_OVERFLOW_FATAL)
            w->overflowed = 1;
        pthread_mutex_unlock(&w->lock);
        return 0;
    }

    size_t off = w->byte_head % w->capacity;
    size_t first = w->capacity - off;
    if (first > len)
        first = len;
    memcpy(w->buf + off, data, first);
    if (len > first)
        memcpy(w->buf, data + first, len - first);

    w->units[w->unit_head % MARVIN_WRITER_MAX_QUEUED_UNITS] =
        (unit_hdr_t){ .kind = kind, .index = index, .off = off, .len = len };
    w->unit_head++;
    w->byte_head += len;
    if (kind == MARVIN_UNIT_VIDEO) {
        w->have_video = 1;
        w->last_video_len = len;
    }

    w->stats.units_pushed++;
    w->stats.bytes_pushed += len;
    w->stats.backlog_bytes = w->byte_head - w->byte_tail + w->rep_bytes;
    if (w->stats.backlog_bytes > w->stats.backlog_high_water)
        w->stats.backlog_high_water = w->stats.backlog_bytes;

    pthread_cond_signal(&w->wake);
    pthread_mutex_unlock(&w->lock);
    return 1;
}

int marvin_writer_push_repeat(marvin_writer_t *w, uint64_t index, uint32_t count)
{
    if (!w || !count)
        return 0;
    pthread_mutex_lock(&w->lock);
    if (w->closed || w->failed || w->overflowed || w->aborted || !(w->flags & MARVIN_WRITER_REPEATS) ||
        !w->have_video) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }
    /* joins the entry before it when that is a repeat the consumer has not taken yet (it takes
     * the entry at unit_tail) */
    unit_hdr_t *prev = w->unit_head - w->unit_tail >= 2
                           ? &w->units[(w->unit_head - 1) % MARVIN_WRITER_MAX_QUEUED_UNITS] : NULL;
    if (prev && prev->repeat && prev->repeat <= UINT32_MAX - count &&
        prev->index + prev->repeat == index && prev->rep_len == w->last_video_len) {
        prev->repeat += count;
    } else if (w->unit_head - w->unit_tail >= MARVIN_WRITER_MAX_QUEUED_UNITS) {
        w->stats.overflow_count++;
        if (w->flags & MARVIN_WRITER_OVERFLOW_FATAL)
            w->overflowed = 1;
        pthread_mutex_unlock(&w->lock);
        return 0;
    } else {
        w->units[w->unit_head % MARVIN_WRITER_MAX_QUEUED_UNITS] =
            (unit_hdr_t){ .kind = MARVIN_UNIT_VIDEO, .index = index, .repeat = count,
                          .rep_len = w->last_video_len };
        w->unit_head++;
    }
    w->stats.units_pushed += count;
    w->stats.bytes_pushed += (uint64_t)w->last_video_len * count;
    /* the queue holds no bytes for them, but the file will: the size and disk checks count them */
    w->rep_bytes += (uint64_t)w->last_video_len * count;
    w->stats.backlog_bytes = w->byte_head - w->byte_tail + w->rep_bytes;
    if (w->stats.backlog_bytes > w->stats.backlog_high_water)
        w->stats.backlog_high_water = w->stats.backlog_bytes;
    pthread_cond_signal(&w->wake);
    pthread_mutex_unlock(&w->lock);
    return 1;
}

void marvin_writer_get_stats(marvin_writer_t *w, marvin_writer_stats_t *out)
{
    if (!w || !out)
        return;
    pthread_mutex_lock(&w->lock);
    *out = w->stats;
    out->failed = w->failed;
    out->overflowed = w->overflowed;
    pthread_mutex_unlock(&w->lock);
}

void marvin_writer_abort(marvin_writer_t *w)
{
    if (!w)
        return;
    pthread_mutex_lock(&w->lock);
    w->aborted = 1;
    pthread_cond_signal(&w->wake);
    pthread_mutex_unlock(&w->lock);
    /* The unit being written may be blocked on a reader that has stopped reading (the only
     * writer that is aborted is a pipe's; there is one standard output): let it give up too. */
    marvin_stdout_cancel();
}

int marvin_writer_stop(marvin_writer_t *w)
{
    if (!w)
        return 0;
    pthread_mutex_lock(&w->lock);
    w->closed = 1;
    pthread_cond_signal(&w->wake);
    pthread_mutex_unlock(&w->lock);
    pthread_join(w->thread, NULL);

    int failed = w->failed;
    if (w->stats.overflow_count)
        marvin_logf(MARVIN_LOG_WARN, "marvin_writer: dropped %llu unit(s), disk fell behind "
                                "(high-water %.1f MB of %.1f MB)\n",
                (unsigned long long)w->stats.overflow_count,
                w->stats.backlog_high_water / (1024.0 * 1024.0),
                w->capacity / (1024.0 * 1024.0));

    pthread_mutex_destroy(&w->lock);
    pthread_cond_destroy(&w->wake);
    free(w->buf);
    free(w);
    return failed ? -1 : 0;
}
