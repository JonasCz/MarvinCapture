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
- **The FX2's I2C does not reach the FPGA or the SAA7113** [M]: it goes only to the EEPROM and header ST13.
  So the "I2C" the host sends to 0x4a (SAA7113) and 0xf0 (capture block) is forwarded by the EEPROM firmware
  to the FPGA by another route, and the FPGA itself is the I2C master for the decoder (2.6). That forwarding
  protocol is the one missing piece for a drop-in replacement of the vendor capture design. It needs the
  EEPROM firmware: dump it (the FX2 reads it through config opcode `80`, or a clip on ST13) and disassemble it
  with `scripts/re/dis8051.py`.
- **No FX2 firmware change is needed to load a design.** The 700/510 EEPROM firmware loads any 78,422-byte
  passive-serial image through `pinnacle_fpga_load()`; Quartus 11.0 produces exactly that size. Designs that
  only use the slave FIFO (section 4, designs 1-3) need nothing else.
- **PCI to the FW3226:** the control lines are measured (2.8); the AD/C/BE#/PAR set is pinned down by
  counting; the bit order follows from a first config read. Four rechecks remain (section 6).

## 2. Pin map

Directions are as seen from the FPGA. "Vendor" says how the vendor capture image (and, where useful, the
ohci or render image) configures the pad [B].

### 2.1 Clocks

| FPGA pin | Net | Other end | Freq | Source | Vendor |
|---|---|---|---|---|---|
| 16 (CLK0) | IFCLK | FX2 pin 13 (~50 ohm series) | 30 MHz, FX2-driven (IFCONFIG 0xA3) | M, B | global clock in all three images |
| 17 (CLK1) | LLC | SAA7113 pin 17 via R53 | 27 MHz (line-locked) | M | invisible in bitstreams (CLK1 is the mux default), consistent |
| 93 (CLK2) | BIT_CLK | EMP202 pin 6 | 12.288 MHz, codec is master (24.576 MHz crystal) | M, B | global clock in capture and render |

There is no FPGA oscillator. A design can run off IFCLK (always present when the FX2 runs) or use the PLL
(PLL1, inputs CLK0/CLK1) to make other frequencies.

### 2.2 FX2 slave FIFO (8-bit, synchronous, IFCLK domain)

| FPGA pin | FX2 pin | FX2 signal | Dir | Source | Vendor capture |
|---|---|---|---|---|---|
| 7, 6, 5, 4, 3, 2, 1, 144 | 18-25 | FD0 .. FD7 (PB0-PB7) | bidir | P (bundle order), B | outputs with IOE output register |
| 127 | 1 | SLRD | out | M | output |
| 128 | 2 | SLWR | out | M | output |
| 132 | 35 | SLOE (PA2) | out | M | output |
| 130 | 37 | FIFOADR0 (PA4) | out | M | output |
| 131 | 38 | FIFOADR1 (PA5) | out | M | output |
| 129 | 39 | PKTEND (PA6) | out | M | ohci only |
| 141 | 29 | FLAGA (CTL0) | in | M, P | |
| 140 | 30 | FLAGB (CTL1) | in | M, P | |
| 139 | 31 | FLAGC (CTL2) | in | M | |
| 124 | 40 | FLAGD / SLCS# (PA7) | in | M | input in ohci. The same net is the FW3226 **INTA#** (U3 pin 6) [P], so PA7 is the 1394 interrupt to the 8051 and to the FPGA, not a FIFO flag. An own design must never drive it. |

FIFOADR: 00 = EP2, 01 = EP4, 10 = EP6, 11 = EP8. Alt setting 3 (analog capture): EP2 = EP 0x82 video IN,
EP6 = EP 0x86 audio IN, AUTOIN 512-byte packets; a short packet needs PKTEND. Flag assignment and polarity
per alt setting are from the classic (Deluxe) firmware (`fpga-pinout-re.md` section 4): in alt 2/3,
FLAGA/B/C = programmable / full / empty of the FIFO selected by FIFOADR, active-high. Check them once on the
700 firmware with a test design (section 4, design 1) before relying on them.

### 2.3 FX2 GPIO and resets

| Net | FX2 pin | Goes to | Source | Notes |
|---|---|---|---|---|
| PA3 | 36 | FPGA 134 (DPCLK) | M, B | A global net in capture/render, a registered input in ohci: the "reset 0xf0" line (config opcodes 03/04 addr 0xf0 assert/release it). Use it as the design reset; active-high in the Deluxe firmware [I]. |
| PA1 / INT1# | 34 | FPGA 133 | M, B | An FPGA output in all three images: an interrupt/status line to the 8051. Leave it as an input until its meaning is known. |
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

### 2.6 Register port and decoder I2C (corrected after the second measurement)

The host addresses the SAA7113 (0x4a) and the capture block (0xf0) with config opcodes 01/02
(`src/core/pinnacle_analog.c`, `docs/analog.md`), and `pinnacle_fpga_load()` polls a 1-byte read of 0xf0
after a load. But the FX2's I2C pins (15/16) reach **only the EEPROM and header ST13**, and not FPGA 142/143
[M]. So:

- **FPGA 142/143 are most likely the FPGA's own I2C master to the SAA7113 (SDA pin 23, SCL pin 24) and
  probably the ADV7179** [P: both come from the decoder/encoder side; B: 143 in + out + OE, 142 input; I].
  Measure 142/143 against SAA7113 24/23 to confirm.
- **Most likely the 700/510 firmware bit-bangs I2C on PA3 (SCL) and PA1 (SDA)** [I]. The same capture
  image runs on the Deluxe, whose FX2 reaches the FPGA's 0xf0 slave over plain I2C, so the slave sits on the
  same FPGA pins on every board. On the 700, the only FX2 lines that reach the FPGA outside the slave FIFO
  are PA3 -> 134 and PA1 -> 133. In the bitstream, 134 is a global net (a slave clocked by SCL) and 133 has
  an output driver (SDA). If PA3/PA1 also reach the SAA7113 (SCL 24 / SDA 23), that bus is the decoder's I2C
  and the register port is plain I2C at 0xf0 on 133/134: no unknown protocol. Measure FX2 36/34 against
  SAA7113 24/23 (in the net tracer).
- Otherwise: **the FX2-to-FPGA command link is FX2 PA3 -> FPGA 134 and FX2 PA1 <-> FPGA 133** [I]. These are the only
  FX2 lines left that reach the FPGA outside the slave FIFO. PA3 drives a global net in the capture and
  render images, as a serial clock would; 133 has an output driver in all three. Config opcodes 03/04 with
  address 0xf0, read as "reset the capture block" in the classic firmware, toggle PA3. An alternative is
  that the 8051 writes the commands into the FIFO path. The EEPROM firmware decides; until it is
  disassembled, own designs that need register access can use their own scheme over the FIFO (EP2/EP6 OUT
  in alt 1/2).

### 2.7 Pins to leave alone

- **PCI to the FW3226** (2.8). An own capture design must not drive them: their state while a non-PCI design runs (FW3226 reset level,
  pull-ups) is not known, so keep them as inputs.
- **47-56 except as inputs**: shared video bus (2.4). 54 and 56 are not VPO lines; probably ADV7179 sync/clock [I].
- 62, 58, 60: unknown (encoder or nothing), leave as inputs.
- 22/23 (MSEL), 20/21 (nCEO/nCE), JTAG 88-90/95: dedicated, not user pins.

### 2.8 PCI to the FW3226 (1394 link + PHY, PCI 32-bit target/master)

Measured [M] (FW3226 pin -> FPGA pin): FRAME# 37 -> **100**, IRDY# 39 -> **99**, TRDY# 40 -> **98**, DEVSEL# 41 ->
**97**, STOP# 42 -> **96**, C/BE1# 47 -> **94**, C/BE2# 36 -> **91**, AD15 48 -> **85**, AD22 26 -> **109**, AD23 25 ->
**110**, AD24 21 -> **112**, PCLK 11 -> **92 (CLK3, a dedicated clock input)**. INTA# 6 -> 124, shared with FX2 PA7
[P, M on the FX2 side]. REQ# 9 has no direct FPGA connection [M].

**Pin set by counting [B + M].** The ohci image drives exactly 42 pads: 67-79, 82-85, 91, 94, 96-100, 103-114,
119-123 and 125. Eight of them are the measured control lines (100, 99, 98, 97, 96, 94, 91, and C/BE3#, see
below). That leaves **34 pads for 34 signals: AD[31:0], C/BE0# and PAR**. So PRST# and GNT# are probably not
FPGA pins: the photo guess "PRST# 123, GNT# 122" contradicts the count, and the arbiter grant is probably
tied active. **PCLK is an input to the FPGA**, so it comes from elsewhere: the FX2 CLKOUT (pin 54, 24/48
MHz) is the obvious candidate, or the IFCLK net. The vendor ohci image clocks its PCI side from CLK3 (a
global clock in the bitstream), which fits.

**Bit order from data.** The order of the 34 is then settled by test, not by more measuring. A config read
with IDSEL on each AD line in turn (IDSEL is a resistor to one AD line) returns the FW3226's known IDs and
class code 0x0C0010 in a scrambled order, which a script unscrambles. PAR is the even parity of AD and C/BE#.
C/BE0# wrong only turns a config read into a write of read-only register 0, which is harmless.



1. **Toolchain:** Quartus II 11.0 Web Edition (the last with Cyclone I) in the OrbStack VM `re`
   (`~/altera/11.0/quartus/bin`, 32-bit, runs under qemu-i386; ~20 s per small compile). Setup notes in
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
   (`docs/analog.md`) so `pinnacle_analog_open()` works unchanged. Then add what the vendor design lacks
   (for example other formats, VBI lines, or a different audio rate).

## 5. Open points

1. **The FX2-to-FPGA command protocol** (2.6): disassemble the EEPROM firmware. It is needed for a drop-in
   capture design and for decoder setup through the existing host code.
2. Flag polarity and assignment on the 700 firmware: the classic-firmware values are assumed. Design 1 settles it.
3. ADV7179 (playout) lines: 54, 56 and maybe 58/60/62 [I], plus the encoder's clock and reset.
4. PCI: the source of PCLK, the C/BE3# conflict and AD0 (section 6), then the bit order from a config read.
5. The 500/510 boards: same FPGA pinout assumed (same images); spot-check FD and IFCLK on a 510.

## 6. Things that need rechecking (possible mistakes)

**Before the first power-up with an own design: nothing.** Safety comes from the rule "drive only pads the
vendor capture image drives on this same board": FD (144, 1-7), 127-132, 57, 61. Everything else stays a
tri-stated input (`marvin700_pins.qsf` sets that). That includes 133/134 (PA1/PA3, possibly the I2C bus),
47-56 (shared video bus) and the PCI pads. Lint every image with `solve_coded.py classify` before loading.

**Before building the video path: one question.** Where does the SAA7113's I2C come from? FX2 36/34
(PA3/PA1) against SAA7113 24/23; if not there, FPGA 142/143 against them. The decoder outputs nothing
until it is set up over I2C. If the bus is on PA3/PA1, the existing driver sets it up whichever design is
loaded. If it is on 142/143, our design must forward I2C first. These are the only items left in the net
tracer's crucial list.

**Before building the 1394 path:** items 1-3 below, plus where PRST# (FW3226 7) and GNT# (8) go: the photos
put them on FPGA 123/122, but the pin count (2.8) says they are not FPGA pins. If they are, two of the
AD/C/BE#/PAR signals sit elsewhere. All of these are in the net tracer's crucial list.

Done and confirmed in the second session: SYNC = 61, BIT_CLK = 93; the FX2 I2C was rechecked (EEPROM and
header only).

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
