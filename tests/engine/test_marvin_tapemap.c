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

/* marvin_tapemap: runs and places by key / TIME CODE (a timecode that starts over, garbled keys, lost units,
 * the DTS wrap) and by picture fingerprint. */
#include "marvin_tapemap.h"
#include "dv_subcode.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

#define FPS 25.0
#define AT(i) ((i) / FPS)

static uint32_t g_seed = 12345;
static uint32_t rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

static marvin_print_t random_print(void)
{
    marvin_print_t p;
    p.n = MARVIN_PRINT_HASHES;
    for (int i = 0; i < p.n; i++)
        p.h[i] = rnd() | 1;
    return p;
}

static marvin_tapemap_unit_t unit(int i, int64_t key)
{
    marvin_tapemap_unit_t u;
    memset(&u, 0, sizeof(u));
    u.pos = AT(i);
    u.dur = 1 / FPS;
    u.key_valid = u.tc_valid = key >= 0;
    u.key = u.tc = key;
    return u;
}

static void add(marvin_tapemap_t *m, int i, int64_t key)
{
    marvin_tapemap_unit_t u = unit(i, key);
    CHECK(marvin_tapemap_add(m, &u) == 0, "add");
}

static int near_to(double a, double b) { return fabs(a - b) < 0.001; }

static void test_runs(void)
{
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    marvin_tapemap_place_t at;
    CHECK(marvin_tapemap_runs(m) == 0 && marvin_tapemap_end(m) == 0, "empty");
    CHECK(!marvin_tapemap_by_key(m, 5, 0, 1e9, 0, 10, &at), "nothing in an empty map");
    for (int i = 0; i < 500; i++) add(m, i, i);
    for (int i = 500; i < 800; i++) add(m, i, i - 500);
    CHECK(marvin_tapemap_runs(m) == 2, "two recordings, two runs");
    CHECK(marvin_tapemap_by_key(m, 100, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(100)) && at.places == 2 && at.run == 0,
          "first candidate");
    CHECK(marvin_tapemap_by_key(m, 100, 0, 1e9, 30, 0, &at) && near_to(at.pos, AT(600)) && at.run == 1, "nearest candidate");
    CHECK(marvin_tapemap_by_key(m, 100, 20, 1e9, 0, 0, &at) && near_to(at.pos, AT(600)) && at.places == 1, "lo");
    CHECK(marvin_tapemap_by_key(m, 100, 0, 20, 30, 0, &at) && near_to(at.pos, AT(100)) && at.places == 1, "hi");
    CHECK(marvin_tapemap_by_tc(m, 0, 0, 1e9, 19, 0, &at) && near_to(at.pos, AT(500)) && at.places == 2, "by tc");
    for (int i = 800; i < 1000; i++) add(m, i, i - 800);
    CHECK(marvin_tapemap_runs(m) == 3, "three recordings");
    CHECK(marvin_tapemap_by_key(m, 100, 0, 1e9, 36, 0, &at) && near_to(at.pos, AT(900)) && at.places == 3, "third");
    CHECK(!marvin_tapemap_by_key(m, 600, 0, 1e9, 0, 3, &at), "too far beyond");
    CHECK(marvin_tapemap_by_key(m, 524, 0, 1e9, 0, 3, &at) && near_to(at.pos, AT(524)) && at.places == 1, "beyond the end");
    CHECK(near_to(marvin_tapemap_end(m), AT(1000)) && marvin_tapemap_count(m) == 1000, "end and count");
    CHECK(marvin_tapemap_bytes(m) > 1000 * 8, "bytes");
    marvin_tapemap_clear(m);
    CHECK(marvin_tapemap_count(m) == 0 && marvin_tapemap_runs(m) == 0, "clear");

    for (int i = 0; i < 100; i++) add(m, i, 1000 + i);
    CHECK(!marvin_tapemap_by_key(m, 975, 0, 1e9, 0, 2, &at), "before the start is outside lo");
    CHECK(marvin_tapemap_by_key(m, 975, -10, 1e9, 0, 2, &at) && near_to(at.pos, -1.0), "beyond the start");
    marvin_tapemap_free(m);
}

static void test_garbled_and_lost(void)
{
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    marvin_tapemap_place_t at;
    for (int i = 0; i < 300; i++) {
        int64_t key = 1000 + i;
        if (i == 0) key = 7;                        /* the very first one too */
        if (i == 100 || i == 101) key = 500000 + i * 1000;
        if (i == 200) key = 3;
        if (i % 17 == 5) key = -1;                  /* keyless */
        add(m, i, key);
    }
    CHECK(marvin_tapemap_runs(m) == 1, "garbled keys make no run");
    CHECK(!marvin_tapemap_by_key(m, 3, 0, 1e9, 0, 0, &at), "a lone misfit is no candidate");
    CHECK(!marvin_tapemap_by_key(m, 7, 0, 1e9, 0, 0, &at), "nor a garbled first one");
    CHECK(marvin_tapemap_by_key(m, 1200, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(200)), "interpolated over it");
    marvin_tapemap_clear(m);

    /* 50 frames lost at unit 100: the keys jump ahead, the positions do not */
    for (int i = 0; i < 200; i++) add(m, i, i < 100 ? i : i + 50);
    CHECK(marvin_tapemap_runs(m) == 1, "lost units: the same run");
    CHECK(marvin_tapemap_by_key(m, 120, 0, 1e9, 0, 0, &at) && at.pos > AT(99) - 0.001 && at.pos < AT(100) + 0.001,
          "a lost key lies where the gap is");
    CHECK(marvin_tapemap_by_key(m, 170, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(120)), "after the gap");
    marvin_tapemap_free(m);
}

static void test_insert_fix(void)
{
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    marvin_tapemap_place_t at;
    for (int i = 0; i < 200; i++)
        if (i < 80 || i >= 90)
            add(m, i, i == 150 ? 9999 : i);
    for (int i = 80; i < 90; i++) {
        marvin_tapemap_unit_t u = unit(i, i);
        u.print = random_print();
        CHECK(marvin_tapemap_insert(m, &u) == 0, "insert");
    }
    CHECK(marvin_tapemap_count(m) == 200 && marvin_tapemap_runs(m) == 1, "inserted");
    CHECK(marvin_tapemap_by_key(m, 85, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(85)), "inserted key");
    CHECK(!marvin_tapemap_by_key(m, 9999, 0, 1e9, 0, 0, &at), "garbled");
    marvin_print_t pr = random_print();
    marvin_tapemap_fix(m, AT(150) + 0.01, 1, 150, &pr);
    CHECK(marvin_tapemap_by_print(m, &pr, 1, 0, 1e9, 0, &at) && near_to(at.pos, AT(150)), "fixed print");
    marvin_tapemap_fix(m, AT(150), 1, 5000, NULL);
    CHECK(!marvin_tapemap_by_key(m, 5000, 0, 1e9, 0, 0, &at), "a fixed key that fits no run");
    marvin_tapemap_fix(m, AT(150), 1, 150, NULL);
    CHECK(marvin_tapemap_by_key(m, 150, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(150)), "fixed key");
    marvin_tapemap_fix(m, 100.0, 1, 1, &pr);
    CHECK(marvin_tapemap_by_print(m, &pr, 1, 0, 1e9, 0, &at) && at.places == 1, "no unit there: nothing fixed");
    marvin_tapemap_free(m);
}

static void test_remove_and_at(void)
{
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    marvin_tapemap_place_t at;
    int64_t v = -1;
    CHECK(marvin_tapemap_run_at(m, 0) == -1 && !marvin_tapemap_key_at(m, 0, &v), "empty");
    marvin_tapemap_remove(m, 0, 10);
    marvin_print_t pr = random_print();
    for (int i = 0; i < 300; i++) {
        marvin_tapemap_unit_t u = unit(i, i == 50 ? -1 : i == 60 ? 9000 : i < 200 ? i : i - 200);
        if (i == 250)
            u.print = pr;
        u.clock_valid = i != 251;
        u.clock = 1000 + i;
        marvin_tapemap_add(m, &u);
    }
    CHECK(marvin_tapemap_clock_fits(m, AT(250), 1253, 5) == 1 && marvin_tapemap_clock_fits(m, AT(250), 1244, 5) == 0 &&
          marvin_tapemap_clock_fits(m, AT(500), 1250, 5) == -1, "clock_fits");
    CHECK(marvin_tapemap_clock_fits(m, AT(251), 1251, 1) == 1 && marvin_tapemap_clock_fits(m, AT(251), 1254, 1) == 0 &&
          marvin_tapemap_clock_fits(m, AT(251), 1248, 1) == 0, "... of a unit without one: between its neighbours");
    CHECK(marvin_tapemap_run_at(m, AT(10)) == 0 && marvin_tapemap_run_at(m, AT(250)) == 1, "run_at");
    CHECK(marvin_tapemap_run_at(m, AT(400)) == -1 && marvin_tapemap_run_at(m, -1) == -1, "run_at outside");
    CHECK(marvin_tapemap_key_at(m, AT(10), &v) && v == 10, "key_at");
    CHECK(marvin_tapemap_key_at(m, AT(50), &v) && v == 50, "a keyless unit");
    CHECK(marvin_tapemap_tc_at(m, AT(60), &v) && v == 60, "a garbled unit");
    CHECK(!marvin_tapemap_key_at(m, AT(500), &v), "no unit");

    marvin_tapemap_remove(m, AT(100) - 0.001, AT(125) - 0.001);
    CHECK(marvin_tapemap_count(m) == 275 && marvin_tapemap_runs(m) == 2, "removed");
    CHECK(marvin_tapemap_run_at(m, AT(110)) == 0 && marvin_tapemap_key_at(m, AT(110), &v) && v == 110, "in the hole");
    CHECK(marvin_tapemap_by_key(m, 130, 0, AT(199), 0, 0, &at) && near_to(at.pos, AT(130)), "positions stay");
    CHECK(marvin_tapemap_by_print(m, &pr, 1, 0, 1e9, 0, &at) && near_to(at.pos, AT(250)), "prints move along");
    CHECK(marvin_tapemap_clock_fits(m, AT(250), 1250, 1) == 1 && marvin_tapemap_clock_fits(m, AT(110), 1110, 1) == -1, "clocks too");
    {   /* the camera's clock started again between two units, the timecode went on: nothing is known of the damaged one there */
        marvin_tapemap_t *c = marvin_tapemap_new(FPS, 0, FPS);
        for (int i = 0; i < 3; i++) {
            marvin_tapemap_unit_t v2 = { .pos = AT(i), .dur = 0.04, .key_valid = 1, .key = i, .clock_valid = i != 1, .clock = i ? 1000 : 5000 };
            marvin_tapemap_add(c, &v2);
        }
        CHECK(marvin_tapemap_clock_fits(c, AT(1), 5000, 5) == -1 && marvin_tapemap_clock_fits(c, AT(1), 1000, 5) == -1, "a clock that started again");
        CHECK(marvin_tapemap_clock_fits(c, AT(2), 1000, 5) == 1 && marvin_tapemap_clock_fits(c, AT(2), 5000, 5) == 0, "... after it");
        marvin_tapemap_free(c);
    }
    marvin_tapemap_remove(m, AT(200) - 0.001, 1e9);
    CHECK(marvin_tapemap_runs(m) == 1 && near_to(marvin_tapemap_end(m), AT(200)), "a whole run removed");
    add(m, 200, 0);
    add(m, 201, 1);
    add(m, 202, 2);
    CHECK(marvin_tapemap_runs(m) == 2, "adding goes on after a remove");

    CHECK(marvin_tapemap_fix(m, AT(50), 1, 50, NULL) == 1, "fix");
    CHECK(marvin_tapemap_by_tc(m, 50, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(50)), "a missing tc is set with the key");
    CHECK(marvin_tapemap_fix(m, AT(60), 1, 60, NULL) == 1 && marvin_tapemap_tc_at(m, AT(60), &v) && v == 60, "tc follows");
    CHECK(marvin_tapemap_fix(m, 100.0, 1, 1, NULL) == 0, "no unit to fix");
    marvin_tapemap_free(m);

    m = marvin_tapemap_new(90000, (int64_t)1 << 33, FPS);
    for (int i = 0; i < 20; i++) {
        marvin_tapemap_unit_t u = unit(i, (int64_t)i * 3600);
        u.tc = 100 + i;
        if (i == 10)
            u.key_valid = u.tc_valid = 0;
        marvin_tapemap_add(m, &u);
    }
    marvin_tapemap_fix(m, AT(10), 1, 36000, NULL);
    CHECK(marvin_tapemap_key_at(m, AT(10), &v) && v == 36000, "HDV key fixed");
    CHECK(marvin_tapemap_tc_at(m, AT(10), &v) && v == 110, "HDV: the key is no TIME CODE");

    /* a loop of removes and inserts over an hour of tape */
    marvin_tapemap_free(m);
    m = marvin_tapemap_new(FPS, 0, FPS);
    for (int i = 0; i < 90000; i++)
        add(m, i, i);
    clock_t t0 = clock();
    for (int i = 0; i < 100; i++) {
        marvin_tapemap_unit_t u = unit(1000 + i, 1000 + i);
        marvin_tapemap_remove(m, AT(1000 + i) - 0.001, AT(1000 + i) + 0.001);
        marvin_tapemap_insert(m, &u);
    }
    double ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC / 200;
    printf("remove / insert over 90000 units: %.2f ms each\n", ms);
    CHECK(ms < 20 && marvin_tapemap_count(m) == 90000 && marvin_tapemap_runs(m) == 1, "remove / insert loop");
    marvin_tapemap_free(m);
}

static void test_wrap(void)
{
    const int64_t wrap = (int64_t)1 << 33;
    marvin_tapemap_t *m = marvin_tapemap_new(90000, wrap, FPS);
    marvin_tapemap_place_t at;
    for (int i = 0; i < 200; i++) {
        marvin_tapemap_unit_t u = unit(i, (wrap - 100 * 3600 + i * 3600) % wrap);
        u.tc = 5000 + i;
        if (i % 3 == 1) u.key_valid = 0;
        marvin_tapemap_add(m, &u);
    }
    CHECK(marvin_tapemap_runs(m) == 1, "the DTS wrap is no new run");
    CHECK(marvin_tapemap_by_key(m, 50 * 3600, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(150)), "after the wrap");
    CHECK(marvin_tapemap_by_key(m, wrap - 50 * 3600, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(50)), "before the wrap");
    CHECK(marvin_tapemap_by_key(m, 0, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(100)), "at the wrap");
    CHECK(marvin_tapemap_by_tc(m, 5100, 0, 1e9, 0, 0, &at) && near_to(at.pos, AT(100)), "tc");
    marvin_tapemap_clear(m);
    /* a polled TIME CODE: the same value for a second at a time, one second late */
    for (int i = 0; i < 500; i++) {
        marvin_tapemap_unit_t u = unit(i, i);
        u.tc = i < 25 ? 0 : (i / 25 - 1) * 25;
        marvin_tapemap_add(m, &u);
    }
    CHECK(marvin_tapemap_by_tc(m, 100, 0, 1e9, 100, 0, &at) && near_to(at.pos, AT(125)) && at.places == 1,
          "the first unit with a tc");
    marvin_tapemap_free(m);
}

/* A DV frame: right IDs, the picture data from seed. */
static void make_frame(uint8_t *f, size_t len, uint32_t seed)
{
    uint32_t keep = g_seed;
    g_seed = seed;
    for (size_t o = 0; o < len; o += DV_BLOCK_SIZE) {
        unsigned b = (unsigned)(o / DV_BLOCK_SIZE) % DV_SEQ_BLOCKS;
        int sct = b == 0 ? 0 : b < 3 ? 1 : b < 6 ? 2 : (b - 6) % 16 == 0 ? 3 : 4;
        f[o] = (uint8_t)(sct << 5 | 0x1f);
        f[o + 1] = 7;
        f[o + 2] = (uint8_t)b;
        f[o + 3] = 0x0a;
        for (int j = 4; j < DV_BLOCK_SIZE; j++)
            f[o + j] = (uint8_t)rnd();
    }
    g_seed = keep;
}

static void test_prints_dv(void)
{
    static uint8_t f[144000], g[144000];
    for (size_t len = 120000; len <= 144000; len += 24000) {
        marvin_print_t a, b;
        make_frame(f, len, 1);
        marvin_print_dv(f, len, 0, &a);
        CHECK(a.n == MARVIN_PRINT_HASHES && marvin_print_match(&a, &a) == 1.0, "a frame equals itself");
        memcpy(g, f, len);
        for (size_t o = 0; o < len; o += DV_BLOCK_SIZE) {
            g[o] ^= 0x0f;
            g[o + 1] ^= 0xf7;
        }
        marvin_print_dv(g, len, 0, &b);
        CHECK(marvin_print_match(&a, &b) == 1.0, "ID bytes changed");
        for (size_t o = 0; o < len; o += 3 * DV_BLOCK_SIZE)
            g[o + 3] |= 0x70, g[o + 10] ^= 0xff;
        for (size_t o = 0; o < len; o += DV_BLOCK_SIZE)
            if ((o / DV_BLOCK_SIZE) % 3 == 1)
                g[o + 20] ^= 0xff;
        marvin_print_dv(g, len, 0, &b);
        double s = marvin_print_match(&a, &b);
        CHECK(s > 0.25 && s <= 1.0, "a third of the blocks damaged");
        make_frame(g, len, 2);
        marvin_print_dv(g, len, 0, &b);
        CHECK(marvin_print_match(&a, &b) == 0.0, "another frame");
        memset(g, 0, len);
        marvin_print_dv(g, len, 0, &b);
        CHECK(marvin_print_match(&b, &b) == 0.0, "lost blocks say nothing");
    }
    marvin_print_t a, b;
    make_frame(f, 144000, 1);
    marvin_print_dv(f, 144000, 0, &a);
    for (size_t o = 0; o < 144000; o += DV_BLOCK_SIZE)
        f[o + 3] |= 0xe0;
    marvin_print_dv(f, 144000, 0, &b);
    CHECK(marvin_print_match(&b, &b) == 0.0, "STA 14 says nothing");
    marvin_print_dv(f, 144000, 1, &b);
    CHECK(marvin_print_match(&a, &b) == 1.0, "unless the source re-encodes");
    marvin_print_dv(f, 1000, 0, &a);
    CHECK(a.n == 0, "bad length");
}

static void test_by_print(void)
{
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    marvin_tapemap_place_t at;
    static marvin_print_t pr[600];
    marvin_print_t still = random_print();
    for (int i = 0; i < 600; i++) {
        marvin_tapemap_unit_t u = unit(i, i);
        pr[i] = i >= 300 && i < 320 ? still : random_print();
        u.print = pr[i];
        marvin_tapemap_add(m, &u);
    }
    CHECK(marvin_tapemap_by_print(m, &pr[100], 3, 0, 1e9, 0, &at) && near_to(at.pos, AT(102)) && at.places == 1 &&
          at.match == 1.0, "three frames in step");
    CHECK(!marvin_tapemap_by_print(m, &pr[100], 3, 10, 1e9, 0, &at), "outside lo..hi");
    marvin_print_t q[3] = { pr[100], pr[102], pr[103] };
    CHECK(!marvin_tapemap_by_print(m, q, 3, 0, 1e9, 0, &at), "a frame missing between: not in step");
    CHECK(marvin_tapemap_by_print(m, &pr[305], 3, 0, 1e9, AT(310), &at) && at.places == 18, "a still picture");
    for (int j = 0; j < 3; j++) {
        q[j] = pr[200 + j];
        for (int k = 0; k < MARVIN_PRINT_HASHES; k += 3)
            q[j].h[k] = 0;
        for (int k = 1; k < MARVIN_PRINT_HASHES; k += 3)
            q[j].h[k] ^= 2;
    }
    CHECK(marvin_tapemap_by_print(m, q, 3, 0, 1e9, 0, &at) && near_to(at.pos, AT(202)) && at.places == 1, "damaged");
    marvin_tapemap_free(m);
}

static void make_ts(uint8_t *ts, int packets, uint32_t seed, int cc)
{
    uint32_t keep = g_seed;
    g_seed = seed;
    for (int i = 0; i < packets; i++) {
        uint8_t *p = ts + i * 188;
        p[0] = 0x47;
        p[1] = 0x08;
        p[2] = 0x10;
        p[3] = (uint8_t)(0x10 | ((i + cc) & 15));
        for (int j = 4; j < 188; j++)
            p[j] = (uint8_t)rnd();
        if (!i) {       /* the picture's PES begins */
            p[1] |= 0x40;
            p[4] = p[5] = 0;
            p[6] = 1;
            p[7] = 0xe0;
        }
    }
    g_seed = keep;
}

static void test_prints_hdv(void)
{
    static uint8_t a[20 * 188], b[21 * 188];
    marvin_print_t pa, pb;
    make_ts(a, 20, 5, 0);
    make_ts(b, 20, 5, 7);
    marvin_print_hdv(a, sizeof(a), &pa);
    memset(b + 20 * 188, 0xff, 188);        /* a null packet */
    b[20 * 188] = 0x47;
    b[20 * 188 + 1] = 0x1f;
    marvin_print_hdv(b, sizeof(b), &pb);
    CHECK(pa.n == 2 && marvin_print_match(&pa, &pb) == 1.0, "other continuity counters and null packets: equal");
    b[20 * 188 + 1] = 0x08;                 /* sound, the clock, a table: other ones on every read */
    b[20 * 188 + 2] = 0x14;
    marvin_print_hdv(b, sizeof(b), &pb);
    CHECK(marvin_print_match(&pa, &pb) == 1.0, "a packet that is not video: equal");
    marvin_print_hdv(b + 188, sizeof(b) - 188, &pb);
    CHECK(pb.n == 0, "no start of a picture: no fingerprint");
    b[100] ^= 1;
    marvin_print_hdv(b, sizeof(b), &pb);
    CHECK(marvin_print_match(&pa, &pb) == 0.0, "one byte differs");

    marvin_tapemap_t *m = marvin_tapemap_new(90000, (int64_t)1 << 33, FPS);
    marvin_tapemap_place_t at;
    static marvin_print_t pr[100];
    for (int i = 0; i < 100; i++) {
        marvin_tapemap_unit_t u = unit(i, (int64_t)i * 3600);
        make_ts(a, 20, 100 + i, 0);
        marvin_print_hdv(a, sizeof(a), &u.print);
        pr[i] = u.print;
        marvin_tapemap_add(m, &u);
    }
    CHECK(marvin_tapemap_by_print(m, &pr[40], 3, 0, 1e9, 0, &at) && near_to(at.pos, AT(42)) && at.places == 1,
          "HDV pictures found");
    marvin_print_t half = pr[40];
    half.h[1] ^= 2;
    CHECK(!marvin_tapemap_by_print(m, &half, 1, 0, 1e9, 0, &at), "half a hash is nothing");
    marvin_tapemap_free(m);
}

static void test_random(void)
{
    enum { N = 3000 };
    static int64_t key[N];
    static int rec[N];
    static marvin_print_t pr[N];
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    int r = 0, k = 0;
    for (int i = 0; i < N; i++) {
        if (i && i % 500 == 0)
            r++, k = 0;
        key[i] = k++;
        rec[i] = r;
        pr[i] = i > 0 && rnd() % 10 == 0 ? pr[rnd() % i] : random_print();
        marvin_tapemap_unit_t u = unit(i, key[i]);
        u.print = pr[i];
        marvin_tapemap_add(m, &u);
    }
    CHECK(marvin_tapemap_runs(m) == 6, "six recordings");
    int bad_key = 0, bad_print = 0;
    for (int t = 0; t < 500; t++) {
        int i = (int)(rnd() % (N - 3));
        double near_pos = AT(rnd() % N), lo = AT(rnd() % N), hi = lo + AT(rnd() % N);
        marvin_tapemap_place_t at;

        int places = 0, last_rec = -1;
        double best = 0;
        for (int j = 0; j < N; j++)
            if (key[j] == key[i] && AT(j) >= lo && AT(j) <= hi) {
                if (!places || fabs(AT(j) - near_pos) < fabs(best - near_pos))
                    best = AT(j);
                if (rec[j] != last_rec)
                    places++, last_rec = rec[j];
            }
        int found = marvin_tapemap_by_key(m, key[i], lo, hi, near_pos, 0, &at);
        if (found != (places > 0) || (found && (at.places != places || !near_to(at.pos, best))))
            bad_key++;

        int n = 1 + (int)(rnd() % 3), hits = 0;
        double pbest = 0;
        for (int j = n - 1; j < N; j++) {
            int ok = AT(j) >= lo && AT(j) <= hi;
            for (int c = 0; ok && c < n; c++)
                ok = marvin_print_match(&pr[j - c], &pr[i + n - 1 - c]) >= 0.25;
            if (ok && (!hits++ || fabs(AT(j) - near_pos) < fabs(pbest - near_pos)))
                pbest = AT(j);
        }
        found = marvin_tapemap_by_print(m, &pr[i], n, lo, hi, near_pos, &at);
        if (found != (hits > 0) || (found && (at.places != hits || !near_to(at.pos, pbest))))
            bad_print++;
    }
    CHECK(bad_key == 0, "by_key equals a naive search");
    CHECK(bad_print == 0, "by_print equals a naive search");
    marvin_tapemap_free(m);
}

static void test_speed(void)
{
    enum { N = 90000 };
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    marvin_tapemap_place_t at;
    marvin_print_t q[3];
    for (int i = 0; i < N; i++) {
        marvin_tapemap_unit_t u = unit(i, i);
        u.print = random_print();
        if (i >= N - 100 && i < N - 97)
            q[i - (N - 100)] = u.print;
        marvin_tapemap_add(m, &u);
    }
    int ok = 1;
    clock_t t0 = clock();
    for (int i = 0; i < 100; i++)
        ok &= marvin_tapemap_by_print(m, q, 3, 0, 1e9, i, &at) && near_to(at.pos, AT(N - 98));
    double ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC / 100;
    printf("by_print over %d units: %.2f ms\n", N, ms);
    CHECK(ok, "found in an hour of tape");
    CHECK(ms < 50, "fast enough");
    t0 = clock();
    for (int i = 0; i < 100; i++)
        ok &= marvin_tapemap_by_key(m, 1000 + i, 0, 1e9, 0, 0, &at);
    printf("by_key over %d units: %.2f ms\n", N, (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC / 100);
    CHECK(ok, "keys found");
    t0 = clock();
    marvin_tapemap_fix(m, AT(5), 1, 6, NULL);
    printf("fix of a key over %d units: %.2f ms; %zu bytes\n", N,
           (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC, marvin_tapemap_bytes(m));
    marvin_tapemap_free(m);
}

/* Track numbers over units [a, b) of the tape at `rate` tracks a frame. */
static void track_fill(marvin_tapemap_t *m, int a, int b, int32_t atn, double rate, int bf)
{
    for (int i = a; i < b; i++) {
        marvin_tapemap_unit_t u = unit(i, i);
        u.atn_valid = 1;
        u.atn = atn + (int32_t)((i - a) * rate);
        u.atn_bf = bf;
        marvin_tapemap_add(m, &u);
    }
}

static marvin_track_t track(const marvin_tapemap_t *m, int32_t atn, int bf, double *pos)
{
    *pos = 1e9;
    return marvin_tapemap_by_track(m, atn, bf, pos);
}

static void test_track(void)
{
    static const struct { double step; double rate; } MODE[] = { { 12, 300 }, { 18, 450 }, { 8, 200 } };
    double p;
    for (int k = 0; k < 3; k++) {
        marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
        CHECK(track(m, 5, 0, &p) == MARVIN_TRACK_NONE, "nothing read");
        track_fill(m, 0, 1000, 90000, MODE[k].step, 0);
        CHECK(marvin_tapemap_track_rate(m) == MODE[k].rate, "the tape's speed");
        CHECK(track(m, 90000 + (int)(500 * MODE[k].step), 0, &p) == MARVIN_TRACK_AT && fabs(p - 20) < 0.03, "a place on tape read");
        CHECK(track(m, 90000 - (int)(100 * MODE[k].rate), 0, &p) == MARVIN_TRACK_BEFORE && fabs(p + 100) < 0.1, "before it");
        CHECK(track(m, 90000 + (int)(60 * MODE[k].rate), 0, &p) == MARVIN_TRACK_AFTER && fabs(p - 60) < 0.1, "after it");
        CHECK(track(m, 40000, 1, &p) == MARVIN_TRACK_AWAY && p < 0, "no break before it, one before what was read: it is before");
        marvin_tapemap_free(m);
    }
    /* what goes on at no tape's rate is worth nothing: all the same, junk */
    marvin_tapemap_t *m = marvin_tapemap_new(FPS, 0, FPS);
    track_fill(m, 0, 500, 777, 0, 1);
    CHECK(track(m, 777, 1, &p) == MARVIN_TRACK_NONE && track(m, 5, 1, &p) == MARVIN_TRACK_NONE, "a number that stands still");
    marvin_tapemap_free(m);
    m = marvin_tapemap_new(FPS, 0, FPS);
    for (int i = 0; i < 500; i++) {
        marvin_tapemap_unit_t u = unit(i, i);
        u.atn_valid = 1;
        u.atn = i % 10 == 3 ? (int32_t)(rnd() & 0x3fffff) : 6000 + 12 * i;
        marvin_tapemap_add(m, &u);
    }
    CHECK(track(m, 6000 + 12 * 250, 0, &p) == MARVIN_TRACK_AT && fabs(p - 10) < 0.03, "junk now and then");
    marvin_tapemap_free(m);
    /* a second recording with the numbers from 0 again: those that are there twice tell nothing */
    m = marvin_tapemap_new(FPS, 0, FPS);
    track_fill(m, 0, 1000, 3000, 12, 0);
    track_fill(m, 1000, 2000, 0, 12, 0);
    int32_t atn = -1;
    int bf = -1;
    double rate = 0;
    CHECK(marvin_tapemap_tracks(m, 1, &p, &atn, &bf, &rate) == 2 && fabs(p - 40) < 0.5 && atn >= 0 && atn < 150 && bf == 0 && rate == 300, "where a stretch begins");
    CHECK(marvin_tapemap_tracks(m, 2, NULL, NULL, NULL, NULL) == 2, "one that is not there");
    CHECK(track(m, 1200, 0, &p) == MARVIN_TRACK_AT && fabs(p - 44) < 0.03, "in the second only");
    CHECK(track(m, 6000, 0, &p) == MARVIN_TRACK_NONE, "in both");
    CHECK(track(m, 14000, 0, &p) == MARVIN_TRACK_AT && p < 40, "in the first only");
    /* taken back: played again */
    marvin_tapemap_remove(m, 40 - 0.001, 1e18);
    CHECK(track(m, 6000, 0, &p) == MARVIN_TRACK_AT && fabs(p - 10) < 0.03, "the second is gone");
    marvin_tapemap_free(m);
    /* HDV: the deck is asked every 2 s, and its answers are up to a second late */
    m = marvin_tapemap_new(90000, INT64_C(1) << 33, FPS);
    for (int i = 0; i < 30; i++)
        marvin_tapemap_track(m, 2.0 * i + (rnd() % 100) / 100.0, 60000 + 600 * i, 1, 2.0);
    CHECK(marvin_tapemap_track_rate(m) == 300 && track(m, 60000 + 300 * 30, 1, &p) == MARVIN_TRACK_AT && fabs(p - 30) < 1.2, "from the deck");
    CHECK(track(m, 0, 1, &p) == MARVIN_TRACK_BEFORE && fabs(p + 200) < 1.2, "from the deck, before");
    CHECK(track(m, 0, 0, &p) == MARVIN_TRACK_PAST && p > 58, "a break came before it, and none before what was read: it is after that");
    marvin_tapemap_free(m);
}

int main(void)
{
    test_track();
    test_runs();
    test_garbled_and_lost();
    test_insert_fix();
    test_remove_and_at();
    test_wrap();
    test_prints_dv();
    test_by_print();
    test_prints_hdv();
    test_random();
    test_speed();
    printf(g_failures ? "%d failures\n" : "ok\n", g_failures);
    return g_failures != 0;
}
