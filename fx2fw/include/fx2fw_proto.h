/*
 * MarvinCapture FX2 firmware - EP1 command protocol (shared by firmware and host).
 * Copyright (C) 2026 Jonas Cz.  SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Plain C, no compiler extensions: the host core may include this file.
 * Full specification: docs/reference/fx2-firmware.md#ep1-protocol.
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
#define FX2FW_PROTO_MINOR 5 /* 1.1: FPGA_BEGIN IFCLK flags, FEAT_IFCLK_AT_LOAD, IFCLK interlocks;
                            * 1.2: LED op, FEAT_LED, PA1 (LINE_AUX) no longer host-writable;
                            * 1.3: LED op removed (PA1 is the FPGA/analog power enable, not an
                            *      LED), POWER op, FEAT_POWER, PROBE power byte (24 bytes);
                            * 1.4: FPGA_STAMP op (full build; no feature bit is left: proto >= 1.4);
                            * 1.5: AUDIO op (500/510/700/710 full build: proto >= 1.5), 0x71 packets on EP1 IN */
#define FX2FW_MAX_PKT     64

/* ---- opcodes ---- */
#define FX2FW_OP_PROBE       0xF8 /* both variants */
#define FX2FW_OP_ECHO        0x47 /* both variants */
#define FX2FW_OP_INFO        0x45 /* both variants: host info block */
#define FX2FW_OP_POWER       0x48 /* 1.3: FPGA/analog power (500/510/700/710 full; else NOT_BUILT) */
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
#define FX2FW_OP_FPGA_STAMP  0x65 /* 1.4: the host's stamp of the running image */

#define FX2FW_OP_AUDIO       0x70 /* 1.5: audio packets FPGA -> ring -> EP1 IN (Deluxe: NOT_BUILT) */

/* ---- AUDIO op (1.5): [70] [tag] [arg] ----
 * ON (alt 3 and FPGA power on, else STATE): ring emptied, PA7 becomes the request line to the FPGA (it is FLAGD
 * otherwise) and EP1 IN carries 64-byte audio packets of the acap / araw image between the replies. Their
 * first byte is FX2FW_AUDIO_MARK, which is never the op of a reply. OFF, any SET_INTERFACE /
 * SET_CONFIGURATION and a bus reset end it. Reply data (OK): [0] on, [1] packets in the ring now,
 * [2] the most since the last AUDIO op -> reply length 3 + 3 = 6. */
#define FX2FW_AUDIO_OFF    0
#define FX2FW_AUDIO_ON     1
#define FX2FW_AUDIO_STATUS 2
#define FX2FW_AUDIO_REPLY_LEN 6
#define FX2FW_AUDIO_MARK   0x71 /* first byte of an audio packet: never use it as an op */
#define FX2FW_AUDIO_RING   116  /* packets the ring holds */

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
 * [17] I2CTL, [18] CPUCS, [19] REVID,
 * 1.3: [20] power state (FX2FW_PWR_*, both variants: read from OEA / the IOA latch)
 *   -> reply length 3 + 21 = 24 */
#define FX2FW_PROBE_LEN 24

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
/* 0x20: FEAT_LED in 1.2 (removed in 1.3, never reused) */
#define FX2FW_FEAT_POWER 0x40 /* 1.3: POWER op (PA1 power enable: 500/510/700/710, full build) */
/* fw 0.6 (full build): alt 3 sets EPxFIFOCFG.ZEROLENIN on EP2 / EP6 (0x4C), so the dv image's PKTEND on an
 * empty buffer goes out as a zero-length packet. The host reads DV in transfers larger than 512 B only
 * with this bit (marvin_hw_mode_usbq_fw). Minimal build: the same alt 3 value, bit not
 * advertised (no FPGA, no DV path). */
#define FX2FW_FEAT_ZEROLENIN 0x80

/* ---- LINE op line ids (board.h maps them to pins) ---- */
#define FX2FW_LINE_SAA_CE    0 /* PD0, SAA7113 CE, low = held */
#define FX2FW_LINE_ENC_RST   1 /* PD1, 0x54 chip reset, low = held */
#define FX2FW_LINE_PRST      2 /* PD2, FW32x PCI PRST#, low = held, high = released */
#define FX2FW_LINE_CODEC_RST 3 /* PD3, codec reset, low = held */
#define FX2FW_LINE_FPGA_BLK  4 /* PA3, FPGA I2C-block reset, HIGH = held */
#define FX2FW_LINE_AUX       5 /* PA1. Absent on both boards since 1.2 (BAD_ARG): on the
                              * 500/510/700/710 it is the FPGA/analog power enable (POWER op only) */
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

/* ---- FPGA_STAMP op (1.4, the 500/510/700/710 full build; Deluxe: NOT_BUILT, no code space): [65] [tag] (read) or [65] [tag] [16 bytes] (set) ----
 * A host-owned 16-byte stamp of the image the FPGA runs (the host: the first 16 bytes of the
 * .rbf's SHA-256), so a later session can keep the image instead of loading it again. The
 * firmware clears it whenever the FPGA may be reconfigured or unpowered: FPGA_BEGIN (before
 * nCONFIG goes low) and POWER UP / DOWN; RAM starts with none. Set is accepted only while no load
 * is active and CONF_DONE is high (else STATE, nothing changed). Reply data (read and set):
 * [0] 1 = valid (a stamp is set, CONF_DONE high, no load active), else 0; [1..16] the last stamp
 * set (meaningful only when valid) -> reply length 3 + 17 = 20 (also with BAD_LEN / STATE). */
#define FX2FW_STAMP_LEN       16
#define FX2FW_STAMP_REPLY_LEN 20

/* ---- POWER op (1.3): [48] [tag] [action], 3 bytes ----
 * PA1 = the FPGA / analog power enable, active LOW (700 and 500 measured 2026-12-18,
 * the 510 works; the 710, the 510's PCB, untested). Reply data (every status that reaches the op):
 * [0] power state FX2FW_PWR_*, [1] IOA latch (shadow), [2] OEA, [3] IOD latch
 * (shadow), [4] OED  -> reply length 3 + 5 = 8.
 * UP   = the vendor `0c 01` (docs/reference/fx2-firmware.md#fpga-and-analog-power-pa1): PD0-PD6 latched
 *        low (PRST#, SAA CE, encoder and codec resets held, nCONFIG low, DCLK /
 *        DATA0 low), PA3 high and driven, OED = 0x7F, then PA1 = 0, POWER_SETTLE_MS
 *        (250 ms; the reply comes after it), then PD0 / PD1 released. nCONFIG stays
 *        low until FPGA_BEGIN; PA3 stays high (LINE fpga-blk low releases it).
 *        IFCONFIG untouched (FPGA_BEGIN sets the image's IFCLK). Already on: OK,
 *        nothing changed.
 * DOWN = the vendor `0c 00`: PD0-PD6 low (PRST# held, FPGA unconfigured), PA3
 *        high, IFCONFIG 0xDF (IFCLK not driven out), OED = 0, OEA PA3/PA7 off,
 *        then PA1 = 1. Already off: OK, nothing changed.
 * STATUS = change nothing.
 * UP / DOWN answer STATE outside alt 0 (streaming) or while an FPGA load is
 * active. While the power is not on, LINE, PORT_WRITE, IFCLK and FPGA_BEGIN
 * answer STATE (nothing is driven into the unpowered chips; pol_needs_power).
 * The takeover never changes PA1: the state is read from OEA and the latch. */
#define FX2FW_PWR_DOWN    0
#define FX2FW_PWR_UP      1
#define FX2FW_PWR_STATUS  2
#define FX2FW_POWER_REPLY_LEN 8
/* power states (PROBE data[20], POWER reply data[0]) */
#define FX2FW_PWR_OFF     0    /* PA1 driven high */
#define FX2FW_PWR_ON      1    /* PA1 driven low */
#define FX2FW_PWR_UNKNOWN 2    /* PA1 not driven (OEA bit 1 clear): never seen with the vendor */
#define FX2FW_PWR_NA      0xFF /* no power enable on this board (Deluxe) */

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
