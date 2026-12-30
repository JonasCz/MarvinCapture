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

/* The USB thread -> worker ring (src/core/marvin_usbring.h): order, wrap-around, arrival times; a full
 * ring throws the transfer away and counts it, and the producer never waits (a consumer that does not
 * take for a long time, as a disk stalled for 0.4 s, must not hold the USB thread); a replay ring
 * waits for room and lets go at close. */

#include "marvin_usbring.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void fill(uint8_t *b, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)(seed * 31u + i);
}

static int same(const uint8_t *b, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++)
        if (b[i] != (uint8_t)(seed * 31u + i))
            return 0;
    return 1;
}

static void test_order_and_wrap(void)
{
    marvin_usbring_t *r = marvin_usbring_new(10000, 0);
    CHECK(r, "new");
    uint8_t in[3000], *tmp = NULL;
    size_t cap = 0;
    unsigned ok = 0;
    /* many rounds through a small ring: every record wraps somewhere */
    for (unsigned i = 0; i < 500; i++) {
        size_t n = 100 + (i * 977u) % 2800u;
        fill(in, n, i);
        CHECK(marvin_usbring_put(r, i & 1, in, n, 1000u + i) == 0, "put (room)");
        unsigned ep = 9;
        uint64_t t = 0;
        size_t got = marvin_usbring_take(r, &tmp, &cap, &ep, &t, 0);
        ok += got == n && ep == (i & 1) && t == 1000u + i && same(tmp, n, i);
    }
    CHECK(ok == 500, "records come back whole, in order, with endpoint and arrival time");
    CHECK(marvin_usbring_take(r, &tmp, &cap, NULL, NULL, 0) == 0, "empty");
    CHECK(marvin_usbring_put(r, 0, in, 0, 0) == 0 && marvin_usbring_used(r) == 0, "zero length: nothing stored");
    marvin_usbring_stats_t st;
    marvin_usbring_stats(r, &st);
    CHECK(st.puts == 500 && st.overflows == 0 && st.max_used <= st.cap, "counters");
    free(tmp);
    marvin_usbring_free(r);
}

static void test_overflow_counted(void)
{
    marvin_usbring_t *r = marvin_usbring_new(4 * (8192 + MARVIN_USBRING_HEADER), 0);
    uint8_t in[8192];
    fill(in, sizeof(in), 7);
    /* nobody takes (a stalled worker): 4 fit, the rest are thrown away at once and counted */
    uint64_t worst = 0;
    int stored = 0, dropped = 0;
    for (int i = 0; i < 1000; i++) {
        uint64_t t0 = now_us();
        int rc = marvin_usbring_put(r, 0, in, sizeof(in), 0);
        uint64_t d = now_us() - t0;
        worst = d > worst ? d : worst;
        rc == 0 ? stored++ : dropped++;
    }
    CHECK(stored == 4 && dropped == 996, "full: the rest thrown away");
    CHECK(worst < 50000, "the producer never waits on a full ring");
    marvin_usbring_stats_t st;
    marvin_usbring_stats(r, &st);
    CHECK(st.overflows == 996 && st.overflow_bytes == 996u * 8192u, "overflow counted (transfers and bytes)");
    CHECK(st.max_used == st.cap, "max held");
    /* after the consumer catches up, the stream goes on */
    uint8_t *tmp = NULL;
    size_t cap = 0;
    while (marvin_usbring_take(r, &tmp, &cap, NULL, NULL, 0))
        ;
    CHECK(marvin_usbring_put(r, 1, in, sizeof(in), 0) == 0, "room again");
    /* closing does not drop what fits (the reads cancelled at the stop come after the close) */
    marvin_usbring_close(r);
    CHECK(marvin_usbring_put(r, 1, in, sizeof(in), 0) == 0, "a put after the close still stored when it fits");
    free(tmp);
    marvin_usbring_free(r);
}

/* a producer thread at full speed while the consumer sleeps 200 ms (a held disk): no put waits */
typedef struct {
    marvin_usbring_t *r;
    uint64_t worst_us;
    int puts, drops;
} prod_t;

static void *producer(void *arg)
{
    prod_t *p = arg;
    uint8_t in[4096];
    fill(in, sizeof(in), 3);
    for (int i = 0; i < 20000; i++) {
        uint64_t t0 = now_us();
        if (marvin_usbring_put(p->r, (unsigned)i & 1, in, sizeof(in), (uint64_t)i) == 0)
            p->puts++;
        else
            p->drops++;
        uint64_t d = now_us() - t0;
        p->worst_us = d > p->worst_us ? d : p->worst_us;
    }
    return NULL;
}

static void test_stalled_consumer(void)
{
    prod_t p;
    memset(&p, 0, sizeof(p));
    p.r = marvin_usbring_new(1u << 20, 0);
    pthread_t th;
    pthread_create(&th, NULL, producer, &p);
    struct timespec ms200 = { 0, 200000000L };
    nanosleep(&ms200, NULL);
    pthread_join(th, NULL);
    marvin_usbring_stats_t st;
    marvin_usbring_stats(p.r, &st);
    CHECK(p.puts + p.drops == 20000 && st.overflows == (uint64_t)p.drops && p.drops > 0,
          "a stalled consumer: the drops are counted, each one");
    CHECK(p.worst_us < 100000, "a stalled consumer never holds the producer");
    marvin_usbring_free(p.r);
}

static void *blocked_put(void *arg)
{
    marvin_usbring_t *r = arg;
    uint8_t in[600];
    fill(in, sizeof(in), 1);
    marvin_usbring_put(r, 0, in, sizeof(in), 0);
    return NULL;
}

static void test_replay_blocks(void)
{
    marvin_usbring_t *r = marvin_usbring_new(1000, 1);
    uint8_t in[600];
    fill(in, sizeof(in), 1);
    CHECK(marvin_usbring_put(r, 0, in, sizeof(in), 0) == 0, "replay: first fits");
    pthread_t th;
    pthread_create(&th, NULL, blocked_put, r);
    struct timespec ms50 = { 0, 50000000L };
    nanosleep(&ms50, NULL);
    marvin_usbring_stats_t st;
    marvin_usbring_stats(r, &st);
    CHECK(st.puts == 1 && st.overflows == 0, "replay: the second waits for room");
    uint8_t *tmp = NULL;
    size_t cap = 0;
    CHECK(marvin_usbring_take(r, &tmp, &cap, NULL, NULL, 100) == 600, "replay: take");
    pthread_join(th, NULL);
    marvin_usbring_stats(r, &st);
    CHECK(st.puts == 2, "replay: stored once there was room");
    /* full again: the close lets a waiting put go (dropped, counted) */
    pthread_create(&th, NULL, blocked_put, r);
    nanosleep(&ms50, NULL);
    marvin_usbring_close(r);
    pthread_join(th, NULL);
    marvin_usbring_stats(r, &st);
    CHECK(st.overflows == 1, "replay: released by the close");
    CHECK(marvin_usbring_take(r, &tmp, &cap, NULL, NULL, 0) == 600, "replay: what was stored stays");
    marvin_usbring_reset(r);
    CHECK(!marvin_usbring_closing(r) && marvin_usbring_used(r) == 0, "reset");
    free(tmp);
    marvin_usbring_free(r);
}

/* one producer and one consumer at full speed on a small ring (copies outside the lock): every record
 * arrives whole and in order, or was dropped and counted */
typedef struct {
    marvin_usbring_t *r;
    int n, puts, drops;
} race_t;

static size_t race_len(unsigned i) { return 1 + (i * 2654435761u) % 9000u; }

static void *race_producer(void *arg)
{
    race_t *x = arg;
    static uint8_t in[9001];
    for (int i = 0; i < x->n; i++) {
        size_t len = race_len((unsigned)i);
        fill(in, len, (unsigned)i);
        if (marvin_usbring_put(x->r, (unsigned)i & 1, in, len, (uint64_t)i) == 0)
            x->puts++;
        else
            x->drops++;
    }
    return NULL;
}

static void test_race(void)
{
    race_t x;
    memset(&x, 0, sizeof(x));
    x.r = marvin_usbring_new(64u << 10, 0);
    x.n = 200000;
    pthread_t th;
    pthread_create(&th, NULL, race_producer, &x);
    uint8_t *tmp = NULL;
    size_t cap = 0;
    long long last = -1;
    int got = 0, bad = 0;
    for (;;) {
        unsigned ep = 0;
        uint64_t t = 0;
        size_t n = marvin_usbring_take(x.r, &tmp, &cap, &ep, &t, 5);
        if (!n) {
            if (got + x.drops >= x.n)
                break;
            continue;
        }
        if ((long long)t <= last || n != race_len((unsigned)t) || ep != ((unsigned)t & 1) || !same(tmp, n, (unsigned)t))
            bad++;
        last = (long long)t;
        got++;
    }
    pthread_join(th, NULL);
    CHECK(bad == 0, "race: every record whole and in order");
    CHECK(got == x.puts && got + x.drops == x.n, "race: stored = taken, the rest counted as drops");
    free(tmp);
    marvin_usbring_free(x.r);
}

/* a consumer inside a long copy (one 48 MiB record) does not hold the producer: the copy runs outside
 * the lock (before 2026-12-19 it did not, and a preempted consumer held the USB thread) */
typedef struct {
    marvin_usbring_t *r;
    uint8_t *tmp;
    size_t cap;
    uint64_t took_us;
    volatile int done;
} big_t;

static void *big_consumer(void *arg)
{
    big_t *b = arg;
    uint64_t t0 = now_us();
    marvin_usbring_take(b->r, &b->tmp, &b->cap, NULL, NULL, 0);
    b->took_us = now_us() - t0;
    b->done = 1;
    return NULL;
}

static void test_copy_outside_lock(void)
{
    const size_t big = 48u << 20;
    uint8_t *in = malloc(big);
    CHECK(in != NULL, "memory");
    if (!in)
        return;
    memset(in, 0x5a, big);
    int ok = 0;
    uint64_t took = 0, wait = 0;
    for (int attempt = 0; attempt < 3 && !ok; attempt++) {
        marvin_usbring_t *r = marvin_usbring_new(big + (1u << 20), 0);
        big_t b;
        memset(&b, 0, sizeof(b));
        b.r = r;
        b.tmp = malloc(big);   /* preallocated: the take's time is the copy */
        b.cap = big;
        marvin_usbring_put(r, 0, in, big, 0);
        marvin_usbring_stats_t st;
        marvin_usbring_stats(r, &st);
        unsigned wait0 = st.max_put_wait_us;
        pthread_t th;
        pthread_create(&th, NULL, big_consumer, &b);
        uint8_t small[512];
        fill(small, sizeof(small), 7);
        while (!b.done)   /* puts all through the consumer's copy (the ring fills: dropped, still timed) */
            marvin_usbring_put(r, 1, small, sizeof(small), 0);
        pthread_join(th, NULL);
        marvin_usbring_stats(r, &st);
        took = b.took_us;
        wait = st.max_put_wait_us > wait0 ? st.max_put_wait_us : 0;
        ok = took >= 2000 && wait * 4 < took;
        free(b.tmp);
        marvin_usbring_free(r);
    }
    if (!ok)
        printf("copy outside the lock: the consumer's take took %llu us, the producer waited up to %llu us\n",
               (unsigned long long)took, (unsigned long long)wait);
    CHECK(ok, "the producer does not wait for the consumer's copy");
    free(in);
}

int main(void)
{
    test_order_and_wrap();
    test_race();
    test_copy_outside_lock();
    test_overflow_counted();
    test_stalled_consumer();
    test_replay_blocks();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_usbring: all passed\n");
    return 0;
}
