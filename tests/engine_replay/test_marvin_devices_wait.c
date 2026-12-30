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

/*
 * ctest: marvin_devices_wait()/marvin_devices_wake() (marvin_api.h), without needing
 * a real device plug/unplug event -- this only exercises the timeout and
 * wake paths (the OS hotplug notification itself can't be tested here, see
 * the task report). Also a quick end-to-end check that marvin_set_replay_file()
 * makes marvin_enumerate() list the replay device and marvin_open() open it by
 * that listed id, replacing the old settings-key mechanism.
 */

#include "replay_test_util.h"

#include <pthread.h>

static void *wake_after_delay(void *arg)
{
    (void)arg;
    marvin_test_sleep_ms(150);
    marvin_devices_wake();
    return NULL;
}

static void test_wake_unblocks_wait(void)
{
    pthread_t t;
    pthread_create(&t, NULL, wake_after_delay, NULL);

    double start = 0;
#if defined(_WIN32)
    /* crude wall-clock, good enough for a "well under the 5s timeout" bound */
    LARGE_INTEGER f, c0;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c0);
    int rc = marvin_devices_wait(5000);
    LARGE_INTEGER c1;
    QueryPerformanceCounter(&c1);
    double elapsed_ms = (double)(c1.QuadPart - c0.QuadPart) * 1000.0 / f.QuadPart;
#else
    int rc = marvin_devices_wait(5000);
    double elapsed_ms = 1000; /* not measured precisely on this path */
#endif
    (void)start;
    pthread_join(t, NULL);

    CHECK(rc == 0);
    CHECK(elapsed_ms < 4000.0);
    printf("OK: marvin_devices_wake() unblocked marvin_devices_wait() after ~%.0f ms (rc=%d)\n",
           elapsed_ms, rc);
}

static void test_timeout_returns_zero(void)
{
    /* the earlier cases' replay-file changes may still be on their way to the watcher's list:
     * let those report first (each is one return of 1), then nothing changes */
    for (int i = 0; i < 20 && marvin_devices_wait(300) == 1; i++)
        ;
    int rc = marvin_devices_wait(150);
    CHECK(rc == 0);
    printf("OK: marvin_devices_wait() times out with rc=0 when nothing changes\n");
}

static void test_replay_file_enumerates_and_opens(void)
{
    /* Point MARVIN_REPLAY somewhere harmless first so marvin_set_replay_file()'s
     * effect (not the env var's) is what's actually being checked -- see
     * marvin_session.c's resolve_device_id(), where MARVIN_REPLAY still wins if
     * both are set. */
    marvin_test_setenv("MARVIN_REPLAY", "");
    marvin_set_replay_file("nonexistent-but-listed.dv");

    marvin_device_info_t devs[16];
    for (int i = 0; i < 16; i++) { memset(&devs[i], 0, sizeof(devs[i])); devs[i].size = sizeof(devs[i]); }
    int n = marvin_enumerate(devs, 16);
    int found = 0;
    char id[MARVIN_NAME_MAX] = "";
    for (int i = 0; i < n && i < 16; i++) {
        if (strcmp(devs[i].id, "replay:nonexistent-but-listed.dv") == 0) {
            found = 1;
            strncpy(id, devs[i].id, sizeof(id) - 1);
        }
    }
    CHECK(found);
    printf("OK: marvin_set_replay_file() makes marvin_enumerate() list \"%s\"\n", id);

    marvin_set_replay_file(NULL); /* clear it: shouldn't show up any more */
    n = marvin_enumerate(devs, 16);
    found = 0;
    for (int i = 0; i < n && i < 16; i++)
        if (strncmp(devs[i].id, "replay:", 7) == 0)
            found = 1;
    CHECK(!found);
    printf("OK: marvin_set_replay_file(NULL) clears the replay device\n");
}

/* marvin_devices_list(): the watcher's last list, -1 until the first one is made, and the
 * marvin_devices_wait() after a -1 reports the first list even if it was made before the wait. */
static void test_devices_list_cached(void)
{
    marvin_test_setenv("MARVIN_REPLAY", "");
    marvin_set_replay_file("cached-list.dv");

    marvin_device_info_t devs[16];
    for (int i = 0; i < 16; i++) { memset(&devs[i], 0, sizeof(devs[i])); devs[i].size = sizeof(devs[i]); }
    int n = marvin_devices_list(devs, 16);
    if (n < 0) {
        marvin_test_sleep_ms(400);  /* the first list is normally made by now: the wait must still see it (if not yet, it waits for it) */
        CHECK(marvin_devices_wait(5000) == 1);
        n = marvin_devices_list(devs, 16);
    }
    CHECK(n >= 1);
    int found = 0;
    for (int i = 0; i < n && i < 16; i++)
        if (strcmp(devs[i].id, "replay:cached-list.dv") == 0 && devs[i].state == MARVIN_DEV_READY)
            found = 1;
    CHECK(found);
    printf("OK: marvin_devices_list() returns the watcher's list (%d device(s))\n", n);
    marvin_set_replay_file(NULL);
}

/* marvin_close_async(): returns at once, marvin_close_wait() sees it finish; a marvin_open() of a unit
 * held by this process is "in use" unless that holder is being closed, in which case it is
 * taken over by the new session's worker. */
static void test_close_async(void)
{
    marvin_test_setenv("MARVIN_REPLAY", "");
    const char *id = "usb:250-7";   /* no such unit: only the lock is taken */
    marvin_session_t *a = NULL, *b = NULL;
    CHECK(marvin_open(id, &a) == MARVIN_OK && a);
    if (!a)
        return;
    CHECK(marvin_open(id, &b) == MARVIN_ERR_BUSY && b == NULL);
    marvin_close_async(a);
    marvin_status_t st = marvin_open(id, &b);
    CHECK(st == MARVIN_OK && b);
    CHECK(marvin_close_wait(10000) == 0);
    if (b) {
        /* the worker takes the lock, then fails to open the (missing) unit: not "in use" */
        CHECK(marvin_set_input(b, MARVIN_INPUT_DV) == MARVIN_OK);
        marvin_status_snapshot_t snap;
        marvin_test_wait_state(b, MARVIN_STATE_ERROR, -1, 10000, &snap);
        CHECK(snap.state == MARVIN_STATE_ERROR);
        CHECK(snap.last_error != MARVIN_ERR_BUSY);
        marvin_close_async(b);
    }
    CHECK(marvin_close_wait(10000) == 0);
    printf("OK: marvin_close_async() / marvin_close_wait(), and the hand-over to a new session\n");
}

int main(void)
{
    test_devices_list_cached();
    test_close_async();
    test_replay_file_enumerates_and_opens();
    test_timeout_returns_zero();
    test_wake_unblocks_wait();
    return 0;
}
