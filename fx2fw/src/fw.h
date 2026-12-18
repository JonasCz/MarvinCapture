/*
 * MarvinCapture FX2 firmware - shared declarations.
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FX2FW_FW_H
#define FX2FW_FW_H

#include <stdint.h>
#include "fx2regs.h"
#include "fx2fw_proto.h"
#include "config.h"
#include "board.h"
#include "policy.h"

/* startup.asm (generated) */
extern __code const uint8_t fx2fw_desc[];
extern __code const uint8_t fx2fw_info[];

/* delay.c (approximate, 48 MHz CPU clock; delays are minimums) */
void delay_us(uint8_t us);
void delay_ms(uint16_t ms);

/* usb.c */
extern __data uint8_t usb_config;
extern __data uint8_t usb_alt;
void usb_start(void);
void usb_poll(void);
void usb_fifo_reset(void);
uint8_t usb_high_speed(void);
#if VARIANT_FULL
uint8_t usb_set_ifclk(uint8_t sel);
void usb_ifconfig_write(uint8_t ifc);

/* ports.c: latch shadows (TRM 13.2: IOx reads return the pins) */
extern __data uint8_t sh_ioa;
extern __data uint8_t sh_iod;
extern __data uint8_t sh_known_a; /* bit 1: shadow == latch (written by us) */
extern __data uint8_t sh_known_d;
void ports_init(void);
uint8_t ports_latch(uint8_t id);
void ports_write(uint8_t id, uint8_t v);
#if BOARD == BOARD_DELUXE
extern __data uint8_t sh_ioe;
void ports_ioe(uint8_t v);
#endif
#endif

#if LED_ENGINE
/* led.c: front LED engine (700/510/710 at run time) */
extern __data uint8_t led_quiet;
extern __data uint8_t led_i2c_err;
extern __data uint8_t led_host;
void led_isr(void) __interrupt(5) __naked;
void led_start(void);
void led_poll(void);
uint8_t led_op(const __xdata uint8_t *r, uint8_t len, __xdata uint8_t *o);
#endif

/* ep1.c */
void ep1_start(void);
void ep1_poll(void);

#if VARIANT_FULL
/* i2c.c */
uint8_t i2c_write(uint8_t addr8, const __xdata uint8_t *d, uint8_t n, uint8_t *acked);
uint8_t i2c_read(uint8_t addr8, const __xdata uint8_t *w, uint8_t nw, __xdata uint8_t *r, uint8_t nr);

/* fpga.c */
extern __data uint8_t fpga_state;
extern __data uint8_t fpga_reply_len;
extern __xdata uint32_t fpga_shifted;
uint8_t fpga_begin(const __xdata uint8_t *args, __xdata uint8_t *out);
uint8_t fpga_data(const __xdata uint8_t *d, uint8_t n, __xdata uint8_t *out);
uint8_t fpga_end(const __xdata uint8_t *args, __xdata uint8_t *out);
uint8_t fpga_status(__xdata uint8_t *out);
void fpga_abort(void);
void fpga_poll(void);
#endif

#endif
