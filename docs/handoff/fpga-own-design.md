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

- **Everything a capture design needs is known.** That covers the FX2 slave-FIFO bus, the three clocks, the
  SAA7113 video port and the AC'97 link. Two pins are inferred, not measured: AC'97 SYNC (61) and the I2C
  register port (142/143). Measuring them takes a few minutes (section 6).
- **No FX2 firmware change is needed.** The 700/510 EEPROM firmware already loads any 78,422-byte
  passive-serial image through `pinnacle_fpga_load()`; Quartus 11.0 produces exactly that size.
- **The data paths can stay format-compatible.** A design that sends the same stream format on EP 0x82 /
  0x86 (`docs/analog.md`) and keeps the register block at I2C 0xf0 works with the existing host code.
  Simpler test designs can use any format.
- **Not yet mapped:** the PCI bus to the FW3226 (only needed for an own 1394 design; photo tracing in
  progress, `board-nets-pci-700usb.md`), the ADV7179 encoder lines (playout) and the pins of section 5.4.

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
| 61 | 10 | SYNC 48 kHz | out | **B, I** (codec side has a 10 k pull-down [M]) | output, IOE register |
| - | 11 | RESET# | (FX2 PD3) | M | |

### 2.6 Register port (I2C slave, address 0xf0)

The host talks to the capture block over the FX2's I2C master (config opcodes 01/02, address 0xf0 /
0xf1; `src/core/pinnacle_analog.c`, `docs/analog.md`). After a load `pinnacle_fpga_load()` polls a 1-byte
read of 0xf0 to see the design come up. Candidate pins [B, P, I]: **SCL = 142** (registered input in
capture), **SDA = 143** (input + output + OE in capture and render, i.e. open-drain). Both arrive from the
I2C side of the board on bottom-layer traces [P]. The FX2-to-142/143 link is **not measured yet** (section 6,
item 1).

### 2.7 Pins to leave alone

- **PCI to the FW3226**: about 42 pads in 67-79, 82-85, 91, 94, 96-100, 103-114, 119-123, 125 (+126) [B];
  photo trace in `board-nets-pci-700usb.md` (PRST# -> 123, GNT# -> 122, INTA# -> 124 shared with FX2 PA7,
  AD/CBE bundles on 67-85, 103-114 and 119-121; continuity list in the net tracer). An
  own capture design must not drive them: their state while a non-PCI design runs (FW3226 reset level,
  pull-ups) is not known, so keep them as inputs.
- **47-56 except as inputs**: shared video bus (2.4). 54 and 56 are not VPO lines; probably ADV7179 sync/clock [I].
- 62, 58, 60: unknown (encoder or nothing), leave as inputs.
- 22/23 (MSEL), 20/21 (nCEO/nCE), JTAG 88-90/95: dedicated, not user pins.

## 3. Loading an own design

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

1. FX2 I2C to the FPGA (142/143) and to the SAA7113: see section 6, item 1.
2. AC'97 SYNC = 61: inferred.
3. Flag polarity and assignment on the 700 firmware: the classic-firmware values are assumed. Design 1 settles it.
4. ADV7179 (playout) lines: 54, 56 and maybe 58/60/62 [I], plus the encoder's clock and reset. Trace or measure when playout matters.
5. PCI to the FW3226 for an own 1394 design: being traced from the photos (`board-nets-pci-700usb.md`), then a
   short continuity list.
6. The 500/510 boards: same FPGA pinout assumed (same images); spot-check FD and IFCLK on a 510.

## 6. Things that need rechecking (possible mistakes)

1. **"FX2 SCL/SDA only reach the ST13 header."** This cannot be the whole story. The host reaches the
   SAA7113 (0x4a), the EEPROM and the FPGA block (0xf0) through the FX2 I2C master, so these lines must
   reach those chips. Most likely there are series resistors (22-100 ohm) that stop the meter beeping.
   Recheck in resistance mode: FX2 15/16 against FPGA 142/143 and against the SAA7113 SCL/SDA pins.
2. **PD1/PD2 recorded against FPGA pins 136/138.** Those are FPGA ground pins; the notes say "10 k to
   ground", so the entries mean "pulled down", not an FPGA connection. They are listed that way in
   `board-connections-700usb.txt`.
3. **VPO bit order** is interleaved (47=3, 48=2, 49=4, 50=1, 51=5, 52=0, 53=6, 55=7). No measurement needed:
   the pins are inputs, so a wrong order is harmless, and one raw capture settles it. Blanking carries
   0x80/0x10 (bits 7 and 4). SAV/EAV codes `FF 00 00 XY` allow only 8 XY values (bit 7 = 1, bits 3-0 =
   protection bits of F/V/H). Data never contains 00/FF. Brute-forcing all 8! = 40,320 permutations
   against a capture leaves the right one, which is then fixed in the design.
4. **SYNC (U1 10)** has no recorded FPGA end. Measure U1 10 against FPGA 61 (expected).
5. **IFCLK series value** "50 ohm" is presumably a 47-51 ohm series resistor. That is fine, but an own design
   should not drive pin 16 (it is a dedicated input anyway).
6. **BIT_CLK = FPGA 93** was clicked on a tracer marker that sat half a pitch off (`chips.py` had the
   right-hand row of the FPGA at the wrong pitch; fixed). The bitstream agrees (CLK2 93 is a global clock
   in capture/render), but measure U1 6 against 93 once. Pins 86/87 were within 0.3 pitch and are fine.
7. **The FD bus order** (144 = FD7, 1..7 = FD6..FD0) rests on photos + bitstream only. Design 1 confirms it
   at no risk (FD is FPGA-driven in capture mode); measure FX2 18 against FPGA 7 if in doubt.
