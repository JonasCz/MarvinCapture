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
 * marvin_monbuf (the audio monitor's buffer) with a sine as the source: the output must have no step a
 * sine would not have, whatever the source's jitter, its clock and the preview's delay do.
 */

#include "marvin_monbuf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

#define BLOCK 1920
#define READ 480
#define MAX_STEP 700 /* 440 Hz at 10000 steps by 576; a fade adds up to 83 */

static unsigned g_rng = 12345;
static double rnd(void) /* 0..1, deterministic */
{
    g_rng = g_rng * 1103515245u + 12345u;
    return (double)((g_rng >> 8) & 0xFFFF) / 65535.0;
}

typedef struct {
    marvin_monbuf_t m;
    uint64_t phase;     /* source frames made */
    int last;           /* last output sample */
    int worst;          /* largest step of the output */
} rig_t;

static void rig_init(rig_t *r)
{
    if (marvin_monbuf_init(&r->m) != 0) {
        printf("no memory\n");
        exit(1);
    }
    r->phase = 0;
    r->last = r->worst = 0;
}

static void put(rig_t *r, int frames)
{
    for (int i = 0; i < frames; i++, r->phase++) {
        int16_t v = (int16_t)lrint(10000 * sin(2 * 3.14159265358979 * 440 * (double)r->phase / 48000));
        int16_t s[2] = { v, v };
        marvin_monbuf_write(&r->m, s, 1);
    }
}

static int get(rig_t *r, unsigned hold)
{
    int16_t out[READ * 2];
    int got = marvin_monbuf_read(&r->m, out, READ, hold);
    CHECK(got == 0 || got == READ, "a read is whole or nothing");
    for (int i = 0; i < READ; i++) {
        int v = got ? out[i * 2] : 0;
        int step = abs(v - r->last);
        if (step > r->worst) r->worst = step;
        r->last = v;
    }
    return got;
}

/* secs of 40 ms blocks, each up to `jitter` s late, read every 10 ms by a card `ppm` fast; the hold
 * goes up by hold_ms and down again every 20 s, at most as fast as marvin_pace moves it. */
static void stream(const char *name, double secs, double jitter, double ppm, double hold_ms)
{
    rig_t r;
    rig_init(&r);
    double t = 0.0037, next = 0;
    long k = 0;
    while (t < secs) {
        while (next <= t) {
            put(&r, BLOCK);
            k++;
            next = k * 0.040 + rnd() * jitter;
        }
        double p = fmod(t, 20.0) / 10.0;
        get(&r, (unsigned)(48 * (4 + hold_ms * (p < 1 ? p : 2 - p))));
        t += 0.010 / (1 + ppm * 1e-6);
    }
    printf("%s: worst step %d, gaps %llu, jumps %llu, level %.0f\n", name, r.worst,
           (unsigned long long)r.m.gaps, (unsigned long long)r.m.jumps, r.m.level);
    CHECK(r.m.gaps == 0, name);
    CHECK(r.m.jumps == 0, name);
    CHECK(r.worst <= MAX_STEP, name);
    CHECK(fabs(r.m.level - MARVIN_MONBUF_TARGET) < 48 * 25, "the reserve stays near its target");
    marvin_monbuf_free(&r.m);
}

int main(void)
{
    stream("steady", 60, 0, 0, 0);
    stream("20 ms jitter", 60, 0.020, 0, 0);
    stream("20 ms jitter, the hold moves by 30 ms", 120, 0.020, 0, 30);
    stream("card 200 ppm fast", 300, 0.005, 200, 0);
    stream("card 200 ppm slow", 300, 0.005, -200, 0);

    /* silent until the reserve is there; the source stops: one faded gap; it comes back */
    rig_t r;
    rig_init(&r);
    put(&r, BLOCK);
    CHECK(get(&r, 0) == 0, "no sound before the reserve is there");
    put(&r, BLOCK);
    CHECK(get(&r, 0) == READ, "plays with the reserve");
    for (int i = 0; i < 20; i++)
        get(&r, 0);
    CHECK(r.m.gaps == 1, "one gap when the source stops");
    CHECK(get(&r, 0) == 0, "silent after it");
    put(&r, BLOCK);
    CHECK(get(&r, 0) == 0, "silent until the reserve is back");
    put(&r, BLOCK);
    CHECK(get(&r, 0) == READ, "plays again");

    /* far too much at once: cut back to the target, without a step */
    put(&r, BLOCK * 8);
    get(&r, 0);
    CHECK(r.m.jumps == 1, "one jump");
    CHECK(marvin_monbuf_available(&r.m, 0) <= MARVIN_MONBUF_TARGET, "back at the target");
    CHECK(r.worst <= MAX_STEP, "gap, restart and jump without a click");

    /* nothing read while the ring went round: starts over */
    put(&r, MARVIN_MONBUF_CAP + 100);
    CHECK(get(&r, 0) == READ, "plays on after an overrun");
    CHECK(marvin_monbuf_available(&r.m, 0) <= MARVIN_MONBUF_TARGET, "at the target after an overrun");

    /* lost sound keeps its time */
    marvin_monbuf_reset(&r.m);
    CHECK(marvin_monbuf_available(&r.m, 0) == 0, "empty after a reset");
    marvin_monbuf_write(&r.m, NULL, BLOCK);
    CHECK(marvin_monbuf_available(&r.m, 0) == BLOCK, "silence is buffered like sound");
    marvin_monbuf_free(&r.m);

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
