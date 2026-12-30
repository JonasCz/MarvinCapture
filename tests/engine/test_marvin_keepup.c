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

/* marvin_keepup: the analog host buffer's keep-up verdict, on a modelled ring: a stream at a fixed rate
 * into it, a consumer at a given speed (multiples of real time) that may stall; ticks of 20 ms. The plain
 * slow-decoder and short-stall verdicts are asserted end to end in test_marvin_asrc. */

#include "marvin_keepup.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, msg)                                                         \
    do {                                                                      \
        if (!(c)) {                                                           \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #c);     \
            failures++;                                                       \
        }                                                                     \
    } while (0)

typedef struct {
    double rate;            /* bytes per ms in */
    double speed;           /* the consumer, x real time */
    double stall_from, stall_ms;
    size_t cap;
    /* results */
    int cannot_at;          /* ms of the first CANNOT, -1 none */
    int behind_seen;
    unsigned max_lag;
    uint64_t lost;
    int why;
    double backlog_end;     /* bytes queued at the end */
} sim_t;

/* runs `ms`; the backlog is in stream time: lag = backlog / rate */
static void sim(sim_t *m, int ms)
{
    marvin_keepup_t k;
    marvin_keepup_init(&k, m->cap);
    double q = 0;   /* bytes queued */
    uint64_t lost = 0;
    m->cannot_at = -1;
    m->behind_seen = 0;
    for (int t = 20; t <= ms; t += 20) {
        q += m->rate * 20;
        int stalled = t > m->stall_from && t <= m->stall_from + m->stall_ms;
        int drained = 0;
        if (stalled) {
            /* the run thread itself stalls: no tick (they run on it); the ring fills */
            if (q > (double)m->cap) {
                q = (double)m->cap;
                lost++;
            }
            continue;
        }
        {
            q -= m->rate * m->speed * 20;
            if (q <= 0) {
                q = 0;
                drained = 1;
            }
        }
        if (q > (double)m->cap) {   /* no room: thrown away */
            q = (double)m->cap;
            lost++;
        }
        unsigned lag = (unsigned)(q / m->rate);
        marvin_keepup_state_t st = marvin_keepup_update(&k, (uint64_t)t, (size_t)q, lag, drained, lost);
        if (st == MARVIN_KEEPUP_BEHIND)
            m->behind_seen = 1;
        if (st == MARVIN_KEEPUP_CANNOT && m->cannot_at < 0) {
            m->cannot_at = t;
            m->why = k.why;
        }
    }
    m->max_lag = k.max_lag_ms;
    m->lost = k.lost;
    m->backlog_end = q;
}

int main(void)
{
    /* the cases test_marvin_asrc's keepup_run (slow decoder; a 1.5 s stall absorbed) does not reach */
    const double comp = 14300.0;   /* araw composite, bytes per ms */
    size_t cap = marvin_keepup_ring_bytes(1, 8u << 20, 0);

    /* a stall at 1.05x: catching up takes 60 s, the lag shrinks in every window: no CANNOT */
    sim_t m = { comp, 1.05, 5000, 2000, cap, 0, 0, 0, 0, 0, 0 };
    sim(&m, 120000);
    CHECK(m.cannot_at < 0 && m.lost == 0, "2 s stall at 1.05x: absorbed (slowly)");

    /* a decoder at 0.95x: the lag grows 0.5 s in 10 s: CANNOT after two windows, long before the
     * ring is full (6 s of composite), nothing lost */
    m = (sim_t){ comp, 0.95, 1e9, 0, cap, 0, 0, 0, 0, 0, 0 };
    sim(&m, 60000);
    CHECK(m.cannot_at > 0 && m.cannot_at <= 21000 && m.why == 3, "0.95x: cannot keep up (steady growth)");
    CHECK(m.lost == 0, "0.95x: stopped before anything was lost");

    /* a stall longer than the ring: data lost -> CANNOT */
    m = (sim_t){ 29000.0, 2.0, 5000, 4000, cap, 0, 0, 0, 0, 0, 0 };
    sim(&m, 20000);
    CHECK(m.cannot_at > 0 && m.cannot_at < 9100, "4 s stall at 29 MB/s: cannot");

    /* the text of a loss, even when drained */
    marvin_keepup_t k;
    marvin_keepup_init(&k, cap);
    char w[200];
    marvin_keepup_update(&k, 0, cap / 2, 1500, 0, 0);
    CHECK(k.state == MARVIN_KEEPUP_BEHIND, "behind");
    marvin_keepup_update(&k, 40, 0, 0, 1, 0);
    CHECK(k.state == MARVIN_KEEPUP_OK, "caught up: OK again");
    marvin_keepup_update(&k, 60, 0, 0, 1, 3);
    marvin_keepup_why(&k, w, sizeof(w));
    CHECK(k.state == MARVIN_KEEPUP_CANNOT && strcmp(w, "the host buffer (87 MB) overflowed: 3 USB transfer(s) lost") == 0,
          "lost text, even when drained");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("test_marvin_keepup: all passed\n");
    return 0;
}
