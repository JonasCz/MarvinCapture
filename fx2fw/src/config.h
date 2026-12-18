/*
 * MarvinCapture FX2 firmware - build switches (override with -D on the command line).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FX2FW_CONFIG_H
#define FX2FW_CONFIG_H

#define FW_VERSION_MAJOR 0
#define FW_VERSION_MINOR 1

/* VARIANT_FULL = 1: ports, I2C, FPGA loader, IFCLK.  0 = "minimal" (handoff
 * 8.7 step 2): descriptors + EP0 + EP1 PROBE/ECHO/INFO only, ports and
 * IFCONFIG never written, no I2C code linked at all. */
#ifndef VARIANT_FULL
#define VARIANT_FULL 1
#endif

/* Alt settings SET_INTERFACE accepts at high speed (bit n = alt n). Default:
 * alt 0 (idle + FPGA loader on EP2 OUT), alt 2 (EP2+EP6 quad OUT, playout),
 * alt 3 (EP2+EP6 quad IN, capture). Alt 1 (the vendor's 2x2 mixed layout)
 * is refused unless -DALT_MASK=0x0F. */
#ifndef ALT_MASK
#define ALT_MASK 0x0D
#endif

/* IFCLK selector (FX2FW_IFCLK_*: 0 = 30 MHz like the vendor, 1 = 48 MHz),
 * applied at start-up and on every alt change (full variant only). Owner
 * 2026-12-18: 48 MHz from the start; the IFCLK op can drop it to 30 MHz. */
#ifndef IFCLK_DEFAULT
#define IFCLK_DEFAULT 1
#endif

/* 1: write I2CTL = 400 kHz at start. 0: keep the inherited rate (the vendor
 * never writes I2CTL: 100 kHz); the host raises it with I2C_SPEED. */
#ifndef I2C_START_400K
#define I2C_START_400K 0
#endif

/* Re-enumeration pulse length (boards with BOARD_RENUMERATE). Vendor Deluxe: 1500 ms. */
#ifndef RENUM_DISCON_MS
#define RENUM_DISCON_MS 1500
#endif

/* FPGA: nSTATUS wait after nCONFIG high (units of 10 us) and the delay before
 * the first DCLK (us; Cyclone tCF2CK >= 40 us). */
#ifndef FPGA_NSTATUS_POLLS
#define FPGA_NSTATUS_POLLS 1000
#endif
#ifndef FPGA_CF2CK_US
#define FPGA_CF2CK_US 60
#endif

#endif
