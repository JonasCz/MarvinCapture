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

/* The command-line parser (docs/cli.md): valid scripts, every validation
 * error, extension -> format mapping, timecodes and durations, --help. */

#include "pin_script.h"
#include "pin_deck_modes.h"
#include "pin_format_opts.h"
#include <math.h>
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

#define ARGS(...) ((const char *const[]){ __VA_ARGS__ })
#define NARGS(...) ((int)(sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *)))
#define PARSE(sc, err, ...) pin_script_parse_args(NARGS(__VA_ARGS__), ARGS(__VA_ARGS__), &(sc), err, sizeof(err))

static const pin_script_item_t *find_step(const pin_script_t *sc, int step)
{
    for (int i = 0; i < sc->nitems; i++)
        if (sc->items[i].kind == PIN_SITEM_STEP && sc->items[i].step == step)
            return &sc->items[i];
    return NULL;
}

static void expect_text(const pin_script_t *sc, int step, const char *want)
{
    char buf[256];
    CHECK(pin_script_step_description(sc, step, buf, sizeof(buf)) == PIN_OK, "step text");
    if (strcmp(buf, want) != 0) {
        printf("FAIL step %d: \"%s\" != \"%s\"\n", step, buf, want);
        g_failures++;
    }
}

/* argv must fail with an error message containing `needle` */
static void expect_error_n(int argc, const char *const *argv, const char *needle)
{
    pin_script_t *sc = NULL;
    char err[256] = "";
    pin_status_t st = pin_script_parse_args(argc, argv, &sc, err, sizeof(err));
    if (st != PIN_ERR_ARG || sc != NULL || !strstr(err, needle) || strchr(err, '\n')) {
        printf("FAIL expected usage error containing \"%s\" for:", needle);
        for (int i = 0; i < argc; i++)
            printf(" %s", argv[i]);
        printf("\n  got status %d, message \"%s\"\n", (int)st, err);
        g_failures++;
        pin_script_destroy(sc);
    }
}
#define EXPECT_ERROR(needle, ...) expect_error_n(NARGS(__VA_ARGS__), ARGS(__VA_ARGS__), needle)

static void test_timecodes(void)
{
    pin_tc_t t;
    char why[64];
    CHECK(pin_tc_parse("00:14:30:00", &t, why, sizeof(why)), "tc ok");
    CHECK(t.h == 0 && t.m == 14 && t.s == 30 && t.f == 0 && t.sep == ':', "tc fields");
    CHECK(pin_tc_parse("01:02:03;29", &t, why, sizeof(why)) && t.sep == ';' && t.f == 29, "drop frame");
    char out[16];
    pin_tc_format(&t, out, sizeof(out));
    CHECK(strcmp(out, "01:02:03;29") == 0, "format keeps ';'");
    CHECK(!pin_tc_parse("00:60:00:00", &t, why, sizeof(why)) && strstr(why, "minutes"), "minutes 60");
    CHECK(!pin_tc_parse("00:00:60:00", &t, why, sizeof(why)) && strstr(why, "seconds"), "seconds 60");
    CHECK(!pin_tc_parse("00:00:00:30", &t, why, sizeof(why)) && strstr(why, "frames"), "frames 30");
    CHECK(!pin_tc_parse("0:00:00:00", &t, why, sizeof(why)), "too short");
    CHECK(!pin_tc_parse("00:00:00", &t, why, sizeof(why)), "three fields");
    CHECK(!pin_tc_parse("00-00-00-00", &t, why, sizeof(why)), "wrong separators");
    CHECK(!pin_tc_parse("0a:00:00:00", &t, why, sizeof(why)), "non-digit");
    CHECK(!pin_tc_parse("", &t, why, sizeof(why)), "empty");

    pin_tc_t a, b;
    pin_tc_parse("00:59:59:29", &a, NULL, 0);
    pin_tc_parse("01:00:00:00", &b, NULL, 0);
    CHECK(pin_tc_compare(&a, &b) < 0 && pin_tc_compare(&b, &a) > 0 && pin_tc_compare(&a, &a) == 0, "compare");
    pin_tc_parse("00:00:01:15", &a, NULL, 0);
    CHECK(fabs(pin_tc_seconds(&a, 30.0) - 1.5) < 1e-9, "seconds at 30 fps");
    CHECK(fabs(pin_tc_seconds(&a, 0) - 1.6) < 1e-9, "seconds default 25 fps");
}

static int cond_is(const pin_script_cond_t *c, pin_cond_kind_t kind, int h, int m, int sec, int f)
{
    return c->kind == kind && c->tc.h == h && c->tc.m == m && c->tc.s == sec && c->tc.f == f;
}

static void expect_cond_text(const char *tok, const char *want)
{
    pin_script_cond_t c;
    char buf[64];
    if (!pin_script_cond_parse(tok, &c, NULL, 0)) {
        printf("FAIL condition \"%s\" does not parse\n", tok);
        g_failures++;
        return;
    }
    pin_script_cond_text(&c, buf, sizeof(buf));
    if (strcmp(buf, want) != 0) {
        printf("FAIL condition text \"%s\" != \"%s\"\n", buf, want);
        g_failures++;
    }
}

static void test_conditions(void)
{
    pin_script_cond_t c;
    char why[160];
    pin_tc_t d;
    pin_script_cond_t c0;
    CHECK(pin_script_cond_parse("tape-end", &c0, why, sizeof(why)) && c0.kind == PIN_COND_TAPE_END, "tape-end");
    {
        char t[32];
        pin_script_cond_text(&c0, t, sizeof(t));
        CHECK(strcmp(t, "tape-end") == 0, "tape-end text");
    }
    CHECK(!pin_script_cond_parse("tape-end=5s", &c0, why, sizeof(why)) && strstr(why, "no value"), "tape-end=: no value");
    CHECK(!pin_script_cond_parse("tapeend", &c0, why, sizeof(why)) && strstr(why, "tape-end"), "the list names tape-end");
    CHECK(pin_dur_parse("01:02:03", &d, why, sizeof(why)) && d.h == 1 && d.m == 2 && d.s == 3 && d.f == 0, "dur HH:MM:SS");
    CHECK(pin_dur_parse("01:02:03:04", &d, why, sizeof(why)) && d.f == 4, "dur HH:MM:SS:FF");
    CHECK(!pin_dur_parse("01:02", &d, why, sizeof(why)), "dur too short");
    CHECK(!pin_dur_parse("+01:02:03", &d, why, sizeof(why)), "dur with +");
    CHECK(!pin_dur_parse("00:00:61", &d, why, sizeof(why)) && strstr(why, "seconds"), "dur seconds 61");
    /* minutes/seconds over 59: say what was meant (durations only) */
    CHECK(!pin_dur_parse("00:00:60", &d, why, sizeof(why)) &&
              strcmp(why, "seconds must be 0-59; did you mean 00:01:00?") == 0, "hint seconds 60");
    CHECK(!pin_dur_parse("00:60:00", &d, why, sizeof(why)) &&
              strcmp(why, "minutes must be 0-59; did you mean 01:00:00?") == 0, "hint minutes 60");
    CHECK(!pin_dur_parse("00:00:90:12", &d, why, sizeof(why)) &&
              strcmp(why, "seconds must be 0-59; did you mean 00:01:30:12?") == 0, "hint seconds 90 with frames");
    CHECK(!pin_dur_parse("00:00:00:30", &d, why, sizeof(why)) && strstr(why, "frames"), "dur frames 30");
    CHECK(!pin_tc_parse("00:00:60:00", &d, why, sizeof(why)) && strstr(why, "did you mean") == NULL, "timecode: no hint");
    CHECK(!pin_script_cond_parse("timecode=00:00:60:00", &c0, why, sizeof(why)) && strstr(why, "did you mean") == NULL,
          "timecode= no hint");
    CHECK(!pin_script_cond_parse("wallclock=00:00:60", &c0, why, sizeof(why)) &&
              strstr(why, "did you mean 00:01:00?") != NULL, "wallclock=00:00:60 hint");
    /* plain durations */
    CHECK(pin_dur_parse("80s", &d, why, sizeof(why)) && d.h == 0 && d.m == 1 && d.s == 20 && d.f == 0, "80s");
    CHECK(pin_dur_parse("1m30s", &d, why, sizeof(why)) && d.m == 1 && d.s == 30, "1m30s");
    CHECK(pin_dur_parse("2h", &d, why, sizeof(why)) && d.h == 2 && d.m == 0 && d.s == 0, "2h");
    CHECK(pin_dur_parse("1h2m3s", &d, why, sizeof(why)) && d.h == 1 && d.m == 2 && d.s == 3, "1h2m3s");
    CHECK(pin_dur_parse("1H2M3S", &d, why, sizeof(why)) && d.h == 1 && d.m == 2 && d.s == 3, "units upper case");
    CHECK(pin_dur_parse("90m", &d, why, sizeof(why)) && d.h == 1 && d.m == 30, "90m normalised");
    CHECK(pin_dur_parse("80", &d, why, sizeof(why)) && d.h == 0 && d.m == 1 && d.s == 20, "bare seconds");
    CHECK(pin_dur_parse("0", &d, why, sizeof(why)) && d.h == 0 && d.m == 0 && d.s == 0, "bare 0");
    CHECK(pin_dur_parse("86400", &d, why, sizeof(why)) && d.h == 24, "bare 86400");
    CHECK(pin_dur_parse("359999", &d, why, sizeof(why)) && d.h == 99 && d.m == 59 && d.s == 59, "max");
    CHECK(!pin_dur_parse("360000", &d, why, sizeof(why)), "over max");
    CHECK(!pin_dur_parse("100h", &d, why, sizeof(why)), "100h over max");
    CHECK(!pin_dur_parse("", &d, why, sizeof(why)), "dur empty");
    CHECK(!pin_dur_parse("s", &d, why, sizeof(why)), "unit alone");
    CHECK(!pin_dur_parse("5x", &d, why, sizeof(why)), "unknown unit");
    CHECK(!pin_dur_parse("3s2m", &d, why, sizeof(why)), "units out of order");
    CHECK(!pin_dur_parse("1m1m", &d, why, sizeof(why)), "unit twice");
    CHECK(!pin_dur_parse("+80", &d, why, sizeof(why)), "plain with +");
    CHECK(!pin_dur_parse("-80", &d, why, sizeof(why)), "plain negative");
    CHECK(!pin_dur_parse("1.5s", &d, why, sizeof(why)), "plain fraction");
    CHECK(!pin_dur_parse("1m 30s", &d, why, sizeof(why)), "plain with space");
    CHECK(pin_script_cond_parse("wallclock=80s", &c0, why, sizeof(why)) && cond_is(&c0, PIN_COND_WALLCLOCK, 0, 1, 20, 0),
          "wallclock=80s");
    CHECK(pin_script_cond_parse("captured=2h", &c0, why, sizeof(why)) && cond_is(&c0, PIN_COND_CAPTURED, 2, 0, 0, 0),
          "captured=2h");
    CHECK(pin_script_cond_parse("idle=10", &c0, why, sizeof(why)) && cond_is(&c0, PIN_COND_IDLE, 0, 0, 10, 0), "idle=10");
    CHECK(pin_script_cond_parse("nosignal=1m30s", &c0, why, sizeof(why)) && cond_is(&c0, PIN_COND_NOSIGNAL, 0, 1, 30, 0),
          "nosignal=1m30s");
    /* a bare number is not a condition, and timecode= keeps its own syntax */
    CHECK(!pin_script_cond_parse("80", &c0, why, sizeof(why)), "bare number is no condition");
    CHECK(!pin_script_cond_parse("timecode=80", &c0, why, sizeof(why)), "timecode=80");
    CHECK(!pin_script_cond_parse("timecode=1m30s", &c0, why, sizeof(why)), "timecode=1m30s");

    /* without a value: 5 s for idle and signal, one minute for nosignal */
    CHECK(pin_script_cond_parse("idle", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_IDLE, 0, 0, 5, 0), "idle default");
    CHECK(pin_script_cond_parse("signal", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_SIGNAL, 0, 0, 5, 0), "signal default");
    CHECK(pin_script_cond_parse("nosignal", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_NOSIGNAL, 0, 1, 0, 0),
          "nosignal default");
    /* with a value, both DUR forms */
    CHECK(pin_script_cond_parse("idle=00:00:10", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_IDLE, 0, 0, 10, 0), "idle=DUR");
    CHECK(pin_script_cond_parse("signal=00:00:05:12", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_SIGNAL, 0, 0, 5, 12),
          "signal=DUR:FF");
    CHECK(pin_script_cond_parse("nosignal=00:00:30", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_NOSIGNAL, 0, 0, 30, 0),
          "nosignal=30s");
    CHECK(pin_script_cond_parse("nosignal=00:00:30:10", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_NOSIGNAL, 0, 0, 30, 10),
          "nosignal=30s+10f");
    CHECK(pin_script_cond_parse("timecode=00:14:30:00", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_TIMECODE, 0, 14, 30, 0),
          "timecode");
    CHECK(pin_script_cond_parse("timecode=01:02:03;04", &c, why, sizeof(why)) && c.tc.sep == ';', "timecode drop-frame");
    CHECK(pin_script_cond_parse("wallclock=00:00:15", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_WALLCLOCK, 0, 0, 15, 0),
          "wallclock=DUR");
    CHECK(pin_script_cond_parse("wallclock=04:00:00:00", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_WALLCLOCK, 4, 0, 0, 0),
          "wallclock=DUR:FF");
    CHECK(pin_script_cond_parse("captured=04:00:00", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_CAPTURED, 4, 0, 0, 0),
          "captured=DUR");
    CHECK(pin_script_cond_parse("captured=00:00:01:05", &c, why, sizeof(why)) && cond_is(&c, PIN_COND_CAPTURED, 0, 0, 1, 5),
          "captured=DUR:FF");

    /* values that are required, malformed, or the old spellings */
    CHECK(!pin_script_cond_parse("timecode", &c, why, sizeof(why)) && strstr(why, "needs a value"), "timecode needs a value");
    CHECK(!pin_script_cond_parse("wallclock", &c, why, sizeof(why)) && strstr(why, "needs a value"), "wallclock needs a value");
    CHECK(!pin_script_cond_parse("captured", &c, why, sizeof(why)) && strstr(why, "needs a value"), "captured needs a value");
    CHECK(!pin_script_cond_parse("timecode=00:14:30", &c, why, sizeof(why)), "timecode needs frames");
    CHECK(!pin_script_cond_parse("timecode=00:60:00:00", &c, why, sizeof(why)), "timecode minutes 60");
    CHECK(!pin_script_cond_parse("idle=", &c, why, sizeof(why)), "idle= empty");
    CHECK(!pin_script_cond_parse("idle=+00:00:10", &c, why, sizeof(why)), "no leading +");
    CHECK(!pin_script_cond_parse("nosignal=+00:00:30:00", &c, why, sizeof(why)), "old nosignal=+DUR");
    CHECK(!pin_script_cond_parse("nosignal=00:99:00", &c, why, sizeof(why)), "nosignal bad value");
    CHECK(!pin_script_cond_parse("wallclock=00:00:00:30", &c, why, sizeof(why)), "duration frames 30");
    CHECK(!pin_script_cond_parse("+00:00:10:00", &c, why, sizeof(why)), "old +HH:MM:SS:FF");
    CHECK(!pin_script_cond_parse("00:21:00:00", &c, why, sizeof(why)), "old bare timecode");
    CHECK(!pin_script_cond_parse("nosignals", &c, why, sizeof(why)), "nosignals unknown");
    CHECK(!pin_script_cond_parse("idles=00:00:10", &c, why, sizeof(why)), "idles unknown");
    CHECK(!pin_script_cond_parse("bogus", &c, why, sizeof(why)), "bogus");
    CHECK(!pin_script_cond_parse("", &c, why, sizeof(why)), "empty");

    expect_cond_text("idle", "idle=00:00:05");
    expect_cond_text("signal=00:00:05:12", "signal=00:00:05:12");
    expect_cond_text("nosignal=00:00:30:00", "nosignal=00:00:30");
    expect_cond_text("timecode=00:14:30:00", "timecode=00:14:30:00");
    expect_cond_text("wallclock=00:00:15", "wallclock=00:00:15");
    expect_cond_text("captured=04:00:00", "captured=04:00:00");
}

static void test_extensions(void)
{
    pin_format_t f[3];
    unsigned mask;
    /* index: analog, DV, HDV */
    CHECK(pin_script_ext_formats("dv", f, &mask) && f[1] == PIN_FMT_DV_RAW && mask == (1u | 4u), ".dv: DV only");
    CHECK(pin_script_ext_formats("avi", f, &mask) && f[0] == PIN_FMT_ANALOG_AVI && f[1] == PIN_FMT_DV_AVI &&
              f[2] == PIN_FMT_HDV_TS && mask == 4u, ".avi: analog and DV");
    CHECK(pin_script_ext_formats("MOV", f, &mask) && f[1] == PIN_FMT_DV_MOV && f[2] == PIN_FMT_HDV_MOV &&
              f[0] == PIN_FMT_ANALOG_AVI && mask == 1u, ".mov (case-insensitive): DV and HDV");
    CHECK(pin_script_ext_formats("ts", f, &mask) && f[2] == PIN_FMT_HDV_TS && mask == (1u | 2u), ".ts");
    CHECK(pin_script_ext_formats("m2t", f, &mask) && f[2] == PIN_FMT_HDV_TS, ".m2t");
    CHECK(pin_script_ext_formats("mkv", f, &mask) && f[0] == PIN_FMT_ANALOG_FFV1_MKV && f[2] == PIN_FMT_HDV_MKV &&
              f[1] == PIN_FMT_DV_RAW && mask == 2u, ".mkv: analog and HDV");
    CHECK(!pin_script_ext_formats("mp4", f, &mask), "unknown extension");

    char base[128], ext[16];
    pin_script_split_ext("C:\\caps\\tape.01.AVI", base, sizeof(base), ext, sizeof(ext));
    CHECK(strcmp(base, "C:\\caps\\tape.01") == 0 && strcmp(ext, "avi") == 0, "split keeps dots in the name");
    pin_script_split_ext("dir.d/clip", base, sizeof(base), ext, sizeof(ext));
    CHECK(strcmp(base, "dir.d/clip") == 0 && ext[0] == 0, "dot in a directory is no extension");
    pin_script_split_ext("clip.xyz", base, sizeof(base), ext, sizeof(ext));
    CHECK(strcmp(base, "clip.xyz") == 0 && ext[0] == 0, "unknown extension stays in the base");
}

static void test_cli_examples(void)
{
    pin_script_t *sc;
    char err[256];

    /* the first example of docs/cli.md */
    CHECK(PARSE(sc, err, "--rew", "--wait", "--play", "--capture", "tape01.avi", "--wait") == PIN_OK, "example 1");
    expect_text(sc, 0, "rew");
    expect_text(sc, 1, "wait-any idle=00:00:05");
    expect_text(sc, 2, "play");
    expect_text(sc, 3, "capture tape01.avi");
    expect_text(sc, 4, "wait-any idle=00:00:05");
    CHECK(sc->nsteps == 5, "example 1 has 5 steps");
    CHECK(!sc->help, "no help");
    pin_script_destroy(sc);

    /* what is probably not meant is refused */
    CHECK(PARSE(sc, err, "--rew", "--wait", "--capture", "t.avi", "--play", "--wait") == PIN_ERR_ARG &&
          strstr(err, "closes that capture"), "a transport action right after --capture");
    CHECK(PARSE(sc, err, "--capture", "a.avi", "--capture", "b.avi", "--wait") == PIN_ERR_ARG,
          "--capture right after --capture");
    CHECK(PARSE(sc, err, "--rew", "--wait", "--capture", "t.avi") == PIN_ERR_ARG && strstr(err, "last action"),
          "--capture as the last action");
    CHECK(PARSE(sc, err, "--eject", "--play") == PIN_ERR_ARG && strstr(err, "cassette is out"),
          "an action after --eject");
    CHECK(PARSE(sc, err, "--retry-attempts", "5", "--rew", "--wait", "--play", "--capture", "t.avi", "--wait",
                "--stop") == PIN_OK, "the right way");
    CHECK(sc && find_step(sc, 3)->cap.retry == 1 && find_step(sc, 3)->cap.retry_attempts == 5,
          "--retry-attempts N turns the retry on");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--retry-attempts", "0", "--capture", "t.avi", "--wait") == PIN_OK &&
          find_step(sc, 0)->cap.retry == 0, "--retry-attempts 0: off");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--rew", "--retry-attempts", "3", "--capture", "t.avi", "--wait") == PIN_ERR_ARG &&
          strstr(err, "before the first action"), "retry settings are configuration");
    CHECK(PARSE(sc, err, "--retry", "--capture", "t.avi", "--wait") == PIN_OK &&
          find_step(sc, 0)->cap.retry == 1 && find_step(sc, 0)->cap.retry_attempts == 0,
          "--retry: on, with the default attempts (0 = the core's default)");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--capture", "t.avi", "--wait") == PIN_OK && find_step(sc, 0)->cap.retry == 0,
          "retry is off unless asked for");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--retry-attempts", "4", "--retry", "--capture", "t.avi", "--wait") == PIN_OK &&
          find_step(sc, 0)->cap.retry_attempts == 4, "--retry keeps a count given before it");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--rew", "--retry", "--capture", "t.avi", "--wait") == PIN_ERR_ARG &&
          strstr(err, "before the first action"), "--retry is configuration too");
    CHECK(PARSE(sc, err, "--retry=3") == PIN_ERR_ARG && strstr(err, "takes no value"), "--retry takes no value");

    /* --where, --seek */
    CHECK(PARSE(sc, err, "--where") == PIN_OK && sc->nsteps == 1, "--where is an action");
    expect_text(sc, 0, "where");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--play", "--capture", "t.dv", "--where", "--wait", "nosignal=30s") == PIN_OK,
          "--where during a capture leaves it open");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--capture", "t.dv", "--where") == PIN_ERR_ARG && strstr(err, "last action"),
          "--where does not count as the capture's wait");
    CHECK(PARSE(sc, err, "-i", "svideo", "--where") == PIN_ERR_ARG && strstr(err, "DV input"), "--where: DV only");
    CHECK(PARSE(sc, err, "--seek", "01:47:30:00", "--play", "--capture", "c.dv", "--wait", "captured=10s") == PIN_OK,
          "--seek parses");
    expect_text(sc, 0, "seek 01:47:30:00");
    CHECK(sc && sc->items[0].step_kind == PIN_SSTEP_SEEK && sc->items[0].seek_tc.h == 1 &&
          sc->items[0].seek_tc.m == 47 && sc->items[0].seek_tc.s == 30, "--seek: the timecode");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--seek=00:01:02:03") == PIN_OK, "--seek=TC");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--seek") == PIN_ERR_ARG && strstr(err, "needs a timecode"), "--seek without a timecode");
    CHECK(PARSE(sc, err, "--seek", "1:2") == PIN_ERR_ARG && strstr(err, "--seek 1:2"), "--seek: a bad timecode");
    CHECK(PARSE(sc, err, "--capture", "t.dv", "--seek", "00:01:00:00") == PIN_ERR_ARG &&
          strstr(err, "closes that capture"), "--seek right after --capture");

    /* --version, --list-devices: print, nothing else */
    CHECK(PARSE(sc, err, "--version") == PIN_OK && sc->version && sc->nsteps == 0, "--version");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "-d", "usb:1-1", "--list-devices", "--bogus") == PIN_OK && sc->list_devices,
          "--list-devices: the rest is not parsed");
    CHECK(sc->has_device && strcmp(sc->device, "usb:1-1") == 0 && !sc->debug, "--list-devices: -d before it applies");
    pin_script_destroy(sc);
    /* -d and --debug apply to the listing wherever they stand (round 13: the listing ran before --debug applied) */
    CHECK(PARSE(sc, err, "--list-devices", "--debug", "--device", "61702907") == PIN_OK && sc->list_devices &&
          sc->debug && sc->has_device && strcmp(sc->device, "61702907") == 0, "--list-devices --debug --device ID");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--debug", "--list-devices", "--device=usb:2-1") == PIN_OK && sc->debug &&
          sc->has_device && strcmp(sc->device, "usb:2-1") == 0, "--debug --list-devices --device=ID");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--list-devices", "-d") == PIN_OK && sc->list_devices && !sc->has_device,
          "--list-devices -d without a value: the whole list");
    pin_script_destroy(sc);

    /* --eject: a transport action */
    CHECK(PARSE(sc, err, "--stop", "--eject") == PIN_OK, "eject parses");
    expect_text(sc, 1, "eject");
    CHECK(sc->nsteps == 2, "eject is a step");
    pin_script_destroy(sc);

    /* --play-mode / --avc-play / --avc-wind / --list-play-modes: transport actions */
    CHECK(PARSE(sc, err, "--list-play-modes", "--play-mode", "slow-rev-1", "--wait", "wallclock=00:00:03",
                "--avc-play", "0x41", "--avc-wind=45", "--play-mode=X1-REV", "--stop") == PIN_OK, "play modes parse");
    if (sc) {
        CHECK(sc->nsteps == 7, "each is a step");
        expect_text(sc, 0, "list-play-modes");
        expect_text(sc, 1, "play-mode slow-rev-1 (PLAY slow reverse 1, c3 47)");
        expect_text(sc, 3, "play-mode slowest-rev (PLAY slowest reverse, c3 41)");
        expect_text(sc, 4, "play-mode wind-hs-rew (WIND high speed rewind, c4 45)");
        expect_text(sc, 5, "play-mode x1-rev (PLAY x1 reverse, c3 48)");
        const pin_script_item_t *it = find_step(sc, 1);
        CHECK(it && it->step_kind == PIN_SSTEP_MODE && it->mode_opcode == 0xc3 && it->mode_operand == 0x47, "operand");
        it = find_step(sc, 0);
        CHECK(it && it->step_kind == PIN_SSTEP_LIST_MODES, "list step");
        pin_script_destroy(sc);
    }
    CHECK(PARSE(sc, err, "--avc-play", "5a") == PIN_OK, "an operand without a name");
    if (sc) {
        expect_text(sc, 0, "avc-play 0x5a (c3 5a)");
        pin_script_destroy(sc);
    }
    EXPECT_ERROR("unknown mode", "--play-mode", "slow-rev");
    EXPECT_ERROR("needs a mode name", "--play-mode");
    EXPECT_ERROR("operand byte in hex", "--avc-play", "0x100");
    EXPECT_ERROR("operand byte in hex", "--avc-wind", "zz");
    EXPECT_ERROR("operand byte in hex", "--avc-play");
    EXPECT_ERROR("takes no value", "--list-play-modes=x");
    EXPECT_ERROR("analog inputs have no deck", "-i", "svideo", "--play-mode", "x1");
    EXPECT_ERROR("closes that capture", "--capture", "t.dv", "--play-mode", "x1");
    EXPECT_ERROR("cassette is out", "--eject", "--list-play-modes");

    /* HDV MOV / MKV always split into scenes: the capture step says so, unless --split was given */
    CHECK(PARSE(sc, err, "--capture", "tape.mov", "--wait") == PIN_OK, "HDV MOV by extension");
    CHECK(sc->items[0].cap.format[2] == PIN_FMT_HDV_MOV && !sc->items[0].cap.split, ".mov: HDV MOV");
    expect_text(sc, 0, "capture tape.mov (HDV: split into scenes, as HDV MOV always is)");
    pin_script_destroy(sc);
    /* ...but not after an analog -i: no HDV arrives there */
    CHECK(PARSE(sc, err, "-i", "svideo", "--capture", "vhs.mkv", "--wait") == PIN_OK, "analog .mkv");
    expect_text(sc, 0, "capture vhs.mkv");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--format", "hdv-mkv", "--split", "--capture", "tape", "--wait") == PIN_OK, "hdv-mkv");
    expect_text(sc, 0, "capture tape");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--capture", "tape.m2t", "--wait") == PIN_OK, "raw HDV");
    expect_text(sc, 0, "capture tape.m2t");
    pin_script_destroy(sc);

    /* example 2 */
    CHECK(PARSE(sc, err, "--rew", "--wait", "--play", "--wait-any", "timecode=00:14:30:00", "--capture", "clip.dv",
                "--wait-any", "timecode=00:21:00:00", "--stop") == PIN_OK, "example 2");
    CHECK(sc->nsteps == 7, "example 2 steps");
    expect_text(sc, 3, "wait-any timecode=00:14:30:00");
    expect_text(sc, 5, "wait-any timecode=00:21:00:00");
    expect_text(sc, 6, "stop");
    const pin_script_item_t *cap = find_step(sc, 4);
    CHECK(cap && cap->step_kind == PIN_SSTEP_CAPTURE && strcmp(cap->cap.base, "clip") == 0 &&
              cap->cap.format[1] == PIN_FMT_DV_RAW && cap->cap.warn_mask == (1u | 4u), "clip.dv capture");
    const pin_script_item_t *w = find_step(sc, 3);
    CHECK(w && !w->wait_all && w->nconds == 1 && w->conds[0].kind == PIN_COND_TIMECODE, "wait-any item");
    pin_script_destroy(sc);

    /* no extension and no --format: each kind's default format, no warning */
    CHECK(PARSE(sc, err, "--capture", "dir.x/clip", "--wait") == PIN_OK, "capture without extension");
    cap = find_step(sc, 0);
    CHECK(cap && strcmp(cap->cap.base, "dir.x/clip") == 0 && cap->cap.format[0] == PIN_FMT_ANALOG_AVI &&
              cap->cap.format[1] == PIN_FMT_DV_RAW && cap->cap.format[2] == PIN_FMT_HDV_TS &&
              cap->cap.warn_mask == 0, "extensionless capture uses the defaults");
    pin_script_destroy(sc);

    /* example 4: analog */
    CHECK(PARSE(sc, err, "-i", "svideo", "--std", "pal", "--capture", "vhs.mkv", "--wait-any", "signal=00:00:05",
                "--wait-any", "nosignal=00:00:30,captured=04:00:00") == PIN_OK, "example 4");
    CHECK(sc->nsteps == 3, "example 4 steps");
    expect_text(sc, 1, "wait-any signal=00:00:05");
    expect_text(sc, 2, "wait-any nosignal=00:00:30,captured=04:00:00");
    CHECK(sc->initial.has_input && sc->initial.input == PIN_INPUT_SVIDEO && sc->initial.has_std &&
              sc->initial.std == PIN_STD_PAL, "initial settings");
    cap = find_step(sc, 0);
    CHECK(cap && cap->cap.format[0] == PIN_FMT_ANALOG_FFV1_MKV, "vhs.mkv is FFV1");
    pin_script_destroy(sc);

    /* --sync-mode: a setting item, in order, case-insensitive */
    CHECK(PARSE(sc, err, "-i", "composite", "--sync-mode", "TV", "--sync-mode=vtr", "--capture", "a.mkv",
                "--wait") == PIN_OK, "sync-mode");
    if (sc) {
        int seen = 0;
        for (int k = 0; k < sc->nitems; k++)
            if (sc->items[k].kind == PIN_SITEM_SYNC) {
                CHECK(sc->items[k].value == (seen ? PIN_SYNC_VTR : PIN_SYNC_TV), "sync-mode values in order");
                seen++;
            }
        CHECK(seen == 2, "two sync-mode items");
        CHECK(sc->nsteps == 2, "sync-mode is not a step");
        pin_script_destroy(sc);
    }

    /* wait-all */
    CHECK(PARSE(sc, err, "--rew", "--wait", "--play", "--capture", "t.avi", "--wait-all", "idle,nosignal=00:00:10")
              == PIN_OK, "wait-all example");
    w = find_step(sc, 4);
    CHECK(w && w->wait_all && w->nconds == 2, "wait-all item");
    expect_text(sc, 4, "wait-all idle=00:00:05,nosignal=00:00:10");
    pin_script_destroy(sc);

    /* streaming to stdout parses and carries the flag */
    CHECK(PARSE(sc, err, "--play", "--capture", "-", "--wait") == PIN_OK, "example 3");
    cap = find_step(sc, 1);
    CHECK(cap && cap->cap.to_stdout, "stdout flag");
    expect_text(sc, 1, "capture -");
    pin_script_destroy(sc);

    /* one stream, no scene split */
    EXPECT_ERROR("only once", "--capture", "-", "--wait", "wallclock=00:00:01", "--capture", "-");
    EXPECT_ERROR("--split", "--split", "--capture", "-");
    CHECK(PARSE(sc, err, "--capture", "-", "--wait", "wallclock=00:00:01", "--capture", "a.dv", "--wait") == PIN_OK,
          "a file after the stream is fine");
    pin_script_destroy(sc);
}

static void test_wait_forms(void)
{
    pin_script_t *sc;
    char err[256];
    const pin_script_item_t *w;

    /* --wait is --wait-any; with a list too; bare is idle */
    CHECK(PARSE(sc, err, "--wait", "signal,wallclock=00:00:10", "--wait") == PIN_OK, "--wait with a list");
    w = find_step(sc, 0);
    CHECK(w && !w->wait_all && w->nconds == 2, "--wait is wait-any");
    expect_text(sc, 0, "wait-any signal=00:00:05,wallclock=00:00:10");
    expect_text(sc, 1, "wait-any idle=00:00:05");
    pin_script_destroy(sc);

    /* inline forms */
    CHECK(PARSE(sc, err, "--wait-any=idle,signal", "--wait-all=signal,nosignal=00:00:02:10", "--wait=idle") == PIN_OK,
          "inline = forms");
    expect_text(sc, 0, "wait-any idle=00:00:05,signal=00:00:05");
    expect_text(sc, 1, "wait-all signal=00:00:05,nosignal=00:00:02:10");
    expect_text(sc, 2, "wait-any idle=00:00:05");
    pin_script_destroy(sc);

    /* chaining, any number */
    CHECK(PARSE(sc, err, "--play", "--wait-any", "wallclock=00:00:01", "--wait-all", "signal=00:00:01",
                "--wait", "wallclock=00:00:02", "--wait-any", "idle") == PIN_OK && sc->nsteps == 5, "chained waits");
    pin_script_destroy(sc);

    /* the list is mandatory for --wait-any / --wait-all, and a following option is not a list */
    EXPECT_ERROR("--wait-any needs a condition list", "--wait-any");
    EXPECT_ERROR("--wait-all needs a condition list", "--wait-all", "--stop");
    EXPECT_ERROR("--wait-any idle,: empty condition", "--wait-any", "idle,");

    /* the removed forms */
    EXPECT_ERROR("--wait +00:00:10:00", "--wait", "+00:00:10:00");
    EXPECT_ERROR("--wait-any 00:21:00:00", "--wait-any", "00:21:00:00");
    EXPECT_ERROR("--wait-all nosignal=+00:00:30:00", "--wait-all", "nosignal=+00:00:30:00");
    EXPECT_ERROR("timecode needs a value", "--wait", "timecode");

    /* captured needs an open capture */
    EXPECT_ERROR("captured needs an open capture", "--wait-any", "captured=00:00:10");
    EXPECT_ERROR("captured needs an open capture", "--play", "--wait", "signal,captured=00:00:10");
    EXPECT_ERROR("captured needs an open capture", "--capture", "a.dv", "--wait", "--stop", "--wait",
                 "captured=00:00:10");
    CHECK(PARSE(sc, err, "--capture", "a.dv", "--wait-all", "signal=00:00:01,captured=00:00:10", "--wait-any",
                "captured=00:00:20") == PIN_OK, "captured after a capture, over several waits");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "-i", "svideo", "--capture", "a.avi", "--wait", "captured=04:00:00") == PIN_OK,
          "captured on an analog input");
    pin_script_destroy(sc);
    /* a new --capture opens a new one */
    CHECK(PARSE(sc, err, "--capture", "a.dv", "--wait", "wallclock=00:00:01", "--capture", "b.dv", "--wait",
                "captured=00:00:05") == PIN_OK, "captured after the second capture");
    pin_script_destroy(sc);

    /* too many conditions */
    EXPECT_ERROR("too many conditions", "--wait", "signal,signal,signal,signal,signal,signal,signal,signal,signal");
}

static void test_settings_state(void)
{
    pin_script_t *sc;
    char err[256];
    CHECK(PARSE(sc, err, "-d", "usb:2-1", "--aspect", "16:9", "--split", "--title", "My tape", "--keep-raw",
                "--overwrite", "--format", "dv-avi", "--format=hdv-ts", "--brightness", "-10", "--hue=5",
                "--audio-gain", "30", "--debug", "--capture", "a.mov", "--wait", "wallclock=00:00:05",
                "--capture", "b.avi", "--wait") == PIN_OK, "settings");
    CHECK(sc->has_device && strcmp(sc->device, "usb:2-1") == 0, "device");
    CHECK(sc->debug, "debug");
    pin_script_settings_t st = { .size = sizeof(st) };
    st = sc->initial;
    CHECK(st.has_aspect && st.aspect == PIN_ASPECT_16_9 && st.has_split && st.split && st.has_title &&
              strcmp(st.title, "My tape") == 0 && st.has_keep_raw, "initial capture settings");
    CHECK(st.has_format_dv && st.format_dv == PIN_FMT_DV_AVI && st.has_format_hdv && st.format_hdv == PIN_FMT_HDV_TS &&
              !st.has_format_analog, "initial formats per kind");
    CHECK((st.controls_set & (1u << PIN_CTL_BRIGHTNESS)) && st.control_brightness == -10 && st.control_hue == 5 &&
              st.control_audio_gain == 30 && !(st.controls_set & (1u << PIN_CTL_CONTRAST)), "controls");
    const pin_script_item_t *a = find_step(sc, 0), *b = find_step(sc, 2);
    CHECK(a && a->cap.aspect == PIN_ASPECT_16_9 && a->cap.split && a->cap.keep_raw && a->cap.overwrite &&
              strcmp(a->cap.title, "My tape") == 0, "capture a carries the settings");
    CHECK(a->cap.format[1] == PIN_FMT_DV_AVI && a->cap.format[2] == PIN_FMT_HDV_TS, "explicit --format wins");
    CHECK(b && b->cap.format[1] == PIN_FMT_DV_AVI, "format persists to the next capture");
    CHECK(!a->cap.slow_play, "double speed is off by default");
    pin_script_destroy(sc);

    CHECK(PARSE(sc, err, "--double-speed", "--play-mode", "slow-fwd-1", "--capture", "a.dv", "--wait",
                "captured=00:01:00", "--stop") == PIN_OK, "--double-speed");
    a = find_step(sc, 1);
    CHECK(a && a->cap.slow_play, "the capture carries --double-speed");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--double-speed", "--play-mode", "slow", "--capture", "a.dv", "--wait",
                "captured=00:01:00", "--stop") == PIN_OK, "--play-mode slow");
    a = find_step(sc, 0);
    CHECK(a && a->step_kind == PIN_SSTEP_MODE && a->mode_opcode == 0, "the session finds the mode");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--retry-slow", "--slow-speed", "2", "--play", "--capture", "a.dv", "--wait",
                "captured=00:01:00", "--stop") == PIN_OK, "--retry-slow");
    a = find_step(sc, 1);
    CHECK(a && a->cap.retry && a->cap.retry_slow && !a->cap.slow_play &&
              strcmp(pin_deck_speeds_label(a->cap.slow_play_speed), "Slow play 2") == 0, "--retry-slow --slow-speed 2");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--double-speed", "--retry-slow", "--slow-speed=auto", "--capture", "a.dv", "--wait",
                "captured=00:01:00", "--stop") == PIN_OK, "--double-speed --retry-slow");
    a = find_step(sc, 0);
    CHECK(a && a->cap.retry && !a->cap.retry_slow && a->cap.slow_play && a->cap.slow_play_speed == 0,
          "with --double-speed all is slow anyway");
    pin_script_destroy(sc);
    EXPECT_ERROR("--slow-speed: expected auto or a whole number from 1 to 7", "--slow-speed", "8", "--capture", "a.dv",
                 "--wait");
    EXPECT_ERROR("--double-speed takes no value", "--double-speed=2", "--capture", "a.dv", "--wait");
    EXPECT_ERROR("put --double-speed before --capture a.dv", "--capture", "a.dv", "--wait", "--double-speed");

    /* settings between captures apply to the steps after them only */
    CHECK(PARSE(sc, err, "--capture", "a.dv", "--wait", "--stop", "--aspect", "4:3", "--capture", "b.dv",
                "--wait") == PIN_OK, "settings after a transport action");
    a = find_step(sc, 0);
    b = find_step(sc, 3);
    CHECK(a->cap.aspect == PIN_ASPECT_AUTO && b->cap.aspect == PIN_ASPECT_4_3, "aspect state per step");
    CHECK(!sc->initial.has_aspect, "later setting is not an initial one");
    pin_script_destroy(sc);

    /* a standard name with and without the dash */
    CHECK(PARSE(sc, err, "--std", "ntsc443") == PIN_OK && sc->initial.std == PIN_STD_NTSC_443, "ntsc443");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--std", "NTSC-443") == PIN_OK && sc->initial.std == PIN_STD_NTSC_443, "ntsc-443");
    CHECK(sc->nsteps == 0, "settings only: no steps");
    pin_script_destroy(sc);

    /* .m2t is the default extension of a raw HDV file; a typed .ts or .m2t is kept */
    CHECK(PARSE(sc, err, "--capture", "a.m2t", "--wait", "--stop", "--capture", "b.ts", "--wait") == PIN_OK,
          "m2t parse");
    a = find_step(sc, 0);
    b = find_step(sc, 3);
    CHECK(a && strcmp(a->cap.ts_ext, "m2t") == 0 && strcmp(a->cap.base, "a") == 0, ".m2t kept");
    CHECK(b && strcmp(b->cap.ts_ext, "ts") == 0, ".ts kept");
    pin_script_destroy(sc);

    /* a bare "--capture x" after "--wait" with the equals form */
    CHECK(PARSE(sc, err, "--play", "--wait=idle", "--capture=z.ts", "--wait") == PIN_OK && sc->nsteps == 4, "= forms");
    expect_text(sc, 1, "wait-any idle=00:00:05");
    expect_text(sc, 2, "capture z.ts");
    pin_script_destroy(sc);
}

static void test_help_flag(void)
{
    pin_script_t *sc;
    char err[64];
    CHECK(pin_script_parse_args(0, NULL, &sc, err, sizeof(err)) == PIN_OK && sc->help, "no arguments: help");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "-h") == PIN_OK && sc->help, "-h");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--rew", "--help", "--bogus") == PIN_OK && sc->help, "--help anywhere wins");
    pin_script_destroy(sc);
}

static void test_errors(void)
{
    EXPECT_ERROR("--bogus", "--bogus");
    EXPECT_ERROR("-x", "-x");
    EXPECT_ERROR("stray", "stray");
    EXPECT_ERROR("--input", "--input");                         /* missing value */
    EXPECT_ERROR("--input: expected dv, svideo or composite", "--input", "s-video");
    EXPECT_ERROR("--std: unknown standard", "--std", "pal-x");
    EXPECT_ERROR("--sync-mode: expected vtr or tv", "--sync-mode", "fast");
    EXPECT_ERROR("--sync-mode", "--sync-mode");                 /* missing value */
    EXPECT_ERROR("--sync-mode comes after --capture", "-i", "svideo", "--capture", "a.mkv", "--sync-mode", "tv");
    EXPECT_ERROR("--format: unknown format \"mp4\"", "--format", "mp4");
    EXPECT_ERROR("--aspect: expected", "--aspect", "21:9");
    EXPECT_ERROR("--brightness: expected a whole number", "--brightness", "bright");
    EXPECT_ERROR("--split takes no value", "--split=1");
    EXPECT_ERROR("--rew takes no value", "--rew=now");
    EXPECT_ERROR("--capture needs a file name", "--capture");
    EXPECT_ERROR("--capture needs a file name", "--capture", "--wait");
    EXPECT_ERROR("cannot tell the format", "--capture", "clip.mp4");
    EXPECT_ERROR("--wait bogus", "--wait", "bogus");
    EXPECT_ERROR("--wait timecode=00:00:60:00", "--wait", "timecode=00:00:60:00");
    EXPECT_ERROR("--wait wallclock=00:00:00:30", "--wait", "wallclock=00:00:00:30");
    EXPECT_ERROR("--wait nosignal=00:01", "--wait", "nosignal=00:01");
    EXPECT_ERROR("--wait idle,", "--wait", "idle,");
    EXPECT_ERROR("must come before the first action", "--play", "-d", "usb:1-1");
    EXPECT_ERROR("must come before the first action", "--wait", "--device", "x");
    /* settings while a capture is open */
    EXPECT_ERROR("--format comes after --capture a.dv, but a setting only applies to the --capture after it: put --format before --capture a.dv", "--capture", "a.dv", "--format", "dv-avi");
    EXPECT_ERROR("put --split before --capture a.dv", "--capture", "a.dv", "--wait", "--split");
    EXPECT_ERROR("put --brightness before --capture a.dv", "--capture", "a.dv", "--brightness", "1");
    EXPECT_ERROR("before --capture a.dv", "--capture", "a.dv", "-i", "svideo");
    /* analog input */
    EXPECT_ERROR("--rew needs the DV input", "-i", "svideo", "--rew");
    EXPECT_ERROR("--play needs the DV input", "-i", "composite", "--play");
    EXPECT_ERROR("--wait idle: idle needs the DV input", "-i", "svideo", "--wait", "idle");
    EXPECT_ERROR("idle needs the DV input", "-i", "svideo", "--wait-all", "signal,idle=00:00:10");
    EXPECT_ERROR("timecode needs the DV input", "-i", "svideo", "--wait", "signal,timecode=00:00:10:00");
    EXPECT_ERROR("--stop needs the DV input", "--input=composite", "--stop");

    /* but the analog-only conditions are fine, and so is dv again after svideo */
    pin_script_t *sc;
    char err[128];
    CHECK(PARSE(sc, err, "-i", "svideo", "--wait", "signal,nosignal,wallclock=00:00:10") == PIN_OK, "analog waits");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "-i", "svideo", "--capture", "a.avi", "--wait", "wallclock=00:00:10", "-i", "dv" ) == PIN_ERR_ARG,
          "input cannot change while capturing");
    CHECK(PARSE(sc, err, "-i", "svideo", "--wait", "signal", "-i", "dv", "--rew") == PIN_OK, "dv again");
    pin_script_destroy(sc);
}

static void test_clone_and_text_range(void)
{
    pin_script_t *sc, *c;
    char err[64], buf[64];
    CHECK(PARSE(sc, err, "--play", "--wait") == PIN_OK, "parse");
    c = pin_script_clone(sc);
    pin_script_destroy(sc);
    CHECK(c && c->nsteps == 2, "clone survives the original");
    expect_text(c, 1, "wait-any idle=00:00:05");
    CHECK(pin_script_step_description(c, 2, buf, sizeof(buf)) == PIN_ERR_ARG, "index out of range");
    CHECK(pin_script_step_description(c, -1, buf, sizeof(buf)) == PIN_ERR_ARG, "negative index");
    pin_script_destroy(c);
}

/* --format keys of the H.264 / HEVC formats, --quality, --deinterlace; --ffv1-compression is gone */
static void test_format_settings(void)
{
    pin_script_t *sc = NULL;
    char err[256];
    const pin_script_item_t *cap;

    /* given before the first action: in the initial settings and in the capture */
    CHECK(PARSE(sc, err, "-i", "composite", "--format", "hevc-mkv", "--quality", "23", "--deinterlace", "no",
                "--capture", "tape", "--wait", "nosignal") == PIN_OK, "analog HEVC");
    cap = find_step(sc, 0);
    CHECK(cap && cap->cap.format[PIN_KIND_ANALOG] == PIN_FMT_ANALOG_HEVC_MKV && cap->cap.video_quality == 23 &&
          cap->cap.deinterlace == PIN_DEINTERLACE_KEEP_FIELDS, "settings reach the capture");
    CHECK(sc->initial.has_format_analog && sc->initial.format_analog == PIN_FMT_ANALOG_HEVC_MKV &&
          sc->initial.has_video_quality && sc->initial.video_quality == 23 && sc->initial.has_deinterlace &&
          sc->initial.deinterlace == PIN_DEINTERLACE_KEEP_FIELDS && !sc->initial.has_ffv1_compression,
          "initial settings");
    pin_script_destroy(sc);

    /* the format keys, each for its own signal; later settings for a later capture */
    CHECK(PARSE(sc, err, "--format", "dv-h264-mkv", "--capture", "a", "--wait", "--play", "--format",
                "dv-hevc-mkv", "--format", "h264-mkv", "--deinterlace", "yes", "--quality", "0",
                "--capture", "b", "--wait") == PIN_OK, "DV keys");
    if (!sc)
        return;
    cap = find_step(sc, 0);
    CHECK(cap && cap->cap.format[PIN_KIND_DV] == PIN_FMT_DV_H264_MKV &&
          cap->cap.format[PIN_KIND_ANALOG] == PIN_FMT_ANALOG_AVI, "dv-h264-mkv is DV");
    cap = find_step(sc, 3);
    CHECK(cap && cap->cap.format[PIN_KIND_DV] == PIN_FMT_DV_HEVC_MKV &&
          cap->cap.format[PIN_KIND_ANALOG] == PIN_FMT_ANALOG_H264_MKV && cap->cap.video_quality == 0 &&
          cap->cap.deinterlace == PIN_DEINTERLACE_DOUBLE_RATE, "second capture");
    CHECK(sc->initial.has_format_dv && sc->initial.format_dv == PIN_FMT_DV_H264_MKV &&
          !sc->initial.has_video_quality, "only what came before the first action is initial");
    pin_script_destroy(sc);

    /* PCM audio and the timecode */
    CHECK(PARSE(sc, err, "--capture", "a.mov", "--wait", "--play", "--pcm-audio", "no", "--timecode-track", "no",
                "--capture", "b.mov", "--wait") == PIN_OK, "MOV settings");
    if (!sc)
        return;
    cap = find_step(sc, 0);
    CHECK(cap && cap->cap.pcm_audio == -1 && cap->cap.timecode_track == 1, "by default: PCM by format, timecode on");
    cap = find_step(sc, 3);
    CHECK(cap && cap->cap.pcm_audio == 0 && cap->cap.timecode_track == 0, "both off for the second capture");
    CHECK(!sc->initial.has_pcm_audio && !sc->initial.has_timecode_track, "not initial");
    pin_script_destroy(sc);
    CHECK(PARSE(sc, err, "--pcm-audio", "no", "--timecode-track", "yes", "--capture", "a.mov", "--wait") == PIN_OK,
          "MOV settings first");
    if (!sc)
        return;
    CHECK(sc->initial.has_pcm_audio && !sc->initial.pcm_audio && sc->initial.has_timecode_track &&
          sc->initial.timecode_track == 1, "initial MOV settings");
    pin_script_destroy(sc);

    /* .mkv still means FFV1 for analog: H.264 / HEVC only by --format */
    pin_format_t f[3];
    unsigned mask = 0;
    CHECK(pin_script_ext_formats("mkv", f, &mask) && f[PIN_KIND_ANALOG] == PIN_FMT_ANALOG_FFV1_MKV, "mkv = FFV1");

    EXPECT_ERROR("--quality: expected a whole number from 0 to 51", "--quality", "52", "--capture", "a.mkv");
    EXPECT_ERROR("--quality: expected a whole number from 0 to 51", "--quality", "-1", "--capture", "a.mkv");
    EXPECT_ERROR("--quality: expected a whole number", "--quality", "high", "--capture", "a.mkv");
    EXPECT_ERROR("--deinterlace: expected yes or no", "--deinterlace", "maybe", "--capture", "a.mkv");
    EXPECT_ERROR("--pcm-audio: expected yes or no", "--pcm-audio", "maybe", "--capture", "a.mov");
    EXPECT_ERROR("--timecode-track: expected yes or no", "--timecode-track", "1", "--capture", "a.mov");
    EXPECT_ERROR("unknown option \"--ffv1-compression\"", "--ffv1-compression", "smallest");
    EXPECT_ERROR("--quality needs a value", "--quality");
    EXPECT_ERROR("hevc-mkv", "--format", "h265-mkv");
    EXPECT_ERROR("put --quality before --capture a.mkv", "--capture", "a.mkv", "--quality", "20");
}

/* The decoder options: generic control items, --video-gain / --colour-gain with their AGC,
 * keywords, the color spellings, range errors. */
static void test_decoder_options(void)
{
    pin_script_t *sc = NULL;
    char err[256];
    CHECK(PARSE(sc, err, "--video-gain", "15", "--colour-gain", "auto", "--colour-bandwidth", "wide",
                "--force-color", "on", "--peaking-center", "2.6", "--chroma-delay=-20", "--colour-lock", "Fast",
                "--brightness", "300") == PIN_OK, err);
    if (sc) {
        const pin_script_settings_t *st = &sc->initial;
        uint32_t want = (1u << PIN_CTL_VIDEO_AGC) | (1u << PIN_CTL_VIDEO_GAIN) | (1u << PIN_CTL_COLOUR_AGC) |
                        (1u << PIN_CTL_COLOUR_BANDWIDTH) | (1u << PIN_CTL_FORCE_COLOUR) |
                        (1u << PIN_CTL_PEAKING_CENTRE) | (1u << PIN_CTL_CHROMA_DELAY) |
                        (1u << PIN_CTL_COLOUR_LOCK) | (1u << PIN_CTL_BRIGHTNESS);
        CHECK(st->controls_set == want, "decoder options given");
        CHECK(st->controls[PIN_CTL_VIDEO_AGC] == 0 && st->controls[PIN_CTL_VIDEO_GAIN] == 15, "fixed video gain");
        CHECK(st->controls[PIN_CTL_COLOUR_AGC] == 1, "colour gain auto");
        CHECK(st->controls[PIN_CTL_COLOUR_BANDWIDTH] == 3 && st->controls[PIN_CTL_FORCE_COLOUR] == 1 &&
              st->controls[PIN_CTL_PEAKING_CENTRE] == 3 && st->controls[PIN_CTL_CHROMA_DELAY] == -20 &&
              st->controls[PIN_CTL_COLOUR_LOCK] == 2, "keywords");
        CHECK(st->controls[PIN_CTL_BRIGHTNESS] == 300 && st->control_brightness == 300,
              "a picture control: any whole number, both places");
        /* the AGC item comes before the gain, so the gain is not set while the AGC still runs */
        int agc = -1, gain = -1;
        for (int i = 0; i < sc->nitems; i++) {
            if (sc->items[i].kind != PIN_SITEM_CONTROL) continue;
            if (sc->items[i].ctl == PIN_CTL_VIDEO_AGC) agc = i;
            if (sc->items[i].ctl == PIN_CTL_VIDEO_GAIN) gain = i;
        }
        CHECK(agc >= 0 && gain > agc, "AGC off, then the gain");
        pin_script_destroy(sc);
        sc = NULL;
    }
    EXPECT_ERROR("--video-gain: expected auto or a whole number from -30 to 60", "--video-gain", "70");
    EXPECT_ERROR("--white-peak: expected on or off", "--white-peak", "yes");
    EXPECT_ERROR("--colour-bandwidth: expected narrow|nominal|medium|wide", "--colour-bandwidth", "huge");
    EXPECT_ERROR("--chroma-delay: expected a whole number from -40 to 40", "--chroma-delay", "50");
    EXPECT_ERROR("--comb-filter needs a value", "--comb-filter");
}

/* --playout / --playout-time are gone (analog playout is MarvinPlayoutAnalog): a pointer */
static void test_playout(void)
{
    EXPECT_ERROR("MarvinPlayoutAnalog", "--playout", "clip.mkv");
    EXPECT_ERROR("MarvinPlayoutAnalog", "--playout-time", "10", "--wait", "wallclock=5");
}

int main(void)
{
    test_timecodes();
    test_playout();
    test_conditions();
    test_extensions();
    test_cli_examples();
    test_wait_forms();
    test_settings_state();
    test_help_flag();
    test_errors();
    test_clone_and_text_range();
    test_format_settings();
    test_decoder_options();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("OK: pin_script parser\n");
    return 0;
}
