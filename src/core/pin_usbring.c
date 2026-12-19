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

/* The USB thread -> worker ring (pin_usbring.h). Moved here from pin_asrc_anacap.c (its ring_t) so
 * the read loop and the tools share it. */

#include "pin_usbring.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct pin_usbring {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *buf;
    size_t cap, head, used;        /* head = read position */
    int block;
    int closing;
    pin_usbring_stats_t st;
};

pin_usbring_t *pin_usbring_new(size_t cap, int block)
{
    if (cap < PIN_USBRING_HEADER + 1)
        return NULL;
    pin_usbring_t *r = calloc(1, sizeof(*r));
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
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    return r;
}

void pin_usbring_free(pin_usbring_t *r)
{
    if (!r)
        return;
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->cv);
    free(r->buf);
    free(r);
}

static void copy_in(pin_usbring_t *r, size_t w, const uint8_t *src, size_t n)
{
    while (n) {
        size_t k = r->cap - w < n ? r->cap - w : n;
        memcpy(r->buf + w, src, k);
        src += k;
        n -= k;
        w = (w + k) % r->cap;
    }
}

static void copy_out(const pin_usbring_t *r, size_t pos, uint8_t *dst, size_t n)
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
static void put_timing(pin_usbring_t *r, uint64_t t0, uint64_t t_locked)
{
    unsigned w = (unsigned)(t_locked - t0), all = (unsigned)(now_us() - t0);
    if (w > r->st.max_put_wait_us)
        r->st.max_put_wait_us = w;
    if (all > r->st.max_put_us)
        r->st.max_put_us = all;
}

int pin_usbring_put(pin_usbring_t *r, unsigned ep, const uint8_t *data, size_t len, uint64_t t_ms)
{
    if (!len)
        return 0;
    size_t need = len + PIN_USBRING_HEADER;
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
    uint8_t hd[PIN_USBRING_HEADER];
    hd[0] = (uint8_t)len;
    hd[1] = (uint8_t)(len >> 8);
    hd[2] = (uint8_t)(len >> 16);
    hd[3] = (uint8_t)(len >> 24);
    hd[4] = (uint8_t)ep;
    for (int i = 0; i < 8; i++)
        hd[5 + i] = (uint8_t)(t_ms >> (8 * i));
    size_t w = (r->head + r->used) % r->cap;
    copy_in(r, w, hd, sizeof(hd));
    copy_in(r, (w + sizeof(hd)) % r->cap, data, len);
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

size_t pin_usbring_take(pin_usbring_t *r, uint8_t **tmp, size_t *tmp_cap, unsigned *ep, uint64_t *t_ms,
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
    uint8_t hd[PIN_USBRING_HEADER];
    copy_out(r, r->head, hd, sizeof(hd));
    size_t len = hd[0] | hd[1] << 8 | hd[2] << 16 | (size_t)hd[3] << 24;
    if (len > *tmp_cap) {
        /* one consumer: the record cannot go away while the lock is dropped for the allocation */
        pthread_mutex_unlock(&r->mu);
        uint8_t *nb = realloc(*tmp, len);
        if (!nb)
            return 0;
        *tmp = nb;
        *tmp_cap = len;
        pthread_mutex_lock(&r->mu);
    }
    copy_out(r, (r->head + sizeof(hd)) % r->cap, *tmp, len);
    r->head = (r->head + len + sizeof(hd)) % r->cap;
    r->used -= len + sizeof(hd);
    if (ep)
        *ep = hd[4];
    if (t_ms) {
        uint64_t t = 0;
        for (int i = 0; i < 8; i++)
            t |= (uint64_t)hd[5 + i] << (8 * i);
        *t_ms = t;
    }
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return len;
}

void pin_usbring_reset(pin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    r->head = r->used = 0;
    r->closing = 0;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

void pin_usbring_close(pin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    r->closing = 1;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

int pin_usbring_closing(pin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    int c = r->closing;
    pthread_mutex_unlock(&r->mu);
    return c;
}

void pin_usbring_wake(pin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

size_t pin_usbring_used(pin_usbring_t *r)
{
    pthread_mutex_lock(&r->mu);
    size_t u = r->used;
    pthread_mutex_unlock(&r->mu);
    return u;
}

void pin_usbring_stats(pin_usbring_t *r, pin_usbring_stats_t *out)
{
    pthread_mutex_lock(&r->mu);
    *out = r->st;
    out->used = r->used;
    pthread_mutex_unlock(&r->mu);
}
