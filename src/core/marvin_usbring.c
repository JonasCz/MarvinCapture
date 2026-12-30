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

/* The USB thread -> worker ring (marvin_usbring.h). Moved here from marvin_asrc_anacap.c (its ring_t) so
 * the read loop and the tools share it. */

#include "marvin_usbring.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The data is copied in and out WITHOUT the lock: the lock guards only head / used / the counters (a
 * few instructions). One producer writes only into the free part (from head + used on), one consumer
 * reads only the oldest record (from head), so neither touches the other's bytes; the lock's
 * release / acquire orders the copy before the record is published or freed. Before (2026-12-19) both
 * copies ran under the lock, and the consumer is a normal-priority thread: preempted inside its 8 KiB
 * copy (a busy machine), it held the SCHED_FIFO USB thread in marvin_usbring_put until the scheduler ran
 * it again (Linux 500: 3.7 ms inside one completion; the Mac's 27 ms: docs/reference/core-runtime.md#the-usb-ring).
 * The lock also inherits priority where the platform has it. gen: a reset while a copy runs makes
 * that copy's record void. */
struct marvin_usbring {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *buf;
    size_t cap, head, used;        /* head = read position */
    int block;
    int closing;
    unsigned gen;                  /* marvin_usbring_reset count */
    marvin_usbring_stats_t st;
};

/* a priority-inheriting mutex where there is one (a held lock lends the waiting USB thread's priority
 * to its holder); else a plain one */
static void mu_init(pthread_mutex_t *m)
{
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(__APPLE__) || \
    (defined(__ANDROID__) && defined(__ANDROID_API__) && __ANDROID_API__ >= 28)
    pthread_mutexattr_t a;
    if (pthread_mutexattr_init(&a) == 0) {
        int ok = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT) == 0 && pthread_mutex_init(m, &a) == 0;
        pthread_mutexattr_destroy(&a);
        if (ok)
            return;
    }
#endif
    pthread_mutex_init(m, NULL);
}

marvin_usbring_t *marvin_usbring_new(size_t cap, int block)
{
    if (cap < MARVIN_USBRING_HEADER + 1)
        return NULL;
    marvin_usbring_t *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->buf = malloc(cap);
    if (!r->buf) {
        free(r);
        return NULL;
    }
    r->cap = cap;
    r->block = block;
    r->st.cap = cap;
    mu_init(&r->mu);
    pthread_cond_init(&r->cv, NULL);
    return r;
}

void marvin_usbring_free(marvin_usbring_t *r)
{
    if (!r)
        return;
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->cv);
    free(r->buf);
    free(r);
}

static void copy_in(marvin_usbring_t *r, size_t w, const uint8_t *src, size_t n)
{
    while (n) {
        size_t k = r->cap - w < n ? r->cap - w : n;
        memcpy(r->buf + w, src, k);
        src += k;
        n -= k;
        w = (w + k) % r->cap;
    }
}

static void copy_out(const marvin_usbring_t *r, size_t pos, uint8_t *dst, size_t n)
{
    while (n) {
        size_t k = r->cap - pos < n ? r->cap - pos : n;
        memcpy(dst, r->buf + pos, k);
        dst += k;
        n -= k;
        pos = (pos + k) % r->cap;
    }
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* the put's timing into the stats; mu held */
static void put_timing(marvin_usbring_t *r, uint64_t t0, uint64_t t_locked)
{
    unsigned w = (unsigned)(t_locked - t0), all = (unsigned)(now_us() - t0);
    if (w > r->st.max_put_wait_us)
        r->st.max_put_wait_us = w;
    if (all > r->st.max_put_us)
        r->st.max_put_us = all;
}

int marvin_usbring_put(marvin_usbring_t *r, unsigned ep, const uint8_t *data, size_t len, uint64_t t_ms)
{
    if (!len)
        return 0;
    size_t need = len + MARVIN_USBRING_HEADER;
    uint64_t t0 = now_us();
    pthread_mutex_lock(&r->mu);
    uint64_t t_locked = now_us();
    while (r->block && !r->closing && r->cap - r->used < need && r->used)
        pthread_cond_wait(&r->cv, &r->mu);
    if (need > r->cap - r->used || len > 0xffffffffu) {
        r->st.overflows++;
        r->st.overflow_bytes += len;
        put_timing(r, t0, t_locked);
        pthread_mutex_unlock(&r->mu);
        return -1;
    }
    size_t w = (r->head + r->used) % r->cap;
    unsigned gen = r->gen;
    pthread_mutex_unlock(&r->mu);
    /* the free part is the producer's alone: copied without the lock */
    uint8_t hd[MARVIN_USBRING_HEADER];
    hd[0] = (uint8_t)len;
    hd[1] = (uint8_t)(len >> 8);
    hd[2] = (uint8_t)(len >> 16);
    hd[3] = (uint8_t)(len >> 24);
    hd[4] = (uint8_t)ep;
    for (int i = 0; i < 8; i++)
        hd[5 + i] = (uint8_t)(t_ms >> (8 * i));
    copy_in(r, w, hd, sizeof(hd));
    copy_in(r, (w + sizeof(hd)) % r->cap, data, len);
    uint64_t t1 = now_us();
    pthread_mutex_lock(&r->mu);
    uint64_t t_locked2 = now_us();
    if (t_locked2 - t1 > t_locked - t0)
        t_locked = t0 + (t_locked2 - t1);   /* the longer of the two lock waits */
    if (gen != r->gen) {
        /* emptied while copying: the record is void (as if it came after the reset and was dropped) */
        put_timing(r, t0, t_locked);
        pthread_mutex_unlock(&r->mu);
        return -1;
    }
    r->used += need;
    if (r->used > r->st.max_used)
        r->st.max_used = r->used;
    r->st.puts++;
    r->st.put_bytes += len;
    pthread_cond_broadcast(&r->cv);
    put_timing(r, t0, t_locked);
    pthread_mutex_unlock(&r->mu);
    return 0;
}

static void abs_after(struct timespec *ts, unsigned ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    ts->tv_sec += (time_t)(ms / 1000u) + ts->tv_nsec / 1000000000L;
    ts->tv_nsec %= 1000000000L;
}

size_t marvin_usbring_take(marvin_usbring_t *r, uint8_t **tmp, size_t *tmp_cap, unsigned *ep, uint64_t *t_ms,
                           unsigned wait_ms)
{
    pthread_mutex_lock(&r->mu);
    if (!r->used && wait_ms && !r->closing) {
        struct timespec ts;
        abs_after(&ts, wait_ms);
        pthread_cond_timedwait(&r->cv, &r->mu, &ts);
    }
    if (!r->used) {
        pthread_mutex_unlock(&r->mu);
        return 0;
    }
    size_t head = r->head;
    unsigned gen = r->gen;
    pthread_mutex_unlock(&r->mu);
    /* the oldest record is the consumer's alone until head moves past it: copied without the lock */
    uint8_t hd[MARVIN_USBRING_HEADER];
    copy_out(r, head, hd, sizeof(hd));
    size_t len = hd[0] | hd[1] << 8 | hd[2] << 16 | (size_t)hd[3] << 24;
    if (len > *tmp_cap) {
        uint8_t *nb = realloc(*tmp, len);
        if (!nb)
            return 0;
        *tmp = nb;
        *tmp_cap = len;
    }
    copy_out(r, (head + sizeof(hd)) % r->cap, *tmp, len);
    pthread_mutex_lock(&r->mu);
    if (gen != r->gen || head != r->head) {
        pthread_mutex_unlock(&r->mu);   /* emptied meanwhile: nothing taken */
        return 0;
    }
    r->head = (head + len + sizeof(hd)) % r->cap;
    r->used -= len + sizeof(hd);
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    if (ep)
        *ep = hd[4];
    if (t_ms) {
        uint64_t t = 0;
        for (int i = 0; i < 8; i++)
            t |= (uint64_t)hd[5 + i] << (8 * i);
        *t_ms = t;
    }
    return len;
}

void marvin_usbring_reset(marvin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    r->head = r->used = 0;
    r->closing = 0;
    r->gen++;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

void marvin_usbring_close(marvin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    r->closing = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

int marvin_usbring_closing(marvin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    int c = r->closing;
    pthread_mutex_unlock(&r->mu);
    return c;
}

void marvin_usbring_wake(marvin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

size_t marvin_usbring_used(marvin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    size_t u = r->used;
    pthread_mutex_unlock(&r->mu);
    return u;
}

void marvin_usbring_stats(marvin_usbring_t *r, marvin_usbring_stats_t *out)
{
    pthread_mutex_lock(&r->mu);
    *out = r->st;
    out->used = r->used;
    pthread_mutex_unlock(&r->mu);
}
