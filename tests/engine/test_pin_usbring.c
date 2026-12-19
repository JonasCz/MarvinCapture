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

/* The USB thread -> worker ring (src/core/pin_usbring.h): order, wrap-around, arrival times; a full
 * ring throws the transfer away and counts it, and the producer never waits (a consumer that does not
 * take for a long time, as a disk stalled for 0.4 s, must not hold the USB thread); a replay ring
 * waits for room and lets go at close. */

#include "pin_usbring.h"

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
    pin_usbring_t *r = pin_usbring_new(10000, 0);
    CHECK(r, "new");
    uint8_t in[3000], *tmp = NULL;
    size_t cap = 0;
    unsigned ok = 0;
    /* many rounds through a small ring: every record wraps somewhere */
    for (unsigned i = 0; i < 500; i++) {
        size_t n = 100 + (i * 977u) % 2800u;
        fill(in, n, i);
        CHECK(pin_usbring_put(r, i & 1, in, n, 1000u + i) == 0, "put (room)");
        unsigned ep = 9;
        uint64_t t = 0;
        size_t got = pin_usbring_take(r, &tmp, &cap, &ep, &t, 0);
        ok += got == n && ep == (i & 1) && t == 1000u + i && same(tmp, n, i);
    }
    CHECK(ok == 500, "records come back whole, in order, with endpoint and arrival time");
    CHECK(pin_usbring_take(r, &tmp, &cap, NULL, NULL, 0) == 0, "empty");
    CHECK(pin_usbring_put(r, 0, in, 0, 0) == 0 && pin_usbring_used(r) == 0, "zero length: nothing stored");
    pin_usbring_stats_t st;
    pin_usbring_stats(r, &st);
    CHECK(st.puts == 500 && st.overflows == 0 && st.max_used <= st.cap, "counters");
    free(tmp);
    pin_usbring_free(r);
}

static void test_overflow_counted(void)
{
    pin_usbring_t *r = pin_usbring_new(4 * (8192 + PIN_USBRING_HEADER), 0);
    uint8_t in[8192];
    fill(in, sizeof(in), 7);
    /* nobody takes (a stalled worker): 4 fit, the rest are thrown away at once and counted */
    uint64_t worst = 0;
    int stored = 0, dropped = 0;
    for (int i = 0; i < 1000; i++) {
        uint64_t t0 = now_us();
        int rc = pin_usbring_put(r, 0, in, sizeof(in), 0);
        uint64_t d = now_us() - t0;
        worst = d > worst ? d : worst;
        rc == 0 ? stored++ : dropped++;
    }
    CHECK(stored == 4 && dropped == 996, "full: the rest thrown away");
    CHECK(worst < 50000, "the producer never waits on a full ring");
    pin_usbring_stats_t st;
    pin_usbring_stats(r, &st);
    CHECK(st.overflows == 996 && st.overflow_bytes == 996u * 8192u, "overflow counted (transfers and bytes)");
    CHECK(st.max_used == st.cap, "max held");
    /* after the consumer catches up, the stream goes on */
    uint8_t *tmp = NULL;
    size_t cap = 0;
    while (pin_usbring_take(r, &tmp, &cap, NULL, NULL, 0))
        ;
    CHECK(pin_usbring_put(r, 1, in, sizeof(in), 0) == 0, "room again");
    /* closing does not drop what fits (the reads cancelled at the stop come after the close) */
    pin_usbring_close(r);
    CHECK(pin_usbring_put(r, 1, in, sizeof(in), 0) == 0, "a put after the close still stored when it fits");
    free(tmp);
    pin_usbring_free(r);
}

/* a producer thread at full speed while the consumer sleeps 200 ms (a held disk): no put waits */
typedef struct {
    pin_usbring_t *r;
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
        if (pin_usbring_put(p->r, (unsigned)i & 1, in, sizeof(in), (uint64_t)i) == 0)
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
    p.r = pin_usbring_new(1u << 20, 0);
    pthread_t th;
    pthread_create(&th, NULL, producer, &p);
    struct timespec ms200 = { 0, 200000000L };
    nanosleep(&ms200, NULL);
    pthread_join(th, NULL);
    pin_usbring_stats_t st;
    pin_usbring_stats(p.r, &st);
    CHECK(p.puts + p.drops == 20000 && st.overflows == (uint64_t)p.drops && p.drops > 0,
          "a stalled consumer: the drops are counted, each one");
    CHECK(p.worst_us < 100000, "a stalled consumer never holds the producer");
    pin_usbring_free(p.r);
}

static void *blocked_put(void *arg)
{
    pin_usbring_t *r = arg;
    uint8_t in[600];
    fill(in, sizeof(in), 1);
    pin_usbring_put(r, 0, in, sizeof(in), 0);
    return NULL;
}

static void test_replay_blocks(void)
{
    pin_usbring_t *r = pin_usbring_new(1000, 1);
    uint8_t in[600];
    fill(in, sizeof(in), 1);
    CHECK(pin_usbring_put(r, 0, in, sizeof(in), 0) == 0, "replay: first fits");
    pthread_t th;
    pthread_create(&th, NULL, blocked_put, r);
    struct timespec ms50 = { 0, 50000000L };
    nanosleep(&ms50, NULL);
    pin_usbring_stats_t st;
    pin_usbring_stats(r, &st);
    CHECK(st.puts == 1 && st.overflows == 0, "replay: the second waits for room");
    uint8_t *tmp = NULL;
    size_t cap = 0;
    CHECK(pin_usbring_take(r, &tmp, &cap, NULL, NULL, 100) == 600, "replay: take");
    pthread_join(th, NULL);
    pin_usbring_stats(r, &st);
    CHECK(st.puts == 2, "replay: stored once there was room");
    /* full again: the close lets a waiting put go (dropped, counted) */
    pthread_create(&th, NULL, blocked_put, r);
    nanosleep(&ms50, NULL);
    pin_usbring_close(r);
    pthread_join(th, NULL);
    pin_usbring_stats(r, &st);
    CHECK(st.overflows == 1, "replay: released by the close");
    CHECK(pin_usbring_take(r, &tmp, &cap, NULL, NULL, 0) == 600, "replay: what was stored stays");
    pin_usbring_reset(r);
    CHECK(!pin_usbring_closing(r) && pin_usbring_used(r) == 0, "reset");
    free(tmp);
    pin_usbring_free(r);
}

int main(void)
{
    test_order_and_wrap();
    test_overflow_counted();
    test_stalled_consumer();
    test_replay_blocks();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_usbring: all passed\n");
    return 0;
}
