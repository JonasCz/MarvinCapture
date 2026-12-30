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

/* Winding to a timecode (marvin_locate.h) against a simulated deck: commands take effect late, a
 * wind spins up and winds on after STOP, PLAY threads first, TIME CODE is answered about every
 * 0.4 s, pictures arrive a moment after they were played. */

#include "marvin_locate.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static double FPS = 25.0;   /* the tape */
#define DT 0.02

typedef struct {
    double now;
    double pos, len;           /* tape position and length, seconds */
    double v;                  /* tape seconds per second now */
    marvin_deck_state_t state; /* as the deck reports it */
    double wind_speed;
    int answers_stopped, answers_winding;
    /* the command in flight */
    marvin_locate_action_t pend;
    double pend_t, busy_until;
    double refuse_s, taken_t; /* a mode change: the deck refuses commands for this long after one it took */
    double ramp_t, ramp_v;    /* v becomes ramp_v at ramp_t */
    marvin_deck_state_t ramp_state;
    /* what the caller knows */
    int tc_valid, tc_stream;
    double tc_pos;
    double fps_known;
    double tc_t, next_answer, next_frame;
    int commands;
} sim_t;

static double REFUSE_S;       /* sim_t.refuse_s of the next sim_init(); > 0: a deck as measured on the Samsung */

static void sim_init(sim_t *d, double pos)
{
    memset(d, 0, sizeof(*d));
    d->pos = pos;
    d->len = 3600;
    d->state = MARVIN_DECK_STOPPED;
    d->wind_speed = 25;
    d->answers_stopped = d->answers_winding = 1;
    d->ramp_t = -1;
    d->taken_t = -100;
    d->refuse_s = REFUSE_S;
    if (REFUSE_S > 0)
        d->wind_speed = 15;
    d->fps_known = 25;
}

static int64_t frames(double pos) { return (int64_t)floor(pos * FPS + 1e-6); }

/* What the caller makes of a position: the tape's timecode, at the rate it knows by then (25
 * until the first picture, as the session). */
static int64_t ticks(double pos, double fps)
{
    int64_t f = frames(pos);
    int n = (int)FPS;
    return marvin_locate_ticks(0, 0, (int)(f / n), (int)(f % n), fps);
}

static void start_seek(marvin_locate_t *l, double target)
{
    int64_t f = frames(target);
    int n = (int)FPS;
    marvin_locate_init(l, 0, 0, (int)(f / n), (int)(f % n));
}

static void sim_command(sim_t *d, marvin_locate_action_t a)
{
    d->pend = a;
    /* a refused command is sent again until the deck takes it (marvin_deck.h MARVIN_DECK_REJECT_RETRIES) */
    double t = d->refuse_s > 0 && d->now < d->taken_t + d->refuse_s ? d->taken_t + d->refuse_s : d->now;
    d->taken_t = t;
    d->pend_t = t + 0.2;
    d->busy_until = t + 0.1;
    d->commands++;
}

static void sim_step(sim_t *d)
{
    d->now += DT;
    if (d->pend != MARVIN_LOCATE_ACT_NONE && d->now >= d->pend_t) {
        switch (d->pend) {
        case MARVIN_LOCATE_ACT_FF:
        case MARVIN_LOCATE_ACT_REW:
            d->state = d->pend == MARVIN_LOCATE_ACT_FF ? MARVIN_DECK_FAST_FORWARD : MARVIN_DECK_REWINDING;
            d->v = 0;
            d->ramp_t = d->now + (d->refuse_s > 0 ? 3.4 : 0.8);   /* unthreading, spinning up */
            d->ramp_v = d->pend == MARVIN_LOCATE_ACT_FF ? d->wind_speed : -d->wind_speed;
            d->ramp_state = d->state;
            break;
        case MARVIN_LOCATE_ACT_STOP:
            d->ramp_t = d->now + (fabs(d->v) > 2 ? 0.4 : 0.05);   /* winds on a little */
            d->ramp_v = 0;
            d->ramp_state = MARVIN_DECK_STOPPED;
            break;
        case MARVIN_LOCATE_ACT_PLAY:
            d->state = MARVIN_DECK_PLAYING;
            d->v = 0;
            d->ramp_t = d->now + (d->state == MARVIN_DECK_PAUSED ? 0.3 : 1.5);  /* threading */
            d->ramp_v = 1;
            d->ramp_state = MARVIN_DECK_PLAYING;
            break;
        case MARVIN_LOCATE_ACT_PAUSE:
            d->ramp_t = d->now + 0.1;
            d->ramp_v = 0;
            d->ramp_state = MARVIN_DECK_PAUSED;
            break;
        default:
            break;
        }
        d->pend = MARVIN_LOCATE_ACT_NONE;
    }
    if (d->ramp_t >= 0 && d->now >= d->ramp_t) {
        d->v = d->ramp_v;
        d->state = d->ramp_state;
        d->ramp_t = -1;
    }
    d->pos += d->v * DT;
    if (d->pos < 0 || d->pos > d->len) {
        d->pos = d->pos < 0 ? 0 : d->len;
        d->v = 0;
        d->state = MARVIN_DECK_STOPPED;
        d->ramp_t = -1;
    }
    int winding = d->state == MARVIN_DECK_FAST_FORWARD || d->state == MARVIN_DECK_REWINDING;
    int still = d->state == MARVIN_DECK_STOPPED;
    int pictures = (d->state == MARVIN_DECK_PLAYING && d->v > 0) || d->state == MARVIN_DECK_PAUSED;
    if (pictures && d->now >= d->next_frame) {
        /* a picture played 0.08 s ago */
        d->tc_pos = d->pos - (d->state == MARVIN_DECK_PAUSED ? 0 : 0.08);
        d->fps_known = FPS;
        d->tc_t = d->now;
        d->tc_valid = 1;
        d->tc_stream = 1;
        d->next_frame = d->now + 1 / FPS;
    } else if (!pictures && d->now >= d->next_answer &&
               ((winding && d->answers_winding) || (still && d->answers_stopped))) {
        d->tc_pos = d->pos;
        d->tc_t = d->now;
        d->tc_valid = 1;
        d->tc_stream = 0;
        d->next_answer = d->now + 0.4;
    }
}

/* Runs a seek to `target` (seconds); returns the status, the deck's final position in *pos. */
static marvin_locate_status_t run(sim_t *d, marvin_locate_t *l, double target, double *pos)
{
    start_seek(l, target);
    for (int i = 0; i < 200000 && l->status == MARVIN_LOCATE_RUNNING; i++) {
        sim_step(d);
        marvin_locate_obs_t o;
        memset(&o, 0, sizeof(o));
        o.now = d->now;
        o.deck = d->state;
        o.tc_valid = d->tc_valid;
        o.fps = d->fps_known;
        o.tc = ticks(d->tc_pos, d->fps_known);
        o.tc_t = d->tc_t;
        o.tc_stream = d->tc_stream;
        o.cmd_busy = d->now < d->busy_until;
        marvin_locate_action_t a = marvin_locate_tick(l, &o);
        if (a != MARVIN_LOCATE_ACT_NONE)
            sim_command(d, a);
    }
    /* let a last command take effect */
    for (int i = 0; i < 100; i++)
        sim_step(d);
    *pos = d->pos;
    return l->status;
}

static void expect_landing(const char *name, double start, double target, int stopped_tc, int winding_tc)
{
    sim_t d;
    marvin_locate_t l;
    double pos;
    sim_init(&d, start);
    d.answers_stopped = stopped_tc;
    d.answers_winding = winding_tc;
    marvin_locate_status_t st = run(&d, &l, target, &pos);
    char msg[256];
    printf("  %-28s %+.2f s off, %d wind(s), %d command(s), %.0f s\n", name, pos - target, l.winds,
           d.commands, d.now);
    snprintf(msg, sizeof(msg), "%s: done (%s)", name, l.why);
    CHECK(st == MARVIN_LOCATE_DONE, msg);
    snprintf(msg, sizeof(msg), "%s: paused at %.2f s, wanted %.2f s", name, pos, target);
    CHECK(fabs(pos - target) <= 0.5 && d.state == MARVIN_DECK_PAUSED, msg);
    snprintf(msg, sizeof(msg), "%s: reports %lld, the deck is at %lld", name, (long long)l.landed,
             (long long)ticks(pos, FPS));
    CHECK(llabs(l.landed - ticks(pos, FPS)) <= 3 * MARVIN_LOCATE_TICKS / (int)FPS, msg);
    snprintf(msg, sizeof(msg), "%s: %d winds", name, l.winds);
    CHECK(l.winds <= 4, msg);
}

int main(void)
{
    expect_landing("forward a long way", 100, 1800, 1, 1);
    expect_landing("back a long way", 3000, 600, 1, 1);
    expect_landing("just before it: play there", 1795, 1800, 1, 1);
    expect_landing("a little past it: back", 1802, 1800, 1, 1);
    expect_landing("no TIME CODE when stopped", 100, 1800, 0, 1);
    expect_landing("no TIME CODE while winding", 100, 1800, 1, 0);
    expect_landing("no TIME CODE at all", 2500, 1200, 0, 0);

    /* a Samsung camcorder: every command is refused for 4.6 s after one it took,
     * 18 s of tape wound in that time */
    REFUSE_S = 4.6;
    expect_landing("slow mode changes, forward", 100, 1800, 1, 1);
    expect_landing("slow mode changes, a little back", 1802, 1800, 1, 1);
    REFUSE_S = 0;

    /* an NTSC tape on a stopped deck: that it is 30 frames per second is known only when the
     * first picture arrives (the Canon ZR85 paused at 5/6 of the timecode, and said it was there) */
    FPS = 30.0;
    expect_landing("NTSC, back (ZR85)", 249, 236, 1, 1);
    expect_landing("NTSC, forward", 100, 1800, 1, 1);
    expect_landing("NTSC, just before it", 230, 236.9, 1, 1);
    expect_landing("NTSC, no TIME CODE at all", 2500, 1200, 0, 0);
    FPS = 25.0;

    /* a PAUSE that lands far from the timecode is not a success */
    {
        marvin_locate_t l;
        start_seek(&l, 100);
        marvin_locate_obs_t o;
        memset(&o, 0, sizeof(o));
        o.fps = 25;
        o.deck = MARVIN_DECK_PLAYING;
        o.tc_valid = o.tc_stream = 1;
        o.now = 1;
        o.tc_t = 0.9;
        o.tc = ticks(90, 25);
        marvin_locate_tick(&l, &o);
        o.now = 11;
        o.tc_t = 10.95;
        o.tc = ticks(99.9, 25);
        CHECK(marvin_locate_tick(&l, &o) == MARVIN_LOCATE_ACT_PAUSE, "PAUSE at the timecode");
        o.now = 14.5;               /* it played on before it paused */
        o.tc_t = 14.4;
        o.tc = ticks(103.3, 25);
        o.deck = MARVIN_DECK_PAUSED;
        marvin_locate_tick(&l, &o);
        CHECK(l.status == MARVIN_LOCATE_FAILED && strstr(l.why, "paused at 00:01:43:"), "a far landing fails");
    }

    /* beyond the end of the tape */
    {
        sim_t d;
        marvin_locate_t l;
        double pos;
        sim_init(&d, 100);
        d.len = 1000;
        CHECK(run(&d, &l, 1500, &pos) == MARVIN_LOCATE_FAILED && strstr(l.why, "ends"), "beyond the tape end fails");
    }

    /* learned values carried to the next seek: still lands */
    {
        sim_t d;
        marvin_locate_t l, l2;
        double pos;
        sim_init(&d, 100);
        run(&d, &l, 1800, &pos);
        start_seek(&l2, 500);
        memcpy(l2.rate, l.rate, sizeof(l.rate));
        memcpy(l2.lead_s, l.lead_s, sizeof(l.lead_s));
        CHECK(l.rate[1] > 20 && l.rate[1] < 30, "FF speed measured");
        double target = 500;
        for (int i = 0; i < 200000 && l2.status == MARVIN_LOCATE_RUNNING; i++) {
            sim_step(&d);
            marvin_locate_obs_t o;
            memset(&o, 0, sizeof(o));
            o.now = d.now;
            o.deck = d.state;
            o.tc_valid = d.tc_valid;
            o.fps = d.fps_known;
            o.tc = ticks(d.tc_pos, d.fps_known);
            o.tc_t = d.tc_t;
            o.tc_stream = d.tc_stream;
            o.cmd_busy = d.now < d.busy_until;
            marvin_locate_action_t a = marvin_locate_tick(&l2, &o);
            if (a != MARVIN_LOCATE_ACT_NONE)
                sim_command(&d, a);
        }
        for (int i = 0; i < 100; i++)
            sim_step(&d);
        CHECK(l2.status == MARVIN_LOCATE_DONE && fabs(d.pos - target) <= 0.5, "second seek lands");
    }

    /* the deck refuses FF */
    {
        marvin_locate_t l;
        start_seek(&l, 1800);
        marvin_locate_obs_t o;
        memset(&o, 0, sizeof(o));
        o.deck = MARVIN_DECK_STOPPED;
        o.tc_valid = 1;
        o.tc = ticks(100, FPS);
        o.now = 1;
        o.tc_t = 0.9;
        CHECK(marvin_locate_tick(&l, &o) == MARVIN_LOCATE_ACT_FF, "FF first");
        o.now = 1.2;
        marvin_locate_t l0 = l;
        const struct { const char *fail, *why; } f[] = {
            { NULL, "the deck refused FF" }, { "refused", "the deck refused FF" },
            { "did not answer", "the deck did not answer FF" },
            { "stayed busy and did not take", "the deck stayed busy and did not take FF" } };
        for (int i = 0; i < 4; i++) {
            l = l0;
            o.cmd_failed = 1;
            o.cmd_fail = f[i].fail;
            marvin_locate_tick(&l, &o);
            CHECK(l.status == MARVIN_LOCATE_FAILED && strcmp(l.why, f[i].why) == 0, "a failed FF says why");
        }
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_marvin_locate: all passed\n");
    return 0;
}
