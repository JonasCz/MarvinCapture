/*
 * MarvinCapture FX2 firmware - build switches (override with -D on the command line).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FX2FW_CONFIG_H
#define FX2FW_CONFIG_H

#define FW_VERSION_MAJOR 0
#define FW_VERSION_MINOR 5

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

/* IFCLK: there is no compile-time default any more. IFCONFIG is inherited
 * (vendor 0xA3, 30 MHz) and never written at start-up or on alt changes: it is
 * the FW3226's PCI clock (max 33 MHz) and the running FPGA image was built for
 * it. The host picks the IFCLK per FPGA image at FPGA_BEGIN time
 * (FX2FW_FPGA_SET_IFCLK) or with the IFCLK op while the FPGA is unconfigured.
 * docs/handoff/fx2-own-firmware.md sections 5 and 7. */
#ifdef IFCLK_DEFAULT
#error "IFCLK_DEFAULT was removed: IFCLK is inherited; the host switches it at FPGA load"
#endif

/* FIFOPINPOLAR in alt 0 (and so at start-up): the vendor's streaming value
 * 0x3F (alts 2/3; alt 1 0x3D): SLOE/SLRD/SLWR/PKTEND/EF/FF active-high, so
 * SLOE low = FX2 does not drive FD. The vendor never wrote it in alt 0. */
#ifndef FIFOPINPOLAR_IDLE
#define FIFOPINPOLAR_IDLE 0x3F
#endif

/* 1: write I2CTL = 400 kHz at start (default, both boards: SAA7113 / ADV717x
 * are 400 kHz parts, the FPGA slave is proven at 400 kHz on the 500 / 700, whose
 * boot loader sets it anyway). 0: keep the inherited rate (the Deluxe vendor
 * firmware never writes I2CTL: 100 kHz). The host changes it with I2C_SPEED.
 * Deluxe: the ID EEPROM read (i2c.c) is always done at 100 kHz and I2CTL is put
 * back afterwards. */
#ifndef I2C_START_400K
#define I2C_START_400K 1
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
