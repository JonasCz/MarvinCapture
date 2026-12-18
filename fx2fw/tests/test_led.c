/*
 * MarvinCapture FX2 firmware - host unit test of the LED pattern engine (src/led_pat.c).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Built with the host cc (make test). Checks the built-in tables, step timing,
 * ramps, the dynamic rate, the repeat count, the gamma, and a C model of the
 * Timer 2 ISR's delta-sigma (led.c led_isr) for every duty.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "led_pat.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* run n ticks of a pattern from level lv0, record the levels */
static uint8_t trace[4096];
static int run(const uint8_t *tab, uint8_t rep, uint8_t lv0, int n, int *done_at)
{
    int i;
    lp_lv = lv0;
    lp_start(tab, rep);
    if (done_at)
        *done_at = -1;
    for (i = 0; i < n; i++) {
        if (lp_tick() && done_at && *done_at < 0)
            *done_at = i;
        trace[i] = lp_lv;
    }
    return n;
}

/* ticks the level is >= thr, in [a, b) */
static int count_on(int a, int b, uint8_t thr)
{
    int i, n = 0;
    for (i = a; i < b; i++)
        n += trace[i] >= thr;
    return n;
}

static int period_of(int n)
{
    /* smallest p with trace[i] == trace[i + p] over the second half */
    int p, i;
    for (p = 1; p < n / 2; p++) {
        for (i = n / 2 - p; i < n - p; i++)
            if (trace[i] != trace[i + p])
                break;
        if (i == n - p)
            return p;
    }
    return -1;
}

static void test_tables(void)
{
    int id, k;
    for (id = 0; id < LP_BUILTIN_IDS; id++) {
        const uint8_t *t = lp_builtin((uint8_t)id);
        CHECK(t[1] != 0); /* never starts with an end marker (lp_tick restarts at step 0) */
        for (k = 0; k < 40 && t[2 * k + 1]; k++)
            ;
        CHECK(k > 0 && k < 40);
        /* the LOAD table is the only one using the dynamic rate */
        for (k = 0; t[2 * k + 1]; k++)
            CHECK((t[2 * k + 1] == 0x80) == (id == FX2FW_LED_LOAD));
    }
    CHECK(FX2FW_LED_HOST_IDS <= LP_BUILTIN_IDS);
    CHECK(FX2FW_LED_RAWID >= LP_BUILTIN_IDS && FX2FW_LED_RAWID != FX2FW_LED_NONE);
    CHECK(5 + 2 * FX2FW_LED_MAX_STEPS <= FX2FW_MAX_PKT);
}

static void test_patterns(void)
{
    int p, done;
    /* ON / OFF / DIM: steady */
    run(lp_builtin(FX2FW_LED_ON), 0, 0, 600, NULL);
    CHECK(count_on(0, 600, 255) == 600);
    run(lp_builtin(FX2FW_LED_OFF), 0, 200, 600, NULL);
    CHECK(count_on(0, 600, 1) == 0);
    run(lp_builtin(FX2FW_LED_DIM), 0, 0, 300, NULL);
    CHECK(trace[0] == 0x30 && trace[299] == 0x30);
    CHECK(lp_duty(0x30) > 0 && lp_duty(0x30) < 12); /* very dim, < 5 % */

    /* BLINK: 63 ticks on, 63 off */
    run(lp_builtin(FX2FW_LED_BLINK), 0, 0, 1260, NULL);
    CHECK(period_of(1260) == 126);
    CHECK(count_on(0, 126, 255) == 63);

    /* BREATHE: ramps one step per tick between 16 and 255, ~4 s */
    run(lp_builtin(FX2FW_LED_BREATHE), 0, 0, 2000, NULL);
    p = period_of(2000);
    CHECK(p == 240 + 240 + 25); /* each ramp: 239 steps + 1 tick at the target */
    {
        int i, max = 0, min = 255, step_ok = 1;
        for (i = 600; i < 2000; i++) {
            int d = trace[i] - trace[i - 1];
            if (d > 1 || d < -1)
                step_ok = 0;
            if (trace[i] > max) max = trace[i];
            if (trace[i] < min) min = trace[i];
        }
        CHECK(step_ok && max == 255 && min == 16);
    }

    /* HEARTBEAT ~1 s, WARN ~0.8 s, WAVE ~0.7 s */
    run(lp_builtin(FX2FW_LED_HEARTBEAT), 0, 0, 2000, NULL);
    p = period_of(2000);
    CHECK(p >= 110 && p <= 140);
    run(lp_builtin(FX2FW_LED_WARN), 0, 0, 2000, NULL);
    CHECK(period_of(2000) == 95);
    CHECK(count_on(0, 95, 255) == 85);
    run(lp_builtin(FX2FW_LED_WAVE), 0, 0, 2000, NULL);
    p = period_of(2000);
    CHECK(p >= 40 && p <= 50);

    /* errors: FPGA 3 blinks, I2C 2 blinks per period */
    run(lp_builtin(FX2FW_LED_ERR_FPGA), 0, 0, 1600, NULL);
    p = period_of(1600);
    CHECK(p == 150);
    {
        int i, edges = 0;
        for (i = 801; i < 801 + p; i++)
            edges += trace[i] == 255 && trace[i - 1] == 0;
        CHECK(edges == 3);
    }
    run(lp_builtin(FX2FW_LED_ERR_I2C), 0, 0, 1600, NULL);
    p = period_of(1600);
    CHECK(p == 130);
    {
        int i, edges = 0;
        for (i = 801; i < 801 + p; i++)
            edges += trace[i] == 255 && trace[i - 1] == 0;
        CHECK(edges == 2);
    }

    /* LOAD: the rate is lp_dyn; faster with a larger slew */
    lp_dyn = 3;
    run(lp_builtin(FX2FW_LED_LOAD), 0, 0, 2000, NULL);
    int slow = period_of(2000);
    lp_dyn = 31;
    run(lp_builtin(FX2FW_LED_LOAD), 0, 0, 2000, NULL);
    int fast = period_of(2000);
    CHECK(slow > 0 && fast > 0 && fast * 5 < slow);
    CHECK(slow >= 140 && slow <= 170);      /* ~1.2 s */
    CHECK(fast >= 14 && fast <= 18);        /* ~0.13 s */

    /* repeat count: done after exactly rep loops, reported once */
    run(lp_builtin(FX2FW_LED_BLINK), 3, 0, 1000, &done);
    CHECK(done == 3 * 126);
    run(lp_builtin(FX2FW_LED_BLINK), 0, 0, 1000, &done);
    CHECK(done == -1);
}

static void test_raw(void)
{
    /* a RAW table as led_op stores it: the host's steps + an end marker */
    uint8_t raw[2 * FX2FW_LED_MAX_STEPS + 2];
    memset(raw, 0xEE, sizeof(raw));
    raw[0] = 0x80; raw[1] = 2;            /* hold 128 for 2 ticks */
    raw[2] = 0xFF; raw[3] = 0x80 | 64;    /* ramp up by 64 */
    raw[4] = 0x00; raw[5] = 0;            /* end */
    run(raw, 2, 0, 12, NULL);
    CHECK(trace[0] == 0x80 && trace[1] == 0x80);   /* hold: 2 ticks */
    CHECK(trace[2] == 0x80);                        /* the ramp step is loaded (no jump) */
    CHECK(trace[3] == 0xC0 && trace[4] == 0xFF);   /* 128 + 64, then clipped to the target */
    CHECK(trace[5] == 0x80);                        /* target shown one tick, then the table loops */

    /* a ramp starts from the level the previous pattern left */
    raw[0] = 0x00; raw[1] = 0x80 | 100; raw[2] = 0; raw[3] = 0x7F; raw[4] = 0; raw[5] = 0;
    run(raw, 0, 250, 5, NULL);
    CHECK(trace[0] == 250 && trace[1] == 150 && trace[2] == 50 && trace[3] == 0);
}

static void test_gamma(void)
{
    int l, prev = 0;
    CHECK(lp_duty(0) == 0);
    CHECK(lp_duty(1) == 1 && lp_duty(15) == 1); /* never dark for a non-zero level */
    CHECK(lp_duty(128) == 64);
    CHECK(lp_duty(255) == 254);
    for (l = 0; l < 256; l++) {
        int d = lp_duty((uint8_t)l);
        CHECK(d >= prev);
        prev = d;
    }
}

/* C model of led_isr: acc += duty, carry -> LED on (PA1 = !carry, active low) */
static void test_isr_model(void)
{
    int duty;
    for (duty = 0; duty < 256; duty++) {
        uint8_t acc = 0;
        int i, on = 0, longest_off = 0, run_off = 0;
        for (i = 0; i < 256; i++) {
            unsigned s = (unsigned)acc + (unsigned)duty;
            int carry = s > 255;
            acc = (uint8_t)s;
            int pa1 = !carry;
            on += !pa1;
            run_off = pa1 ? run_off + 1 : 0;
            if (run_off > longest_off)
                longest_off = run_off;
        }
        CHECK(on == duty); /* exact duty over 256 ISR periods (25.6 ms at 10 kHz) */
        /* first order delta-sigma spreads the pulses: the gaps are <= 256 / duty + 1 */
        if (duty)
            CHECK(longest_off <= 256 / duty + 1);
    }
}

int main(void)
{
    test_tables();
    test_patterns();
    test_raw();
    test_gamma();
    test_isr_model();
    printf("test_led: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
