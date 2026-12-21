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

/* pin_rawsamples: S-Video split into Y / C across odd-length chunks, composite as it comes, the
 * format in the file names and fixed by the first run, a later run's break reported, never over an
 * existing file. Plus the script option
 * --write-raw-samples (needs --decoder software, before the first action). */

#include "pin_rawsamples.h"
#include "pin_script.h"
#include "../core/pin_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);    \
            failures++;                                                      \
        }                                                                    \
    } while (0)
#define CHECKEQ(a, b, msg)                                                                   \
    do {                                                                                     \
        long long _a = (long long)(a), _b = (long long)(b);                                  \
        if (_a != _b) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s: %lld != %lld\n", __FILE__, __LINE__, msg, _a, _b); \
            failures++;                                                                      \
        }                                                                                    \
    } while (0)

static long slurp(const char *path, uint8_t *buf, size_t cap)
{
    FILE *f = pin_fs_fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return (long)n;
}

static void rm_all(const char *base)
{
    char y[512], c[512];
    for (int ntsc = 0; ntsc < 2; ntsc++) {
        pin_rawsamples_paths(base, 1, ntsc, y, c, sizeof(y));
        pin_fs_remove(y);
        pin_fs_remove(c);
        pin_rawsamples_paths(base, 0, ntsc, y, NULL, sizeof(y));
        pin_fs_remove(y);
    }
}

static void test_svideo(void)
{
    const char *base = "test_rawsamples_sv";
    rm_all(base);
    CHECK(!pin_rawsamples_exists(base, NULL, 0), "nothing there yet");
    pin_rawsamples_t *w = pin_rawsamples_new(base);
    char why[300];
    CHECKEQ(pin_rawsamples_start(w, 1, 0, why, sizeof(why)), 1, "first run written");
    CHECK(why[0] == 0, "nothing to say about the first run");
    /* 2.5 M pairs (crosses the 1 MiB buffer) in odd chunks: Y = i, C = 255 - i (mod 256) */
    const size_t pairs = 2500000;
    uint8_t *src = malloc(pairs * 2);
    for (size_t i = 0; i < pairs; i++) {
        src[2 * i] = (uint8_t)i;
        src[2 * i + 1] = (uint8_t)(255 - (i & 255));
    }
    size_t at = 0, step = 1;
    while (at < pairs * 2) {
        size_t n = step < pairs * 2 - at ? step : pairs * 2 - at;
        pin_rawsamples_write(w, src + at, n);
        at += n;
        step = step * 3 + 1;
        if (step > 300000)
            step = 7;
    }
    pin_rawsamples_write(w, src, 1);   /* a dangling Y at the run's end: dropped */
    CHECKEQ(pin_rawsamples_stats(w)->samples, pairs, "samples per file");
    /* a second run, PAL S-Video again: appended */
    CHECKEQ(pin_rawsamples_start(w, 1, 0, why, sizeof(why)), 1, "second run written");
    CHECK(strstr(why, "run 2 starts at sample 2500000") != NULL, why);
    CHECK(pin_rawsamples_stats(w)->odd_byte, "the dangling Y counted");
    pin_rawsamples_write(w, (const uint8_t *)"\x10\x20\x11\x21", 4);
    /* another format: not written */
    CHECKEQ(pin_rawsamples_start(w, 0, 0, why, sizeof(why)), 0, "composite run refused");
    CHECK(strstr(why, "composite") != NULL, why);
    pin_rawsamples_write(w, (const uint8_t *)"\x99\x99", 2);
    CHECKEQ(pin_rawsamples_start(w, 1, 1, why, sizeof(why)), 0, "NTSC run refused");
    CHECK(strstr(why, "NTSC") != NULL, why);
    CHECKEQ(pin_rawsamples_stats(w)->runs, 2, "runs");
    CHECKEQ(pin_rawsamples_stats(w)->runs_skipped, 2, "runs skipped");
    CHECKEQ(pin_rawsamples_close(w), 0, "close");

    char py[512], pc[512];
    pin_rawsamples_paths(base, 1, 0, py, pc, sizeof(py));
    CHECK(strcmp(py, "test_rawsamples_sv.pal.y.u8") == 0 && strcmp(pc, "test_rawsamples_sv.pal.c.u8") == 0, py);
    uint8_t *got = malloc(pairs + 16);
    CHECKEQ(slurp(py, got, pairs + 16), pairs + 2, "Y file length");
    int ok = 1;
    for (size_t i = 0; i < pairs; i++)
        ok &= got[i] == (uint8_t)i;
    CHECK(ok && got[pairs] == 0x10 && got[pairs + 1] == 0x11, "Y content");
    CHECKEQ(slurp(pc, got, pairs + 16), pairs + 2, "C file length");
    ok = 1;
    for (size_t i = 0; i < pairs; i++)
        ok &= got[i] == (uint8_t)(255 - (i & 255));
    CHECK(ok && got[pairs] == 0x20 && got[pairs + 1] == 0x21, "C content");
    /* never over existing files */
    char there[512];
    CHECK(pin_rawsamples_exists(base, there, sizeof(there)), "exists");
    w = pin_rawsamples_new(base);
    CHECKEQ(pin_rawsamples_start(w, 0, 1, why, sizeof(why)), 0, "refused over existing files (any format)");
    CHECK(strstr(why, "already there") != NULL, why);
    CHECKEQ(pin_rawsamples_close(w), 0, "close unused");
    CHECKEQ(slurp(py, got, pairs + 16), pairs + 2, "Y file untouched");
    rm_all(base);
    free(src);
    free(got);
}

static void test_composite(void)
{
    const char *base = "test_rawsamples_cv";
    rm_all(base);
    pin_rawsamples_t *w = pin_rawsamples_new(base);
    pin_rawsamples_write(w, (const uint8_t *)"xx", 2);   /* before a run: ignored */
    char why[300];
    CHECKEQ(pin_rawsamples_start(w, 0, 1, why, sizeof(why)), 1, "composite NTSC");
    pin_rawsamples_write(w, (const uint8_t *)"abc", 3);
    pin_rawsamples_write(w, (const uint8_t *)"de", 2);
    CHECKEQ(pin_rawsamples_close(w), 0, "close");
    char py[512];
    pin_rawsamples_paths(base, 0, 1, py, NULL, sizeof(py));
    CHECK(strcmp(py, "test_rawsamples_cv.ntsc.cvbs.u8") == 0, py);
    uint8_t got[16];
    CHECKEQ(slurp(py, got, sizeof(got)), 5, "cvbs length");
    CHECK(memcmp(got, "abcde", 5) == 0, "cvbs content");
    char c1[512];
    pin_rawsamples_paths(base, 1, 1, NULL, c1, sizeof(c1));
    CHECK(!pin_fs_exists(c1), "no chroma file for composite");
    rm_all(base);

    /* a writer that never ran makes no files */
    w = pin_rawsamples_new(base);
    CHECKEQ(pin_rawsamples_close(w), 0, "close unused");
    CHECK(!pin_rawsamples_exists(base, NULL, 0), "no files from an unused writer");
    CHECK(pin_rawsamples_new("") == NULL, "empty base refused");
}

static int parse(const char *const *argv, int argc, pin_script_t **sc, char *err, size_t cap)
{
    return pin_script_parse_args(argc, argv, sc, err, cap) == PIN_OK;
}

static void test_script(void)
{
    char err[512];
    pin_script_t *sc = NULL;
    const char *ok[] = { "--input", "svideo", "--decoder", "software", "--write-raw-samples", "cap1",
                         "--wait", "wallclock=5s" };
    CHECK(parse(ok, 8, &sc, err, sizeof(err)), err);
    if (sc)
        CHECK(strcmp(sc->raw_samples, "cap1") == 0, "base kept");
    pin_script_destroy(sc);
    sc = NULL;
    const char *nodec[] = { "--input", "svideo", "--write-raw-samples", "cap1", "--wait", "wallclock=5s" };
    CHECK(!parse(nodec, 6, &sc, err, sizeof(err)), "refused without --decoder software");
    CHECK(strstr(err, "--decoder software") != NULL, err);
    const char *hw[] = { "--decoder", "hardware", "--write-raw-samples", "cap1", "--wait", "wallclock=5s" };
    CHECK(!parse(hw, 6, &sc, err, sizeof(err)), "refused with the hardware decoder");
    const char *late[] = { "--decoder", "software", "--wait", "wallclock=5s", "--write-raw-samples", "cap1" };
    CHECK(!parse(late, 6, &sc, err, sizeof(err)), "refused after the first action");
    CHECK(strstr(err, "before the first action") != NULL, err);
    const char *noval[] = { "--decoder", "software", "--write-raw-samples" };
    CHECK(!parse(noval, 3, &sc, err, sizeof(err)), "refused without a value");
}

int main(void)
{
    test_svideo();
    test_composite();
    test_script();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_pin_rawsamples: OK\n");
    return 0;
}
