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

/* Device hand-over inside the process (a closing session or a probe letting a device go, a new
 * session waiting for it) and the back-off after failed bring-ups. */

#include "marvin_handover.h"
#include <pthread.h>
#include <stdio.h>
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

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static int g_held;   /* the "device lock" of the fake try function */

static int try_take(const char *id, void *user)
{
    (void)id;
    (void)user;
    if (g_held)
        return 0;
    g_held = 1;
    return 1;
}

static void *releaser(void *arg)
{
    (void)arg;
    sleep_ms(100);
    g_held = 0;                     /* the holder lets the lock go first ... */
    marvin_handover_end("usb:1-2"); /* ... then says so */
    return NULL;
}

static void test_release(void)
{
    CHECK(!marvin_handover_releasing("usb:1-2"), "nothing released at first");
    CHECK(marvin_handover_pending() == 0, "no release pending at first");

    g_held = 1;
    marvin_handover_begin("usb:1-2");
    CHECK(marvin_handover_releasing("usb:1-2"), "released while begun");
    CHECK(!marvin_handover_releasing("usb:1-3"), "another device is not");
    CHECK(marvin_handover_pending() == 1, "one pending");

    int releasing = 0;
    CHECK(marvin_handover_try("usb:1-2", try_take, NULL, &releasing) == 0, "busy while held");
    CHECK(releasing, "busy because it is being released");
    CHECK(marvin_handover_try("usb:1-3", try_take, NULL, &releasing) == 0 && !releasing,
          "another device: busy, not being released");

    pthread_t th;
    pthread_create(&th, NULL, releaser, NULL);
    unsigned seen = 0;
    double t0 = mono_s();
    int got = 0;
    while (!got && mono_s() - t0 < 5) {
        got = marvin_handover_try("usb:1-2", try_take, NULL, &releasing);
        if (!got)
            marvin_handover_wait(&seen, 2000);
    }
    double took = mono_s() - t0;
    pthread_join(th, NULL);
    CHECK(got, "taken after the release");
    CHECK(took < 1.0, "the waiter woke on the release, not on its timeout");
    CHECK(marvin_handover_pending() == 0, "nothing pending after the end");
    CHECK(!marvin_handover_releasing("usb:1-2"), "not released after the end");

    /* nesting */
    marvin_handover_begin("usb:1-4");
    marvin_handover_begin("usb:1-4");
    marvin_handover_end("usb:1-4");
    CHECK(marvin_handover_releasing("usb:1-4"), "still released after one of two ends");
    marvin_handover_end("usb:1-4");
    CHECK(!marvin_handover_releasing("usb:1-4"), "free after both ends");
}

static void *ender(void *arg)
{
    sleep_ms(80);
    marvin_handover_end((const char *)arg);
    return NULL;
}

static void test_wait_all(void)
{
    CHECK(marvin_handover_wait_all(0) == 0, "nothing to wait for");
    marvin_handover_begin("usb:2-1");
    double t0 = mono_s();
    CHECK(marvin_handover_wait_all(50) == 1, "still pending after a short wait");
    CHECK(mono_s() - t0 >= 0.04, "waited the time asked");
    pthread_t th;
    pthread_create(&th, NULL, ender, "usb:2-1");
    CHECK(marvin_handover_wait_all(5000) == 0, "done once it ended");
    CHECK(mono_s() - t0 < 2.0, "returned at the end, not the timeout");
    pthread_join(th, NULL);
}

static void test_kick(void)
{
    unsigned seen = 0;
    marvin_handover_wait(&seen, 0);  /* catch up */
    marvin_handover_kick();
    double t0 = mono_s();
    marvin_handover_wait(&seen, 2000);
    CHECK(mono_s() - t0 < 0.5, "a kick since the last look returns at once");
}

static void test_backoff(void)
{
    marvin_handover_reset();
    double t = 1000.0;
    CHECK(marvin_handover_backoff_s("usb:3-1", t) == 0, "no failure: no wait");
    marvin_handover_failed("usb:3-1", t);
    CHECK(marvin_handover_backoff_s("usb:3-1", t) == 1.0, "1 failure: 1 s");
    CHECK(marvin_handover_backoff_s("usb:3-1", t + 0.4) > 0.59 &&
          marvin_handover_backoff_s("usb:3-1", t + 0.4) < 0.61, "measured from the failure");
    CHECK(marvin_handover_backoff_s("usb:3-2", t) == 0, "another device is not held back");
    marvin_handover_failed("usb:3-1", t + 2);
    CHECK(marvin_handover_backoff_s("usb:3-1", t + 2) == 2.0, "2 failures: 2 s");
    for (int i = 0; i < 10; i++)
        marvin_handover_failed("usb:3-1", t + 3);
    CHECK(marvin_handover_backoff_s("usb:3-1", t + 3) == MARVIN_HANDOVER_MAX_DELAY_S, "capped");
    CHECK(marvin_handover_backoff_s("usb:3-1", t + 3 + MARVIN_HANDOVER_MAX_DELAY_S) == 0, "waited out");
    marvin_handover_succeeded("usb:3-1");
    CHECK(marvin_handover_backoff_s("usb:3-1", t + 3) == 0, "a bring-up that worked clears it");

    /* an old failure is forgotten: a replug much later starts again at 1 s */
    marvin_handover_failed("usb:3-3", t);
    marvin_handover_failed("usb:3-3", t + 1);
    marvin_handover_failed("usb:3-3", t + 1 + MARVIN_HANDOVER_FORGET_S + 1);
    CHECK(marvin_handover_backoff_s("usb:3-3", t + 1 + MARVIN_HANDOVER_FORGET_S + 1) == 1.0,
          "counting restarts after a long quiet time");
    CHECK(marvin_handover_backoff_s("usb:3-3", t + 1 + 3 * MARVIN_HANDOVER_FORGET_S) == 0,
          "nothing held back long after the last failure");
}

int main(void)
{
    test_release();
    test_wait_all();
    test_kick();
    test_backoff();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
