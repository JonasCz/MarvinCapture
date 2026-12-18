/*
 * MarvinCapture FX2 firmware - safety policy and request checks (pure logic).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * No hardware access here: compiled into the firmware and, unchanged, into the
 * host unit test fx2fw/tests/test_policy.c.
 */
#ifndef FX2FW_POLICY_H
#define FX2FW_POLICY_H

#include <stdint.h>
#include "board.h"

/* The only I2C targets the host may reach (8-bit write addresses).
 * 0x4A SAA7113, 0x54 ADV717x, 0xF0 our FPGA register block (7-bit 0x78). */
#ifndef I2C_ALLOW_A
#define I2C_ALLOW_A 0x4A
#endif
#ifndef I2C_ALLOW_B
#define I2C_ALLOW_B 0x54
#endif
#ifndef I2C_ALLOW_C
#define I2C_ALLOW_C 0xF0
#endif

/* 1 if addr8 (R/W bit ignored) is in the EEPROM range 7-bit 0x50-0x57. */
uint8_t pol_i2c_is_eeprom(uint8_t addr8);
/* 1 if the host may address addr8 (read or write). Never true for the EEPROM range. */
uint8_t pol_i2c_allowed(uint8_t addr8);

/* Bits of a port the host may change (0 for unknown ports). */
uint8_t pol_port_writable(uint8_t port);
/* Check a PORT_WRITE argument list: n triples (port, mask, value) at args.
 * Returns FX2FW_ST_OK, FX2FW_ST_BAD_ARG (unknown port) or FX2FW_ST_REFUSED. */
uint8_t pol_port_write_check(const uint8_t *args, uint8_t n);
/* Masked update. */
uint8_t pol_port_apply(uint8_t old, uint8_t mask, uint8_t value);

/* Line id -> port id and bit. Returns FX2FW_ST_OK / FX2FW_ST_BAD_ARG. */
uint8_t pol_line(uint8_t line, uint8_t *port, uint8_t *bit);

/* 1 if SET_INTERFACE(alt) is accepted at this speed with this alt mask. */
uint8_t pol_alt_allowed(uint8_t alt, uint8_t high_speed, uint8_t alt_mask);

/* IFCONFIG value for an IFCLK selector; FX2FW_ST_OK or FX2FW_ST_BAD_ARG. */
uint8_t pol_ifconfig(uint8_t sel, uint8_t *ifconfig);

/* Length check for a request: FX2FW_ST_OK / FX2FW_ST_BAD_LEN / FX2FW_ST_UNKNOWN_OP. */
uint8_t pol_req_len(uint8_t op, uint8_t len);

#endif
