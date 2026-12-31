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

/* marvin_flightrec: what is dumped reads back. */
#include "marvin_flightrec.h"
#include "marvin_retry.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_failures++; } } while (0)

typedef struct {
    char *s;
    size_t len, cap;
    int lines, too_long, bad;
    const char *prefix;
} text_t;

static void take(void *user, const char *line)
{
    text_t *t = user;
    size_t n = strlen(line), p = t->prefix ? strlen(t->prefix) : 0;
    if (n > 200) t->too_long++;
    if (strncmp(line, "fr ", 3) || n < 2 || line[n - 1] != '\n') t->bad++;
    if (t->len + p + n + 1 > t->cap) {
        t->cap = (t->len + p + n + 1) * 2;
        t->s = realloc(t->s, t->cap);
    }
    if (p) memcpy(t->s + t->len, t->prefix, p);
    memcpy(t->s + t->len + p, line, n + 1);
    t->len += p + n;
    t->lines++;
}

static marvin_fr_t g_in[MARVIN_FLIGHTREC_MAX * 2], g_out[MARVIN_FLIGHTREC_MAX * 2];

static int same_d(double a, double b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

/* all fields. A unit that may be part of a run (merged): time within 0.25 s, length near the run's mean, no print. */
static int same(const marvin_fr_t *a, const marvin_fr_t *b)
{
    const int unit = a->kind == MARVIN_FR_UNIT, run = unit || a->kind == MARVIN_FR_TC || a->kind == MARVIN_FR_STATE;
    return (same_d(a->t, b->t) || (run && fabs(a->t - b->t) <= 0.25)) && a->kind == b->kind && a->a == b->a && a->b == b->b &&
           a->fate == b->fate && a->hdv == b->hdv && a->opens_gop == b->opens_gop && a->damaged == b->damaged &&
           a->lost_before == b->lost_before && a->key_valid == b->key_valid && a->clock_valid == b->clock_valid &&
           a->key == b->key && a->clock == b->clock &&
           (a->len == b->len || (unit && fabs((double)a->len - b->len) <= 0.4 * b->len + 1)) &&
           (a->print == b->print || (b->print == 0 && unit)) && same_d(a->x, b->x) && same_d(a->err, b->err);
}

/* dumps n entries of g_in (in the order of time) and compares what comes back, kind by kind (runs spread their times, so
 * entries of different kinds may change places); returns the lines */
static int round_trip(const char *name, int n, const char *prefix)
{
    marvin_flightrec_t *f = marvin_flightrec_new();
    for (int i = 0; i < n; i++) marvin_flightrec_add(f, &g_in[i]);
    text_t t = { .prefix = prefix };
    const int lines = marvin_flightrec_dump(f, n ? g_in[n - 1].t : 0, take, &t);
    const int got = marvin_flightrec_parse(t.s ? t.s : "", g_out, MARVIN_FLIGHTREC_MAX * 2);
    CHECK(lines == t.lines, name);
    CHECK(!t.too_long && (prefix || !t.bad), "lines: short, begin with fr, end with a newline");
    if (got != n) {
        printf("FAIL: %s: %d of %d back\n", name, got, n);
        g_failures++;
    } else {
        for (int i = 1; i < got; i++)
            if (g_out[i].t < g_out[i - 1].t) {
                CHECK(0, "sorted by time");
                break;
            }
        for (const char *kind = "CASTUPR"; *kind; kind++)
            for (int i = 0, j = 0; ; i++, j++) {
                while (i < n && (char)g_in[i].kind != *kind) i++;
                while (j < n && (char)g_out[j].kind != *kind) j++;
                if (i >= n && j >= n) break;
                if (i >= n || j >= n || !same(&g_in[i], &g_out[j])) {
                    const marvin_fr_t *a = &g_in[i < n ? i : 0], *b = &g_out[j < n ? j : 0];
                    printf("FAIL: %s: entry %d differs (kind %c/%c, t %.6f/%.6f, key %lld/%lld, len %u/%u)\n", name, i,
                           (char)a->kind, (char)b->kind, a->t, b->t, (long long)a->key, (long long)b->key, (unsigned)a->len,
                           (unsigned)b->len);
                    g_failures++;
                    break;
                }
            }
    }
    free(t.s);
    marvin_flightrec_free(f);
    return lines;
}

static uint64_t g_rng;
static uint32_t rnd(uint32_t n)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16) % n;
}

static int64_t rnd64(void)
{
    static const int64_t edge[] = { 0, 1, -1, INT64_MAX, INT64_MIN, INT64_C(1) << 33 };
    if (rnd(4) == 0) return edge[rnd(6)];
    return (int64_t)rnd(1000000) - 1000;
}

/* any field, any value */
static void wild(marvin_fr_t *e)
{
    static const marvin_fr_kind_t kinds[] = { MARVIN_FR_COMMAND, MARVIN_FR_ANSWER, MARVIN_FR_STATE, MARVIN_FR_TC, MARVIN_FR_ATN, MARVIN_FR_UNIT,
                                           MARVIN_FR_PLACE, MARVIN_FR_RESET, MARVIN_FR_FLAGS, MARVIN_FR_LOST, MARVIN_FR_SLOW, MARVIN_FR_SETUP };
    static const marvin_fr_fate_t fates[] = { 0, MARVIN_FR_TAPE, MARVIN_FR_ASIDE, MARVIN_FR_DROPPED, MARVIN_FR_MERGED };
    const double t = e->t;
    memset(e, 0, sizeof *e);
    e->t = t;
    e->kind = kinds[rnd(sizeof kinds / sizeof *kinds)];
#define SOME(x, v) if (rnd(3) == 0) e->x = (v)
    SOME(a, (int)rnd(12) - 3);
    SOME(b, rnd(8) ? (int)rnd(256) : -(int)rnd(100000));
    SOME(fate, fates[rnd(5)]);
    SOME(hdv, (int)rnd(3));
    SOME(opens_gop, (int)rnd(2));
    SOME(damaged, (int)rnd(3));
    SOME(lost_before, (int)rnd(2));
    SOME(key_valid, rnd(9) ? 1 : 7);
    SOME(clock_valid, rnd(9) ? 1 : -1);
    SOME(key, rnd64());
    SOME(clock, rnd64());
    SOME(len, rnd(2) ? 144000u : UINT32_MAX - rnd(10));
    SOME(print, rnd(2) ? UINT32_MAX - rnd(5) : rnd(1000));
    SOME(x, rnd(4) ? rnd(100000) / 7.0 : (rnd(2) ? -0.0 : HUGE_VAL));
    SOME(err, (double)rnd(1000) / 3.0);
#undef SOME
}

/* stretches of play with the odd thing in between, and now and then wild entries */
static int random_tape(uint64_t seed, int n)
{
    g_rng = seed;
    double t = 100.0 + rnd(1000) / 1000.0;
    int i = 0;
    while (i < n) {
        if (rnd(3) == 0) {
            const int m = 1 + (int)rnd(20);
            for (int j = 0; j < m && i < n; j++, i++) {
                t += rnd(100) / 10000.0;
                g_in[i].t = t;
                wild(&g_in[i]);
            }
            continue;
        }
        const int hdv = rnd(2), ntsc = rnd(2), gop = rnd(4) ? (ntsc ? 15 : 12) : 1;
        const int gopk = rnd(5), m = 1 + (int)rnd(300);
        const double dt = ntsc ? 1001.0 / 30000.0 : 0.04, burst = rnd(3) ? 0.01 * (1 + rnd(15)) : 0.0;
        const int polls = (int)rnd(4);
        int64_t code = rnd64() / 4;
        const int64_t k0 = rnd64() / 4, kstep = hdv ? (ntsc ? 3003 : 3600) : 1;
        int64_t clock = 1000000 + rnd(1000);
        const int cv = rnd(3) != 0, kv = rnd(5) != 0, phase = (int)rnd(30), per = ntsc ? 30 : 25;
        const uint32_t len = hdv ? 1000 + rnd(3) * 40000 : 144000;
        const marvin_fr_fate_t fate = rnd(2) ? MARVIN_FR_TAPE : MARVIN_FR_ASIDE;
        for (int j = 0; j < m && i < n; j++, i++) {
            marvin_fr_t *e = &g_in[i];
            memset(e, 0, sizeof *e);
            t += dt;
            /* arrival: the end of the burst, never before what came already */
            double at = burst > 0 ? ceil(t / burst) * burst : t;
            if (i && at < g_in[i - 1].t) at = g_in[i - 1].t;
            e->t = at;
            if (polls && i + 1 < n && rnd(8) == 0) {
                e->kind = rnd(polls) ? MARVIN_FR_TC : MARVIN_FR_STATE;
                if (e->kind == MARVIN_FR_TC) {
                    e->key = code += rnd(9) ? (int64_t)rnd(3) + 4 : -(int64_t)rnd(2000);
                    e->key_valid = 1;
                } else {
                    e->a = rnd(20) ? MARVIN_RETRY_DECK_PLAYING : (int)rnd(8);
                }
                g_in[++i] = *e;
                e = &g_in[i];
                memset(e, 0, sizeof *e);
                e->t = at;
            }
            e->kind = MARVIN_FR_UNIT;
            e->fate = fate;
            e->hdv = hdv;
            e->opens_gop = hdv && j % gop == 0 && gopk;
            if (kv && (!hdv || gop == 1 || j % gop == 0 || !gopk)) {
                e->key_valid = 1;
                e->key = k0 + j * kstep;
                if (rnd(200) == 0) e->key += 2;
            }
            if (cv) {
                if ((j + phase) % per == 0) clock++;
                if (ntsc && rnd(100) == 0) clock++;
                e->clock_valid = 1;
                e->clock = clock;
            }
            e->len = rnd(150) ? len + rnd(len / 4) : len * 2 / 5;
            e->print = rnd(4) ? rnd(100000) : 0;
            e->damaged = rnd(200) == 0;
            e->lost_before = rnd(300) == 0;
        }
    }
    for (int k = 1; k < n; k++)
        if (g_in[k].t < g_in[k - 1].t) g_in[k].t = g_in[k - 1].t;
    return n;
}

static void test_kinds(void)
{
    const marvin_fr_t k[] = {
        { .t = 123.456, .kind = MARVIN_FR_COMMAND, .a = 4, .b = 0x4f },
        { .t = 123.5, .kind = MARVIN_FR_COMMAND, .a = 1 },
        { .t = 123.5, .kind = MARVIN_FR_COMMAND, .a = 99, .b = 3, .print = 5 },
        { .t = 123.6, .kind = MARVIN_FR_ANSWER, .a = 1 },
        { .t = 123.7, .kind = MARVIN_FR_STATE, .a = 3 },
        { .t = 123.8, .kind = MARVIN_FR_TC, .key = 90000 },
        { .t = 1.0 / 3 + 124, .kind = MARVIN_FR_PLACE, .x = 812.5, .err = 1.0 / 7 },
        { .t = 125, .kind = MARVIN_FR_RESET },
        { .t = 126, .kind = MARVIN_FR_UNIT, .fate = MARVIN_FR_DROPPED, .hdv = 1, .opens_gop = 1, .damaged = 1, .lost_before = 1,
          .key_valid = 1, .clock_valid = 1, .key = -5, .clock = 63900000000LL, .len = 4321, .print = 0xdeadbeef },
    };
    const int n = (int)(sizeof k / sizeof k[0]);
    memcpy(g_in, k, sizeof k);
    round_trip("every kind", n, NULL);
    round_trip("every kind after a log prefix", n, "[12:00:01.234] INFO retry: ");
}

/* every field at its longest: the line goes on in "fr + " lines */
static void test_long(void)
{
    for (int i = 0; i < 2; i++)
        g_in[i] = (marvin_fr_t){ .t = 1234567.0 + 1.0 / 3, .kind = i ? MARVIN_FR_COMMAND : MARVIN_FR_UNIT, .a = INT32_MIN, .b = INT32_MIN,
                              .fate = (marvin_fr_fate_t)123456, .hdv = INT32_MIN, .opens_gop = INT32_MIN, .damaged = INT32_MIN,
                              .lost_before = INT32_MIN, .key_valid = INT32_MIN, .clock_valid = INT32_MIN, .key = INT64_MIN,
                              .clock = INT64_MIN, .len = UINT32_MAX, .print = UINT32_MAX, .x = -1.0 / 3e300, .err = -1.0 / 7e300 };
    CHECK(round_trip("longest entries", 2, NULL) > 2, "continuation lines");
}

static void test_play(void)
{
    for (int ntsc = 0; ntsc < 2; ntsc++) {
        const int n = ntsc ? 1798 : 1500;
        for (int i = 0; i < n; i++)
            g_in[i] = (marvin_fr_t){ .t = 500.0 + i * (ntsc ? 1001.0 / 30000 : 0.04), .kind = MARVIN_FR_UNIT, .fate = MARVIN_FR_TAPE,
                                  .key_valid = 1, .key = 90000 + i, .clock_valid = 1, .clock = 1000 + (int)((i + 7) / (ntsc ? 29.97 : 25.0)),
                                  .len = ntsc ? 120000 : 144000, .print = (uint32_t)i * 7 };
        const int lines = round_trip("a minute of DV play", n, NULL);
        printf("a minute of %s DV play: %d line(s)\n", ntsc ? "NTSC" : "PAL", lines);
        CHECK(lines < 10, "a minute of play in fewer than 10 lines");
    }
    /* HDV: keys on the GOP openers, DTS steps of 3003 */
    for (int i = 0; i < 1800; i++)
        g_in[i] = (marvin_fr_t){ .t = 500.0 + i * 1001.0 / 30000, .kind = MARVIN_FR_UNIT, .fate = MARVIN_FR_ASIDE, .hdv = 1,
                              .opens_gop = i % 15 == 0, .key_valid = i % 15 == 0, .key = i % 15 == 0 ? 900000 + i * 3003 : 0,
                              .len = 16000 };
    CHECK(round_trip("HDV play of equal sizes", 1800, NULL) < 10, "HDV pictures of one size are put together");
}

/* a minute of DV as it really comes: units in bursts, a TIME CODE poll every 0.2 s, a state poll each second */
static void test_bursts(void)
{
    g_rng = 77;
    int n = 0, unit = 0, tc = 1, state = 1;
    double arrive = 500.0;
    while (unit < 1500) {
        arrive += 0.02 + rnd(131) / 1000.0;        /* a burst of up to 0.15 s */
        for (; unit < 1500 && 500.0 + unit * 0.04 <= arrive; unit++)
            g_in[n++] = (marvin_fr_t){ .t = arrive, .kind = MARVIN_FR_UNIT, .fate = MARVIN_FR_TAPE, .key_valid = 1, .key = 90000 + unit,
                                    .clock_valid = 1, .clock = 1000 + (unit + 7) / 25, .len = 144000, .print = rnd(1000) };
        if (arrive >= 500.0 + tc * 0.2) {
            g_in[n++] = (marvin_fr_t){ .t = arrive, .kind = MARVIN_FR_TC, .key = 90000 + unit - (int)rnd(3), .key_valid = 1 };
            tc++;
        }
        if (arrive >= 500.0 + state) {
            g_in[n++] = (marvin_fr_t){ .t = arrive, .kind = MARVIN_FR_STATE, .a = MARVIN_RETRY_DECK_PLAYING };
            state++;
        }
    }
    const int lines = round_trip("a minute in bursts with polls", n, NULL);
    printf("a minute of DV in bursts with %d polls: %d lines\n", tc + state - 2, lines);
    CHECK(lines < 40, "a minute in bursts with polls in fewer than 40 lines");

    /* a search picture among the pictures of play still shows */
    for (int i = 0; i < 100; i++)
        g_in[i] = (marvin_fr_t){ .t = 10 + i * 0.04, .kind = MARVIN_FR_UNIT, .fate = MARVIN_FR_ASIDE, .hdv = 1,
                              .len = i == 50 ? 44000 : 100000 + (uint32_t)rnd(30000) };
    CHECK(round_trip("a short picture", 100, NULL) == 3 && g_out[50].len == 44000, "a search picture ends the run");
}

/* every name of the header's enums reads back */
static void test_names(void)
{
    int n = 0;
    for (int a = MARVIN_RETRY_ACT_NONE; a <= MARVIN_RETRY_ACT_PAUSE; a++) {
        g_in[n] = (marvin_fr_t){ .t = n, .kind = MARVIN_FR_COMMAND, .a = a, .b = a == MARVIN_RETRY_ACT_SEARCH_FWD ? 0x3f : 0 }; n++;
    }
    for (int a = MARVIN_RETRY_DECK_UNKNOWN; a <= MARVIN_RETRY_DECK_PAUSED; a++) {
        g_in[n] = (marvin_fr_t){ .t = n, .kind = MARVIN_FR_STATE, .a = a }; n++;
    }
    round_trip("names", n, NULL);
    marvin_fr_t o[4];
    CHECK(marvin_flightrec_parse("fr 1 C search-fwd 3f\nfr 2 C ff\nfr 3 C pause\nfr 4 S back\n", o, 4) == 4 &&
          o[0].a == MARVIN_RETRY_ACT_SEARCH_FWD && o[0].b == 0x3f && o[1].a == MARVIN_RETRY_ACT_FF && o[2].a == MARVIN_RETRY_ACT_PAUSE &&
          o[3].a == MARVIN_RETRY_DECK_BACK, "names read");
}

static void test_random(void)
{
    for (uint64_t seed = 1; seed <= 200; seed++) {
        char name[32];
        snprintf(name, sizeof name, "random, seed %u", (unsigned)seed);
        round_trip(name, random_tape(seed * 0x9e3779b97f4a7c15u, 3000), NULL);
        if (g_failures) return;
    }
}

static void test_bad_lines(void)
{
    marvin_fr_t o[8];
    CHECK(marvin_flightrec_parse("retry: from here\n\nnot a record, fr instance\n[1] fr 1.5 R\r\nbye\n", o, 8) == 1 &&
          o[0].kind == MARVIN_FR_RESET && o[0].t == 1.5, "unrelated lines and prefixes skipped");
    static const char *const bad[] = {
        "fr 1 Q\n", "fr 1\n", "fr 1x R\n", "fr 1 R zz\n", "fr 1 C\n", "fr 1 C flay\n", "fr 1 A\n", "fr 1 T 4x\n",
        "fr 1 P 3\n", "fr 1 U 0 t dv\n", "fr 1 U 2 t dv\n", "fr 1~2 U 1 t dv\n", "fr 1 U 1 q dv\n", "fr 1 U 1 t xx\n",
        "fr 1 U 1 t dv l=\n", "fr 1 U 1 t dv l=12z\n", "fr 1 U 1 t dv k=a\n", "fr 1~2 U 3 t dv c=1@1,0\n",
        "fr 1~2 U 3 t dv c=1@1,2*9\n", "fr 1~2 U 3 t dv k=1+1@7\n", "fr + l=1\n", "fr 1~2 R\n",
        "fr 1~2 T 3 5\n", "fr 1~2 T 3 5 1\n", "fr 1~2 T 3 5 1,1,1\n", "fr 1~2 T 3 5 1*9\n", "fr 1~2 S 1 playing\n",
    };
    for (int i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++)
        CHECK(marvin_flightrec_parse(bad[i], o, 8) == -1, bad[i]);
    CHECK(marvin_flightrec_parse("fr 1 R\nfr 2 R\nfr 3 R\n", o, 2) == 2, "at most max");
    CHECK(marvin_flightrec_parse("fr 1~2 U 100 t dv\n", o, 8) == 8, "at most max of a run");
}

static void test_ring(void)
{
    marvin_flightrec_t *f = marvin_flightrec_new();
    const int n = MARVIN_FLIGHTREC_MAX + 100;
    for (int i = 0; i < n; i++) {
        marvin_fr_t e = { .t = 10 + i * 0.001, .kind = MARVIN_FR_STATE, .a = i };
        marvin_flightrec_add(f, &e);
    }
    CHECK(marvin_flightrec_count(f) == MARVIN_FLIGHTREC_MAX, "full ring keeps the maximum");
    text_t t = { 0 };
    marvin_flightrec_dump(f, 10 + n * 0.001, take, &t);
    int got = marvin_flightrec_parse(t.s, g_out, MARVIN_FLIGHTREC_MAX * 2);
    CHECK(got == MARVIN_FLIGHTREC_MAX && g_out[0].a == 100 && g_out[got - 1].a == n - 1, "the oldest were dropped");

    t.len = 0;
    t.lines = 0;
    CHECK(marvin_flightrec_dump(f, 30, take, &t) == 0, "nothing new: no lines");
    for (int i = 0; i < 3; i++) {
        marvin_fr_t e = { .t = 40 + i, .kind = MARVIN_FR_STATE, .a = 1000 + i };
        marvin_flightrec_add(f, &e);
    }
    marvin_flightrec_dump(f, 42, take, &t);
    got = marvin_flightrec_parse(t.s, g_out, 16);
    CHECK(got == 3 && g_out[0].a == 1000 && g_out[2].a == 1002, "the second dump goes on after the first");

    /* older than MARVIN_FLIGHTREC_S is not written */
    marvin_fr_t e = { .t = 100, .kind = MARVIN_FR_RESET };
    marvin_flightrec_add(f, &e);
    e.t = 300;
    marvin_flightrec_add(f, &e);
    t.len = 0;
    marvin_flightrec_dump(f, 300, take, &t);
    CHECK(marvin_flightrec_parse(t.s, g_out, 16) == 1 && g_out[0].t == 300, "only the last 2 minutes");
    free(t.s);
    marvin_flightrec_free(f);
}

int main(void)
{
    test_kinds();
    test_long();
    test_play();
    test_bursts();
    test_names();
    test_random();
    test_bad_lines();
    test_ring();

    marvin_fr_t e = { .kind = MARVIN_FR_RESET };
    marvin_flightrec_add(NULL, &e);
    marvin_flightrec_free(NULL);
    CHECK(marvin_flightrec_count(NULL) == 0 && marvin_flightrec_dump(NULL, 0, take, NULL) == 0 &&
          marvin_flightrec_parse(NULL, g_out, 4) == 0, "NULL safe");

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all marvin_flightrec tests passed\n");
    return 0;
}
