/*
 * MarvinCapture FX2 firmware - LED pattern engine, pure logic (no hardware).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Compiled into the firmware (led.c drives it from the 8 ms tick) and,
 * unchanged, into the host unit test fx2fw/tests/test_led.c.
 * Step format: fx2fw_proto.h (FX2FW_LED_*). docs/handoff/fx2-own-firmware.md 5a.
 */
#ifndef FX2FW_LED_PAT_H
#define FX2FW_LED_PAT_H

#include <stdint.h>
#include "fx2fw_proto.h"

#ifdef __SDCC
#define LP_DATA __data
#define LP_CODE __code
#define LP_X    __xdata
#else
#define LP_DATA
#define LP_CODE
#define LP_X
#endif

/* Tables are read through an xdata pointer, built-in ones too: the FX2's
 * on-chip RAM is one memory seen as code AND data (TRM 5.2; usb.c reads the
 * descriptors the same way), so a code table is readable with MOVX at its
 * own address. One pointer type, no generic-pointer calls. */
typedef const LP_X uint8_t lp_tab_t;

/* engine state (direct RAM on the 8051: short code) */
extern LP_DATA uint8_t lp_lv;   /* current level, perceptual 0..255 */
extern LP_DATA uint8_t lp_tgt;  /* target of the current step */
extern LP_DATA uint8_t lp_ctl;  /* hold: ticks left; ramp: 0x80 | slew */
extern LP_DATA uint8_t lp_pos;  /* byte index of the next step */
extern LP_DATA uint8_t lp_rep;  /* loops left before the pattern ends (0 = forever) */
extern LP_DATA uint8_t lp_dyn;  /* slew of 0x80 ramp steps (>= 1) */
extern lp_tab_t *LP_DATA lp_tab; /* running table */

/* the built-in tables (ids FX2FW_LED_OFF .. FX2FW_LED_ERR_I2C) */
#define LP_BUILTIN_IDS 11
lp_tab_t *lp_builtin(uint8_t id);

/* Start a table from its first step (the level is kept, so a ramp starts where the last pattern left it). */
void lp_start(lp_tab_t *tab, uint8_t rep);
/* One 8 ms tick. Returns 1 when the repeat count ran out (the table restarts anyway). */
uint8_t lp_tick(void);
/* Output duty for the ISR: level^2 / 256, at least 1 for a non-zero level. */
uint8_t lp_duty(uint8_t level);

#endif
