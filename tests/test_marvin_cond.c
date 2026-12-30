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

/* marvin_cond.h: the timed wait never returns ETIMEDOUT before the requested time on the monotonic
 * clock (the encoder sinks' 10 s watchdogs rely on it; a wall-clock wait fired early), and 0 or a
 * negative time is an immediate timeout. Upper bounds are not asserted (a loaded machine). */

#include "marvin_cond.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(cond, msg)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);         \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv;

int main(void)
{
    marvin_cond_init_timed(&cv);

    pthread_mutex_lock(&mu);
    long long t0 = marvin_cond_mono_ns();
    int rc;
    do
        rc = marvin_cond_timedwait_ms(&cv, &mu, 150);
    while (rc == 0);  /* a spurious wake-up is allowed; the caller loops */
    double ms = (double)(marvin_cond_mono_ns() - t0) / 1e6;
    CHECK(rc == ETIMEDOUT, "an unsignalled wait ends with ETIMEDOUT");
    CHECK(ms >= 149.0, "ETIMEDOUT never comes before the requested time");

    t0 = marvin_cond_mono_ns();
    CHECK(marvin_cond_timedwait_ms(&cv, &mu, 0) == ETIMEDOUT, "0 ms is an immediate timeout");
    CHECK(marvin_cond_timedwait_ms(&cv, &mu, -5) == ETIMEDOUT, "a negative time is an immediate timeout");
    CHECK((double)(marvin_cond_mono_ns() - t0) / 1e6 < 100.0, "0 ms does not block");
    pthread_mutex_unlock(&mu);

    pthread_cond_destroy(&cv);
    printf("marvin_cond: ok (150 ms wait took %.1f ms)\n", ms);
    return 0;
}
