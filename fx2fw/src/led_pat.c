/*
 * MarvinCapture FX2 firmware - LED pattern engine, pure logic (no hardware).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A pattern is a table of 2-byte steps (level, ctl), ended by ctl = 0
 * (fx2fw_proto.h). Ramps slew by a fixed amount per tick, so there is no
 * division anywhere; the gamma is one 8x8 MUL. 1 tick = 8 ms.
 */
#include "led_pat.h"

LP_DATA uint8_t lp_lv;
LP_DATA uint8_t lp_tgt;
LP_DATA uint8_t lp_ctl;
LP_DATA uint8_t lp_pos;
LP_DATA uint8_t lp_rep;
LP_DATA uint8_t lp_dyn;
lp_tab_t *LP_DATA lp_tab;

#define END 0x00, 0x00
#define HOLD(lv, t) (lv), (t)
#define RAMP(lv, s) (lv), (0x80 | (s))

static LP_CODE const uint8_t tabs[] = {
    /*  0 OFF  */ HOLD(0x00, 0x7F), END,
    /*  4 ON   */ HOLD(0xFF, 0x7F), END,
    /*  8 BREATHE: 1.9 s up, 1.9 s down, 0.2 s low */
    RAMP(0xFF, 1), RAMP(0x10, 1), HOLD(0x10, 25), END,
    /* 16 BLINK */ HOLD(0xFF, 63), HOLD(0x00, 63), END,
    /* 22 HEARTBEAT: lub (fast up, partial fall), dub, slow fall, rest */
    RAMP(0xFF, 64), RAMP(0x30, 16), RAMP(0xD0, 64), RAMP(0x00, 8), HOLD(0x00, 80), END,
    /* 34 WARN: on, two quick dark flicks */
    HOLD(0xFF, 80), HOLD(0x00, 5), HOLD(0xFF, 5), HOLD(0x00, 5), END,
    /* 44 WAVE */ RAMP(0xFF, 8), RAMP(0x50, 8), END,
    /* 50 DIM: level 48 -> duty 9/256 */ HOLD(0x30, 0x7F), END,
    /* 54 LOAD: rate = lp_dyn (FPGA load progress) */ RAMP(0xFF, 0), RAMP(0x18, 0), END,
    /* 60 ERR_FPGA: 3 blinks + pause; 64 ERR_I2C = the last 2 blinks + pause */
    HOLD(0xFF, 10), HOLD(0x00, 10),
    HOLD(0xFF, 10), HOLD(0x00, 10), HOLD(0xFF, 10), HOLD(0x00, 100), END,
};

static LP_CODE const uint8_t offs[LP_BUILTIN_IDS] = { 0, 4, 8, 16, 22, 34, 44, 50, 54, 60, 64 };

lp_tab_t *lp_builtin(uint8_t id)
{
    return (lp_tab_t *)&tabs[offs[id]];
}

void lp_start(lp_tab_t *tab, uint8_t rep)
{
    lp_tab = tab;
    lp_pos = 0;
    lp_ctl = 1;      /* "hold, 1 tick left": the next tick loads step 0 */
    lp_rep = rep;
}

uint8_t lp_tick(void)
{
    uint8_t c = lp_ctl, t, d, done = 0;
    if (c & 0x80) {
        c &= 0x7F;
        if (!c)
            c = lp_dyn;
        t = lp_tgt;
        /* 8-bit differences only (no int promotion on the 8051) */
        if (lp_lv < t) {
            d = (uint8_t)(t - lp_lv);
            lp_lv = (d > c) ? (uint8_t)(lp_lv + c) : t;
        } else {
            d = (uint8_t)(lp_lv - t);
            lp_lv = (d > c) ? (uint8_t)(lp_lv - c) : t;
        }
        if (lp_lv == t)
            lp_ctl = 1;         /* arrived: show the target for one tick, then the next step */
        return 0;
    } else if (--lp_ctl) {
        return 0;
    }
    /* next step; an end marker restarts the table (a table never starts with one) */
    c = lp_tab[lp_pos + 1];
    if (!c) {
        lp_pos = 0;
        if (lp_rep && !--lp_rep)
            done = 1;
        c = lp_tab[1];
    }
    t = lp_tab[lp_pos];
    lp_pos += 2;
    lp_tgt = t;
    lp_ctl = c;
    if (!(c & 0x80))
        lp_lv = t;
    return done;
}

uint8_t lp_duty(uint8_t level)
{
    uint8_t d = (uint8_t)(((uint16_t)level * level) >> 8);
    return (level && !d) ? 1 : d;
}
