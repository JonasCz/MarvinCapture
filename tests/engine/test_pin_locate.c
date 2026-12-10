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

/* Winding to a timecode (pin_locate.h) against a simulated deck: commands take effect late, a
 * wind spins up and winds on after STOP, PLAY threads first, TIME CODE is answered about every
 * 0.4 s, pictures arrive a moment after they were played. */

#include "pin_locate.h"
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

#define FPS 25.0
#define DT 0.02

typedef struct {
    double now;
    double pos, len;          /* tape position and length, seconds */
    double v;                 /* tape seconds per second now */
    pin_deck_state_t state;   /* as the deck reports it */
    double wind_speed;
    int answers_stopped, answers_winding;
    /* the command in flight */
    pin_locate_action_t pend;
    double pend_t, busy_until;
    double ramp_t, ramp_v;    /* v becomes ramp_v at ramp_t */
    pin_deck_state_t ramp_state;
    /* what the caller knows */
    int tc_valid, tc_stream;
    int64_t tc;
    double tc_t, next_answer, next_frame;
    int commands;
} sim_t;

static void sim_init(sim_t *d, double pos)
{
    memset(d, 0, sizeof(*d));
    d->pos = pos;
    d->len = 3600;
    d->state = PIN_DECK_STOPPED;
    d->wind_speed = 25;
    d->answers_stopped = d->answers_winding = 1;
    d->ramp_t = -1;
}

static int64_t frames(double pos) { return (int64_t)floor(pos * FPS + 1e-6); }

static void sim_command(sim_t *d, pin_locate_action_t a)
{
    d->pend = a;
    d->pend_t = d->now + 0.2;
    d->busy_until = d->now + 0.1;
    d->commands++;
}

static void sim_step(sim_t *d)
{
    d->now += DT;
    if (d->pend != PIN_LOCATE_ACT_NONE && d->now >= d->pend_t) {
        switch (d->pend) {
        case PIN_LOCATE_ACT_FF:
        case PIN_LOCATE_ACT_REW:
            d->state = d->pend == PIN_LOCATE_ACT_FF ? PIN_DECK_FAST_FORWARD : PIN_DECK_REWINDING;
            d->v = 0;
            d->ramp_t = d->now + 0.8;   /* unthreading, spinning up */
            d->ramp_v = d->pend == PIN_LOCATE_ACT_FF ? d->wind_speed : -d->wind_speed;
            d->ramp_state = d->state;
            break;
        case PIN_LOCATE_ACT_STOP:
            d->ramp_t = d->now + (fabs(d->v) > 2 ? 0.4 : 0.05);   /* winds on a little */
            d->ramp_v = 0;
            d->ramp_state = PIN_DECK_STOPPED;
            break;
        case PIN_LOCATE_ACT_PLAY:
            d->state = PIN_DECK_PLAYING;
            d->v = 0;
            d->ramp_t = d->now + (d->state == PIN_DECK_PAUSED ? 0.3 : 1.5);   /* threading */
            d->ramp_v = 1;
            d->ramp_state = PIN_DECK_PLAYING;
            break;
        case PIN_LOCATE_ACT_PAUSE:
            d->ramp_t = d->now + 0.1;
            d->ramp_v = 0;
            d->ramp_state = PIN_DECK_PAUSED;
            break;
        default:
            break;
        }
        d->pend = PIN_LOCATE_ACT_NONE;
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
        d->state = PIN_DECK_STOPPED;
        d->ramp_t = -1;
    }
    int winding = d->state == PIN_DECK_FAST_FORWARD || d->state == PIN_DECK_REWINDING;
    int still = d->state == PIN_DECK_STOPPED;
    int pictures = (d->state == PIN_DECK_PLAYING && d->v > 0) || d->state == PIN_DECK_PAUSED;
    if (pictures && d->now >= d->next_frame) {
        /* a picture played 0.08 s ago */
        d->tc = frames(d->pos - (d->state == PIN_DECK_PAUSED ? 0 : 0.08));
        d->tc_t = d->now;
        d->tc_valid = 1;
        d->tc_stream = 1;
        d->next_frame = d->now + 1 / FPS;
    } else if (!pictures && d->now >= d->next_answer &&
               ((winding && d->answers_winding) || (still && d->answers_stopped))) {
        d->tc = frames(d->pos);
        d->tc_t = d->now;
        d->tc_valid = 1;
        d->tc_stream = 0;
        d->next_answer = d->now + 0.4;
    }
}

/* Runs a seek to `target` (seconds); returns the status, the deck's final position in *pos. */
static pin_locate_status_t run(sim_t *d, pin_locate_t *l, double target, double *pos)
{
    pin_locate_init(l, frames(target), FPS);
    for (int i = 0; i < 200000 && l->status == PIN_LOCATE_RUNNING; i++) {
        sim_step(d);
        pin_locate_obs_t o;
        memset(&o, 0, sizeof(o));
        o.now = d->now;
        o.deck = d->state;
        o.tc_valid = d->tc_valid;
        o.tc = d->tc;
        o.tc_t = d->tc_t;
        o.tc_stream = d->tc_stream;
        o.cmd_busy = d->now < d->busy_until;
        pin_locate_action_t a = pin_locate_tick(l, &o);
        if (a != PIN_LOCATE_ACT_NONE)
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
    pin_locate_t l;
    double pos;
    sim_init(&d, start);
    d.answers_stopped = stopped_tc;
    d.answers_winding = winding_tc;
    pin_locate_status_t st = run(&d, &l, target, &pos);
    char msg[256];
    printf("  %-28s %+.2f s off, %d wind(s), %d command(s), %.0f s\n", name, pos - target, l.winds,
           d.commands, d.now);
    snprintf(msg, sizeof(msg), "%s: done (%s)", name, l.why);
    CHECK(st == PIN_LOCATE_DONE, msg);
    snprintf(msg, sizeof(msg), "%s: paused at %.2f s, wanted %.2f s", name, pos, target);
    CHECK(fabs(pos - target) <= 0.5 && d.state == PIN_DECK_PAUSED, msg);
    snprintf(msg, sizeof(msg), "%s: reports %lld, the deck is at %lld", name, (long long)l.landed,
             (long long)frames(pos));
    CHECK(llabs(l.landed - frames(pos)) <= 3, msg);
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

    /* beyond the end of the tape */
    {
        sim_t d;
        pin_locate_t l;
        double pos;
        sim_init(&d, 100);
        d.len = 1000;
        CHECK(run(&d, &l, 1500, &pos) == PIN_LOCATE_FAILED && strstr(l.why, "ends"), "beyond the tape end fails");
    }

    /* learned values carried to the next seek: still lands */
    {
        sim_t d;
        pin_locate_t l, l2;
        double pos;
        sim_init(&d, 100);
        run(&d, &l, 1800, &pos);
        pin_locate_init(&l2, frames(500), FPS);
        memcpy(l2.rate, l.rate, sizeof(l.rate));
        memcpy(l2.lead_s, l.lead_s, sizeof(l.lead_s));
        CHECK(l.rate[1] > 20 && l.rate[1] < 30, "FF speed measured");
        double target = 500;
        for (int i = 0; i < 200000 && l2.status == PIN_LOCATE_RUNNING; i++) {
            sim_step(&d);
            pin_locate_obs_t o;
            memset(&o, 0, sizeof(o));
            o.now = d.now;
            o.deck = d.state;
            o.tc_valid = d.tc_valid;
            o.tc = d.tc;
            o.tc_t = d.tc_t;
            o.tc_stream = d.tc_stream;
            o.cmd_busy = d.now < d.busy_until;
            pin_locate_action_t a = pin_locate_tick(&l2, &o);
            if (a != PIN_LOCATE_ACT_NONE)
                sim_command(&d, a);
        }
        for (int i = 0; i < 100; i++)
            sim_step(&d);
        CHECK(l2.status == PIN_LOCATE_DONE && fabs(d.pos - target) <= 0.5, "second seek lands");
    }

    /* the deck refuses FF */
    {
        pin_locate_t l;
        pin_locate_init(&l, frames(1800), FPS);
        pin_locate_obs_t o;
        memset(&o, 0, sizeof(o));
        o.deck = PIN_DECK_STOPPED;
        o.tc_valid = 1;
        o.tc = frames(100);
        o.now = 1;
        o.tc_t = 0.9;
        CHECK(pin_locate_tick(&l, &o) == PIN_LOCATE_ACT_FF, "FF first");
        o.now = 1.2;
        o.cmd_failed = 1;
        pin_locate_tick(&l, &o);
        CHECK(l.status == PIN_LOCATE_FAILED && strstr(l.why, "refused FF"), "a refused FF fails");
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_pin_locate: all passed\n");
    return 0;
}
