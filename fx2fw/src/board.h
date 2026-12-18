/*
 * MarvinCapture FX2 firmware - board port maps (BOARD switch).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Pure macros: included by the 8051 sources AND by the host-side unit tests
 * (tests/test_policy.c), so nothing here may use sdcc keywords.
 *
 * Sources: docs/handoff/fx2-vendor-firmware.md sections 8-9 (500/510/700/710,
 * QFN56) and docs/handoff/fx2-deluxe-firmware.md section 9 (MovieBox Deluxe,
 * 100-pin). (guess) marks roles not measured.
 */
#ifndef FX2FW_BOARD_H
#define FX2FW_BOARD_H

#define BOARD_MARVIN56 0   /* 500 / 510 / 700 / 710: QFN56 FX2LP, EEPROM-booted, takeover */
#define BOARD_DELUXE   1   /* MovieBox Deluxe 0206: 100-pin FX2, RAM-loaded, re-enumerates */

#ifndef BOARD
#define BOARD BOARD_MARVIN56
#endif

/* Port ids used by the EP1 PORT_READ/PORT_WRITE ops (fx2fw_proto.h). */
#define PORT_IOA 0
#define PORT_IOD 1
#define PORT_OEA 2
#define PORT_OED 3
#define PORT_IOE 4   /* Deluxe only (read) */
#define PORT_OEE 5   /* Deluxe only (read) */
#define PORT_IOC 6   /* Deluxe only (read) */
#define PORT_COUNT 7

#if BOARD == BOARD_MARVIN56
#define BOARD_NAME_ID           0
#define BOARD_TAKEOVER          1    /* loaded under the running vendor firmware, no re-enumeration */
#define BOARD_RENUMERATE        0
#define BOARD_COLD_INIT         0    /* ports inherited, never initialised by us */
#define BOARD_PWR_SENSE         0
#define BOARD_HAS_PWR_PIN       0    /* no external-power sense: reported as n/a */
/* Build-time descriptor patch (the host patches 0x006A/0x006B/0x0083/0x0084 per model anyway). */
#define BOARD_DEFAULT_PID       0x0212
#define BOARD_HS_ATTR           0x80
#define BOARD_HS_POWER          0xC8

/* FPGA passive-serial pins (fx2-vendor-firmware.md section 8): PD6 nCONFIG,
 * PD7 nSTATUS (in), PA0 CONF_DONE (in), PD4 DCLK, PD5 DATA0 (bit-bang). */
#define FPGA_LOADER_UART1       0
/* Single-bit writes (TRM 13.2/15: "writing a register bit writes the port
 * latch"); whole-byte IOD writes go through the shadow (ports.c), which keeps
 * PD4/PD5 in step here and always writes PD6 = 1 (BOARD_IOD_FORCE). */
#define FPGA_OE_SETUP()         do { PD4 = 0; PD5 = 0; sh_iod &= (uint8_t)~0x30; OED |= 0x30; } while (0)
#define FPGA_NCONFIG_LOW()      do { PD6 = 0; OED |= 0x40; } while (0)
#define FPGA_NCONFIG_HIGH()     do { PD6 = 1; OED |= 0x40; } while (0)
#define FPGA_NSTATUS()          (PD7)
#define FPGA_CONF_DONE()        (PA0)

/* Port write policy (EP1 PORT_WRITE / LINE). A bit may be changed by the host
 * only if it is set here. Everything else is refused, nothing is written.
 *  IOA: PA3 (FPGA I2C-block reset). PA1 (front LED through a transistor,
 *       measured on the 700) is not host-writable since protocol 1.2: the LED
 *       engine (led.c) owns it on the 700/510/710 and it is never driven on
 *       the 500 (no LED there; the net is unknown). PA0 = CONF_DONE input;
 *       PA2/PA4-PA7 = slave-FIFO pins (SLOE, FIFOADR, PKTEND, FLAGD).
 *  IOD: PD0 SAA7113 CE, PD1 0x54 reset, PD2 FW3226 PRST#, PD3 codec reset.
 *       PD4/PD5/PD6 belong to the FPGA loader; PD6 = nCONFIG is never driven LOW
 *       here (only FPGA_BEGIN pulses it; whole-byte writes force it to 1); PD7 = nSTATUS input.
 *  OEA/OED: the same output bits; OE of the inputs (PA0, PD7) can never be
 *       set; OE of PD4-PD6 only by the FPGA loader. */
#define POLICY_IOA_WR  0x08
#define POLICY_IOD_WR  0x0F
/* Bits forced to 1 in every whole-byte IOD write (shadow, ports.c): PD6 =
 * nCONFIG, so a misread pin (TRM 13.2: IOx reads return pin levels) can never
 * re-latch it low. fpga_begin drives it low, with a single-bit write; a
 * takeover inside the vendor's own nCONFIG-low window (`0c 01` .. op 05) is
 * ended by the first whole-byte IOD write, which releases it (ports.c). */
#define BOARD_IOD_FORCE 0x40
#define POLICY_OEA_WR  0x08
#define POLICY_OED_WR  0x0F
#define POLICY_IOE_WR  0x00
#define POLICY_OEE_WR  0x00
#define POLICY_IOC_WR  0x00

/* Named lines for EP1 LINE: port id and bit. */
#define LINE_SAA_CE_PORT    PORT_IOD
#define LINE_SAA_CE_BIT     0x01
#define LINE_ENC_RST_PORT   PORT_IOD
#define LINE_ENC_RST_BIT    0x02
#define LINE_PRST_PORT      PORT_IOD
#define LINE_PRST_BIT       0x04
#define LINE_CODEC_RST_PORT PORT_IOD
#define LINE_CODEC_RST_BIT  0x08
#define LINE_FPGA_BLK_PORT  PORT_IOA
#define LINE_FPGA_BLK_BIT   0x08
#define LINE_AUX_PORT       0xFF     /* 1.2: PA1 belongs to the LED engine (700/510/710) */
#define LINE_AUX_BIT        0x00

/* Front LED on PA1 through a transistor (board-unknowns.md, 700). Active LOW:
 * the vendor drives PA1 = 0 while running ("LED on solid", after `0c 01`) and 1
 * after `0c 00` / at boot (guess from those states, not measured). Board
 * families (owner 2026-12-18): 500; 700; 510 / 710 (the 510 is a 710 without
 * the video-out parts). 700, 510 and 710 have the LED, the 500 has none. They
 * share this image, so led.c starts only when the RAM descriptor's idProduct
 * (patched by the host per unit) is 0x0212, 0x0223 or 0x0224; on the 500
 * (0x0213) PA1 is never written. Never touches OEA (the vendor leaves PA1 an
 * output). */
#define BOARD_HAS_LED           1
#define LED_ACTIVE_LOW          1
#define LED_PID_HI              0x02
#define LED_PID_A               0x12   /* 700-USB */
#define LED_PID_B               0x23   /* 510-USB */
#define LED_PID_C               0x24   /* 710-USB */

#elif BOARD == BOARD_DELUXE
#define BOARD_NAME_ID           1
#define BOARD_TAKEOVER          0
#define BOARD_RENUMERATE        1    /* blank FX2 boots from the C0 EEPROM: we DISCON/RENUM */
#define BOARD_COLD_INIT         1    /* we own the port set-up, as the vendor TD_Init does */
/* PC6 low -> DISCON, as the vendor image does. PC6 (pin 63) is the USB 5 V
 * (VBUS) rail through a resistor divider (owner measured 2026-12-18): the
 * standard VBUS sense of a self-powered device (no D+ pull-up without VBUS).
 * -DDELUXE_PWR_SENSE=0 turns the disconnect off (the PROBE flag stays). */
#ifndef DELUXE_PWR_SENSE
#define DELUXE_PWR_SENSE 1
#endif
#define BOARD_PWR_SENSE         DELUXE_PWR_SENSE
#define BOARD_HAS_PWR_PIN       1    /* PC6 VBUS sense, reported in PROBE flags even with DELUXE_PWR_SENSE=0 */
#define BOARD_DEFAULT_PID       0x0206
#define BOARD_HS_ATTR           0xC0 /* self-powered */
#define BOARD_HS_POWER          0x00

#define BOARD_PORTACFG          0x80 /* PA7 = FLAGD */
#define BOARD_PORTCCFG          0x00
#define BOARD_PORTECFG          0x18 /* PE4 = RXD1OUT (DATA0), PE3 = RXD0OUT (unused, vendor copy) */
#define BOARD_OEA               0x88 /* PA7, PA3 */
#define BOARD_OEC               0x00 /* PC6 power-sense input */
#define BOARD_OED               0xFF
#define BOARD_OEE               0x20 /* PE5 = nCONFIG; PE6/PE7 inputs */
#define BOARD_IFCONFIG_BOOT     0xA3
/* Port latches the cold init writes (whole bytes, so the shadows are exact):
 * IOD first 0x00 (PD0/PD1 held as the vendor's PD0 = PD1 = 0, and PD2 =
 * PRST# held across the IFCONFIG write), after the OE set-up 0x6B = the
 * vendor's first TD_Poll pass (PD0 = PD1 = 1, PD2 = 0, PD3 = 1, PD4 = 0,
 * PD5 = PD6 = 1, PD7 = 0); IOA 0x08 = PA3 high (FPGA I2C block held), the
 * other PA bits are inputs / FLAGD. fx2-deluxe-firmware.md section 3. */
#define BOARD_IOD_PRE           0x00
#define BOARD_IOD_INIT          0x6B
#define BOARD_IOA_INIT          0x08

/* FPGA: nCONFIG PE5, DCLK TXD1 + DATA0 PE4/RXD1OUT via UART1 mode 0
 * (LSB first, CLKOUT/4), nSTATUS PE7 (guess), CONF_DONE PE6 (guess). */
#define FPGA_LOADER_UART1       1
#define FPGA_OE_SETUP()         do { } while (0)
/* IOE is written only from its shadow (ports.c ports_ioe), and bit 5 of the
 * shadow is changed only here (cold init: 0 = held). */
#define FPGA_NCONFIG_LOW()      do { ports_ioe((uint8_t)(sh_ioe & (uint8_t)~0x20)); OEE |= 0x20; } while (0)
#define FPGA_NCONFIG_HIGH()     do { ports_ioe((uint8_t)(sh_ioe | 0x20)); OEE |= 0x20; } while (0)
#define FPGA_NSTATUS()          ((IOE & 0x80) != 0)
#define FPGA_CONF_DONE()        ((IOE & 0x40) != 0)
#define PWR_SENSE()             ((IOC & 0x40) != 0)

/* PD4-PD7 are unknown "mode lines" on this board (not FPGA config pins), so
 * the host may drive the whole of IOD; OE stays as the vendor set it (0xFF).
 * PA1 is not an output here (OEA = 0x88). Port E belongs to the loader. */
#define POLICY_IOA_WR  0x08
#define POLICY_IOD_WR  0xFF
#define BOARD_IOD_FORCE 0x00 /* PD6 is a mode line here; nCONFIG is PE5 (IOE shadow) */
#define POLICY_OEA_WR  0x08
#define POLICY_OED_WR  0x00
#define POLICY_IOE_WR  0x00
#define POLICY_OEE_WR  0x00
#define POLICY_IOC_WR  0x00

/* Vendor per-alt pattern of the unknown mode lines (fx2-deluxe-firmware.md
 * section 5): PD5 = (alt <= 1), PD6 = (alt != 1), PD4 = 0. Roles unknown
 * (guess: LEDs / DV-analog select). Kept so the board behaves as with the
 * vendor image; switch off with -DDELUXE_ALT_LINES=0. */
#ifndef DELUXE_ALT_LINES
#define DELUXE_ALT_LINES 1
#endif

#define LINE_SAA_CE_PORT    PORT_IOD
#define LINE_SAA_CE_BIT     0x01
#define LINE_ENC_RST_PORT   PORT_IOD
#define LINE_ENC_RST_BIT    0x02
#define LINE_PRST_PORT      PORT_IOD
#define LINE_PRST_BIT       0x04
#define LINE_CODEC_RST_PORT PORT_IOD
#define LINE_CODEC_RST_BIT  0x08
#define LINE_FPGA_BLK_PORT  PORT_IOA
#define LINE_FPGA_BLK_BIT   0x08
#define LINE_AUX_PORT       0xFF     /* no PA1 output on the Deluxe */
#define LINE_AUX_BIT        0x00

/* The Deluxe's LED hangs on a power rail, not on the FX2 (owner checked
 * 2026-12-18): no LED engine on this board. FX2 pin 79 (WAKEUP) goes somewhere
 * unknown: we never enable WAKEUP-pin wake-up (WAKEUPCS is never written, the
 * CPU never suspends). */
#define BOARD_HAS_LED           0

#else
#error "unknown BOARD"
#endif

/* LED engine built: boards with an LED, full variant (the minimal image
 * writes no port at all). The host unit test (no VARIANT_FULL) counts as full. */
#ifndef LED_ENGINE
#if BOARD_HAS_LED && (!defined(VARIANT_FULL) || VARIANT_FULL)
#define LED_ENGINE 1
#else
#define LED_ENGINE 0
#endif
#endif

#endif
