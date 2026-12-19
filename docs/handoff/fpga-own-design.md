# Own FPGA designs for the Marvin boards: pin map, loading, first designs

Date: 2026-12-15. Board measured: **700-USB (Marvin-CR, PCB 5101 8830-1.1)**. The 500/510 boards use the same
FPGA images and, as far as checked, the same FPGA wiring; confirm before using a design there.

Sources, strongest first: **[M]** continuity measured on the unpowered board
(`fpga-re-data/board-connections-700usb.txt`, recorded with the net tracer `scripts/pcb/netapp`);
**[B]** the vendor bitstreams decoded with Quartus as an oracle (`fpga-pinout-re.md` section 12, tables in
`fpga-re-data/`); **[P]** the board photos (`board-nets-700usb.md`); **[I]** inference. Wherever more than one
source applies they agree, except where section 6 says otherwise.

Ready-made Quartus pin assignments: [`fpga/common/marvin700_pins.qsf`](../../fpga/common/marvin700_pins.qsf).

## 1. Summary

- **The capture-side wiring is known and measured.** That covers the FX2 slave-FIFO bus, the three clocks,
  the SAA7113 video port and the AC'97 link (SYNC 61 and BIT_CLK 93 rechecked).
- **Register access is plain I2C, as on the Deluxe** (2.6): the FPGA is a slave at 0xf0 on the bus with the
  SAA7113 (0x4a) and ADV7179 (0x54), SCL = 142 (input only), SDA = 143. The FX2 masters that bus without
  the FPGA (the vendor sets up the decoder before any upload); a software-only cold-start test confirms it.
- **No FX2 firmware change is needed to load a design.** The 700/510 EEPROM firmware loads any 78,422-byte
  passive-serial image through `pinnacle_fpga_load()`; Quartus 11.0 produces exactly that size. Designs that
  only use the slave FIFO (section 4, designs 1-3) need nothing else.
- **PCI to the FW3226 is mapped** (2.8): control lines, C/BE#, GNT#, PCLK input and six AD anchors are
  measured, the remaining 26 AD pads are known as a set, and their order follows from a first config read.
  The FX2 owns the 1394 reset (PD2), and the PCI clock is the FX2's 30 MHz IFCLK. Nothing left to measure.

## 2. Pin map

Directions are as seen from the FPGA. "Vendor" says how the vendor capture image (and, where useful, the
ohci or render image) configures the pad [B].

### 2.1 Clocks

| FPGA pin | Net | Other end | Freq | Source | Vendor |
|---|---|---|---|---|---|
| 16 (CLK0) | IFCLK | FX2 pin 13 (~50 ohm series) | 30 MHz, FX2-driven (IFCONFIG 0xA3) | M, B | global clock in all three images |
| 92 (CLK3) | PCI clock = IFCLK | FX2 pin 13 (~50 ohm) and FW3226 PCLK (pin 11) | 30 MHz | M | global clock in ohci |
| 17 (CLK1) | LLC | SAA7113 pin 17 via R53 | 27 MHz (line-locked) | M | invisible in bitstreams (CLK1 is the mux default), consistent |
| 93 (CLK2) | BIT_CLK | EMP202 pin 6 | 12.288 MHz, codec is master; no crystal of its own: its clock is derived from LLC (rawcap time stamps: exactly 281.25 LLC/2 pairs per frame, docs/reference/rawcap.md "Audio clock") | M, B | global clock in capture and render |

There is no FPGA oscillator. A design can run off IFCLK (always present when the FX2 runs) or use the PLL
(PLL1, inputs CLK0/CLK1) to make other frequencies. **The PCI bus runs on IFCLK too** (30 MHz, its own
branch into CLK3), so FIFO and PCI logic can share one clock domain.

### 2.2 FX2 slave FIFO (8-bit, synchronous, IFCLK domain)

| FPGA pin | FX2 pin | FX2 signal | Dir | Source | Vendor capture |
|---|---|---|---|---|---|
| 7, 6, 5, 4, 3, 2, 1, 144 | 18-25 | FD0 .. FD7 (PB0-PB7) | bidir | P (bundle order), B | outputs with IOE output register |
| 127 | 1 | SLRD | out | M | output |
| 128 | 2 | SLWR | out | M | output |
| 133 | 35 | SLOE (PA2) | out | M (owner, 2026-12-17) | output. Must be driven low (inactive) by every own image; floating it risks the FX2 driving FD |
| 131 | 37 | FIFOADR0 (PA4) | out | M (owner, 2026-12-17); hardware: 131 high = EP4 | output |
| 132 | 38 | FIFOADR1 (PA5) | out | hardware 2026-12-17 (EP6 reached with 132 high) | output |
| 130 | 39 | PKTEND (PA6) | out | M (owner, 2026-12-17) | output; own images hold it low (inactive) |
| 141 | 29 | FLAGA (CTL0) | in | M, P | |
| 140 | 30 | FLAGB (CTL1) | in | M, P | |
| 139 | 31 | FLAGC (CTL2) | in | M | |
| 124 | 40 | FLAGD / SLCS# (PA7) | in | M | input in ohci. The same net is the FW3226 **INTA#** (U3 pin 6) [P], so PA7 is the 1394 interrupt to the 8051 and to the FPGA, not a FIFO flag. An own design must never drive it. |

**Correction 2026-12-17:** the earlier map (130 = FIFOADR0, 131 = FIFOADR1, 129 = PKTEND, 132 = SLOE, 133 = PA1) was a probe list, not measurements; the owner's re-measurement and the pin-monitor FIFO tests give the table above. FIFOADR: 00 = EP2, 01 = EP4, 10 = EP6, 11 = EP8. Alt setting 3 (analog capture): EP2 = EP 0x82 video IN,
EP6 = EP 0x86 audio IN, AUTOIN 512-byte packets; a short packet needs PKTEND. Flag assignment and polarity
per alt setting are from the classic (Deluxe) firmware (`fpga-pinout-re.md` section 4): in alt 2/3,
FLAGA/B/C = programmable / full / empty of the FIFO selected by FIFOADR, active-high. Check them once on the
700 firmware with a test design (section 4, design 1) before relying on them.

### 2.3 FX2 GPIO and resets

| Net | FX2 pin | Goes to | Source | Notes |
|---|---|---|---|---|
| PA3 | 36 | FPGA 134 (DPCLK) | M, B | A global net in capture/render, a registered input in ohci: the "reset 0xf0" line (config opcodes 03/04 addr 0xf0 assert/release it). Use it as the design reset; active-high in the Deluxe firmware [I]. |
| PA1 / INT1# | 34 | **not known** (129, inferred earlier, is PCI PAR: measured 2026-12-17) | I | An interrupt/status line to the 8051 in the vendor design. Its FPGA pad is open. |
| PA0 / INT0# | 33 | FPGA 86 CONF_DONE (R64 pull-up on the FPGA side) | M | Loader status |
| PD0 | 45 | SAA7113 CE (pin 40) | M | Opcodes 03/04 addr 0x4a |
| PD1, PD2 | 46, 47 | 10 k to ground | M | Unused straps (on the Deluxe these were "mode lines") |
| PD3 | 48 | EMP202 RESET# (pin 11) | M | Opcodes 03/04 addr 0xf2 (the codec reset is the FX2's job, not the FPGA's) |
| PD4 | 49 | FPGA 24 DCLK | M | PS configuration |
| PD5 | 50 | FPGA 13 DATA0 | M | PS configuration |
| PD6 | 51 | FPGA 14 nCONFIG | M | PS configuration |
| PD7 | 52 | FPGA 87 nSTATUS | M | PS configuration |
| SCL / SDA | 15 / 16 | header ST13 (measured); SAA7113, EEPROM and the FPGA register port must be on this bus too | M, I | See section 6, item 1 |

This matches the reset map in the classic firmware (0x4a -> PD0, 0xf2 -> PD3, 0xf0 -> PA3). The loader now uses
port D (the QFN56 FX2 has no port E).

### 2.4 SAA7113 video port (input; 8-bit ITU-R BT.656, 4:2:2, LLC = 27 MHz)

| VPO bit | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|---|
| SAA7113 pin | 22 | 21 | 20 | 19 | 15 | 14 | 13 | 12 |
| FPGA pin | 52 | 50 | 48 | 47 | 49 | 51 | 53 | 55 |

[M] for all eight. [B] agrees: capture configures 47-53 and 55 as inputs. The order is interleaved, so the
port mapping must follow the table, not the pin order. Each line has a 47 ohm series resistor (packs
RN5/RN6) between the decoder and a bus that the FPGA **shares with the ADV7179 encoder** [P]. The render
image drives these pins (playout into the encoder). So a capture design must keep 47-55 as inputs, and a
playout design may drive them only after the SAA7113 outputs are tri-stated over I2C.

### 2.5 EMP202 AC'97 link

| FPGA pin | Codec pin | Signal | Dir | Source | Vendor capture |
|---|---|---|---|---|---|
| 93 (CLK2) | 6 | BIT_CLK 12.288 MHz | in | M, B | global clock |
| 57 | 5 | SDATA_OUT | out | M, B | output, IOE register |
| 59 | 8 | SDATA_IN | in | M, B | input (render) |
| 61 | 10 | SYNC 48 kHz | out | M, B (10 k pull-down at the codec) | output, IOE register |
| - | 11 | RESET# | (FX2 PD3) | M | |

### 2.6 Register port and decoder/encoder I2C

- **FPGA 142 = SCL** of the bus with the SAA7113 (SCL pin 24, via ~50 ohm) and the ADV7179 (SCLOCK pin 21)
  [M]. **FPGA 143 = SDA** [B, I; SAA7113 23 / ADV7179 22 not measured yet].
- **The FPGA never drives SCL** [B, checked with Quartus]: an open-drain output, plain or with Cyclone's
  open-drain option, configures the pad as an output. The vendor capture and render images configure 142
  as an input and 143 as an output; the ohci image leaves both unused. So the FPGA is an **I2C slave at
  0xf0** on this bus.
- **The master is the FX2, without the FPGA's help** [vendor trace]: the vendor's cold boot writes the whole
  SAA7113 table three times *before* the FPGA bitstream is uploaded (`src/core/protocol_data.h`). At that
  point all FPGA pads are tri-stated.
- The meter confirms the FX2 bus reaches the decoder directly: FX2 I2C <-> SAA7113 pin 23 (SDA) [M; recorded
  against FX2 15 = SCL, but the adjacent FX2 pad 16 is SDA, so most likely SDA-SDA]. Header ST13 to FPGA 142
  read 500 k ohm, so how SCL reaches 142 (50 ohm to SAA7113 24) is not fully traced; the software test below
  settles it.
- **Done 2026-12-15 (5a): the decoder answers (version 0x11) before any design is loaded.** The test:
  cold device, our existing driver. `power_up()` reads the
  SAA7113 version over I2C before any FPGA design is loaded, and logs "video decoder at I2C 0x4a answered" or
  "does not answer before the FPGA design is loaded". If it answers, the FX2 masters the bus directly and
  our design only needs the 0xf0 slave. A pin-monitor design (all pads inputs, section 4) then shows 142/143
  toggling during the host's I2C traffic. Nothing is driven, so nothing can clash.
- FX2 PA3 -> 134 is the "reset 0xf0" line (config opcodes 03/04 address 0xf0, a global net in the vendor
  designs), and PA1 <- 133 an interrupt/status line from the FPGA, as in the classic firmware.
- **For own designs:** an I2C slave at 0xf0 on 142 (input only, never driven) and 143 (open-drain).

### 2.7 Pins to leave alone

- **PCI to the FW3226** (2.8). An own capture design must not drive them: their state while a non-PCI design runs (FW3226 reset level,
  pull-ups) is not known, so keep them as inputs.
- **47-56 except as inputs**: shared video bus (2.4). 54 and 56 are not VPO lines; probably ADV7179 sync/clock [I].
- 62, 58, 60: unknown (encoder or nothing), leave as inputs.
- 22/23 (MSEL), 20/21 (nCEO/nCE), JTAG 88-90/95: dedicated, not user pins.

### 2.8 PCI to the FW3226 (1394 link + PHY, PCI 32-bit target/master)

Measured [M] (FW3226 pin -> FPGA pin):

| Signal | FW3226 | FPGA | | Signal | FW3226 | FPGA |
|---|---|---|---|---|---|---|
| FRAME# | 37 | 100 | | C/BE0# | 58 | **111** |
| IRDY# | 39 | 99 | | C/BE1# | 47 | 94 |
| TRDY# | 40 | 98 | | C/BE2# | 36 | 91 |
| DEVSEL# | 41 | 97 | | C/BE3# | 23 | **75** (rechecked) |
| STOP# | 42 | 96 | | GNT# | 8 | 125 |
| PCLK | 11 | 92 (CLK3 input) **and FX2 13 (IFCLK, 50 ohm)** | | AD0 / AD1 | 69 / 68 | 67 / 68 |
| AD15 | 48 | 85 | | AD22 / AD23 / AD24 | 26 / 25 / 21 | 109 / 110 / 112 |
| PRST# | 7 | **FX2 PD2** (pin 47, 10 k pull-down) | | INTA# | 6 | 124 (+ FX2 PA7) |
| PAR | 46 | **129** (measured 2026-12-17; no pull-up on the board) | | | | |
| REQ# | 9 | not to the FPGA | | | | |

- The C/BE# lines are crossed (C/BE0# on 111, C/BE3# on 75); both are rechecked, so that is the layout.
- **The FX2 owns the 1394 reset** (PD2 -> PRST#). A design never has to drive it.
- **The FPGA is the arbiter** (GNT# on 125, an output in the ohci image). REQ# is not wired, so the design
  grants the bus whenever it is idle.
- **The PCI clock is the FX2's IFCLK** (30 MHz) [M]: FX2 13 -> 50 ohm -> FW3226 PCLK and FPGA 92 (CLK3).
  So the 1394 chip only gets a clock while the FX2 drives IFCLK (internal clock, IFCONFIG bit 5 = 1).
- **The AD set by counting [B + M]:** the ohci image drives 42 pads (67-79, 82-85, 91, 94, 96-100, 103-114,
  119-123, 125). Minus the 10 measured control pads (91, 94, 96-100, 75, 111, 125) that leaves **32 pads =
  AD[31:0]**. **PAR is 129** (measured 2026-12-17; the ohci image drives 129 too, so it is the 43rd driven
  pad when the count includes it). 126 is not PAR: it stayed 1 through odd-parity read data. The FW3226
  target-aborts an address phase with wrong parity whatever Command bit 6 says, so a host must drive PAR
  (pciprobe revision 2 does; revision 1 matched the floating PAR from the host, phase1-pci.md section 12).
- **Bit order from data:** a config read with IDSEL on each AD line in turn (IDSEL is a resistor to one AD
  line) returns the FW3226's known IDs and class code 0x0C0010 in scrambled order, and a script unscrambles
  it. Six AD lines are already measured as anchors (AD0/1/15/22/23/24).
- **PERR# (FW3226 44) and SERR# (45):** each has a "103" (10 k) resistor, probably a pull-up to 3.3 V; no trace to the FPGA seen (owner, photos, 2026-12-17). Not used by our designs. **REQ# (9):** not connected: no trace leaves the pin, neither outward nor under the IC (owner, photos, confirmed 2026-12-17). The FPGA arbiter must park GNT# on the FW3226 for it to master.
- GNT# is not connected to header ST13 (rechecked; the earlier record was a slip and is removed).

## 3. Loading an own design

1. **Toolchain:** Quartus II 11.0 Web Edition (the last with Cyclone I) in the OrbStack VM `re`
   (`~/altera/11.0/quartus/bin`, 32-bit x86 only), run under FEX-Emu through `fpga/tools/quartus/` (README
   there; ~2x faster than qemu-i386, same bitstream; the dv image ~4 min). Setup notes in
   `fpga-pinout-re.md` section 12. Device EP1C3T144C8. Speed grade 8 matches the board part (EP1C3T144C8N).
2. **Settings:** `source fpga/common/marvin700_pins.qsf` in the project's .qsf. It sets passive serial, no
   compression, an .rbf output, and unused pins as tri-stated inputs (the old Quartus default "output driving
   ground" would fight the FX2, decoder and codec).
3. **Size check:** the .rbf must be exactly **78,422 bytes** (`FPGA_BITSTREAM_BYTES`; Quartus 11.0 images are,
   with the same header and CRC layout as the vendor files).
4. **Lint before loading:** run `scripts/re/solve_coded.py classify` / `pin_table.py` on the .rbf. It shows
   per pad whether an output driver is enabled; nothing outside the allowed output list (FD bus, 127-132,
   57, 61, 143 open-drain, and later the PCI/encoder pins) may drive.
5. **Load:** the existing path `pinnacle_fpga_load(dev, path, fast)` (alt 0, opcode 05 = loader ready,
   78,422 bytes in chunks on EP 0x02, the FX2 bit-bangs PD4/PD5/PD6, then opcode 06 / CONF_DONE on PA0).
   Today the core picks the file by model (`fpga-capture.bin`); add a CLI/dev option to load an arbitrary
   file (small change in `src/core` / `src/cli`; not done yet).
6. If the design has no I2C slave at 0xf0, the fast-load path just waits its full 1.1 s and carries on.
   `pinnacle_analog_open()` will fail its register writes, so test designs need their own small host tool
   or CLI mode.

## 4. Suggested first designs (in order)

1. **FIFO sign of life.** IFCLK clocks a byte counter. In alt 3 it writes to EP2 (FIFOADR = 00) with SLWR
   while FLAG "full" is clear and sends PKTEND every N bytes. All other pins stay inputs. The host reads EP
   0x82 and checks the counter sequence. This proves the clock, FD order, strobes, flag polarity and the
   maximum rate (expect up to ~30 MB/s burst, 512-byte packets).
2. **Pin monitor.** All pads are inputs. A mux, selected by a counter, streams every pad's level plus an
   edge counter over the FIFO. Then the host toggles FX2 PA/PD lines, resets the codec (opcode 03/04 0xf2),
   enables the SAA7113 output over I2C and so on. This finds or confirms 142/143, SYNC and the encoder
   lines with no risk, and it doubles as a live logic analyser for the remaining unknowns.
3. **Raw video.** Sample VPO[7:0] on LLC (CLK1), sync to IFCLK through a small M4K FIFO (the EP1C3 has 13
   M4K, ~6.5 KB) and stream to EP 0x82. Active video PAL is 720 x 2 x 576 x 25 = 20.7 MB/s (fits under the
   30 MB/s FIFO ceiling); full BT.656 with blanking at 27 MB/s is marginal.
4. **Audio.** AC'97 controller (SYNC/SDATA_OUT frames on BIT_CLK, slots 3/4 PCM from SDATA_IN), stream to EP
   0x86.
5. **Drop-in capture.** Same register block at 0xf0 and the same stream format as the vendor design
   (`docs/reference/analog.md`) so `pinnacle_analog_open()` works unchanged. Then add what the vendor design lacks
   (for example other formats, VBI lines, or a different audio rate).

## 4a. Status (2026-12-15): rawcap built and working

`fpga/rawcap` is designs 1 and 3 combined, plus audio (design 4): raw SAA7113 ADC samples (VIPB = 1)
and AC'97 line-in, in 512-byte packets with a sequence number, on EP 0x82 in alt 3. It also has an I2C
slave at 0xf0 for configuration. Host tool: `MarvinRawCapture` ([docs/reference/rawcap.md](../reference/rawcap.md)).
Confirmed on the 700-USB:

- **FD order** (144 = FD7, 1..7 = FD6..FD0): right. 56 M test-pattern bytes arrived in order.
- **Flags:** FLAGB = full of the FIFOADR-selected FIFO, active-high; the strobes are active-high (the
  classic-firmware values hold on the 700 firmware). After FIFO reset (opcode 08) the AUTOIN packets
  are 512 bytes and aligned.
- **I2C slave at 0xf0** on 142 (SCL, input) / 143 (SDA, open drain): the FX2's config opcodes 01/02
  read and write it.
- **VPO bit order** (2.4): right. The raw Y shows clean 864-sample lines and the picture.
- **AC-link:** codec ready, 48 kHz frames, the AC'97 register path works. With no audio connected the
  samples are only noise, so the level has not been checked.
- **Rate:** 27.6 MB/s sustained (92 % of the 30 MB/s IFCLK ceiling) with no drops in 60 s.

## 5. Open points

1. **The FX2-to-FPGA command protocol** (2.6): disassemble the EEPROM firmware. It is needed for a drop-in
   capture design and for decoder setup through the existing host code.
2. ~~Flag polarity and assignment on the 700 firmware~~: settled by rawcap (4a).
3. ADV7179 (playout) lines: 54, 56 and maybe 58/60/62 [I], plus the encoder's clock and reset.
4. PCI: the source of PCLK, the C/BE3# conflict and AD0 (section 6), then the bit order from a config read.
5. The 500/510 boards: same FPGA pinout assumed (same images); spot-check FD and IFCLK on a 510.

## 5a. Hardware check with the vendor designs (2026-12-15, macOS, 700-USB behind a hub)

All three vendor designs load and every IC answers through the existing tools:

| Design | Command | Result |
|---|---|---|
| capture | `MarvinCaptureCLI --debug -i composite --wait wallclock=00:00:05` | upload 1.0 s, decoder table written, SAA7113 status 0x1f read (0xc0: no signal, 50 Hz), 128 frames of the read loop, exit 0 |
| render | `MarvinPlayoutAnalog --debug --bars` | ADV7179 at 0x54 answers (regs 00..18 `05 90 00 08 ...`), bars at 40.00 ms/frame, 247 frames, 0 repeated |
| ohci | `MarvinCaptureCLI --debug --rew --wait` | FW3226 link up: vendor status 0x81, config ROM read (GUID 36959603128d3000), self-ID done, node 0 of 1; exit 3 only because no camera was attached |

**Cold-start I2C test (2.6): passed.** After a replug, the analog command as the first run went through
`power_up()` (0c answered 01) and logged "video decoder at I2C 0x4a answered, chip version 11" **before**
the FPGA upload. So the FX2 masters the decoder bus on its own; an own design needs only the 0xf0 slave on
142/143 (and may leave the bus alone entirely if it needs no registers).

The 700 has warm start disabled (`warm_ok`), so every run re-uploads (about 2-3 s).

## 6. Things that need rechecking (possible mistakes)

**Before the first power-up with an own design: nothing.** Safety comes from the rule "drive only pads the
vendor capture image drives on this same board": FD (144, 1-7), 127-132, 57, 61. Everything else stays a
tri-stated input (`marvin700_pins.qsf` sets that). That includes 133/134 (PA1/PA3, possibly the I2C bus),
47-56 (shared video bus) and the PCI pads. Lint every image with `solve_coded.py classify` before loading.

**Before building the video path: nothing to measure.** The I2C question (2.6) is settled safely in
software: a cold start with the existing driver shows whether the FX2 reaches the decoder without the FPGA.

**Before building the 1394 path: nothing left to measure.** The PCI clock source (IFCLK) and the GNT# record
were settled in the fifth session; items 1-3 below are done.

1. **C/BE3# (FW3226 pin 23) recorded on FPGA 75.** The order on the FW3226 side is AD24 (21, measured 112),
   C/BE3# (23), AD23 (25, measured 110), so C/BE3# belongs on **111**. The photos put C/BE0# (58) on 75.
   Probably a slip of the probe or a mis-click: measure 23 against 111 and 75, and 58 against 75.
2. **AD0 (FW3226 pin 69): "160 k to a plane, not to the FPGA".** AD0 must reach the FPGA (photos: 67). Either
   the probe sat on pin 70 (PCI_VIOS, tied to the 3.3 V plane, which would explain 160 k through the chip) or
   the FW3226 pinout differs from the FW322 07 datasheet here. Measure pins 68, 69 and 70 against FPGA 67/68.
3. **PCLK source:** FW3226 11 / FPGA 92 against FX2 54 (CLKOUT), FX2 13 (IFCLK) and FPGA 125.
4. **Decoder I2C:** FPGA 142/143 against SAA7113 24 (SCL) / 23 (SDA), and against the ADV7179's I2C pins.
5. **PD1/PD2 recorded against FPGA pins 136/138.** Those are FPGA ground pins; the notes say "10 k to
   ground", so the entries mean "pulled down", not an FPGA connection.
6. **VPO bit order** is interleaved (47=3, 48=2, 49=4, 50=1, 51=5, 52=0, 53=6, 55=7). No measurement needed:
   the pins are inputs, so a wrong order is harmless, and one raw capture settles it (blanking 0x80/0x10,
   SAV/EAV `FF 00 00 XY` with 8 valid XY values, no 00/FF in data: brute-force the 8! orders).
7. **The FD bus order** (144 = FD7, 1..7 = FD6..FD0) rests on photos + bitstream only. Design 1 confirms it at
   no risk.
