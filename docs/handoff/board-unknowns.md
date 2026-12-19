# Board unknowns: what is still open on the 700-USB / 500-USB, and how to settle it

Date: 2026-12-17. Purpose: one list of every chip pin and FPGA pad that the three own images (**dv**: DV/HDV
over PCI to the FW3226, **acap**: analog capture, **aplay**: analog playout through the ADV7179) depend on and
that is not measured yet. Each row says how to settle it, as cheaply as possible. The owner's rule applies:
anything that a safe software experiment can settle goes into the experiment list (section 3). Only what
cannot goes into the multimeter plan (section 4, also in the net viewer at `index.html?probe=1`).

**Safe** means: a pin-monitor image (`fpga/pinmon`, every unknown pad is an input) while the host drives
chips over I2C and config opcodes, switches alt settings or resets chips; or an image that only drives
pads already proven safe (FD, 127, 128, 130-133, 57, 61, 143 open drain; the PCI pads in pciprobe; 47-53
and 55 once the SAA7113 VPO is tri-stated, as the vendor render image does).

Excluded here: the order of the 8 unsolved PCI AD lines (the LPS test runs separately).

Sources: `fpga-own-design.md` (pin map), `fpga-re-data/board-connections-700usb.txt` (measured),
`fpga-re-data/vendor-ioe.txt` (pad use in the vendor images), `board-nets-700usb.md` (photos),
`analog-playout-re.md`, `adv717x-reference.md`, `phase1-pci.md`, `fx2-vendor-firmware.md`, the data sheets.
Confidence tags as elsewhere: **M** measured, **H** proven on hardware by a test, **B** bitstream, **P** photo,
**V** vendor driver or firmware code, **I** inference.

Corrections made today and used throughout: 130 = PKTEND, 131 = FIFOADR0, 132 = FIFOADR1, 133 = SLOE
(measured and tested), 129 = PCI PAR (measured). The "probe-list" records in `connections.json` (for example
129-FX2 39, 132-FX2 35, 133-FX2 34) are not measurements.

## 1. Summary

- **Settled for acap:** everything. VPO, LLC, AC-link, I2C, FIFO and resets are measured or proven by rawcap.
- **Settled for dv:** everything except the 8 AD lines (separate test). The sideband (PERR#, SERR#, REQ#,
  PME#, the FW3226 serial ROM) is not needed by the design: it runs with parity checks off, no interrupts
  and GNT# parked. E8/E9 only document where those lines go.
- **Open for aplay, in order of weight:**
  1. **ADV7179 CLOCK.** No 27 MHz oscillator is on the board (crystals: Q3 24.000 MHz FX2, Q1 24.576 MHz
     FW3226, Q2 24.576 MHz SAA7113). So CLOCK is either LLC or an FPGA output. The playout clock data
     (`playout-analog.md`: video -10.2 ppm and device time -10.7 ppm track the FX2 crystal, audio -1.7 ppm
     does not) says the vendor render image makes the pixel clock from IFCLK, i.e. **the FPGA PLL
     (30 MHz x 9/10 = 27 MHz) on pad 26 or 27 (PLL1_OUTp/n, the only PLL output pads)**. The bitstream
     classifier does not model PLL outputs, which is why `vendor-ioe.txt` shows 26/27 as plain inputs.
     This decides the clock domain of the whole aplay image. E5 + probe group 1.
  2. **ADV7179 RESET** (FX2 PD1 per the firmware, 10 k pull-down measured on PD1): E4, software.
  3. **ADV7179 P0-P7** = the shared VPO bus bit for bit (inferred: the vendor render image drives exactly
     the 8 VPO pads 47-53, 55, and loop-through needs no reordering). E7, software.
  4. HSYNC / FIELD / BLANK: not needed (Mode 0 subordinate, timing from the 656 codes, TR0 = 0x08 as the
     vendor). For completeness: probe group 2 (rail check) + E6.
- **FPGA pads nobody maps:** 25 (10, 11, 12, 25-28, 31-42, 54, 56, 58, 60, 62, 126). All stay tri-stated
  inputs in every image until mapped. On the 500 (pinmon, 2026-12-17) 10-42 and 126 read a steady 1 with no
  edges, and an undriven pad on this FPGA reads 1, so 1 tells nothing; a pad that reads 0 or toggles does.
- **Multimeter:** 13 entries, all conditional on experiment results (section 4); group 1 (4 beeps, ADV7179 CLOCK) is the one expected to be needed.

## 2. Unknowns table

Columns: what we believe; source and confidence; which image needs it; how to settle it (Ex = section 3
experiment, Pg = section 4 probe group).

### 2.1 ADV7179 (U7, 700/710 only; I2C 0x54)

| Pin | Belief | Source | Needed by | Settle |
|---|---|---|---|---|
| 1 CLOCK | FPGA PLL1 output (pad 26 or 27), 27 MHz from IFCLK; possibly LLC | I (ppm data, no oscillator on the board, P) | **aplay** (clock domain) | E5, then Pg1 if E5 shows no picture with pinmon loaded |
| 20 RESET | FX2 PD1 (op 03 54 asserts = PD1 low), 10 k pull-down holds it in reset while port D is hi-Z | V (firmware op table), M (PD1 10 k to ground), R84 10 k next to U7 (P) | aplay | E4 |
| 16 ALSB | tied low | H (answers at 0x54) | - | settled |
| 21 SCLOCK / 22 SDATA | on the FX2 I2C bus with the SAA7113 and FPGA 142/143 | M (21 = FPGA 142), H (answers) | - | settled |
| 35-39, 3-5 P0-P7 | P[i] = VPO[i] on the FPGA side of RN5/RN6: P0 = 52, P1 = 50, P2 = 48, P3 = 47, P4 = 49, P5 = 51, P6 = 53, P7 = 55 | P (shared bus), B (render drives exactly these 8), I | aplay | E7 |
| 13 HSYNC, 14 FIELD/VSYNC, 15 BLANK | unknown: tied high, pulled, or to some of 54/56/58/60/62. Not needed (subordinate Mode 0, TR0 = 0x08) | I | (none) | Pg2, then E6 |
| 32 SCRESET/RTC | SAA7113 RTCO (vendor loop-through uses MR2 = 0x06, RTC genlock) | V, I | loop-through only | E2 (if RTCO reaches an FPGA pad) / E7 colour lock |
| 33 TTXREQ, 34 TTX | unused (teletext off) | I | - | not needed |
| 24/28/29 DAC C/B/A | DAC B = CVBS, A = Y, C = C into the top-edge jacks (ST4 composite, ST18 S-video) | H (MarvinPlayoutAnalog: composite and S-video) | - | settled |
| 31 RSET, 30 VREF, 23 COMP | 150 ohm, decoupling (R30-R35, C55-C58 row above U7) | P | - | not needed |

### 2.2 SAA7113 (U6, I2C 0x4a)

| Pin | Belief | Source | Needed by | Settle |
|---|---|---|---|---|
| 12-15, 19-22 VPO | FPGA 55, 53, 51, 49 / 47, 48, 50, 52 via RN5/RN6 47 ohm | M, H (rawcap) | - | settled |
| 17 LLC | FPGA 17 (CLK1) via R53; also the EMP202 clock (and maybe ADV CLOCK) | M, H | - | settled (codec: E3) |
| 23 SDA / 24 SCL | FX2 bus; 24 to FPGA 142 via 50 ohm | M, H | - | settled |
| 40 CE | FX2 PD0 | M | - | settled |
| 25 RTCO, 26 RTS0, 27 RTS1 | unknown. The vendor sets 0x12 = 0x02 (RTS0 = GPSW0 level) and 0x11 = 0x0c (OERT on): RTS0 is used as a general-purpose output, so it probably drives something (a pad, or a switch). RTCO probably goes to ADV SCRESET/RTC | V, I | acap (optional HREF/VS help), loop-through | E2 |
| 31/32 XTAL/XTALI | 24.576 MHz crystal Q2 | P, H | - | settled |
| 4 AI11, 7 AI12, 1 AI22, 43 AI21 | AI11 = composite (mode 0xc0), AI12 + AI22 = S-video (0xc9); AI21 unused. The 700 has one input set (right edge: ST6 composite, ST19 S-video, ST2 audio) | V, H | - | settled |
| 8 TRST, 36-39 JTAG | strapped | - | - | not needed |

### 2.3 EMP202 (U1, AC'97)

| Pin | Belief | Source | Needed by | Settle |
|---|---|---|---|---|
| 5/6/8/10/11 AC-link, RESET# | FPGA 57/93/59/61, FX2 PD3 | M, H | - | settled |
| 2 XTL-IN, 3 XTL-OUT, 45/46 ID0/ID1 | XTL-IN = LLC (27 MHz mode: XTL-OUT to ground, ID0 pulled down) | H (audio locked to LLC exactly, rawcap), I (straps) | acap (sync), aplay (audio clock = LLC, video = FX2 crystal) | E3 (cheap confirmation) |
| 35/36 LINE_OUT | the audio out jacks (top edge, ST1) | H (MarvinPlayoutAnalog: master 0x02 on, HP 0x04 muted, sound captured) | - | settled |
| 23/24 LINE_IN | the audio in jacks (ST2) | H (capture) | - | settled |
| 39/41 HP_OUT, 37 MONO_OUT | unused or parallel; not needed | I | - | not needed |
| 5 SDATA_OUT (FPGA 57) | **couples into LLC on the 500** (round 11): with 24 mA drive its edges glitch the FPGA's LLC input in ~25 % of codec starts (phase set at RESET#); 4 mA (minimum current) on pads 57 / 61: 0 of 120. Codec registers equal in both states; strap 28 = 0601 (ID 00, XTL-OUT grounded: 27 MHz mode, datasheet 4.5) | H (acap-image.md 12, round 11) | acap, araw, aplay (drive strength) | settled (mechanism: inference) |
| 43/44 GPIO0/1, 47 EAPD, 48 SPDIFOUT | unknown; defaults work (EAPD 0 = amplifier on). If ever needed: rawcap's codec bridge (regs 08-0b) writes 0x4C/0x54/0x74 | I | - | not needed |
| 12-22 other analog in | unused | I | - | not needed |

### 2.4 FW3226 (U3)

| Pin | Belief | Source | Needed by | Settle |
|---|---|---|---|---|
| PCI AD/CBE/control, PCLK, PRST#, GNT#, PAR | see `fpga-own-design.md` 2.8 | M, H | dv | settled (AD order: separate) |
| 6 INTA# | FPGA 124 + FX2 PA7 (FLAGD) | M (124-PA7), P (INTA#) | dv (must stay masked) | design rule: IntMask = 0. No test (asserting it would fight the FX2) |
| 9 REQ# | not on the FPGA directly (measured); probably a pull-up only | M | dv (arbiter parks GNT#) | not needed |
| 24 IDSEL | strapped (a cycle with no AD high is claimed) | H (pciprobe) | - | settled |
| 44 PERR#, 45 SERR# | candidates for pad 126 (an input in the ohci image, near the PCI pads, reads 1 = pulled up or undriven); else pull-ups only | I | none (parity checks off) | E8 |
| 10 PME# | pull-up only | I | none | not needed |
| 3/4 ROM_CLK/ROM_AD | unknown: own EEPROM, or the FX2 bus / boot EEPROM 0x51 (the FX2 firmware reads the 1394 GUID from the boot EEPROM, op 80 idx 3) | I | dv: if the FW3226 masters the shared I2C bus at PRST# release, the 0xf0 slave sees that traffic | E9 |
| LPS/LKON, PHY cable pins | internal (integrated link + PHY) / irrelevant | - | - | not needed |

### 2.5 FX2

| Pin | Belief | Source | Needed by | Settle |
|---|---|---|---|---|
| 34 PA1/INT1# | **FPGA/analog power enable, active low (measured 2026-12-18, 700; section 8)**; the front LED only shows it. FX2 output (OEA = 0x8A): 1 at boot (power off), 0 after op 0c 01 (power up), 1 after 0c 00 | V, **H** | every FPGA load: PA1 = 0 first; never PWM'd | **settled (700)**; 500: assumed the same (its PA1 = 0 after the vendor bring-up, IOA 29) |
| 33 PA0 | CONF_DONE (86) | M | - | settled |
| 36 PA3 | FPGA 134 | M, H | - | settled |
| 40 PA7 | FPGA 124 (FLAGD / INTA#) | M | - | settled |
| 45-52 PD0-PD7 | CE, ADV RESET, PRST#, codec RESET#, DCLK, DATA0, nCONFIG, nSTATUS | M (PD1 only the pull-down) | - | settled (PD1: E4) |
| 54 CLKOUT | unknown, not used (IFCLK is the clock) | - | - | not needed |

### 2.6 FPGA pads nobody maps (EP1C3T144: 100 user I/O, 75 mapped)

All 25 stay tri-stated inputs. "Candidates" are the unmapped chip pins that could plausibly land there.

| Pad | Special function | Candidates | Settle |
|---|---|---|---|
| 10 | DPCLK | FX2 PA1 (photo: its via is near the top-left corner) | E1, Pg3 |
| 11 | | FX2 PA1 | E1, Pg3 |
| 12 | nCSO (regular I/O after config) | FX2 PA1 | E1, Pg3 |
| 25 | ASDO (regular I/O) | - | E1 |
| 26 | PLL1_OUTp | **ADV7179 CLOCK** | E5, Pg1 |
| 27 | PLL1_OUTn | ADV7179 CLOCK | E5, Pg1 |
| 28 | DPCLK | - | E1 |
| 31-42 | | nothing known (left/bottom side, routes inward). Capture image sets an OE bit on 41 without an output: noise in the classifier, not a use | E1 (nothing expected) |
| 54, 56, 58, 60, 62 (62 DPCLK) | | ADV HSYNC/FIELD/BLANK, SAA RTS0/RTS1/RTCO (they sit among the VPO and AC'97 pads, between the two chips) | E1, E2, E6 |
| 126 | | FW3226 PERR# / SERR# (not PAR: stays 1 through odd-parity data) | E8 |

### 2.7 Series resistors

| Net | Value | Source |
|---|---|---|
| IFCLK: FX2 13 to FPGA 16 and to FW3226 PCLK | ~50 ohm each | M |
| SCL: SAA7113 24 to FPGA 142 | ~50 ohm | M |
| VPO[7:0]: SAA7113 to the shared bus | 47 ohm (RN5, RN6) | P |
| LLC: SAA7113 17 to FPGA 17 | R53 (value not read) | P, M |
| AC-link (EMP202 pins 1-12) | 100 ohm row below U1 | P |
| ADV7179 CLOCK (if via R29) | R29 "101" = 100 ohm | P (Pg1 reads it) |

None changes a design decision. Drive strength is a per-bus table since 2026-12-19 (FD and FIFO strobes
24 mA, 4 mA failed on FD in phase 0; AC-link 57 / 61, VPO and SDA 4 mA slow; SDATA_OUT coupled onto
LLC on the 500): `scripts/re/drive-table.txt`, enforced by `scripts/re/lint_rbf.py --drive IMAGE`
(crosstalk-audit.md section 8).

### 2.8 500 vs 700

- **Different PCBs**: the 700 is Marvin-CR (PCB 5101 8830-1.1, the photographed one); the 500 is Marvin-Lite.
  Same FPGA images, and every shared net tested so far matches on the 500: FD, IFCLK, LLC, BIT_CLK, PCI clock,
  PA3-134, 130-133 (EP2 + EP6 work), PCI (24 of 32 AD lines proven, PAR on 129).
- **No ADV7179** on the 500/510 (vendor caps 0x101, no render pins), so aplay runs on the 700/710 and the
  MovieBox Deluxe (encoder at 0x54; owner 2026-12-19) only, and pads that
  go to the encoder on the 700 may go nowhere (or elsewhere) on the 500.
- 1394: FW3226 on the 500 and 700, FW3227 on the 510; only PHY port 0 is wired on the 500 (`startup.md`).
- The unknown-pad results (E1, E2) are per board; run them on the 700 for the 700 map.

## 3. Software experiments (no probing)

Common setup: `MarvinFpgaTool load fpga/pinmon/out/pinmon.rbf --design d` (alt 3). Levels and edges:
`MarvinFpgaTool pinmon --secs 2 [--fsel PIN]`. Config ops are written as bytes: I2C write
`01 <addr> <n> <sub> <data...>` (n = 1 + data bytes), I2C read `02 <addr> <nr> <nw> <sub>`, reset assert
`03 <addr>`, release `04 <addr>` (`fx2-vendor-firmware.md` section 6).

**Tool additions:** done (2026-12-17), see 3.1.

| # | Board | Question | Steps | Read-out |
|---|---|---|---|---|
| **E1** | 700 (500 for its own map) | Which unknown pads are driven at all; is FX2 PA1 on the FPGA? | pinmon, alt 3, then `pinmon --i2c --alt 1`. Once with no video, once with a composite source | Per pad level and edges. PA1 is 0 in alt 1-3: **a pad that reads a steady 0 is a PA1 candidate** (or a pull-down / strap); none = PA1 is not on the FPGA (no probe needed). A toggling pad is a clock or sync |
| **E2** | 700 (and 500) | SAA7113 RTS0, RTS1, RTCO: which pads? | `01 4a 02 12 22` (RTS0 = GPSW0, RTS1 = GPSW1). Then `01 4a 02 11 0c` (both low), snapshot; `01 4a 02 11 2c` (RTS0 high), snapshot; `01 4a 02 11 8c` (RTS1 high), snapshot. RTCO: `01 4a 02 11 08` (OERT = 0: RTS0/1/RTCO hi-Z) vs `0c`, compare edge counts. Optional: `01 4a 02 12 b7` (RTS0 = HREF, RTS1 = VS) with a source: 15.6 k and 50 edges/s. Restore `01 4a 02 12 02`, `01 4a 02 11 0c` | The pad that follows GPSW0 = RTS0, GPSW1 = RTS1; the pad that toggles only with OERT = 1 = RTCO. A pad reading 0 in step 1 is enough to see it (undriven pads read 1). None moves: the line goes elsewhere (RTCO then most likely to ADV SCRESET) |
| **E3** | 500 and 700 | Is the codec clock LLC? | pinmon frequencies, then `03 4a` (SAA7113 CE low: sleep), pinmon again, then `04 4a` and re-run the decoder table (CE release resets its registers); if BIT_CLK does not come back, `03 f2` / `04 f2` | LLC goes to 0; **BIT_CLK to 0 too = codec clocked from LLC**. LLC 0 but BIT_CLK alive = the codec has another source |
| **E4** | 700 | ADV7179 RESET = PD1? | `01 54 02 01 10` (MR1 = 0x10), `02 54 01 01 01` reads 10; `03 54`, `04 54`, wait 50 ms; `02 54 01 01 01` | Reads **58** (reset value) = RESET on PD1. Still 10 = not on PD1 (then the firmware's 0x54 reset does nothing; RC reset only) |
| **E5** | 700 + a TV, or the 700's composite out (ST4) cabled into the 500's composite in (MarvinCaptureCLI on the 500, decoder status 0x1f: locked or not) | ADV7179 CLOCK = LLC? | Reference first: vendor `MarvinPlayoutAnalog --bars` gives bars (known). Then pinmon loaded (drives no clock pad): `03 54`, `04 54`, wait 50 ms; `01 54 06 00 01 10 00 08 00` (MR0 PAL, MR1 DACs on, MR2 0, MR3 0x08, MR4 0); `01 54 02 07 08`; `01 54 02 08 00`; `01 54 05 09 cb 8a 09 2a` (FSC PAL); `01 54 02 01 90` (bars); `01 54 02 07 88`, `01 54 02 07 08` (TR07 toggle). Then `03 4a` (LLC off) and `04 4a` | **Bars with pinmon, gone with 03 4a = CLOCK is LLC** (skip probe group 1). **No signal with pinmon = CLOCK comes from an FPGA pad** the vendor render image drives (expected: PLL1_OUT 26/27): do probe group 1 |
| **E6** | 700, only after probe group 2 shows no hard tie, and with CLOCK running (E5 positive, or a pinmon variant driving the clock pad found by Pg1) | Where do HSYNC / FIELD / BLANK go? | Encoder set up as E5 without bars (`01 54 02 01 10`); main Mode 0: `01 54 02 07 01`, `01 54 02 07 81`, `01 54 02 07 01`; pinmon `--secs 2`; restore `01 54 02 07 08`, `88`, `08` | Pads with ~31,250 edges/s = HSYNC (and BLANK), ~50 edges/s = FIELD. Nothing toggles: the pins are pulled/tied and not on the FPGA |
| **E7** | 700 + TV or the 500 capturing | ADV7179 P0-P7 order (and SCRESET/RTC) | At the first aplay bring-up: SAA7113 VPO off first (`01 4a 02 11 04`), then a 656 test frame with a horizontal luma ramp (Y = 16..235 across the line, Cb = Cr = 128), captured on the 500 (or seen on a waveform monitor); or earlier, loop-through with the vendor capture image: encoder as E5 with MR2 = 0x06 (RTC genlock) and FSC 0 (`01 54 05 09 00 00 00 00`) | A monotonic ramp = P[i] = VPO[i]; a swapped bit pair gives a sawtooth whose step size names the two bits. Loop-through: a correct picture = same; colour locked with MR2 = 0x06 = RTCO reaches SCRESET/RTC |
| **E8** | 500 or 700, pciprobe | FW3226 PERR#/SERR# on pad 126? | pciprobe session (`--trace`, pad 126 is in the trace): config write Command (offset 0x04) = 0x0142 (memory, parity response, SERR# enable); one memory read with the address PAR inverted (FW3226: target abort + SERR#); one memory write to a harmless OHCI register (e.g. ATRetries) with the data PAR inverted (PERR# two clocks after the data phase); Command = 0 | A one-clock low pulse on 126 after the bad address = SERR#; after the bad data = PERR#. Nothing on 126: both are pull-ups only (or on another unknown pad: a pciprobe variant can add the 25 pads to the trace) |
| **E9** | 500 or 700, pinmon | Does the FW3226 read its serial ROM over the FX2/FPGA I2C bus? | Arm a trace on 142 falling (`trace --group 0 --trig-pin 142 --mode fall`), switch to alt 1 (PRST# released: the first PCI reset release loads the ROM) with no host I2C traffic, back to alt 3, collect the trace. Also compare the GUID from op `80 03 08` with the config-ROM GUID the dv/ohci path reads | SCL/SDA activity right after PRST# release = the FW3226 ROM shares the bus (the 0xf0 slave must ignore it, the host must not talk then). None = own EEPROM or none |

### 3.1 Command sequences (MarvinFpgaTool, `T` below; build 2026-12-17)

Tool additions: `i2c-wr ADDR SUB BYTE..` / `i2c-rd ADDR SUB [N]` (hex; 4a and 54 only; config ops 01 /
02; the core's guard still refuses 0xA0-0xAF and 0x10), `reset 54` / `release 54` (ADV7179, PD1),
`trace ... --alt1 S` (E9) with an I2C decode of 142/143, and pciprobe revision 3 with the `pci` ops
`badpar-a` / `badpar-d` (E8). None of the I2C / reset commands needs an FPGA image or changes the alt
setting. Hex everywhere; a `;` separates commands.

**E1** (pin monitor loaded; once without and once with a composite source):
`T load fpga/pinmon/out/pinmon.rbf --design d` ; `T pinmon --secs 3` ; `T pinmon --i2c --alt 1 --secs 3`

**E2** (pin monitor loaded; levels from `pinmon --secs 2`, edges/s for RTCO):
`T i2c-rd 4a 11 2` (note 11/12 to restore) ; `T i2c-wr 4a 12 22` ;
`T i2c-wr 4a 11 0c` ; `T pinmon --secs 2` ; `T i2c-wr 4a 11 2c` ; `T pinmon --secs 2` ;
`T i2c-wr 4a 11 8c` ; `T pinmon --secs 2` ; `T i2c-wr 4a 11 08` ; `T pinmon --secs 2` ;
`T i2c-wr 4a 11 0c` ; `T pinmon --secs 2` ; optional with a source: `T i2c-wr 4a 12 b7` ; `T pinmon --secs 2` ;
restore: `T i2c-wr 4a 12 02` ; `T i2c-wr 4a 11 0c`

**E3** (pin monitor loaded): `T pinmon --secs 2` (LLC 27.0 MHz, BIT_CLK 12.288 MHz) ; `T reset 4a` ;
`T pinmon --secs 2` ; `T release 4a` ; `T pinmon --secs 2` ; if BIT_CLK stays 0: `T reset f2` ;
`T release f2` ; `T pinmon --secs 2`. (CE release resets the SAA7113's registers: load the capture image
or run MarvinCaptureCLI before using video again.)

**E4** (700): `T i2c-wr 54 01 10` ; `T i2c-rd 54 01` (10) ; `T reset 54` ; `T release 54` ; `sleep 0.05` ;
`T i2c-rd 54 01` (58 = RESET on PD1; 10 = not).

**E5** (700, pin monitor loaded, TV or the 500 capturing): `T reset 54` ; `T release 54` ;
`T i2c-wr 54 00 01 10 00 08 00` ; `T i2c-wr 54 07 08` ; `T i2c-wr 54 08 00` ; `T i2c-wr 54 09 cb 8a 09 2a` ;
`T i2c-wr 54 01 90` ; `T i2c-wr 54 07 88` ; `T i2c-wr 54 07 08` ; look ; `T reset 4a` ; look ; `T release 4a`.

**E6** (after E5 shows a clock): `T i2c-wr 54 01 10` ; `T i2c-wr 54 07 01` ; `T i2c-wr 54 07 81` ;
`T i2c-wr 54 07 01` ; `T pinmon --secs 2` ; restore `T i2c-wr 54 07 08` ; `T i2c-wr 54 07 88` ; `T i2c-wr 54 07 08`.

**E7** (later, aplay bring-up; loop-through variant now): encoder as E5, then `T i2c-wr 54 02 06` ;
`T i2c-wr 54 09 00 00 00 00` ; SAA7113 VPO off for the aplay test frame: `T i2c-wr 4a 11 04`.

**E8** (pciprobe revision 3, FireWire unplugged): `T load fpga/pciprobe/out/pciprobe.rbf` ;
`T pci cfgwr 10 ffffffff cfgwr 4 142:3 memrd fffff000 badpar-a memrd fffff008 memrd fffff008 badpar-d memwr fffff008 0 memrd fffff008 cfgrd 4 cfgwr 4 0:3 --trace /tmp/e8.txt --post 500 --change`.
Command = 0142 (memory, parity response, SERR# enable); the read with the inverted address PAR should
target-abort, the write with the inverted data PAR completes; `cfgrd 4` shows the status error bits
(15 detected parity error, 14 signaled system error). In /tmp/e8.txt look at column p126 two clocks after
each bad phase (low pulse = PERR# / SERR# on 126). PRST# on the way to alt 3 resets everything.

**E9** (pin monitor loaded, no other program using the unit):
`T trace --out /tmp/e9.vcd --group 0 --div 59 --trig-pin 142 --mode fall --pre 512 --alt1 2`.
Arms (streams off; 2 us per sample, 1 ms before the trigger so the arming write's own trailing SCL
edges cannot trigger it), alt 1 for 2 s with no I2C from the tool, alt 3, collects the trace and decodes
the I2C bytes in it. First address f0 = nothing happened in alt 1 (the collection's own register write
triggered); a0-af = an EEPROM read during alt 1 (the FW3226's serial ROM, or the FX2's). The capture is
not reset by the alt switch: only the power-on reset and register 28 b3 stop it; the PA3 interlock and
register 04 only pause the stream writer, which resumes at the same chunk (pinmon.v). GUID compare: the
vendor path's config-ROM GUID (MarvinCaptureCLI --debug, ohci image) against EEPROM 0x1FE8.

Already settled by hardware, kept for reference: decoder answers before any FPGA image (FX2 masters the bus),
ADV7179 answers at 0x54, line out works (`MarvinPlayoutAnalog`), LLC / BIT_CLK / PCI clock frequencies,
PA3 on 134, FD, FIFOADR, IDSEL strapped, PAR on 129.

## 4. Multimeter plan (only what software cannot settle)

In the net viewer: `http://192.168.0.105:8765/index.html?probe=1` (files: `scripts/pcb/netapp/index.html`,
`probes.json`, generator `build_probes.py`; deployed copy in `docs/board-photos-highres/netapp/`). Board
unpowered, **all on the 700** (the photographed board).

| Group | Probes | Why software cannot settle it | Condition |
|---|---|---|---|
| 1. ADV7179 CLOCK (U7 1) vs FPGA 26, 27, 17 and SAA7113 17 | 4 | CLOCK is a chip input. E5 tells LLC from not-LLC; if not LLC, the pad can only be found by driving unknown pads, which is not proven safe. R29 (100 ohm) may be in the path: resistance mode | needed unless E5 shows CLOCK = LLC (the ppm data says it will not) |
| 2. ADV7179 13/14/15 vs VAA and GND | 6 | In slave mode they are inputs: a pin monitor cannot tell a hard tie from a pull-up or a pad. Main mode (E6) would short them if tied hard | only needed for E6, which only maps optional pins |
| 3. FX2 34 (PA1) vs FPGA 10, 11, 12 | 3 | PA1 only changes with op 0c, which stops IFCLK or unconfigures the FPGA | only if E1 finds an unknown pad held low |
| Done (owner, 2026-12-17) | 4 | FPGA 130-FX2 39, FX2 37-FPGA 131, FX2 35-FPGA 133, FPGA 129-FW3226 46 | shown as measured |

If E1 finds a low pad other than 10-12, probe FX2 34 against that pad instead (one beep).

## 5. Viewer chips

All needed chips are in `pins.json` with pad geometry: U4 (FPGA), FX2, U3 (FW3226), U6 (SAA7113), U7
(ADV7179, LFCSP-40, orientation confirmed by the measured U7 21 - FPGA 142), U1 (EMP202). The SAA7113 and
EMP202 pin names were mostly blank; they are now filled from the data sheets (`build_data.py` and the
deployed `pins.json`).

## 5. Results (2026-12-17, 500-USB)

- **E3 (codec clock): settled.** Pin monitor: with the SAA7113 in reset (`reset 4a`, CE low) LLC and
  BIT_CLK both read 0 MHz; after `release 4a` both are back (26.997 / 12.286 MHz). The EMP202 is clocked
  from the decoder's LLC, so audio is locked to the video clock by hardware.
- **E8 (PERR#/SERR# to pad 126): not run, settled by photos.** Owner: FW3226 44 (PERR#) and 45 (SERR#)
  each go to a 10 k resistor, not to the FPGA; REQ# (9) is not connected. Pad 126 stays unmapped.
- **E9 (FW3226 serial ROM on the shared I2C bus): no.** Four traces armed on SCL (142) across 0-2 s of
  alt 1 (PRST# released): two showed no I2C activity at all, two showed only fragments at the alt
  switch (our own traffic edges, no valid address). The FW3226 does not read an I2C ROM on this bus; the
  GUID comes from the FX2 boot EEPROM (op 80 03), as the vendor driver does.
- Still open, need the 700: E1, E2, E4-E7 (encoder clock, reset, pixel bus, RTS pins, PA1, unknown pads).

## 6. Owner's measurements (2026-12-17, 700, unpowered)

- **ADV7179 CLOCK (U7 pin 1) = LLC:** U7 1, FPGA 17 (CLK1) and SAA7113 17 (LLC) are one net, with the
  ~50 ohm series resistor. The encoder runs on the decoder's line-locked clock, so aplay runs in the
  LLC domain; the SAA7113 must be powered and clocking (free-running from its crystal) during playout.
  Probe group 1 and the clock part of E5 are settled; no PLL output on pads 26/27 is needed.
- **ADV7179 HSYNC:** pulled to a supply rail through 10 k, not to the FPGA. Consistent with the vendor
  set-up: slave Mode 0, timing from EAV/SAV in the pixel stream (TR0 = 0x08). E6 is not needed.
- **FX2 PA1 (34):** ~~drives the front LED through a transistor~~ superseded 2026-12-18: the FPGA / analog power enable (active low, section 8 below); the LED only shows that rail. It does not reach the FPGA. The old
  probe-list record FX2 34 - FPGA 133 is wrong (133 is SLOE). Probe group 3 is settled.
- Remaining, all software on the 700, no probing: E1 (which unmapped FPGA pads carry anything), E2 (SAA7113
  RTS0/RTS1/RTCO), E4 (ADV7179 RESET on FX2 PD1), E5/E7 (bars out, pixel-bus bit order).

## 7. Results (2026-12-18, 700-USB, software only)

Run with `scripts/hw/board_map_700.py` (vendor FX2 firmware, pin monitor `pinmon.rbf` crc e90864b1); raw
output in `build/hw-tests-2026-12-18/04-boardmap-*` (not in git). No video source on the 700's inputs, so
E1 part 2 ("with a source") and the optional E2 step (12 = b7) were skipped.

- **E1 (unmapped pads): all 25 read a steady 1 with no edges** (10-12, 25-28, 31-42, 54, 56, 58, 60, 62,
  126), in alt 3 and in alt 1 (PRST# released), no source. None is a clock or sync; none is held low (no
  PA1 candidate, consistent with PA1 = LED, section 6). Undriven pads read 1, so "floating or pulled up";
  the with-source run is still open (only a sync/clock from the SAA7113 with a picture could show up).
  Alt 3 -> alt 1 changed only the known FX2 lines: FLAGA/FLAGC/FLAGD stop toggling (streams), SCL/SDA
  show the `--i2c` polling.
- **E2 (SAA7113 RTS0 / RTS1 / RTCO): no FPGA pad follows any of them.** 0x12 = 22, then 0x11 = 0c / 2c /
  8c / 08 / 0c: no pad of the whole pin-monitor set (86 pads) changed level or edge rate (VPO0 52 and
  FLAGA 141 vary by < 1 %, noise). RTS0, RTS1 and RTCO go elsewhere (RTCO most likely to the ADV7179
  SCRESET/RTC, as guessed) or nowhere. Note: after a replug, with no capture image run, SAA7113 0x11 /
  0x12 read **00 00** (not 0c 02: the decoder is unprogrammed until a capture image starts); the script
  restores 0c / 02 regardless.
- **E4: ADV7179 RESET is on FX2 PD1 — yes.** MR1 written 10, read 10; `reset 54` (port D c9) / `release
  54` (port D cb); MR1 reads **58** (the reset value).
- **E5: encoder colour bars with the pin monitor (no clock pad driven), captured on the 500: yes**; with
  the SAA7113 held in reset (LLC off) the 500 sees **no signal** (black, Y 26-27, Cb/Cr 128). Confirms the
  owner's measurement: ADV7179 CLOCK = LLC; nothing but I2C + LLC is needed for the encoder to run.
  Captures: `e5-bars-pinmon.avi` (201 frames, 0 errors; 75 % bars, white Y 235), `e5-bars-llc-off.avi`.
- **Clocks (pin monitor, SAA7113 free-running, no source):** LLC 26.9960-26.9968 MHz, BIT_CLK 12.2864
  MHz, PCI clock (IFCLK) 30.0000 MHz. BIT_CLK / LLC = 0.455119 = 512/1125 (0.455111) within the counter's
  resolution: the AC'97 frame rate is **LLC x 2/1125 = 48.000 kHz at LLC = 27 MHz**, i.e. **3.072 samples
  per PAL line** (1728 LLC per line / 562.5 LLC per sample), locked to the video clock. Not 3.375 (that
  would need BIT_CLK = LLC / 2 = 13.5 MHz). With a source LLC follows the source, and audio with it.
- **I2C dumps (vendor firmware, after E2/E4/E5 restore):** SAA7113 00-1f: `11 00 00 00 00 00 00 00 00 00
  00 00 00 00 00 0f 00 0c 02 00 ... 00 d0` (version 0x11; status 0x1f = d0: no horizontal lock, no
  source). ADV7179 00-19 after reset: `00 58 00 00 10 00 00 00 00 16 7c f0 21 00 ...` (MR0 00 = NTSC,
  MR1 58, FSC 21f07c16 = the NTSC default).
- Left: E1 with a source (needs a picture into the 700), E7 (pixel-bus order, at the aplay bring-up).

## 8. Hardware facts (2026-12-18, second run, 700 + 500; raw output `build/hw-tests-2026-12-18-r2/`)

- **FX2 PA1 = power enable for the FPGA / analog section, active low** (700). Shown in one plug cycle:
  with PA1 = 1 the FPGA holds nSTATUS low and no load starts (FPGA_BEGIN times out on nSTATUS, also with
  a 60 ms nCONFIG pulse and every port D line driven as `0c 01` does); a LINE PA1 = 0 (fw 0.2) brought
  nSTATUS high at once and the next load worked. Firmware 0.3's LED PWM on PA1 browned the FPGA out: right
  after the takeover CONF_DONE dropped (IOA 09 -> 7c) and nSTATUS went low (IOD eb -> 6b); a load then
  shifted all 78,422 bytes and ended with CONF_DONE 0 (FPGA_FAIL). The same 0.3 built without the LED
  engine loads fine. The LED just follows the rail ("on solid while running"), so it is not separately
  controllable on the 700. Cold vendor boot leaves PA1 = 1 (IOD 00, CONF_DONE 0): **our firmware needs a
  power-up (PA1 = 0, then the load) before any FPGA load from a cold unit** (fx2-own-firmware.md 15).
- Vendor `0c 01` measured: 253 ms for the reply; afterwards IOD 03 (PD0/PD1 high, **nCONFIG PD6 held low
  until the load**), IOA 74 (PA1 0, PA3 0), OEA 8a, OED 7f, IFCONFIG a3, CPUCS 12.
- **ADV7179 pixel bus order P0-P7 = as the qsf (E7 settled):** aplay's luma ramp captured by the 500 is
  monotonic, 0 negative steps over 84 blocks of 8 pixels, step 1.7-2.6 (aplay-image.md 9).
- **Audio right channel:** the 500 captures the 700's left channel only (1 kHz on L, R peak 2-9 counts),
  both with the vendor capture path and with acap: the right channel is missing in the cabling, the 700's
  output or the 500's input (owner to check the cable).
- **Pad 124 (FLAGD / INTA#)** toggles in alt 3 under our firmware (dv: 182 falling edges in ~6 s with
  IntMask 0, so not the FW3226): PORTACFG bit 7 (FLAGD on PA7) is inherited from the vendor. If INTA# is
  ever to be used, the firmware must make PA7 an input (PORTACFG.7 = 0) in alt 3.

