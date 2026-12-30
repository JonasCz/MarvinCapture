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

/* marvin_holdback: a cut lands on a unit a file may start with, the memory bound, and the ring keeps
 * every unit once, in order, across wraps and growth. (The window of the DV split and the release
 * before a pending cut run in every scene split: test_replay_dv_scene, test_replay_hdv_split.) */

#include "marvin_holdback.h"
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

/* What reached commit(): unit ids (the first data byte) in order, and where
 * the cut went (-1 = none): the number of units committed before it. */
typedef struct {
    int ids[1024];
    long frames[1024];
    int n;
    int cut_after;
    long cut_index;
} log_t;

static void commit(void *user, const uint8_t *data, size_t len, long frame_index)
{
    log_t *l = user;
    (void)len;
    l->frames[l->n] = frame_index;
    l->ids[l->n++] = data[0];
}

static void at_cut(void *user, long index)
{
    log_t *l = user;
    l->cut_after = l->n;
    l->cut_index = index;
}

static void reset(log_t *l, marvin_holdback_t *q)
{
    memset(l, 0, sizeof(*l));
    l->cut_after = -1;
    marvin_holdback_init(q, commit, l);
}

static void push(marvin_holdback_t *q, int id, long frame, unsigned flags)
{
    uint8_t buf[100];
    memset(buf, 0, sizeof(buf));
    buf[0] = (uint8_t)id;
    marvin_holdback_push(q, buf, sizeof(buf), frame, flags);
}

static int in_order(const log_t *l, int first, int count)
{
    if (l->n != count)
        return 0;
    for (int i = 0; i < count; i++)
        if (l->ids[i] != first + i)
            return 0;
    return 1;
}

/* the cut lands on the CUT_OK unit, with the units of its frame before it */
static void test_cut_on_gop(void)
{
    log_t l;
    marvin_holdback_t q;
    reset(&l, &q);
    /* frames 0..29, GOPs (CUT_OK) every 12; a PAT/PMT pair rides with frame 12 */
    int id = 0;
    for (int f = 0; f < 30; f++) {
        if (f == 12) {
            push(&q, id++, 12, 0);
            push(&q, id++, 12, 0);
        }
        push(&q, id++, f, f % 12 == 0 ? MARVIN_HOLD_CUT_OK : 0);
    }
    marvin_holdback_cut(&q, 12, at_cut, &l);
    CHECK(in_order(&l, 0, id), "every unit once, in order");
    CHECK(l.cut_after == 12, "frames 0-11 before the cut");
    CHECK(l.cut_index == 12, "the cut is at frame 12");
    CHECK(l.ids[12] == 12 && l.frames[12] == 12, "the units of frame 12 follow the cut");
    CHECK(q.count == 0, "nothing stays held");

    /* asked for a frame that is not a GOP start: the next one */
    reset(&l, &q);
    for (int f = 0; f < 30; f++)
        push(&q, f, f, f % 12 == 0 ? MARVIN_HOLD_CUT_OK : 0);
    marvin_holdback_cut(&q, 13, at_cut, &l);
    CHECK(in_order(&l, 0, 30) && l.cut_after == 24 && l.cut_index == 24, "rounds up to frame 24");

    marvin_holdback_free(&q);
}

/* the memory bound: the oldest go out even if a cut would want them */
static void test_max_bytes(void)
{
    log_t l;
    marvin_holdback_t q;
    reset(&l, &q);
    q.max_bytes = 1000; /* 10 units of 100 */
    for (int f = 0; f < 25; f++)
        push(&q, f, f, MARVIN_HOLD_CUT_OK);
    CHECK(q.count == 10 && q.bytes == 1000, "holds at most max_bytes");
    CHECK(in_order(&l, 0, 15), "the oldest committed in order");
    marvin_holdback_free(&q);
    CHECK(q.count == 0 && q.items == NULL, "free drops what is held");
    CHECK(l.n == 15, "free commits nothing");
}

/* a ring that wraps and grows keeps the order */
static void test_wrap_and_grow(void)
{
    log_t l;
    marvin_holdback_t q;
    reset(&l, &q);
    int id = 0, next = 0;
    for (int round = 0; round < 6; round++) {
        for (int i = 0; i < 50 + round * 20; i++, id++)
            push(&q, id & 0xFF, id, MARVIN_HOLD_CUT_OK);
        marvin_holdback_release_before(&q, id - 30);
    }
    marvin_holdback_flush(&q);
    int ok = l.n == id;
    for (int i = 0; i < l.n && ok; i++, next++)
        ok = l.ids[i] == (next & 0xFF) && l.frames[i] == next;
    CHECK(ok, "every unit once, in order, across wraps and growth");
    marvin_holdback_free(&q);
}

int main(void)
{
    test_cut_on_gop();
    test_max_bytes();
    test_wrap_and_grow();
    if (g_failures == 0) {
        printf("test_marvin_holdback: all tests passed\n");
        return 0;
    }
    printf("test_marvin_holdback: %d failure(s)\n", g_failures);
    return 1;
}
