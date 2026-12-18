/*
 * MarvinCapture FX2 firmware - EP1 command protocol (shared by firmware and host).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Plain C, no compiler extensions: the host core may include this file.
 * Full specification: docs/handoff/fx2-own-firmware.md section 5.
 *
 * Transport: EP1 OUT (0x01) carries one request per bulk packet, EP1 IN (0x81)
 * one reply per request. Both <= 64 bytes. Every request gets exactly one reply.
 *
 *   request : [op] [tag] [args ...]
 *   reply   : [op] [tag] [status] [data ...]
 *
 * tag is chosen by the host and echoed, so a stale reply (e.g. one left armed
 * in EP1 IN by the vendor firmware before the takeover) can be told apart.
 * A request shorter than 2 bytes is answered with op = the received op (or 0),
 * tag 0, status FX2FW_ST_BAD_LEN.
 *
 * Opcodes deliberately avoid the vendor firmware's (01-09, 0c, 80, 81, e0) so a
 * command sent to the wrong firmware is ignored by it (the vendor answers
 * unknown opcodes with nothing). The probe shares 0xF8 with the vendor's
 * version op on purpose: the vendor answers `f8 65` (700/500) or `f8 6f`
 * (Deluxe), 2 bytes; we answer >= 7 bytes with the magic "MCFW".
 */
#ifndef FX2FW_PROTO_H
#define FX2FW_PROTO_H

#define FX2FW_PROTO_MAJOR 1
#define FX2FW_PROTO_MINOR 2 /* 1.1: FPGA_BEGIN IFCLK flags, FEAT_IFCLK_AT_LOAD, IFCLK interlocks;
                            * 1.2: LED op, FEAT_LED, PA1 (LINE_AUX) no longer host-writable */
#define FX2FW_MAX_PKT     64

/* ---- opcodes ---- */
#define FX2FW_OP_PROBE       0xF8 /* both variants */
#define FX2FW_OP_ECHO        0x47 /* both variants */
#define FX2FW_OP_INFO        0x45 /* both variants: host info block */
#define FX2FW_OP_LED         0x46 /* 1.2: LED pattern engine (700/510/710 full; else NOT_BUILT) */
#define FX2FW_OP_PORT_READ   0x40
#define FX2FW_OP_PORT_WRITE  0x41
#define FX2FW_OP_LINE        0x42
#define FX2FW_OP_IFCLK       0x43
#define FX2FW_OP_FIFO_RESET  0x44
#define FX2FW_OP_I2C_WRITE   0x50
#define FX2FW_OP_I2C_READ    0x51
#define FX2FW_OP_I2C_SPEED   0x52
#define FX2FW_OP_FPGA_BEGIN  0x60
#define FX2FW_OP_FPGA_DATA   0x61
#define FX2FW_OP_FPGA_END    0x62
#define FX2FW_OP_FPGA_STATUS 0x63
#define FX2FW_OP_FPGA_ABORT  0x64

/* ---- status byte ---- */
#define FX2FW_ST_OK          0x00
#define FX2FW_ST_UNKNOWN_OP  0x01
#define FX2FW_ST_BAD_LEN     0x02
#define FX2FW_ST_BAD_ARG     0x03
#define FX2FW_ST_REFUSED     0x04 /* safety policy: nothing was changed (also: an IFCLK
                                    * change while PRST# is not held, PRST# release at 48 MHz) */
#define FX2FW_ST_NACK        0x05 /* I2C: address or data byte not acknowledged */
#define FX2FW_ST_BUS         0x06 /* I2C: bus error / timeout */
#define FX2FW_ST_STATE       0x07 /* wrong state (e.g. no FPGA load active) */
#define FX2FW_ST_TIMEOUT     0x08 /* FPGA: nSTATUS did not go high */
#define FX2FW_ST_NOT_BUILT   0x09 /* op exists but not in this variant (minimal) */
#define FX2FW_ST_FPGA_FAIL   0x0A /* FPGA: CONF_DONE low after the data */

/* ---- probe reply data (after the 3-byte header) ---- */
#define FX2FW_PROBE_MAGIC0 'M'
#define FX2FW_PROBE_MAGIC1 'C'
#define FX2FW_PROBE_MAGIC2 'F'
#define FX2FW_PROBE_MAGIC3 'W'
/* data[0..3] magic, [4] proto major, [5] proto minor, [6] fw major, [7] fw minor,
 * [8] variant, [9] board, [10] usb flags (FX2FW_USBF_*: bit0 high speed, bit1 configured,
 * 1.1: bit2 VBUS sense present (Deluxe PC6), bit3 VBUS present),
 * [11] configuration, [12] alt setting, [13] alt mask (bit n = alt n allowed),
 * [14] feature bits (FX2FW_FEAT_*), [15] FPGA loader state, [16] IFCONFIG,
 * [17] I2CTL, [18] CPUCS, [19] REVID  -> reply length 3 + 20 = 23 */
#define FX2FW_PROBE_LEN 23

/* usb flags byte (probe data[10]) */
#define FX2FW_USBF_HIGH_SPEED 0x01
#define FX2FW_USBF_CONFIGURED 0x02
#define FX2FW_USBF_PWR_SENSE  0x04 /* 1.1: board has a VBUS sense (Deluxe PC6); 0 on the 500/700 = n/a */
#define FX2FW_USBF_VBUS       0x08 /* 1.2 name (1.1: EXT_POWER, same bit): PC6 high = USB 5 V present
                                    * (owner measured 2026-12-18: PC6 = VBUS through a divider, not the
                                    * power brick). Informational; only set with PWR_SENSE */

#define FX2FW_VARIANT_MINIMAL 0
#define FX2FW_VARIANT_FULL    1

#define FX2FW_FEAT_PORTS 0x01
#define FX2FW_FEAT_I2C   0x02
#define FX2FW_FEAT_FPGA  0x04
#define FX2FW_FEAT_IFCLK 0x08
#define FX2FW_FEAT_IFCLK_AT_LOAD 0x10 /* 1.1: FPGA_BEGIN takes FX2FW_FPGA_SET_IFCLK */
#define FX2FW_FEAT_LED   0x20 /* 1.2: the LED engine runs on this unit (700/510/710 PID, full build) */

/* ---- LINE op line ids (board.h maps them to pins) ---- */
#define FX2FW_LINE_SAA_CE    0 /* PD0, SAA7113 CE, low = held */
#define FX2FW_LINE_ENC_RST   1 /* PD1, 0x54 chip reset, low = held */
#define FX2FW_LINE_PRST      2 /* PD2, FW32x PCI PRST#, low = held, high = released */
#define FX2FW_LINE_CODEC_RST 3 /* PD3, codec reset, low = held */
#define FX2FW_LINE_FPGA_BLK  4 /* PA3, FPGA I2C-block reset, HIGH = held */
#define FX2FW_LINE_AUX       5 /* PA1 (LED). 1.2: absent on both boards (BAD_ARG): the LED engine
                              * owns PA1 on the 700/510/710, the 500's PA1 is never driven */
#define FX2FW_LINE_COUNT     6
#define FX2FW_LEVEL_LOW   0
#define FX2FW_LEVEL_HIGH  1
#define FX2FW_LEVEL_FLOAT 2    /* output disabled */

/* ---- IFCLK op selector ----
 * IFCONFIG is never written at start-up or on alt changes (the inherited value
 * stays, vendor 0xA3 = 30 MHz). It changes only (a) with the IFCLK op, accepted
 * only while the FPGA is unconfigured (CONF_DONE low) and no load is active, or
 * (b) inside FPGA_BEGIN with FX2FW_FPGA_SET_IFCLK, while nCONFIG is low.
 * IFCLK is also the FW3226's PCI clock (max 33 MHz): any IFCONFIG change
 * (fw 0.2: not only to 48 MHz) is refused (REFUSED) unless PRST# (PD2) is
 * driven low and was written by us since the takeover, and while IFCLK is
 * driven out at 48 MHz (IFCONFIG & 0xE0 == 0xE0; the vendor boot value 0xDF
 * is not) a LINE / PORT_WRITE that would release PRST# is refused.
 * FPGA_BEGIN without FX2FW_FPGA_SET_IFCLK answers STATE while IFCLK is not
 * driven out (the image would get no clock): the host always sends it. */
#define FX2FW_IFCLK_48MHZ  0x01 /* else 30 MHz */
#define FX2FW_IFCLK_INVERT 0x02 /* IFCLKPOL */
#define FX2FW_IFCLK_VALID  0x03

/* ---- FPGA_BEGIN flags ---- */
#define FX2FW_FPGA_SRC_EP2   0x01 /* also take data from EP2 OUT (high speed only) */
#define FX2FW_FPGA_SET_IFCLK 0x02 /* 1.1: switch IFCLK while nCONFIG is low ... */
#define FX2FW_FPGA_IFCLK_SHIFT 2  /* ... to the selector in bits 3:2 (FX2FW_IFCLK_* << 2) */
#define FX2FW_FPGA_FLAGS_VALID 0x0F
/* FPGA_BEGIN is accepted in alt 0 only (else STATE). */

/* ---- FPGA loader states ---- */
#define FX2FW_FPGA_IDLE   0
#define FX2FW_FPGA_ACTIVE 1
#define FX2FW_FPGA_ERROR  2

/* ---- LED op (1.2): [46] [tag] [kind] [flags] [repeat] [data ...], 5..64 bytes ----
 * kind AUTO: drop the host pattern (the firmware's own states show); BUILTIN:
 * data[0] = pattern id (< FX2FW_LED_HOST_IDS); RAW: data = 1..29 steps of 2
 * bytes (level, ctl), no step may have ctl == 0; STATUS: change nothing.
 * flags: FX2FW_LED_F_DIPS = brief dark dip on streaming-endpoint activity.
 * repeat: number of pattern loops, then back to AUTO (0 = until replaced).
 * Reply data (OK only): running pattern id (FX2FW_LED_NONE
 * right after a change: restarts at the next tick), host pattern id
 * (FX2FW_LED_NONE = none), level, state bits (FX2FW_LED_S_*).
 * NOT_BUILT: no LED engine on this unit (500, Deluxe, minimal).
 * Priority (firmware, 1 tick = 8 ms), highest first: USB suspend (dim), FPGA load failed, I2C bus error,
 * FPGA load in progress, host pattern, streaming alt (on + dips), no host
 * request for ~10 s (breathe), on.
 * Step: level = perceptual brightness 0..255 (duty = level^2 / 256); ctl:
 *   0x01..0x7F hold: jump to level, stay ctl ticks (1 tick = 8 ms);
 *   0x81..0xFF ramp: move toward level by (ctl & 0x7F) per tick from wherever the
 *              level is; the target shows for one tick, then the next step;
 *   0x80 ramp at the firmware's dynamic rate (FPGA load progress);
 *   0x00 end of table (the firmware appends it to RAW tables). */
#define FX2FW_LED_AUTO    0
#define FX2FW_LED_BUILTIN 1
#define FX2FW_LED_RAW     2
#define FX2FW_LED_STATUS  3
#define FX2FW_LED_F_DIPS  0x01
#define FX2FW_LED_MAX_STEPS 29
#define FX2FW_LED_REPLY_LEN 7 /* 3 + 4 */
/* pattern ids: 0..7 may be set by the host; the firmware's own above */
#define FX2FW_LED_OFF       0
#define FX2FW_LED_ON        1
#define FX2FW_LED_BREATHE   2  /* slow, ~4 s: idle */
#define FX2FW_LED_BLINK     3  /* 0.5 s on / off */
#define FX2FW_LED_HEARTBEAT 4  /* lub-dub, ~1 s */
#define FX2FW_LED_WARN      5  /* on with two quick dark flicks every ~0.8 s */
#define FX2FW_LED_WAVE      6  /* fast soft wave, ~0.8 s */
#define FX2FW_LED_DIM       7  /* very dim steady glow (USB suspend) */
#define FX2FW_LED_HOST_IDS  8
#define FX2FW_LED_LOAD      8  /* firmware: FPGA load, pulse rate follows progress */
#define FX2FW_LED_ERR_FPGA  9  /* firmware: 3 fast blinks, pause */
#define FX2FW_LED_ERR_I2C   10 /* firmware: 2 fast blinks, pause */
/* 11 reserved (identify, owner 2026-12-18: later) */
#define FX2FW_LED_RAWID     15 /* the host's RAW table */
#define FX2FW_LED_NONE      0xFF
#define FX2FW_LED_S_SUSPEND 0x01 /* no SOF for >= 3 ticks */
#define FX2FW_LED_S_I2C_ERR 0x02 /* last I2C op ended BUS */
#define FX2FW_LED_S_ACTIVE  0x04 /* streaming-endpoint activity in the last tick */

/* ---- host info block (image address FX2FW_INFO_ADDR, FX2FW_INFO_LEN bytes) ----
 * The host may patch it in the image before the load; the firmware never
 * writes it and returns it with FX2FW_OP_INFO. */
#define FX2FW_INFO_ADDR   0x01B0
#define FX2FW_INFO_LEN    32
#define FX2FW_INFO_MAGIC  "MCIB"
#define FX2FW_INFO_OFF_VERSION 4 /* 1 */
#define FX2FW_INFO_OFF_FLAGS   5 /* bit0: CONFIG/ALT below are valid */
#define FX2FW_INFO_OFF_CONFIG  6 /* configuration the device is in at load time */
#define FX2FW_INFO_OFF_ALT     7 /* alt setting the device is in at load time */
#define FX2FW_INFO_OFF_GUID    8 /* 8 bytes, opaque to the firmware (host stash) */
#define FX2FW_INFO_OFF_PID     16 /* 2 bytes LE, informational */
#define FX2FW_INFO_FLAG_STATE  0x01

/* ---- descriptor patch points (same RAM addresses as the vendor images) ---- */
#define FX2FW_DESC_ADDR      0x0060
#define FX2FW_DESC_END       0x01B0
#define FX2FW_PATCH_PID_L    0x006A
#define FX2FW_PATCH_PID_H    0x006B
#define FX2FW_PATCH_HS_ATTR  0x0083
#define FX2FW_PATCH_HS_POWER 0x0084

#endif
