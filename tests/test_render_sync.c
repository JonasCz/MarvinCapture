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

/* Analog playout's audio clock tracking (pinnacle_render_sync_t, pinnacle_render_adjust_audio):
 * a simulated 700-USB whose AC'97 clock runs a few ppm off the encoder's, fed the way
 * pinnacle_render_run() feeds it (2 video frames queued, each frame's audio sent with it), for an
 * hour. Without the tracking the audio drifts against the picture by the clock difference; with
 * it the offset stays within a millisecond. */

#include "../src/core/pinnacle_render.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); g_failures++; } } while (0)

#define RATE 48000
#define SPF 1920          /* samples per PAL frame */
#define AQ 64

typedef struct {
    long long first_off, last_off, min_off, max_off; /* content audio - video position, samples */
    long long net;
    unsigned long underruns;
} sim_result_t;

/* secs of playout; video_ppm / audio_ppm: the device's two clocks against nominal; fifo: its
 * audio FIFO in samples; track: use the tracking. Event driven: the device takes a video frame
 * per frame period (2 queued, so the host submits the next frame and its audio at that moment);
 * it plays audio continuously, and an audio transfer completes once its last sample fits into
 * the FIFO, rounded up to the next 125 us USB microframe. The host looks at its queues every
 * 5 ms, as pinnacle_render_run() does at least. */
static sim_result_t simulate(double secs, double video_ppm, double audio_ppm, unsigned fifo, int track)
{
    sim_result_t res;
    memset(&res, 0, sizeof(res));
    pinnacle_render_sync_t sync;
    pinnacle_render_sync_init(&sync);

    const double tv = 0.04 / (1 + video_ppm * 1e-6);
    const double arate = RATE * (1 + audio_ppm * 1e-6);
    const double uframe = 125e-6;
    struct { double sub, done; long long end; int adj; } blk[AQ];
    unsigned nblk = 0;            /* blocks submitted */
    unsigned played = 0;          /* blocks whose adjustment is played */
    long long cum = 0, played_adj = 0;
    unsigned long long vdone = 0;

    /* submits a frame's audio at time t */
#define SUBMIT(t) do { \
        int adj_ = track ? pinnacle_render_sync_step(&sync, 1) : 0; \
        cum += SPF + adj_; \
        double fit_ = (double)(cum - (long long)fifo) / arate, done_ = (t) > fit_ ? (t) : fit_; \
        done_ = ((long long)(done_ / uframe) + 1) * uframe; \
        if (nblk && (t) * arate > (double)blk[(nblk - 1) % AQ].end) \
            res.underruns++; \
        blk[nblk % AQ].sub = (t); \
        blk[nblk % AQ].done = done_; \
        blk[nblk % AQ].end = cum; \
        blk[nblk % AQ].adj = adj_; \
        nblk++; \
    } while (0)

#define OBSERVE(t) do { \
        long long aqs_ = 0; \
        for (unsigned i_ = nblk > AQ ? nblk - AQ : 0; i_ < nblk; i_++) \
            if (blk[i_ % AQ].sub <= (t) && (t) < blk[i_ % AQ].done) \
                aqs_ += SPF + blk[i_ % AQ].adj; \
        pinnacle_render_sync_observe(&sync, (t), 2 * SPF, aqs_); \
    } while (0)

    SUBMIT(0.0);   /* frames 0 and 1 at the start */
    SUBMIT(0.0);
    OBSERVE(0.0);
    unsigned ndone = 0;           /* the next block to complete */
    double next_tick = tv, next_obs = 0.005;
    while (next_tick < secs) {
        /* a completion: the host sees it after a wake-up latency of up to 0.5 ms */
        double next_done = ndone < nblk ? blk[ndone % AQ].done + (ndone % 7) * 70e-6 : 1e30;
        if (next_done <= next_tick && next_done <= next_obs) {
            ndone++;
            OBSERVE(next_done);
            continue;
        }
        if (next_obs <= next_tick) {
            double t = next_obs;
            next_obs += 0.005;
            OBSERVE(t);
            continue;
        }
        double t = next_tick;
        next_tick += tv;
        vdone++;   /* frame vdone - 1 done: frame vdone is shown from now */
        OBSERVE(t);
        SUBMIT(t);
        OBSERVE(t);
        /* where the content is: audio content played against the frame shown */
        double consumed = t * arate;
        while (played < nblk && (double)blk[played % AQ].end <= consumed)
            played_adj += blk[played++ % AQ].adj;
        long long off = (long long)(consumed - (double)played_adj - (double)vdone * SPF);
        if (t > 60) {
            if (!res.first_off) {
                res.first_off = off;
                res.min_off = res.max_off = off;
            }
            res.last_off = off;
            if (off < res.min_off) res.min_off = off;
            if (off > res.max_off) res.max_off = off;
        }
    }
#undef SUBMIT
#undef OBSERVE
    res.net = sync.net;
    return res;
}

static void test_adjust_audio(void)
{
    int16_t src[8] = { 0, 100, 10, 200, 20, 300, 30, 400 };  /* 4 stereo frames */
    int16_t dst[12];
    memset(dst, 0x55, sizeof(dst));
    CHECK(pinnacle_render_adjust_audio(dst, src, 4, 0) == 4 && !memcmp(dst, src, 16), "copy");

    /* add: between frames 1 and 2 the mean of the two */
    CHECK(pinnacle_render_adjust_audio(dst, src, 4, 1) == 5, "add count");
    int16_t add[10] = { 0, 100, 10, 200, 15, 250, 20, 300, 30, 400 };
    CHECK(!memcmp(dst, add, sizeof(add)), "add: %d %d %d %d %d %d %d %d %d %d", dst[0], dst[1],
          dst[2], dst[3], dst[4], dst[5], dst[6], dst[7], dst[8], dst[9]);

    /* drop: frames 1 and 2 become their mean */
    CHECK(pinnacle_render_adjust_audio(dst, src, 4, -1) == 3, "drop count");
    int16_t drop[6] = { 0, 100, 15, 250, 30, 400 };
    CHECK(!memcmp(dst, drop, sizeof(drop)), "drop: %d %d %d %d %d %d", dst[0], dst[1], dst[2],
          dst[3], dst[4], dst[5]);

    /* too short to change: a copy */
    CHECK(pinnacle_render_adjust_audio(dst, src, 1, 1) == 1 && dst[0] == 0 && dst[1] == 100, "n=1");

    /* negative values average correctly */
    int16_t neg[4] = { -32768, 32767, -32768, 32767 };
    CHECK(pinnacle_render_adjust_audio(dst, neg, 2, 1) == 3 && dst[2] == -32768 && dst[3] == 32767,
          "extremes");
}

static void test_sync_basics(void)
{
    pinnacle_render_sync_t s;
    pinnacle_render_sync_init(&s);
    /* nothing before the reference is measured */
    for (double t = 0; t < PINNACLE_RENDER_SYNC_SETTLE_S + PINNACLE_RENDER_SYNC_REF_S - 1; t += 0.01) {
        pinnacle_render_sync_observe(&s, t, 3840, 1920);
        CHECK(pinnacle_render_sync_step(&s, 1) == 0, "step before the reference at %.2f", t);
    }
    /* a steady state: no corrections ever */
    for (double t = 40; t < 400; t += 0.01) {
        pinnacle_render_sync_observe(&s, t, 3840, 1920);
        CHECK(pinnacle_render_sync_step(&s, 1) == 0, "step in a steady state at %.2f", t);
    }
    CHECK(s.phase == 2 && s.d0 > 1919.99 && s.d0 < 1920.01, "reference %f", s.d0);

    /* the audio queue shrinks by 10 samples for good: 10 added, one a call, then none */
    int added = 0;
    for (double t = 400; t < 600; t += 0.01) {
        pinnacle_render_sync_observe(&s, t, 3840, 1910 + added);
        int d = pinnacle_render_sync_step(&s, 1);
        CHECK(d >= 0 && d <= 1, "step %d", d);
        added += d;
    }
    CHECK(added == 10 && s.net == 10, "added %d, net %lld", added, s.net);
}

static void test_simulated_hour(void)
{
    struct { double vppm, appm; unsigned fifo; } cases[] = {
        { 0, 8, 1024 },      /* the 700-USB measured: codec ~8 ppm fast */
        { 30, 38, 1024 },    /* the same difference, both off nominal */
        { 0, -50, 1024 },    /* a slow codec */
        { 0, 120, 512 },     /* a far-off one, a smaller FIFO */
        { 0, -8, 1600 },     /* a larger FIFO */
        { 0, 0, 1024 },      /* locked clocks */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        double diff = cases[i].appm - cases[i].vppm;
        sim_result_t off = simulate(3600, cases[i].vppm, cases[i].appm, cases[i].fifo, 0);
        sim_result_t on = simulate(3600, cases[i].vppm, cases[i].appm, cases[i].fifo, 1);
        long long drift_off = off.last_off - off.first_off, drift_on = on.last_off - on.first_off;
        long long expect = (long long)(diff * 1e-6 * RATE * 3540);
        printf("audio %+g ppm against video: untracked drift %lld samples (expect ~%lld), tracked "
               "%lld (range %lld..%lld), %lld samples adjusted, underruns %lu\n", diff, drift_off,
               expect, drift_on, on.min_off - on.first_off, on.max_off - on.first_off, on.net,
               on.underruns);
        /* the model drifts as the clocks say (a fast codec plays the audio early: the content
         * position runs ahead) */
        long long tol = 48 + (expect < 0 ? -expect : expect) / 10;
        /* (a codec fast enough to empty the queue in the hour underruns instead) */
        CHECK(llabs(expect) > 1500 || llabs(drift_off - expect) <= tol, "case %zu untracked drift %lld, expect %lld", i,
              drift_off, expect);
        /* tracked: within a millisecond (48 samples) of where it began, the whole hour */
        CHECK(llabs(drift_on) <= 48, "case %zu tracked drift %lld", i, drift_on);
        CHECK(on.max_off - on.first_off <= 48 + 48 && on.first_off - on.min_off <= 48 + 48,
              "case %zu tracked range %lld..%lld", i, on.min_off - on.first_off,
              on.max_off - on.first_off);
        CHECK(llabs(on.net - expect) <= 48 + (expect < 0 ? -expect : expect) / 20,
              "case %zu adjusted %lld, expect ~%lld", i, on.net, expect);
        CHECK(on.underruns == 0, "case %zu underruns %lu", i, on.underruns);
    }
}

int main(void)
{
    test_adjust_audio();
    test_sync_basics();
    test_simulated_hour();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
