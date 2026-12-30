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

/* marvin_spool: the contents come back, the owner never waits for a slow drive (MARVIN_TEST_SPOOL_DELAY_MS), a folder
 * that cannot be written leaves everything in memory. */

#include "marvin_spool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, what); failures++; } } while (0)

#define LEN 10000u
#define N 40

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void wait_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void delay(const char *ms)
{
#ifdef _WIN32
    _putenv_s("MARVIN_TEST_SPOOL_DELAY_MS", ms);
#else
    setenv("MARVIN_TEST_SPOOL_DELAY_MS", ms, 1);
#endif
}

static marvin_spool_block_t *put(marvin_spool_t *sp, int v)
{
    uint8_t *d = malloc(LEN);
    memset(d, v, LEN);
    marvin_spool_block_t *b = marvin_spool_put(sp, d, LEN);
    CHECK(b != NULL, "put");
    return b;
}

static int is(marvin_spool_t *sp, marvin_spool_block_t *b, int v)
{
    static uint8_t out[LEN];
    memset(out, ~v, sizeof(out));
    if (marvin_spool_get(sp, b, out) != 0)
        return 0;
    for (unsigned i = 0; i < LEN; i++)
        if (out[i] != (uint8_t)v)
            return 0;
    return 1;
}

static int written(marvin_spool_t *sp)
{
    for (int i = 0; i < 1000 && marvin_spool_waiting(sp); i++)
        wait_ms(10);
    return marvin_spool_waiting(sp) == 0;
}

static int ready_soon(marvin_spool_t *sp, marvin_spool_block_t *b)
{
    for (int i = 0; i < 1000 && !marvin_spool_ready(sp, b); i++)
        wait_ms(10);
    return marvin_spool_ready(sp, b);
}

static void test_contents(void)
{
    marvin_spool_block_t *b[N];
    marvin_spool_t *sp = marvin_spool_open("", 3 * LEN);
    CHECK(sp != NULL, "open");
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < N; i++)
            b[i] = put(sp, i + round);
        CHECK(marvin_spool_bytes(sp) == (uint64_t)N * LEN, "the file starts over once nothing is left");
        for (int i = 0; i < N; i += 3) {    /* mended, also while the first contents are being written */
            uint8_t d[LEN];
            memset(d, 100 + i, sizeof(d));
            CHECK(marvin_spool_set(sp, b[i], d) == 0, "set");
        }
        if (round)
            CHECK(written(sp) && !marvin_spool_failed(sp), "written");
        int in_memory = 0;
        for (int i = 0; i < N; i++)
            in_memory += marvin_spool_ready(sp, b[i]);
        CHECK(!round || in_memory == 0, "what is written leaves the memory");
        for (int i = N - 1; i >= 0; i--)
            CHECK(is(sp, b[i], i % 3 ? i + round : 100 + i), "the contents come back");
        for (int i = 0; i < N; i++)
            marvin_spool_want(sp, b[i]);
        CHECK(ready_soon(sp, b[N - 1]), "asked for, read ahead");
        if (written(sp)) {
            in_memory = 0;
            for (int i = 0; i < N; i++)
                in_memory += marvin_spool_ready(sp, b[i]);
            CHECK(in_memory <= 3, "only the last ones asked for are kept");
        }
        for (int i = 0; i < N; i++)
            marvin_spool_free(b[i]);
        CHECK(marvin_spool_bytes(sp) == 0 && marvin_spool_waiting(sp) == 0, "empty");
    }
    marvin_spool_close(sp);
}

static void test_slow_drive(void)
{
    delay("50");
    marvin_spool_t *sp = marvin_spool_open(".", 100 * LEN);
    marvin_spool_block_t *b[N];
    double t0 = now_s();
    for (int i = 0; i < N; i++)
        b[i] = put(sp, i);
    CHECK(marvin_spool_ready(sp, b[N - 1]) && marvin_spool_ready(sp, b[N - 2]), "what waits is still in memory");
    CHECK(is(sp, b[N - 1], N - 1), "and is read from there");
    marvin_spool_free(b[N - 1]);
    double took = now_s() - t0;
    CHECK(took < 1.0, "40 writes of 50 ms: nothing waits for them");
    CHECK(marvin_spool_waiting(sp) > 0, "they are not written yet");
    for (int i = 0; i < N - 1; i++)
        marvin_spool_free(b[i]);
    t0 = now_s();
    marvin_spool_close(sp);
    CHECK(now_s() - t0 < 1.0, "close drops what is not written");
    delay("0");
}

/* A long section goes to the output, so blocks are asked for without end: what is put meanwhile is written all the same
 * (2026-12-30: nothing was for 75 s, and the retry gave the file up). */
static void test_turns(void)
{
    enum { BIG = 1 << 20, OLD = 60, NEW = 12 };
    marvin_spool_block_t *b[OLD], *n[NEW];
    marvin_spool_t *sp = marvin_spool_open("", 4 * (size_t)BIG);
    for (int i = 0; i < OLD; i++) {
        uint8_t *d = malloc(BIG);
        memset(d, i, BIG);
        b[i] = marvin_spool_put(sp, d, BIG);
    }
    CHECK(written(sp), "written");
    for (int i = 0; i < NEW; i++) {
        uint8_t *d = malloc(BIG);
        memset(d, 200 + i, BIG);
        n[i] = marvin_spool_put(sp, d, BIG);
    }
    for (int k = 0; k < 3000 && marvin_spool_waiting(sp); k++) {
        for (int i = 0; i < 16; i++)        /* more than is kept: there is always something to read */
            marvin_spool_want(sp, b[(k * 16 + i) % OLD]);
        wait_ms(1);
    }
    CHECK(marvin_spool_waiting(sp) == 0, "writes get their turn while reads go on");
    static uint8_t out[BIG];
    for (int i = 0; i < OLD; i += 7)
        CHECK(marvin_spool_get(sp, b[i], out) == 0 && out[0] == i && out[BIG - 1] == i, "the contents, read in pieces");
    for (int i = 0; i < NEW; i++)
        CHECK(marvin_spool_get(sp, n[i], out) == 0 && out[0] == 200 + i && out[BIG - 1] == 200 + i, "and those written in pieces");
    for (int i = 0; i < OLD; i++)
        marvin_spool_free(b[i]);
    for (int i = 0; i < NEW; i++)
        marvin_spool_free(n[i]);
    marvin_spool_close(sp);
}

static void test_no_folder(void)
{
    marvin_spool_t *sp = marvin_spool_open("no/such/folder", LEN);
    marvin_spool_block_t *b[4];
    for (int i = 0; i < 4; i++)
        b[i] = put(sp, i);
    for (int i = 0; i < 1000 && !marvin_spool_failed(sp); i++)
        wait_ms(10);
    CHECK(marvin_spool_failed(sp), "it says so");
    for (int i = 0; i < 4; i++) {
        CHECK(marvin_spool_ready(sp, b[i]) && is(sp, b[i], i), "all in memory");
        marvin_spool_free(b[i]);
    }
    marvin_spool_free(NULL);
    marvin_spool_close(sp);
    marvin_spool_close(NULL);
}

int main(void)
{
    test_contents();
    test_slow_drive();
    test_turns();
    test_no_folder();
    if (!failures)
        printf("ok: spool\n");
    return failures ? 1 : 0;
}
