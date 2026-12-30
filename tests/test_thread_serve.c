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

/* marvin_thread_serve_begin / _end: a thread with a deadline is raised (checked on Windows; on Linux only if the
 * limits allow it, and that threads it creates are not) and gets its old
 * priority back; an end on another thread leaves that thread's priority alone. */

#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "marvin_thread_boost.h"

#include <pthread.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

#ifdef _WIN32
#define RAISED THREAD_PRIORITY_HIGHEST
static int prio(void) { return GetThreadPriority(GetCurrentThread()); }
static void set_prio(int p) { SetThreadPriority(GetCurrentThread(), p); }
#else
#define RAISED 0                    /* nothing changes there */
static int prio(void) { return 0; }
static void set_prio(int p) { (void)p; }
#endif

#ifdef __linux__
static int thread_nice(void) { return getpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid)); }

static void *child_is_normal(void *arg)
{
    (void)arg;
    CHECK(sched_getscheduler(0) == SCHED_OTHER, "a thread made by a raised one is real-time");
    CHECK(thread_nice() >= 0, "a thread made by a raised one has a negative nice value");
    return NULL;
}

static void linux_checks(void)
{
    marvin_thread_serve_t s = { 0 };
    int nice0 = thread_nice();
    marvin_thread_serve_begin(&s);
    int policy = sched_getscheduler(0) & ~SCHED_RESET_ON_FORK;
    CHECK(s.raised == (policy == SCHED_FIFO || thread_nice() < nice0), "raised does not say what happened");
    printf("raised: %s\n", !s.raised ? "no (limits)" : policy == SCHED_FIFO ? "SCHED_FIFO" : "nice");
    pthread_t t;
    if (pthread_create(&t, NULL, child_is_normal, NULL) == 0)
        pthread_join(t, NULL);
    marvin_thread_serve_end(&s);
    CHECK((sched_getscheduler(0) & ~SCHED_RESET_ON_FORK) == SCHED_OTHER && thread_nice() == nice0,
          "the old priority did not come back");
}
#endif

static void *other_end(void *arg)
{
    int was = prio();
    marvin_thread_serve_end(arg);
    CHECK(prio() == was, "end on another thread changed that thread's priority");
    return NULL;
}

int main(void)
{
    marvin_thread_serve_t s = { 0 };
    int normal = prio();
#ifdef __linux__
    linux_checks();
#endif

    marvin_thread_serve_end(&s);
    CHECK(prio() == normal, "end without begin changed the priority");

    marvin_thread_serve_begin(&s);
    CHECK(prio() == RAISED, "not raised");
    marvin_thread_serve_begin(&s);  /* twice: the first old priority is kept */
    marvin_thread_serve_end(&s);
    CHECK(prio() == normal, "the old priority did not come back");

    /* the worker ended without taking the link down: whoever frees it keeps its own priority */
    marvin_thread_serve_begin(&s);
    pthread_t t;
    if (pthread_create(&t, NULL, other_end, &s) != 0)
        return 1;
    pthread_join(t, NULL);
    CHECK(!s.raised, "still marked raised");
    CHECK(prio() == RAISED, "end on another thread changed the raised one");
    set_prio(normal);

    if (g_failures)
        return 1;
    printf("thread_serve: ok\n");
    return 0;
}
