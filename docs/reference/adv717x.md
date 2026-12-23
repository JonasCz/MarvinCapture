# ADV7174 / ADV7179 data sheet summary (PAL/NTSC encoder, I2C)

Source: Analog Devices data sheet "ADV7174/ADV7179 Chip Scale PAL/NTSC Video Encoder with Advanced Power
Management", Rev. D (4/2025), `docs/datasheets/adv7174_7179.pdf` (local, not in git). Page numbers below are datasheet pages. Register bit
layouts exist only as figures in the PDF; they were read from the page images (Figures 37-53).
Items marked **[derived]** are not stated in the datasheet; **[unclear]** means the datasheet is ambiguous
or self-contradictory. Naming: the datasheet uses "main/subordinate" for master/slave.

The 700-USB, 710-USB and MovieBox Deluxe carry an ADV7179 at I2C 0x54 (8-bit write address). The values
our aplay set-up writes, and why: [fpga-aplay.md](fpga-aplay.md#encoder-set-up).

## Device summary

- 8-bit CCIR-656 / 4:2:2 YCrCb in on P7-P0, byte order Cb0, Y0, Cr0, Y1, Cb1, Y2 ... sampled on the
  rising CLOCK edge. Y nominal 16-235, Cb/Cr 128 +/- 112 (1-254 accepted).
- Three 10-bit DACs (A, B, C), 2x oversampling, 32-bit DDS subcarrier. One 27 MHz TTL clock.
- Standards: NTSC-M, PAL B/D/G/H/I, PAL-N (Combination N), PAL-60, PAL-M (**ADV7174 only**).
- Outputs: CVBS+CVBS, S-video (Y/C)+CVBS, RGB (SCART / EUROSCART), YPbPr. 40-lead 6x6 LFCSP, 2.8 V or 3.3 V (VAA).
- I2C "compatible and fast I2C", SCLOCK max 400 kHz.

### ADV7174 vs ADV7179

| Item | ADV7174 | ADV7179 |
|---|---|---|
| 7-bit I2C base address | 0x6A (ALSB=0) / 0x6B (ALSB=1) | 0x2A (ALSB=0) / 0x2B (ALSB=1) |
| Macrovision 7.1 | yes (registers 0x1E-0x2F) | no |
| PAL-M | yes | no ("PAL M is available on the ADV7174 only") |
| Register map | 0x00-0x19 + Macrovision | 0x00-0x19 only |
| MR1 reset value | 0x58 | (map in Fig. 37 shows ADV7179 column without reset values; assume same as 174) **[unclear]** |
| Ordering | ADV7174KCPZ-REEL, ADV7174WBCPZ-REEL | ADV7179K/B/WB; "not recommended for new designs" |

Everything else (core registers, filters, CC/WSS/CGMS/teletext, timing) is common. MR3 bits 1:0 are a
read-only revision code.

## I2C

### Addresses (Fig. 33, 34; p. 24)
There is no MODE pin; the only address pin is **ALSB**. The 8-bit address byte (7-bit address + R/W):

| Part | ALSB | Write byte | Read byte | 7-bit |
|---|---|---|---|---|
| ADV7174 | 0 | 0xD4 | 0xD5 | 0x6A |
| ADV7174 | 1 | 0xD6 | 0xD7 | 0x6B |
| ADV7179 | 0 | 0x54 | 0x55 | 0x2A |
| ADV7179 | 1 | 0x56 | 0x57 | 0x2B |

Address bits: ADV7174 = 1 1 0 1 0 1 ALSB R/W; ADV7179 = 0 1 0 1 0 1 ALSB R/W.

### Protocol (Fig. 35, 36; pp. 24-25)
- Write: `S, ADDR+W, A, SUBADDR, A, DATA0, A, DATA1, A, ... , P`. The subaddress auto-increments after each
  data byte.
- Read: `S, ADDR+W, A, SUBADDR, A, S(repeated), ADDR+R, A, DATA0, A(M), ... , DATAn, NA(M), P`. Auto-increments;
  ends with main NACK + stop.
- Subaddress register: 8 bits, write-only; write 0 to SR7-SR6; SR5-SR0 select the register. All other
  registers are readable and writable.
- 26 subaddresses. Invalid subaddress: no ACK, part returns to idle. Auto-increment past the highest
  address: read keeps returning the last register until NACK; write is NACKed and not loaded.
- **Subcarrier frequency registers 0x09-0x0C must be written in one sequence starting at 0x09 using
  auto-increment; do not access them individually.** All others can be accessed singly.
- Issue only one start/stop (or stop+start) per SCLOCK high period; an out-of-sequence start/stop returns the
  part to idle.
- Timing: SCLOCK <= 400 kHz, high >= 0.6 us, low >= 1.3 us, start hold/setup >= 0.6 us, data setup >= 100 ns,
  stop setup >= 0.6 us (3.3 V table).
- Registers stay accessible in sleep mode.

## Register map

Reset values (Fig. 37, p. 26 and text p. 24): all registers 0x00 except MR1 = **0x58**, MR4 = **0x10**,
FSC0-3 = 0x16 / 0x7C / 0xF0 / 0x21 (code 21F07C16h, which is NTSC with a slightly wrong low byte; write 0x1E).
Reset gives NTSC, timing slave Mode 0, 8-bit, pedestal on.

| Addr | Name | Reset |
|---|---|---|
| 0x00 | Mode Register 0 (MR0) | 0x00 |
| 0x01 | Mode Register 1 (MR1) | 0x58 |
| 0x02 | Mode Register 2 (MR2) | 0x00 |
| 0x03 | Mode Register 3 (MR3) | 0x00 |
| 0x04 | Mode Register 4 (MR4) | 0x10 |
| 0x05, 0x06 | Reserved | 0x00 |
| 0x07 | Timing Register 0 (TR0) | 0x00 |
| 0x08 | Timing Register 1 (TR1) | 0x00 |
| 0x09-0x0C | Subcarrier Frequency Reg 0-3 (FSC0 = LSB at 0x09) | 0x16, 0x7C, 0xF0, 0x21 |
| 0x0D | Subcarrier Phase | 0x00 |
| 0x0E, 0x0F | Closed Captioning Extended Data (even field, line 284), byte 0 / byte 1 | 0x00 |
| 0x10, 0x11 | Closed Captioning Data (odd field, line 21), byte 0 / byte 1 | 0x00 |
| 0x12-0x15 | NTSC Pedestal Control 0-3 / PAL Teletext Control 0-3 | 0x00 |
| 0x16 | CGMS_WSS 0 | 0x00 |
| 0x17 | CGMS_WSS 1 | 0x00 |
| 0x18 | CGMS_WSS 2 | 0x00 |
| 0x19 | Teletext Request Control | 0x00 |
| 0x1A-0x1D | Reserved | 0x00 |
| 0x1E-0x2F | Macrovision registers (**ADV7174 only**, undocumented here) | 0x00 |

### MR0 (0x00) - standard and filters
| Bits | Field | Values |
|---|---|---|
| MR01:MR00 | Output standard | 00 NTSC; 01 PAL (B,D,G,H,I and N); 10 PAL (M) (ADV7174 only); 11 reserved |
| MR04:MR02 | Luma filter | 000 low-pass NTSC; 001 low-pass PAL; 010 notch NTSC; 011 notch PAL; 100 extended (SSAF); 101 CIF; 110 QCIF; 111 reserved |
| MR07:MR05 | Chroma filter | 000 1.3 MHz LP; 001 0.65 MHz LP; 010 1.0 MHz LP; 011 2.0 MHz LP; 100 reserved; 101 CIF; 110 QCIF; 111 reserved |

Luma filter choice is independent of the standard. Filter data (Tables 7, 8, 3 dB BW): luma LP NTSC 4.157 MHz,
LP PAL 4.74, notch NTSC 6.54, notch PAL 6.24, SSAF 6.217, CIF 3.0, QCIF 1.5. Chroma 1.3 -> 1.395 MHz,
0.65 -> 0.65, 1.0 -> 1.0, 2.0 -> 2.2, CIF 0.7, QCIF 0.5.

### MR1 (0x01)
| Bit | Field | Values |
|---|---|---|
| MR10 | Interlace | 0 interlaced; 1 non-interlaced |
| MR12:MR11 | Closed-caption field | 00 none; 01 odd field only; 10 even field only; 11 both |
| MR13 | DAC C power | 0 normal; 1 power-down |
| MR14 | Reserved | **write 1** |
| MR15 | DAC B power | 0 normal; 1 power-down |
| MR16 | DAC A power | 0 normal; 1 power-down |
| MR17 | Colour bars | 0 off; 1 on (100/7.5/75/7.5 NTSC, 100/0/75/0 PAL) |

Reset 0x58 = MR16=1, MR14=1, MR13=1: DAC A and DAC C are powered down, only DAC B is on.
[unclear] The power-on reset text (p. 24) says "MR13, DAC A, and MR16, DAC C" (swapped) and the RESET pin
description says all three DACs are enabled; Figure 39 and Table 13 context agree with the bit assignment
above. Always write MR1 explicitly (0x10 = all three DACs on). Power-down is only meaningful in composite
mode per Table 10 text.

### MR2 (0x02)
| Bit | Field | Values |
|---|---|---|
| MR20 | Square pixel | 0 off; 1 on (subordinate timing only; CLOCK must be 24.5454 MHz NTSC / 29.5 MHz PAL) |
| MR22:MR21 | Genlock | x0 disabled; 01 SCRESET/RTC pin = subcarrier reset input (low-to-high resets subcarrier/SCH to Field 0 at next field); 11 SCRESET/RTC pin = real-time control (RTC) input |
| MR23 | Active line duration | 0 CCIR-601: 720 pixels; 1 ITU-R BT.470: 710 (NTSC) / 702 (PAL) |
| MR24 | Chrominance | 0 enable colour; 1 disable colour (colour kill) |
| MR25 | Burst | 0 enable burst; 1 disable burst |
| MR26 | Low power mode | 0 off; 1 on (DAC current reduced 45%) |
| MR27 | Reserved | write 0 |

### MR3 (0x03)
| Bit | Field | Values |
|---|---|---|
| MR31:MR30 | Revision code | read-only |
| MR32 | VBI open | 0 VBI blanked; 1 VBI data from input passed through (partial blanking: lines without sync/equalisation pulses). Not available in subordinate Mode 0; BLANK input control has priority over it |
| MR33 | DAC A selection | 0 CVBS (SCART); 1 Y or G (EUROSCART). See Table 13 |
| MR34 | Chroma output select | 0 off; 1 puts C on DAC A in any configuration that has CVBS |
| MR35 | Teletext enable | 1 enables TTX pin data insertion |
| MR36 | TTXREQ mode | 0 continuous-high request; 1 bitwise request |
| MR37 | Input default colour | 0 colour for pixel code 0x00 is shown; 1 forces black for 0x00 data (no/disconnected input) |

### MR4 (0x04)
| Bit | Field | Values |
|---|---|---|
| MR40 | Output select | 0 composite / Y-C group; 1 RGB/YPbPr group on DAC B and C |
| MR41 | RGB/YPbPr | 0 RGB; 1 YPbPr (only relevant when MR40=1) |
| MR42 | RGB sync | 1 puts sync on all RGB outputs |
| MR43 | VSYNC_3H | 1: in subordinate mode VSYNC input may be low 3 lines NTSC / 2.5 lines PAL; in main mode outputs active-low VSYNC for the same duration |
| MR44 | Pedestal | 0 pedestal off (0 IRE); 1 7.5 IRE pedestal. "Invalid if configured in PAL mode" |
| MR45 | Active video filter | 1 filters outside active video so sync edges stay in spec regardless of luma filter |
| MR46 | Sleep mode | 1 sleep (about 200 nA; I2C stays active); 0 returns to normal. A RESET also wakes it |
| MR47 | Reserved | write 0 |

### Table 13 - DAC output matrix (MR34, MR40, MR41, MR33 -> DAC A / B / C)
| MR34 | MR40 | MR41 | MR33 | DAC A | DAC B | DAC C |
|---|---|---|---|---|---|---|
| 0 | 0 | x | 0 | CVBS | CVBS | C |
| 0 | 0 | x | 1 | Y | CVBS | C |
| 0 | 1 | 0 | 0 | CVBS | B | R |
| 0 | 1 | 0 | 1 | G | B | R |
| 0 | 1 | 1 | 0 | CVBS | Pb | Pr |
| 0 | 1 | 1 | 1 | Y | Pb | Pr |
| 1 | 0 | x | 0 | C | CVBS | C |
| 1 | 0 | x | 1 | Y | CVBS | C |
| 1 | 1 | 0 | 0 | C | B | R |
| 1 | 1 | 0 | 1 | G | B | R |
| 1 | 1 | 1 | 0 | C | Pb | Pr |
| 1 | 1 | 1 | 1 | Y | Pb | Pr |

(x = don't care; the datasheet lists MR41 0/1 identically for composite rows.)

### TR0 (0x07) - timing
| Bit | Field | Values |
|---|---|---|
| TR00 | Main/subordinate | 0 subordinate (encoder takes timing); 1 main (encoder generates timing outputs) |
| TR02:TR01 | Timing mode | 00 Mode 0; 01 Mode 1; 10 Mode 2; 11 Mode 3 |
| TR03 | BLANK input | 0 BLANK input enabled; 1 disabled (subordinate mode) |
| TR05:TR04 | Luma delay | 00 0 ns; 01 74 ns; 10 148 ns; 11 222 ns |
| TR06 | Pixel port | 0 = 8-bit; 1 forbidden (write 0) |
| TR07 | Timing reset | toggle 0 -> 1 -> 0 to reset the timing counters |

### TR1 (0x08) - main-mode timing adjust (TPCLK = pixel clock period)
| Bits | Field | Values |
|---|---|---|
| TR11:TR10 | HSYNC width (TA) | 00 1xTPCLK; 01 4x; 10 16x; 11 128x |
| TR13:TR12 | HSYNC to FIELD/VSYNC delay (TB) | 00 0xTPCLK; 01 4x; 10 8x; 11 16x |
| TR15:TR14 | Mode 1: HSYNC to FIELD rising-edge delay (TC) | x0 = TB; x1 = TB + 32 us |
| TR15:TR14 | Mode 2: VSYNC width | 00 1xTPCLK; 01 4x; 10 16x; 11 128x |
| TR17:TR16 | HSYNC to pixel data adjust | 00 0xTPCLK; 01 1x; 10 2x; 11 3x (can be used to swap Cb/Cr order); works in main and subordinate |

### 0x09-0x0C Subcarrier frequency
`FSC = round(subcarrier_cycles_per_line / 27MHz_clocks_per_line * 2^32)`. FSC0 (0x09) = bits 7:0, FSC3 (0x0C) =
bits 31:24. NTSC: 227.5/1716*2^32 = 0x21F07C1E. PAL: 4.43361875 MHz / 27 MHz * 2^32 = 0x2A098ACB. Write
all four in one auto-increment burst from 0x09. Write 0x00 to all four when using RTC genlock (MR22:MR21 = 11).

### 0x0D Subcarrier phase
FP7-FP0, 1.41 degrees per LSB; 0x00 for normal operation.

### 0x0E-0x11 Closed caption data
- 0x10 (byte 0, CCD7-0), 0x11 (byte 1, CCD15-8): odd-field data, output on line 21.
- 0x0E (CED7-0), 0x0F (CED15-8): extended data, even field, line 284.
- Each byte is 7 data bits + odd parity; the part does NOT compute the parity (host must). Run-in, start bit
  and timing are generated automatically; pixel inputs are ignored on lines 21 and 284.
- Single-buffered (one byte deep): load at least one line before (line 20 / 283), typically once per field
  from a VSYNC/field interrupt. If nothing to send, write 0x00 to both bytes ("nulling"). Control codes are
  byte pairs and must land in the same field (pad odd character counts).
- Field enable is MR12:MR11.

### 0x12-0x15 NTSC pedestal / PAL teletext line control
A 1 in a bit turns the **pedestal off** on that line (NTSC) or **teletext on** for that line (PAL).
Bit-to-line mapping from Fig. 48/49 (the datasheet does not label which address is which row; the
ordering below follows the figure order and is **[derived]**):

| Addr | NTSC pedestal (bit7..bit0) | PAL teletext (bit7..bit0) |
|---|---|---|
| 0x12 | odd fields (1/3), PCO7..PCO0 = lines 17..10 | TXO7..TXO0 = lines 14..7 |
| 0x13 | odd fields, PCO15..PCO8 = lines 25..18 | TXO15..TXO8 = lines 22..15 |
| 0x14 | even fields (2/4), PCE7..PCE0 = lines 17..10 | TXE7..TXE0 = lines 14..7 |
| 0x15 | even fields, PCE15..PCE8 = lines 25..18 | TXE15..TXE8 = lines 22..15 |

### 0x16-0x18 CGMS / WSS
C/W0 (0x16): bits 3:0 CGMS data (last four CGMS bits, C19-C16, NTSC only); bit4 CGMS CRC calc (1 = part calculates
the last six bits, 0 = CRC taken from the registers); bit5 CGMS odd-field enable; bit6 CGMS even-field enable;
bit7 WSS enable. CGMS is NTSC only, WSS is PAL only.
C/W1 (0x17): bits 5:0 shared CGMS/WSS data; bits 7:6 CGMS only. C/W2 (0x18): 8 shared CGMS/WSS bits.
Details in [VBI services](#vbi-services).

### 0x19 Teletext request control
TC07:TC04 TTXREQ rising edge position, TC03:TC00 falling edge position, each 0-15 CLOCK cycles. TC03:TC00 = 0
gives the standard window of 360 bits (PAL-WST, 6.9375 Mbit/s); larger values shorten it. Only active with MR35=1
and PAL; TTX port is a separate pin (TTX in, TTXREQ out) and is irrelevant if the FPGA does not feed it.

## Recommended register values

Data sheet Appendix 8, pp. 49-50.

All of these assume: composite output, all DACs on, BLANK input control left at TR0=0x00, burst and colour on,
colour bars off, subordinate timing Mode 0 (CCIR-656 with EAV/SAV), no CC/CGMS/WSS/teletext. Values not
listed are 0x00. `W` = write, FSC bytes go to 0x09..0x0C.

| Reg | PAL B/D/G/H/I (Tbl 24) | PAL-N (Tbl 25) | PAL-60 (Tbl 26) | NTSC-M (Tbl 27) |
|---|---|---|---|---|
| 0x00 MR0 | 0x05 | 0x05 | 0x04 | 0x00 |
| 0x01 MR1 | 0x10 | 0x10 | 0x10 | 0x10 |
| 0x02 MR2 | 0x00 | 0x00 | 0x00 | 0x00 |
| 0x03 MR3 | 0x00 | 0x00 | 0x00 | 0x00 |
| 0x04 MR4 | 0x00 | 0x00 | 0x00 | 0x10 (pedestal on) |
| 0x07 TR0 | 0x00 | 0x00 | 0x00 | 0x00 |
| 0x08 TR1 | 0x00 | 0x00 | 0x00 | 0x00 |
| 0x09-0x0C FSC0..3 | CB 8A 09 2A | CB 8A 09 2A | CB 8A 09 2A | 1E 7C F0 21 |
| 0x0D..0x19 | 0x00 | 0x00 | 0x00 | 0x00 |

Notes on the table:
- MR0 = 0x05: PAL mode (MR01:00 = 01) + PAL low-pass luma (MR04:02 = 001). NTSC 0x00 = NTSC + NTSC low-pass luma.
- PAL-60 (0x04) is MR01:00 = 00, i.e. the **NTSC (525-line) timing mode with the PAL subcarrier**, luma LP
  PAL filter, no pedestal. The datasheet gives no further PAL-60 description (nothing on V-switch/phase alternation).
  Measured 2026-12-23 (700, composite, raw samples): no burst swing and no V switch, so what comes out is
  NTSC 4.43 without setup, not PAL-60; both our decoders take it as NTSC 4.43, with the right colours.
- PAL-N: the datasheet's table is identical to PAL B/D/G/H/I (MR44 is documented as invalid in PAL mode, so no
  7.5 IRE pedestal is generated for N). Real PAL-N may expect pedestal; not addressable per this datasheet.
- **NTSC-J / no pedestal** [derived from MR44]: NTSC table with MR4 = 0x00 (waveforms for NTSC without pedestal
  are Figs. 65-68; with pedestal Figs. 61-64).
- **PAL-M (ADV7174 only)** has no table. [derived] MR0 = 0x02 (MR01:00 = 10) with NTSC low-pass luma filter
  (MR04:02 = 000), i.e. MR0 = 0x02; PAL-M is 525-line/60 Hz so the line is 1716 clocks and 227.25 subcarrier
  cycles, which makes FSC identical to NTSC: 1E 7C F0 21. Pedestal (MR4 bit 4) behaviour for PAL-M is not specified;
  verify on a scope.
- Rule of thumb from the table: line system comes from MR01:00 (NTSC/PAL-60/PAL-M = 525 lines, PAL/N = 625),
  subcarrier from FSC regs, luma filter independently from MR04:02.
- Before the first register write or after every power-up: pulse RESET ([reset and init order](#reset-and-init-order)), then program, then toggle TR07.

## Output configuration

Given MR1 = 0x10 (DACs on, interlaced), MR4 composite group (MR40 = 0):

| Goal | MR3 | MR4 | DAC A | DAC B | DAC C |
|---|---|---|---|---|---|
| CVBS on A and B, chroma on C (reset-like) | 0x00 | std | CVBS | CVBS | C |
| **S-video (Y/C) + composite simultaneously** | **0x08** (MR33=1) | std | **Y** | **CVBS** | **C** |
| Composite only (A and B duplicate) | 0x00 | std | CVBS | CVBS | C unused (MR13=1 powers it down) |
| RGB (SCART) | 0x00 | std\|0x01 (MR40=1) | CVBS | B | R |
| RGB, EUROSCART (G on A) | 0x08 | std\|0x01 | G | B | R |
| YPbPr (component) | 0x00 or 0x08 | std\|0x03 (MR41=1, MR40=1) | CVBS or Y | Pb | Pr |
| Sync on RGB outputs | | std\|0x04 (MR42) | | | |
(`std` = 0x10 NTSC with pedestal, 0x00 otherwise.) MR34=1 would put chroma on DAC A instead of CVBS/Y; not needed for S-video.

Hardware notes: RSET = 150 ohm, VREF 1.235 V, COMP 0.1 uF to VAA. DAC full-scale 34.7 mA typ into 37.5 ohm (150/37.5);
best performance at 18 mA (RSET = 300, RL = 75, 3.3 V). 75 ohm load resistors close to the part. Unused inputs
must not float. Output filter is optional (Appendix 7) unless the sink samples the signal.

## Power control
- Per-DAC power-down: MR16 (A), MR15 (B), MR13 (C) in MR1.
- Low power mode: MR26 (DAC current -45%); COMP capacitor may drop to 2.2 nF for dynamic performance.
- Sleep: MR46 = 1 (about 200 nA). I2C still works; clear MR46 or pulse RESET to resume.
- Colour kill MR24, burst kill MR25 are signal controls, not power controls.

## Interlaced vs non-interlaced
MR10 = 0 interlaced (default); MR10 = 1 non-interlaced, which gives progressive 240p (NTSC) / 288p (PAL) style
output with every field the same. The datasheet does not state line counts (262/263 or 312/313) for the
non-interlaced mode **[unclear]**; confirm on the bench. In non-interlaced operation the CCIR-656 field bit and
EAV/SAV sequencing from the FPGA must still be consistent with the chosen standard (the part follows the incoming codes in Mode 0).

## Timing modes, clock, reset and init order

### Clock
- Single 27 MHz TTL CLOCK, stable (2x oversampling). Square-pixel alternatives (subordinate only, MR20=1):
  24.5454 MHz NTSC, 29.5 MHz PAL. CLOCK high/low >= 8 ns; data/control setup 3.5 ns / hold 4 ns.

### Timing modes (TR0)
TR0 bits [2:0] = mode and main/subordinate. From text:
| TR0 [2:0] | Mode |
|---|---|
| 000 | Mode 0 CCIR-656 subordinate (EAV/SAV in the pixel stream) |
| 001 | Mode 0 main (part outputs H/V/F on HSYNC/BLANK/FIELD pins) |
| 010 | Mode 1 subordinate (HSYNC, BLANK, FIELD inputs) |
| 011 | Mode 1 main |
| 100 | Mode 2 subordinate (HSYNC, VSYNC, BLANK) |
| 101 | Mode 2 main |
| 110 / 111 | Mode 3 subordinate / main (HSYNC, BLANK, FIELD; FIELD toggle while HSYNC high = new frame) |

For an FPGA that sends CCIR-656 with embedded codes use **Mode 0 subordinate, TR0 = 0x00**. Tie HSYNC,
FIELD/VSYNC and BLANK high (datasheet: "should be tied high during this mode"). With TR03 = 0 the BLANK pin is
enabled, so an undriven/low BLANK would blank the picture: either tie it high or set TR03 = 1 (TR0 = 0x08).
In Mode 0 subordinate, VBI open (MR32) is not available: the VBI is blanked and only part-generated data
(CC, CGMS, WSS, teletext) appears there. Modes 1-3 blank normally-blank lines per CCIR-624 when BLANK is off.

### Colour bars
MR17 = 1. The datasheet says the part must be in a main timing mode while bars are on, so set TR00 = 1
(TR0 = 0x01, then toggle TR07). Input pixel data is then not required. In the datasheet's wording
"when color bars are enabled, the part is configured in a main timing mode" **[unclear]** whether it forces
main mode itself.

### Reset and init order
Datasheet statements (pp. 24, 32, 49): after power-up a reset is required, triggered by the falling edge of
RESET (low >= 6 ns; keep it low longer in practice). After reset the part is NTSC, Mode 0 subordinate, 8-bit.
**TR07 must be toggled (0 -> 1 -> 0) after power-up, after reset and after changing timing mode.** No other
mandatory order is stated. Suggested sequence (the order is **[derived]**):
1. Drive CLOCK = 27 MHz and CCIR-656 data; pulse RESET low then high.
2. Write 0x00-0x04 (MR0..MR4) in one auto-increment burst (MR1 bit 4 = 1; DAC bits per [output configuration](#output-configuration)).
3. Write TR0 (0x07) and TR1 (0x08).
4. Write the four FSC bytes 0x09-0x0C in one burst, then 0x0D = 0x00.
5. Set CC/CGMS/WSS/pedestal registers if used.
6. Toggle TR07: write TR0 | 0x80, then TR0 (also usable as a "re-sync" when the FPGA restarts video).
For a standard change at runtime redo steps 2-6.

### SCH phase / subcarrier reset
SCH phase is reset every 4 (NTSC) or 8 (PAL) fields by default to avoid SCH drift. Do not reset it if the source
timing is unstable or in RTC mode. With MR22:MR21 = 01 the SCRESET pin low-to-high resets subcarrier to Field 0
at the next field; with MR22 = 0, MR21 = 1 and no pulse applied the SCH phase is never reset and the output tracks
the input. RTC mode: connect a decoder RTC stream (e.g. ADV7183A), MR22:MR21 = 11 and FSC = 0x00000000.
For a free-running FPGA source leave MR2[2:1] = 00.

## Filters, delay, gain
- Luma and chroma filters: MR0 ([register map](#register-map)). Active video filter: MR45. SSAF (extended) luma = MR0 bits 4:2 = 100.
- Luma delay: TR05:TR04 (0, 74, 148, 222 ns); there is no chroma delay register.
- Colour/burst on/off: MR24/MR25 (kill only; no adjustable saturation).
- **No gamma correction, no luma/chroma gain, brightness, contrast, saturation or hue registers exist in this
  part.** Subcarrier phase offset (0x0D) is the only hue-like control and is a raw SCH/phase offset.
- Pedestal: MR44 (global) and 0x12-0x15 per line (NTSC).
- Active line width MR23 (720 vs 710/702 pixels).

## VBI services
- **Closed captioning (NTSC)**: 0x0E-0x11, MR12:MR11, lines 21/284 ([register map](#register-map)). EIA-608 byte pairs with odd parity.
- **CGMS-A (NTSC)**: line 20 (odd fields) and line 283 (even fields); C/W05, C/W06 enable per field. 20 bits C0-C19
  preceded by a reference pulse. Register mapping: C/W00=C16, C/W01=C17, C/W02=C18, C/W03=C19, C/W10=C8 ...
  C/W17=C15, C/W20=C0 ... C/W27=C7. With C/W04=1 the CRC (C14-C19, polynomial X^6+X+1, preset 111111) is computed
  from C0-C13; with C/W04=0 all 20 bits are taken as written. Word 0 (B1 aspect 16:9=1/4:3=0, B2 display format,
  etc. - 6 bits), Word 1 (4 bits), Word 2 (4 bits), CRC (6 bits).
- **WSS (PAL)**: line 23, 14 bits W0-W13: W0-W7 = C/W20-C/W27, W8-W13 = C/W10-C/W15; enable C/W07. Aspect
  codes B0-B3 (B3 = odd parity of B0-B2): 0001 4:3 full; 1000 14:9 letterbox centre; 0100 14:9 letterbox top;
  1101 16:9 letterbox centre; 0010 16:9 letterbox top; 1011 >16:9 letterbox centre; 0111 14:9 full; 1110 16:9 full.
  B4 camera/film, B5 standard/Motion Adaptive Colour Plus, B6 no/modulated helper, B7 reserved, B8 no/teletext
  subtitles, B9:B10 open subtitles (00 none, 10 in active image, 01 out of active image, 11 reserved), B11 no/ surround
  sound (0 none, 1 surround), B12-B13 reserved. [bit meanings partially garbled in the extracted text; check
  Tables 22/23 on p. 42 when implementing]. The last 42.5 us of line 23 is left for picture.
- **Teletext (PAL-WST)**: TTX pin (6.9375 Mbit/s, 360 bits/line), TTXREQ output, MR35, MR36, 0x12-0x15 lines,
  0x19 request timing. Needs a separate data input from the FPGA; skip unless you wire it.
- **Macrovision (ADV7174 only)**: Macrovision 7.1 anti-taping, registers at subaddresses 0x1E-0x2F. **This
  datasheet gives no register descriptions, bit fields or programming values for them** (Figure 37 only
  labels them "MACROVISION REGISTERS", reset 0x00). The datasheet says the process is licensed for
  non-commercial home use only and to contact Analog Devices sales for the latest version; programming
  information is in a separate, licensed Macrovision/ADI document that is not part of this PDF. Do not write
  to 0x1E-0x2F; leave at reset. The ADV7179 has no Macrovision.

## Features worth exposing to a user in a playout tool

| Feature | Control | Registers |
|---|---|---|
| Video standard: PAL B/D/G/H/I, PAL-N, PAL-60, NTSC-M, NTSC-J, PAL-M (174 only) | MR0 standard + FSC + pedestal | 0x00 [1:0],[4:2]; 0x09-0x0C; 0x04 bit 4 |
| Output mode: composite+S-video, composite only, RGB/SCART, YPbPr | DAC matrix | 0x03 bits 4,3; 0x04 bits 0,1,2; per DAC power 0x01 bits 6,5,3 |
| Pedestal on/off (NTSC 7.5 IRE vs NTSC-J 0 IRE) | | 0x04 bit 4 |
| Colour bars test pattern | | 0x01 bit 7 (plus TR00 = 1) |
| Black/force default colour on no input | | 0x03 bit 7 |
| Colour kill (monochrome) and burst kill | | 0x02 bits 4, 5 |
| Luma filter (LPF / notch / SSAF) and chroma bandwidth (0.65-2.0 MHz) | softening vs sharpness, SSAF default | 0x00 bits 4:2 and 7:5 |
| Luma/chroma delay trim (0 / 74 / 148 / 222 ns) | fix lip-sync of cheap TVs, S-video skew | 0x07 bits 5:4 |
| Interlaced vs progressive (240p/288p) | game/retro mode | 0x01 bit 0 |
| Wide-screen signalling (PAL WSS) and CGMS-A (NTSC) | aspect flag on lines 23 / 20, 283 | 0x16-0x18 |
| Closed captions | pass EIA-608 pairs | 0x0E-0x11, 0x01 bits 2:1 |
| Active-line width 720 vs 710/702 | overscan/edge trim | 0x02 bit 3 |
| Subcarrier phase (hue-like offset) | advanced | 0x0D |
| Power: low-power mode, sleep, per-DAC off | idle/standby | 0x02 bit 6, 0x04 bit 6, 0x01 bits 6,5,3 |
| Line-wise pedestal off in VBI | NTSC VBI cleanliness | 0x12-0x15 |
| Teletext | only if the data path exists | 0x03 bits 5,6; 0x12-0x15; 0x19 |

Not available on this chip (do not promise): gamma, brightness/contrast/saturation/hue, user-adjustable
chroma delay, Macrovision control (documentation absent).
