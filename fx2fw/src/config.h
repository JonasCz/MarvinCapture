/*
 * MarvinCapture FX2 firmware - build switches (override with -D on the command line).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FX2FW_CONFIG_H
#define FX2FW_CONFIG_H

#define FW_VERSION_MAJOR 0
#define FW_VERSION_MINOR 9

/* VARIANT_FULL = 1: ports, I2C, FPGA loader, IFCLK.  0 = "minimal"
 * (docs/reference/fx2-firmware.md#variants): descriptors + EP0 + EP1 PROBE/ECHO/INFO only, ports and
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
 * docs/reference/fx2-firmware.md#ep1-protocol, #start-up-and-takeover. */
#ifdef IFCLK_DEFAULT
#error "IFCLK_DEFAULT was removed: IFCLK is inherited; the host switches it at FPGA load"
#endif

/* FIFOPINPOLAR in alt 0 (and so at start-up): the vendor's streaming value
 * 0x3F (alts 2/3; alt 1 0x3D): SLOE/SLRD/SLWR/PKTEND/EF/FF active-high, so
 * SLOE low = FX2 does not drive FD. The vendor never wrote it in alt 0. */
#ifndef FIFOPINPOLAR_IDLE
#define FIFOPINPOLAR_IDLE 0x3F
#endif

/* 1: write I2CTL = 400 kHz at start. 0: keep the inherited rate.
 * fw 0.7: 1 on every board. The 500/510/700/710 boot loader sets 400 kHz anyway; SAA7113,
 * ADV717x and the FPGA slave are 400 kHz parts. The Deluxe's ID EEPROM is an ST M24C01-W
 * (400 kHz at VCC 2.5-5.5 V); the owner measured VCC 3.3 V and 2.7 kOhm pull-ups on the board
 * (2026-12-19), so a high is 3.3 V >= VIH 2.31 V and tR = 0.8473 * 2.7 kOhm * C stays under
 * 300 ns up to ~130 pF (docs/reference/fx2-firmware.md#i2c-speed). The host sets each model's speed with
 * I2C_SPEED right after the takeover anyway (marvin_hw_bringup_i2c_khz, settings override
 * [USB] deluxe_i2c_khz=100). Build with -DI2C_START_400K=0 for the inherited rate. */
#ifndef I2C_START_400K
#define I2C_START_400K 1
#endif

/* Deluxe: 1 = the ID EEPROM read (i2c.c) always runs at 100 kHz and ep1.c puts I2CTL back
 * afterwards (fw 0.5 / 0.6). 0 (fw 0.7 default) = it runs at the current I2CTL like every other
 * transfer: the EEPROM is a 400 kHz part on a 3.3 V bus (section 21 of docs/reference/fx2-firmware.md).
 * Build with -DI2C_EE_100K=1 to get the exception back (deluxe-full ~22 bytes larger). */
#ifndef I2C_EE_100K
#define I2C_EE_100K 0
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
