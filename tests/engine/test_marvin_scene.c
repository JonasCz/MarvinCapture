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

#include "marvin_scene.h"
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

static marvin_scene_record_t mk_tc(long idx, int h, int m, int s, int f, int drop)
{
    marvin_scene_record_t r;
    memset(&r, 0, sizeof(r));
    r.frame_index = idx;
    r.tc_valid = 1;
    r.tc_hour = h; r.tc_minute = m; r.tc_second = s; r.tc_frame = f;
    r.tc_drop_frame = drop;
    return r;
}

static void add_date(marvin_scene_record_t *r, int d, int mo, int y, int h, int mi, int s)
{
    r->date_valid = 1;
    r->date_day = d; r->date_month = mo; r->date_year = y;
    r->time_valid = 1;
    r->time_hour = h; r->time_minute = mi; r->time_second = s;
}

static void feed_and_expect_no_cut(marvin_scene_detector_t *d, const marvin_scene_record_t *r, const char *msg)
{
    long cut;
    int hit = marvin_scene_feed(d, r, &cut);
    CHECK(!hit, msg);
}

static void test_single_bad_frame_absorbed(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_defaults(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);

    long idx = 0;
    for (int s = 0; s < 5; s++) {
        marvin_scene_record_t r = mk_tc(idx++, 0, 0, s, 0, 0);
        feed_and_expect_no_cut(&d, &r, "warm-up frames");
    }
    /* One garbage frame, unrelated to the run. */
    marvin_scene_record_t bad = mk_tc(idx++, 12, 34, 56, 10, 0);
    long cut;
    CHECK(marvin_scene_feed(&d, &bad, &cut) == 0, "a single glitch never confirms immediately");

    /* Real tape resumes close to where it left off (within the 1-second
     * jump threshold of the last good frame, 0:00:04:00). */
    marvin_scene_record_t resume = mk_tc(idx++, 0, 0, 4, 2, 0);
    CHECK(marvin_scene_feed(&d, &resume, &cut) == 0, "resuming the old run absorbs the glitch, no cut");

    /* And the run should keep going normally afterwards. */
    marvin_scene_record_t next = mk_tc(idx++, 0, 0, 4, 3, 0);
    feed_and_expect_no_cut(&d, &next, "continues normally after the absorbed glitch");
}

static void test_tc_backward_confirms(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_defaults(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);

    long idx = 0;
    for (int s = 10; s < 15; s++) {
        marvin_scene_record_t r = mk_tc(idx++, 0, 1, s, 0, 0);
        feed_and_expect_no_cut(&d, &r, "warm-up frames");
    }
    long first_anomalous = idx;
    long cut = -1;
    int confirmed = 0;
    for (int s = 0; s < (int)cfg.debounce_frames && !confirmed; s++) {
        marvin_scene_record_t r = mk_tc(idx++, 0, 0, s, 0, 0); /* earlier than 0:01:xx */
        confirmed = marvin_scene_feed(&d, &r, &cut);
    }
    CHECK(confirmed, "timecode running backward and staying there must confirm a cut");
    CHECK(cut == first_anomalous, "cut back-dated correctly");
}

static void test_midnight_wrap_no_cut(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_defaults(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);

    long idx = 0;
    marvin_scene_record_t before = mk_tc(idx++, 23, 59, 59, 24, 0); /* last frame of the day, PAL 25fps */
    feed_and_expect_no_cut(&d, &before, "warm-up frame before midnight");
    marvin_scene_record_t after = mk_tc(idx++, 0, 0, 0, 0, 0); /* wraps to the next day */
    feed_and_expect_no_cut(&d, &after, "midnight wrap must not look like a backward jump");
}

/* A camera that holds REC START over several frames: one cut, at the first flagged frame. */
static void test_rec_start_held(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_defaults(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0, cut = -1;
    int cuts = 0;
    for (int f = 0; f < 10; f++) {
        marvin_scene_record_t r = mk_tc(idx++, 0, 0, 0, f, 0);
        feed_and_expect_no_cut(&d, &r, "frames before REC START");
    }
    long first_flagged = idx;
    for (int f = 0; f < 20; f++) {
        marvin_scene_record_t r = mk_tc(idx++, 0, 0, 10, f, 0);
        r.rec_start_valid = 1;
        r.rec_start = f < 4;   /* flagged on the first four frames of the new recording */
        long c;
        if (marvin_scene_feed(&d, &r, &c)) { cuts++; cut = c; }
    }
    CHECK(cuts == 1, "held REC START: one cut");
    CHECK(cut == first_flagged, "held REC START: cut at the first flagged frame");
}

/* Just after midnight a frame has the new time but no date pack, then the date comes back
 * with the new day: the timecode runs on, so no cut. Also a stretch without date packs. */
static void test_date_pack_missing_at_midnight(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_defaults(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0;
    int cuts = 0;
    long c;
    /* 23:59:58 .. 00:00:03, one record per frame, 25 frames a second */
    for (int k = 0; k < 6 * 25; k++) {
        int sec = 58 + k / 25;
        marvin_scene_record_t r = mk_tc(idx++, 1, 0, k / 25, k % 25, 0);
        int day = sec >= 60 ? 2 : 1;
        int t = sec % 60;
        add_date(&r, day, 6, 2024, sec >= 60 ? 0 : 23, sec >= 60 ? 0 : 59, t);
        if (sec == 60 && k % 25 < 3) r.date_valid = 0;   /* the new time, no date pack */
        cuts += marvin_scene_feed(&d, &r, &c);
    }
    CHECK(cuts == 0, "midnight with a missing date pack: no cut");

    /* ten seconds without any date pack, the timecode continuous: no cut when it returns */
    for (int k = 0; k < 10 * 25; k++) {
        marvin_scene_record_t r = mk_tc(idx++, 1, 0, 6 + k / 25, k % 25, 0);
        cuts += marvin_scene_feed(&d, &r, &c);
    }
    for (int k = 0; k < 2 * 25; k++) {
        marvin_scene_record_t r = mk_tc(idx++, 1, 0, 16 + k / 25, k % 25, 0);
        add_date(&r, 2, 6, 2024, 0, 0, 14 + k / 25);
        cuts += marvin_scene_feed(&d, &r, &c);
    }
    CHECK(cuts == 0, "date packs back after a stretch without: no cut");

    /* but a date jump with the timecode running on still cuts */
    for (int k = 0; k < 10; k++) {
        marvin_scene_record_t r = mk_tc(idx++, 1, 0, 18, k, 0);
        add_date(&r, 2, 6, 2024, 5, 0, 0);
        cuts += marvin_scene_feed(&d, &r, &c);
    }
    CHECK(cuts == 1, "a real date jump still cuts");
}

static void test_invalid_tc_stretch_is_neutral(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_defaults(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);

    long idx = 0;
    for (int s = 0; s < 5; s++) {
        marvin_scene_record_t r = mk_tc(idx++, 0, 0, s, 0, 0);
        feed_and_expect_no_cut(&d, &r, "warm-up frames");
    }
    for (int i = 0; i < 20; i++) {
        marvin_scene_record_t r;
        memset(&r, 0, sizeof(r));
        r.frame_index = idx++; /* everything invalid: dropout / no lock */
        feed_and_expect_no_cut(&d, &r, "a long invalid-TC stretch must never cut on its own");
    }
    /* Resuming close to where the real tape would be (well within the
     * jump threshold of the last *valid* frame, 0:00:04:00) must be seen
     * as continuous, proving the invalid stretch never silently mutated
     * the baseline or by itself counted as a jump. */
    marvin_scene_record_t resume = mk_tc(idx++, 0, 0, 4, 20, 0);
    feed_and_expect_no_cut(&d, &resume, "resuming after an invalid stretch is continuous");
}

/* ---- HDV: one record per picture, a timecode only on the GOP's first one ---- */

/* Feeds n pictures of 12-picture GOPs at 25 fps, starting at picture *idx with
 * the timecode tc0 (in frames) on the first; gop_tc(g) can override GOP g's
 * timecode in frames (-1 = no GOP header found, -2 = the run's own). Returns
 * 1 on a cut (its index in *cut). */
static long tc_frames_of(int h, int m, int s, int f) { return ((h * 60L + m) * 60 + s) * 25 + f; }

static marvin_scene_record_t mk_frames(long idx, long frames)
{
    return mk_tc(idx, (int)(frames / 90000), (int)(frames / 1500 % 60), (int)(frames / 25 % 60),
                 (int)(frames % 25), 0);
}

static int feed_gops(marvin_scene_detector_t *d, long *idx, long tc0, int gops, const long *gop_tc,
                     long *cut)
{
    for (int g = 0; g < gops; g++) {
        for (int p = 0; p < 12; p++) {
            marvin_scene_record_t r;
            memset(&r, 0, sizeof(r));
            r.frame_index = *idx;
            long tc = gop_tc && gop_tc[g] != -2 ? gop_tc[g] : tc0 + g * 12;
            if (p == 0 && tc >= 0)
                r = mk_frames(*idx, tc);
            (*idx)++;
            if (marvin_scene_feed(d, &r, cut))
                return 1;
        }
    }
    return 0;
}

/* the user's cool-down: one GOP with a wrong timecode never splits */
/* A dropout of 3 s, whose frames have no timecode to go by, is no new scene; a new recording after it is one. */
static void test_dropout_no_cut(void)
{
    for (int jump = 0; jump < 2; jump++) {
        marvin_scene_detector_t d;
        marvin_scene_config_t cfg;
        marvin_scene_config_defaults(&cfg, 25.0);
        marvin_scene_init(&d, &cfg);
        int cuts = 0;
        for (int i = 0; i < 400; i++) {
            marvin_scene_record_t r;
            memset(&r, 0, sizeof(r));
            r.frame_index = i;
            if (i < 100 || i >= 175) {
                const int f = 90000 + i + (jump && i >= 175 ? 1500 : 0);
                r.tc_valid = 1;
                r.tc_hour = f / 90000; r.tc_minute = f / 1500 % 60; r.tc_second = f / 25 % 60; r.tc_frame = f % 25;
            }
            long at;
            cuts += marvin_scene_feed(&d, &r, &at) != 0;
        }
        CHECK(cuts == jump, "a dropout is no scene change, a jump of the timecode over it is");
    }
}

static void test_hdv_stray_gops_absorbed(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_hdv(&cfg, 25.0);
    long t0 = tc_frames_of(1, 0, 0, 0), bad = tc_frames_of(5, 0, 0, 0), cut;

    /* one stray GOP */
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0;
    long one[8] = { -2, -2, -2, bad, -2, -2, -2, -2 };
    CHECK(!feed_gops(&d, &idx, t0, 8, one, &cut), "HDV: one stray GOP never splits");
    CHECK(!marvin_scene_pending(&d, NULL), "HDV: absorbed, nothing pending");

    /* two stray GOPs, each wrong in its own way */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    long two[8] = { -2, -2, -2, bad, tc_frames_of(9, 9, 9, 9), -2, -2, -2 };
    CHECK(!feed_gops(&d, &idx, t0, 8, two, &cut), "HDV: two stray GOPs never split");

    /* GOP headers lost for 3 GOPs (1.4 s): the next one is where the timecode should be */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    long lost[8] = { -2, -2, -1, -1, -1, -2, -2, -2 };
    CHECK(!feed_gops(&d, &idx, t0, 8, lost, &cut), "HDV: lost GOP headers never split");
}

/* a real jump: confirmed at the third GOP, back-dated to the first */
static void test_hdv_jump_confirms(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_hdv(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0, cut = -1, start = -1;
    CHECK(!feed_gops(&d, &idx, tc_frames_of(1, 0, 0, 0), 4, NULL, &cut), "HDV: first scene");
    long first_new = idx; /* 48 */
    long tc = tc_frames_of(5, 0, 0, 0);
    int confirmed = 0;
    for (int g = 0; g < 3 && !confirmed; g++) {
        confirmed = feed_gops(&d, &idx, tc + g * 12, 1, NULL, &cut);
        if (g < 2)
            CHECK(!confirmed && marvin_scene_pending(&d, &start) && start == first_new,
                  "HDV: pending from the first new GOP until confirmed");
    }
    CHECK(confirmed, "HDV: a real jump confirms within 3 GOPs");
    CHECK(cut == first_new, "HDV: cut at the first picture of the first new GOP");
    CHECK(idx == first_new + 24 + 1, "HDV: confirmed at the third GOP's first picture");
    CHECK(!marvin_scene_pending(&d, NULL), "HDV: nothing pending after the cut");

    /* backward, even by less than a second: a break too */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    CHECK(!feed_gops(&d, &idx, tc_frames_of(1, 0, 10, 0), 4, NULL, &cut), "HDV: first scene");
    first_new = idx;
    CHECK(feed_gops(&d, &idx, tc_frames_of(1, 0, 10, 0) + 48 - 20, 4, NULL, &cut) && cut == first_new,
          "HDV: a timecode 20 frames back splits at the GOP");
}

/* a camera that writes 00:00:00:00 in every GOP header (3.9): never a cut, as before,
 * even after a stretch without GOP headers */
static void test_hdv_zero_tc_never_cuts(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_hdv(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0, cut;
    long zeros[12];
    for (int g = 0; g < 12; g++)
        zeros[g] = g >= 4 && g < 8 ? -1 : 0;
    CHECK(!feed_gops(&d, &idx, 0, 12, zeros, &cut), "HDV: zero timecode never cuts");
}

/* HDV's camera clock (the video PES DTS, on each GOP-opening picture next to the timecode): a
 * jump of it splits even where the timecode runs on (a camera that pauses and resumes), a dropout
 * that lost pictures does not, and neither does the 33-bit wrap. 12-picture GOPs at 25 fps. */
static int feed_clock(marvin_scene_detector_t *d, long *idx, long tc, int64_t *ts, int gops, long *cut)
{
    int fired = 0;
    for (int g = 0; g < gops; g++) {
        for (int p = 0; p < 12; p++) {
            marvin_scene_record_t r;
            memset(&r, 0, sizeof(r));
            r.frame_index = (*idx)++;
            if (p == 0) {
                r.tc_valid = 1;
                r.tc_hour = (int)(tc / (25 * 3600));
                r.tc_minute = (int)(tc / (25 * 60) % 60);
                r.tc_second = (int)(tc / 25 % 60);
                r.tc_frame = (int)(tc % 25);
                r.ts_valid = 1;
                r.ts = *ts & ((1LL << 33) - 1);
            }
            if (marvin_scene_feed(d, &r, cut))
                fired = 1;
        }
        tc += 12;
        *ts += 12 * 3600;
    }
    return fired;
}

static void test_hdv_clock(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_hdv(&cfg, 25.0);
    marvin_scene_detector_t d;
    long idx, cut = -1, tc = tc_frames_of(1, 0, 0, 0);
    int64_t ts;

    /* a clean run across the 33-bit wrap: no cut */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    ts = (1LL << 33) - 10 * 12 * 3600;
    CHECK(!feed_clock(&d, &idx, tc, &ts, 20, &cut), "clock: the 33-bit wrap is no jump");

    /* the clock jumps 10 s ahead, the timecode runs on: a cut at the first GOP after it */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    ts = 834LL * 90000;
    CHECK(!feed_clock(&d, &idx, tc, &ts, 4, &cut), "clock: first recording");
    long first_new = idx;
    ts += 10LL * 90000;
    CHECK(feed_clock(&d, &idx, tc + 48, &ts, 4, &cut) && cut == first_new,
          "clock: a jump with the timecode running on splits at the GOP");

    /* back by a second: a cut too */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    ts = 834LL * 90000;
    feed_clock(&d, &idx, tc, &ts, 4, &cut);
    first_new = idx;
    ts -= 2LL * 90000;
    CHECK(feed_clock(&d, &idx, tc + 48, &ts, 4, &cut) && cut == first_new, "clock: backward splits");

    /* a dropout: 0.6 s of pictures never arrived, clock and timecode moved on by them: no cut */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    ts = 834LL * 90000;
    feed_clock(&d, &idx, tc, &ts, 4, &cut);
    ts += 15 * 3600;
    CHECK(!feed_clock(&d, &idx, tc + 48 + 15, &ts, 6, &cut), "clock: a dropout that lost pictures");

    /* a single GOP with a garbled clock: absorbed by the debounce */
    marvin_scene_init(&d, &cfg);
    idx = 0;
    ts = 834LL * 90000;
    feed_clock(&d, &idx, tc, &ts, 4, &cut);
    int64_t bad = ts + 500LL * 90000;
    CHECK(!feed_clock(&d, &idx, tc + 48, &bad, 1, &cut), "clock: one garbled GOP");
    ts += 12 * 3600;
    CHECK(!feed_clock(&d, &idx, tc + 60, &ts, 6, &cut), "clock: back on the run, no cut");
}

/* One GOP (12 pictures) from AUX-V: timecode n frames, recording time sec s after 16:00. */
static int feed_auxv(marvin_scene_detector_t *d, long *idx, long n, int s, int start, long *cut)
{
    int hit = 0;
    for (int k = 0; k < 12; k++) {
        marvin_scene_record_t r;
        memset(&r, 0, sizeof(r));
        r.frame_index = (*idx)++;
        if (!k) {
            r = mk_tc(r.frame_index, 0, (int)(n / 1500), (int)(n / 25 % 60), (int)(n % 25), 0);
            r.tc_source = 1;
            add_date(&r, 16, 2, 2008, 16, s / 60, s % 60);
            r.rec_start_valid = 1;
            r.rec_start = start;
            r.ts_valid = 1;
            r.ts = r.frame_index * 3600;
        }
        hit |= marvin_scene_feed(d, &r, cut);
    }
    return hit;
}

/* HDV with AUX-V: the timecode and the clock run on, only the date or the rec start mark tell. */
static void test_hdv_auxv(void)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_hdv(&cfg, 25.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0, cut = -1;
    int hit = 0;
    /* first GOPs whose pack was missed: the GOP header's zeros, another source, no jump */
    for (int g = 0; g < 2; g++, idx += 12) {
        marvin_scene_record_t r = mk_tc(idx, 0, 0, 0, 0, 0);
        hit |= marvin_scene_feed(&d, &r, &cut);
    }
    for (int g = 2; g < 20; g++)
        hit |= feed_auxv(&d, &idx, 30000 + g * 12, (g * 12 + 7) / 25, 0, &cut);
    CHECK(!hit, "auxv: one recording, no cut");
    long at = idx;
    for (int g = 20; g < 24; g++)
        hit |= feed_auxv(&d, &idx, 30000 + g * 12, 217 + (g * 12 + 7) / 25, 0, &cut);
    CHECK(hit && cut == at, "auxv: the recording time jumps");
    hit = 0;
    at = idx;
    for (int g = 24; g < 28; g++)
        hit |= feed_auxv(&d, &idx, 30000 + g * 12, 217 + (g * 12 + 7) / 25, g == 24, &cut);
    CHECK(hit && cut == at, "auxv: a rec start alone (recorded on within a second)");
}

/* One GOP (15 pictures at 29.97, got of them arrived) whose timecode is frame n (30 to the second, non-drop) and
 * whose recording time is sec s after 11:00. The clock of this tape (3235) is 1432431 at frame 465. */
static int feed_gop_ntsc(marvin_scene_detector_t *d, long *idx, long n, int got, int s, int date, long *cut)
{
    int hit = 0;
    for (int k = 0; k < got; k++) {
        marvin_scene_record_t r;
        memset(&r, 0, sizeof(r));
        r.frame_index = (*idx)++;
        if (!k) {
            r = mk_tc(r.frame_index, 0, (int)(n / 1800), (int)(n / 30 % 60), (int)(n % 30), 0);
            r.tc_source = 1;
            if (date)
                add_date(&r, 22, 5, 2012, 11, s / 60, s % 60);
            r.ts_valid = 1;
            r.ts = 1432431 + (n - 465) * 3003;
        }
        hit |= marvin_scene_feed(d, &r, cut);
    }
    return hit;
}

/* Five GOPs up to the one at frame n, apart frames to the next good one with got pictures between, then five more.
 * s0: the recording time at n, in s with its fraction; jump: s it jumps over the damage; undated: so many GOPs before
 * the damage without a date; cut: a GOP came so many frames after n of which only the start arrived, so its clock but not its AUX-V
 * pack (0: none). */
static int dropout_ntsc(long n, int apart, int got, double s0, int jump, int undated, int cut, int *at_gop)
{
    marvin_scene_config_t cfg;
    marvin_scene_config_hdv(&cfg, 30000.0 / 1001.0);
    marvin_scene_detector_t d;
    marvin_scene_init(&d, &cfg);
    long idx = 0, at = -1;
    int hit = 0;
    for (int g = -4; g <= 0; g++)
        hit |= feed_gop_ntsc(&d, &idx, n + g * 15, g ? 15 : got, (int)(s0 + g * 15 * 1.001 / 30), g <= -undated, &at);
    if (cut) {
        marvin_scene_record_t r;
        memset(&r, 0, sizeof(r));
        r.frame_index = idx++;
        r.ts_valid = 1;
        r.ts = 1432431 + (n + cut - 465) * 3003;
        hit |= marvin_scene_feed(&d, &r, &at);
    }
    const long after = idx;
    for (int g = 0; g < 5; g++)
        hit |= feed_gop_ntsc(&d, &idx, n + apart + g * 15, 15, (int)(s0 + jump + (apart + g * 15) * 1.001 / 30), 1, &at);
    *at_gop = hit && at == after;
    return hit;
}

/* Pictures lost in a dropout (tape 3235, 2012-05-22, at 0:13 and 8:20): timecode, clock and recording time run on over them,
 * no new recording. The recording time has whole seconds only: counted in pictures it was 1.2 and 1.3 s ahead. */
static void test_hdv_dropout_lost_pictures(void)
{
    int at;
    CHECK(!dropout_ntsc(465, 45, 25, 5 * 60 + 32.7, 0, 0, 0, &at), "dropout at 0:13: 20 of 45 pictures lost, no cut");
    CHECK(!dropout_ntsc(15090, 45, 20, 13 * 60 + 40.7, 0, 0, 0, &at), "dropout at 8:20: 25 of 45 pictures lost, no cut");
    CHECK(!dropout_ntsc(15090, 60, 23, 13 * 60 + 40.7, 0, 0, 0, &at), "37 pictures lost, more than 1 s: no cut");
    CHECK(!dropout_ntsc(15090, 300, 15, 13 * 60 + 40.7, 0, 0, 0, &at), "9.5 s lost: no cut");
    CHECK(!dropout_ntsc(15090, 45, 20, 13 * 60 + 40.7, 0, 2, 0, &at), "the last GOPs before it without a date: no cut");
    CHECK(!dropout_ntsc(15090, 45, 7, 13 * 60 + 40.7, 0, 0, 30, &at), "dropout at 8:20, read again: a GOP cut off in it, no cut");
    CHECK(dropout_ntsc(15090, 45, 7, 13 * 60 + 40.7, 217, 0, 30, &at) && at, "... and a new recording after it");
    CHECK(dropout_ntsc(15090, 45, 20, 13 * 60 + 40.7, 5, 0, 0, &at) && at, "a new recording after it: the recording time jumps");
    CHECK(dropout_ntsc(15090, 60, 23, 13 * 60 + 40.7, 217, 2, 0, &at) && at, "... and without a date just before it");
}

int main(void)
{
    test_hdv_dropout_lost_pictures();
    test_hdv_auxv();
    test_single_bad_frame_absorbed();
    test_tc_backward_confirms();
    test_midnight_wrap_no_cut();
    test_invalid_tc_stretch_is_neutral();
    test_rec_start_held();
    test_date_pack_missing_at_midnight();
    test_dropout_no_cut();
    test_hdv_stray_gops_absorbed();
    test_hdv_jump_confirms();
    test_hdv_zero_tc_never_cuts();
    test_hdv_clock();

    if (g_failures == 0) {
        printf("test_marvin_scene: all tests passed\n");
        return 0;
    }
    printf("test_marvin_scene: %d failure(s)\n", g_failures);
    return g_failures;
}
