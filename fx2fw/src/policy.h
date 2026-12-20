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

#if BOARD == BOARD_DELUXE
/* The one EEPROM exception, Deluxe build only (docs/reference/fx2-firmware.md#deluxe-id-eeprom-read):
 * a READ of the C0 ID EEPROM at 7-bit 0x50 (8-bit 0xA0 / 0xA1), which holds the unit's 1394
 * GUID at 0x74-0x7B. Only as a random read with exactly one sub-address byte (nw == 1): that
 * byte only sets the 24C01's address pointer, no data byte is ever sent, so no write cycle can
 * start. 1 if addr8 / nw is that read. Never true on the 500/510/700/710 build (there the
 * function does not exist), never for 0x51-0x57, never for I2C_WRITE (i2c_write does not ask). */
#define POL_EE_ID_ADDR8 0xA0
uint8_t pol_i2c_ee_read_ok(uint8_t addr8, uint8_t nw);
#endif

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

/* IFCONFIG bits: IFCLKSRC (7, internal), 3048MHZ (6), IFCLKOE (5, IFCLK pin driven). */
#define POL_IFC_SRC 0x80
#define POL_IFC_48  0x40
#define POL_IFC_OE  0x20
/* 1 if the FX2 drives IFCLK out (internal source, IFCLKOE). The vendor boot value
 * 0xDF (docs/reference/fx2-firmware.md#vendor-boot-state, before its `0c 01`) does NOT. */
uint8_t pol_ifclk_out(uint8_t ifconfig);
/* 1 if IFCLK is actually driven out at 48 MHz (internal, 3048MHZ, IFCLKOE). */
uint8_t pol_ifclk_out48(uint8_t ifconfig);
/* 1 if PRST# (FW3226 PCI reset, PD2 on both boards) is held: latch low AND
 * output enabled AND the shadow bit known (written by us, not a pin read at
 * takeover). iod = the IOD shadow latch, oed = OED, known = the shadow's
 * known-bit mask (ports.c). */
uint8_t pol_prst_held(uint8_t iod, uint8_t oed, uint8_t known);
/* 1 if this IFCONFIG / PRST# combination is allowed: IFCLK is also the
 * FW3226's PCI clock (max 33 MHz), so an IFCLK driven out at 48 MHz only with
 * PRST# held. */
uint8_t pol_prst_ok(uint8_t ifconfig, uint8_t iod, uint8_t oed, uint8_t known);
/* May IFCLK change to selector sel? fpga_live = 1 if the FPGA is (or may be)
 * running a design (CONF_DONE high or a load active); cur = IFCONFIG now.
 * ANY change of IFCONFIG needs PRST# held (a 30 MHz switch or inversion gives
 * a live FW3226 a runt PCLK edge); writing the current value needs nothing.
 * Returns FX2FW_ST_OK (and *ifconfig), FX2FW_ST_BAD_ARG, FX2FW_ST_REFUSED
 * (a change with PRST# not held) or FX2FW_ST_STATE (FPGA live). */
uint8_t pol_ifclk_check(uint8_t sel, uint8_t fpga_live, uint8_t cur, uint8_t iod, uint8_t oed, uint8_t known,
                        uint8_t *ifconfig);
/* FPGA_BEGIN flags: FX2FW_ST_OK / FX2FW_ST_BAD_ARG; *sel = IFCLK selector or
 * POL_IFCLK_KEEP when FX2FW_FPGA_SET_IFCLK is not set. */
#define POL_IFCLK_KEEP 0xFF
uint8_t pol_fpga_flags(uint8_t flags, uint8_t *sel);

/* Value actually latched by a whole-byte write of v to IOD (BOARD_IOD_FORCE). */
uint8_t pol_iod_latch(uint8_t v);

/* Power enable (PA1 on the 500/510/700/710, board.h PWR_EN_BIT; 0 on the Deluxe).
 * The value ports_write latches for IOA / OEA: v with the power-enable bit taken
 * from cur (the shadow / OEA as they are), so no generic write (LINE, PORT_WRITE,
 * pa3_hold, the OE path) can ever move PA1 or its driver: only ports_pwr can. */
uint8_t pol_keep_pwr(uint8_t v, uint8_t cur);
/* FX2FW_PWR_* from OEA and the IOA latch: OFF (PA1 driven 1), ON (driven 0),
 * UNKNOWN (not driven), NA (no power enable on this board). */
uint8_t pol_pwr_state(uint8_t oea, uint8_t ioa_latch);
/* 1 if op needs the power on (boards with a power enable): LINE, PORT_WRITE,
 * IFCLK, FPGA_BEGIN drive pins / clocks into the powered section. */
uint8_t pol_needs_power(uint8_t op);

/* Length check for a request: FX2FW_ST_OK / FX2FW_ST_BAD_LEN / FX2FW_ST_UNKNOWN_OP. */
uint8_t pol_req_len(uint8_t op, uint8_t len);

#endif
