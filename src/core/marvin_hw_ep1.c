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

/* EP 0x81 shared by the EP1 commands and the read loop (marvin_hw_ep1.h). */

#include "marvin_hw_ep1.h"

#include "marvin_cond.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define QUEUE 32u
#define PKT   64

struct marvin_hw_ep1 {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int refs;
    int loop;                    /* the read loop owns EP 0x81 */
    pthread_t loop_thread;
    int reading;                 /* synchronous reads under way */
    int beginning;               /* a loop waits for them: no new one starts */
    unsigned left;               /* reads a loop left behind: they may take a reply */
    unsigned char q[QUEUE][PKT];
    int len[QUEUE];
    unsigned r, n;
};

static unsigned long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u;
}

marvin_hw_ep1_t *marvin_hw_ep1_new(void)
{
    marvin_hw_ep1_t *e = calloc(1, sizeof(*e));
    if (!e)
        return NULL;
    pthread_mutex_init(&e->mu, NULL);
    marvin_cond_init_timed(&e->cv);
    e->refs = 1;
    return e;
}

marvin_hw_ep1_t *marvin_hw_ep1_ref(marvin_hw_ep1_t *e)
{
    if (e) {
        pthread_mutex_lock(&e->mu);
        e->refs++;
        pthread_mutex_unlock(&e->mu);
    }
    return e;
}

void marvin_hw_ep1_unref(marvin_hw_ep1_t *e)
{
    if (!e)
        return;
    pthread_mutex_lock(&e->mu);
    int left = --e->refs;
    pthread_mutex_unlock(&e->mu);
    if (left)
        return;
    pthread_cond_destroy(&e->cv);
    pthread_mutex_destroy(&e->mu);
    free(e);
}

int marvin_hw_ep1_in(marvin_hw_ep1_t *e, const marvin_hw_ep1_io_t *io, unsigned char *buf, int cap, int *got,
                     unsigned timeout_ms)
{
    *got = 0;
    if (!e)
        return io->read(io->user, buf, cap, got, timeout_ms);
    unsigned long long end = now_ms() + timeout_ms;
    pthread_mutex_lock(&e->mu);
    for (;;) {
        if (e->n) {
            int len = e->len[e->r] < cap ? e->len[e->r] : cap;
            memcpy(buf, e->q[e->r], (size_t)len);
            e->r = (e->r + 1) % QUEUE;
            e->n--;
            *got = len;
            pthread_mutex_unlock(&e->mu);
            return 0;
        }
        unsigned long long now = now_ms();
        unsigned left = now < end ? (unsigned)(end - now) : 0;
        if (!e->loop && !e->beginning) {
            unsigned slice = e->left && left > 20 ? 20 : left;
            e->reading++;
            pthread_mutex_unlock(&e->mu);
            /* at least 1 ms: libusb takes 0 as forever */
            int rc = io->read(io->user, buf, cap, got, slice ? slice : 1);
            pthread_mutex_lock(&e->mu);
            e->reading--;
            pthread_cond_broadcast(&e->cv);
            if (rc == 1 && (e->n || e->loop || e->beginning || slice < left))
                continue;        /* a reply came the other way meanwhile, or there is time left */
            pthread_mutex_unlock(&e->mu);
            return rc;
        }
        if (!left) {
            pthread_mutex_unlock(&e->mu);
            return 1;
        }
        if (e->loop && io->pump && pthread_equal(e->loop_thread, pthread_self())) {
            pthread_mutex_unlock(&e->mu);
            io->pump(io->user, left < 10 ? left : 10);
            pthread_mutex_lock(&e->mu);
        } else {
            marvin_cond_timedwait_ms(&e->cv, &e->mu, (long)left);
        }
    }
}

void marvin_hw_ep1_begin(marvin_hw_ep1_t *e)
{
    if (!e)
        return;
    pthread_mutex_lock(&e->mu);
    e->beginning = 1;            /* (a thread that sends command after command would hold it off for good) */
    while (e->reading)
        pthread_cond_wait(&e->cv, &e->mu);
    e->beginning = 0;
    e->loop = 1;
    e->loop_thread = pthread_self();
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}

void marvin_hw_ep1_end(marvin_hw_ep1_t *e, unsigned left)
{
    if (!e)
        return;
    pthread_mutex_lock(&e->mu);
    e->loop = 0;
    e->left += left;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}

void marvin_hw_ep1_put(marvin_hw_ep1_t *e, const unsigned char *data, int len)
{
    if (!e || !data || len <= 0)
        return;
    if (len > PKT)
        len = PKT;
    pthread_mutex_lock(&e->mu);
    if (e->n == QUEUE) {
        e->r = (e->r + 1) % QUEUE;
        e->n--;
    }
    unsigned i = (e->r + e->n++) % QUEUE;
    memcpy(e->q[i], data, (size_t)len);
    e->len[i] = len;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}
