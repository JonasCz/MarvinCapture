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
#if BOARD == BOARD_MARVIN56
void ports_iod_raw(uint8_t v);
#endif
#if BOARD_HAS_PWR_EN
void ports_pwr(uint8_t off);
#endif
#if BOARD == BOARD_DELUXE
extern __data uint8_t sh_ioe;
void ports_ioe(uint8_t v);
#endif
#endif

/* ep1.c */
void ep1_start(void);
void ep1_poll(void);
extern __data uint8_t rep_pending;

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
/* FPGA_STAMP (proto 1.4): the 500/510/700/710 image only; the Deluxe's 8 KB FX2 has no room for
 * it (~20 bytes of code space left; the op costs ~180): NOT_BUILT there, the host reloads */
#if BOARD != BOARD_DELUXE
#define FPGA_STAMP_BUILT 1
extern __data uint8_t fpga_stamp_set;
#define FPGA_STAMP_CLEAR() (fpga_stamp_set = 0)
uint8_t fpga_stamp_op(const __xdata uint8_t *d, uint8_t n, __xdata uint8_t *out);
#else
#define FPGA_STAMP_BUILT 0
#define FPGA_STAMP_CLEAR() ((void)0)
#endif

/* audio.c: acap / araw audio, 500/510/700/710 (the Deluxe has no RAM for the ring: NOT_BUILT) */
#if BOARD_HAS_AUDIO
void audio_stop(void);
uint8_t audio_op(uint8_t arg, __xdata uint8_t *out);
uint8_t audio_poll(uint8_t ep1_free);
#endif

#if BOARD_HAS_PWR_EN
/* power.c: FPGA / analog power enable (PA1); the Deluxe has none (POWER NOT_BUILT) */
extern __data uint8_t pwr_state;
void power_init(void);
uint8_t power_op(uint8_t action, __xdata uint8_t *out);
#endif
#endif

#endif
