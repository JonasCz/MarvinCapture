# Board schematic: the Marvin boards (500 / 510 / 700 / 710-USB and MovieBox Deluxe)

The one document for what is wired to what on the boards: chips, every known connection with the pin
number on both ends, the FPGA pad map, passives, clocks, resets, power, the per-model differences, and how
each fact was established. It replaces the board notes that were spread over `docs/handoff/`
(board-unknowns, board-nets-700usb, board-nets-pci-700usb, board-map-runbook, the pin-map parts of
fpga-own-design and fpga-pinout-re, and `fpga-re-data/board-connections-700usb.txt`).

The board that was photographed and continuity-measured is a **700-USB** (Marvin-CR, PCB 5101 8830-1.1).
The 500 was checked with the pin monitor and the PCI bit-order solve; the MovieBox Deluxe with the pin
monitor and our images. The 510 runs our firmware and images (owner, 2026-12-21); the 710 is untested, but it is
the 510's PCB with the video-out parts populated.

Quartus pin assignments for our images: [`fpga/common/marvin700_pins.qsf`](../fpga/common/marvin700_pins.qsf)
(and the designs' own `.qsf` files). Data sheets: `docs/datasheets/` (local only, not in git).

**Confidence tags** (in every table and in the diagrams):
**M** continuity measured on the unpowered board (owner, net tracer, 2026-12-15 to 2026-12-17);
**H** proven on hardware: an image or experiment that only works if the wire is there;
**P** board photo (traced on the registered top/bottom photos, 50 px/mm);
**B** vendor bitstream decode (how the vendor images configure the pad);
**V** vendor FX2 firmware (disassembly); **Q** data-sheet fact; **I** inference.

## 1. Diagrams

500 / 510 / 700 / 710-USB (700 measured):

![500/510/700/710-USB board schematic](board-schematic-700usb.svg)

MovieBox Deluxe:

![MovieBox Deluxe board schematic](board-schematic-deluxe.svg)

Line styles: **solid** = measured, clearly seen on the board, or used by our images / software and working
as expected; **dashed** = a real guess (on the 700 only the ST5 JTAG pin names; on the Deluxe the parts
nothing has exercised yet). Buses
carry their pin lists at both ends; the PCI table in each diagram has every AD line.

## 2. Chips (700-USB)

| Ref | Part | Package | Role | I2C | Clock |
|---|---|---|---|---|---|
| U4 | Altera Cyclone **EP1C3T144C8N** | TQFP-144, 0.5 mm | FPGA; no configuration flash, loaded by the FX2 in passive serial on every open | slave 0xf0 in our images (and the vendor's) | none of its own: IFCLK, LLC, BIT_CLK |
| FX2 (refdes not read for certain; "U11" is printed next to it) | Cypress **CY7C68013A-56LFXC** (FX2LP) | QFN-56 | USB 2.0, slave FIFO, I2C master, all reset lines, power enable | master | Q3 24.000 MHz (pins 4/5) |
| (refdes not recorded) | 24LC64-class boot EEPROM | SO-8 | C2 boot image (vendor FX2 firmware) and the 1394 GUID at 0x1FE8 | 0x51 (2-byte address) | - |
| U3 | Agere **LFW3226-100** (FW3226; FW3227 on the 510) | TQFP-100 | 1394a OHCI link + PHY, 32-bit PCI | - | Q1 24.576 MHz (XI/XO 93/94); PCI clock = IFCLK |
| U6 | Philips **SAA7113H** | QFP-44, 0.8 mm | video decoder | 0x4a | Q2 24.576 MHz (31/32); makes LLC 27 MHz |
| U7 | Analog Devices **ADV7179KCPZ** (700/710 only) | LFCSP-40 | video encoder (composite + S-video out) | 0x54 (ALSB low) | CLOCK = LLC |
| U1 | eMPIA **EMP202** | LQFP-48 | AC'97 codec | - (AC-link) | XTL-IN = LLC (27 MHz mode) |
| U2 | SO-8, marking "472"? | SO-8 | between U3 and the 1394 jack, probably cable power (not traced) | - | - |

Pin numbering: FX2 = QFN-56; U3 = the FW322 07 T100 data sheet (the FW3226's own sheet is not available;
every measured U3 pin agrees with it; summary in [fpga-images.md](reference/fpga-images.md#fw3226-data-sheet-facts));
U7 = LFCSP-40 (orientation confirmed by the measured U7 21 - FPGA 142). FPGA numbers are pads throughout.

Package orientation on the 700 photos (only matters for probing): U4 pin 1 top-left; FX2 pin 1 top side,
right end; **U3 pin 1 top-right** (the 1394 termination RN2 sits at pins 82-86, the crystal Q1 at 93/94);
U6 pin 1 right side, bottom end; U1 pin 1 bottom side, left end; U7 pin 1 bottom side, left end.

## 3. Connections (500 / 510 / 700 / 710; measured on the 700)

### 3.1 Clocks

| Net | Source | Destinations | Freq | Conf |
|---|---|---|---|---|
| IFCLK | FX2 13 (IFCONFIG 0xA3: internal clock driven out) | U4 16 (CLK0) via ~50 Ω; **and** U3 11 PCLK + U4 92 (CLK3) via a second ~50 Ω | 30 MHz (48 MHz with our 48 MHz images) | M (both branches), H |
| LLC | U6 17 via **R53** (~50 Ω) | U4 17 (CLK1), U7 1 CLOCK, U1 2 XTL-IN | 27 MHz, line-locked to the source; free-running from Q2 without one | M (U6 17 - U4 17 - U7 1 one net), H (encoder bars die with the SAA7113 in reset: E5; BIT_CLK stops too: E3) |
| BIT_CLK | U1 6 | U4 93 (CLK2) | 12.288 MHz = LLC x 512/1125: AC'97 frames at 48.000 kHz locked to the video clock | M, H |
| PCI clock | the IFCLK branch above | U3 11, U4 92 | 30 MHz (the FW3226 is rated 33 MHz max) | M |

There is **no FPGA oscillator and no 27 MHz crystal**: the crystals are Q3 24.000 MHz (FX2), Q1 24.576 MHz
(FW3226), Q2 24.576 MHz (SAA7113). The EMP202 has no crystal: it runs in its 27 MHz mode from LLC (XTL-OUT
to ground, strap register 28 = 0601). So the 1394 chip only gets a clock while the FX2 drives IFCLK, and
the codec and encoder only while the SAA7113 runs (it must stay powered and clocking during playout). Two
pairs of clock pads sit next to each other in the package (16/17 IFCLK/LLC, 92/93 PCI clock/BIT_CLK); all
four are driven by other chips. Our images take the PCI clock from pad 16 and leave 92 unused.

### 3.2 FX2 slave FIFO (8-bit, synchronous to IFCLK)

| FX2 pin | FX2 signal | U4 pad | Dir (seen from the FPGA) | Conf |
|---|---|---|---|---|
| 18-25 | PB0-PB7 = FD0-FD7 | **7, 6, 5, 4, 3, 2, 1, 144** (FD0 = 7 ... FD6 = 1, FD7 = 144) | bidir | P (7-trace bundle, order preserved), H (test patterns arrive in order) |
| 1 | RDY0 / SLRD | 127 | out | M |
| 2 | RDY1 / SLWR | 128 | out | M |
| 35 | PA2 / SLOE | 133 | out (our images hold it low) | M (2026-12-17) |
| 37 | PA4 / FIFOADR0 | 131 | out | M (2026-12-17), H (131 high = EP4) |
| 38 | PA5 / FIFOADR1 | 132 | out | H (EP6 reached with 132 high) |
| 39 | PA6 / PKTEND | 130 | out | M (2026-12-17) |
| 29 | CTL0 / FLAGA | 141 | in | M, P |
| 30 | CTL1 / FLAGB | 140 | in | M, P |
| 31 | CTL2 / FLAGC | 139 | in | M |
| 40 | PA7 / FLAGD / SLCS# | **124** | in | M; H: pad 124 follows FLAGD (182 edges in ~6 s with the FW3226's IntMask 0), **not** INTA# |

FIFOADR: 00 = EP2, 01 = EP4, 10 = EP6, 11 = EP8. Flags and strobes are active-high in alt 2/3 (FLAGB = full
of the FIFOADR-selected FIFO; proven by rawcap). FX2 RDY0 and RDY1 are not connected to each other (M).

### 3.3 FPGA configuration (passive serial, bit-banged by the FX2 on port D)

On the 500, 510, 700 and 710 the FX2 loads the FPGA through PD4-PD7 and PA0 (measured on the 700, loads work on
the 500, 510 and 700; the 710 is the 510's PCB, untested). Only the Deluxe differs: it loads through port E
(section 8.2), and there PD4-PD7 are the vendor's mode lines with unknown nets.

| FX2 pin | FX2 port | U4 pad | FPGA pin | Conf |
|---|---|---|---|---|
| 49 | PD4 | 24 | DCLK | M |
| 50 | PD5 | 13 | DATA0 | M |
| 51 | PD6 | 14 | nCONFIG | M |
| 52 | PD7 (input) | 87 | nSTATUS | M |
| 33 | PA0 / INT0# (input) | 86 | CONF_DONE (pull-up R64 on the FPGA side) | M |

Dedicated pads not connected to the FX2: 20 nCEO, 21 nCE, 22/23 MSEL0/1 (strapped for passive serial; not
measured). The image is 78,422 bytes, uncompressed. Our firmware writes port D only as whole bytes and never
drives PD6 low outside a load (`fx2fw/src/board.h`).

### 3.4 FX2 GPIO: resets, power enable, other lines

| FX2 pin | Port | Goes to | Active | Conf | Notes |
|---|---|---|---|---|---|
| 34 | PA1 / INT1# | **power enable of the FPGA and the analog section** | low | H (700, A/B in one plug cycle, and 500, `fw-power cycle`, 2026-12-18) | Not an FPGA pad (FX2 34 against pads 10-12 reads only the LED path). Vendor boot PA1 = 1 (off), `0c 01` sets 0, `0c 00` back to 1. With PA1 = 1 nSTATUS stays low and no load starts; a PWM on PA1 browned the FPGA out. The front LED only shows that rail. 510: works (our POWER op and loads run on it); 710: untested, the 510's PCB |
| 36 | PA3 / WU2 | U4 134 (DPCLK2) | high = hold | M, H | the "reset 0xf0" line (config ops 03/04 address f0); our images use it as the soft reset / I2C-block reset |
| 45 | PD0 | U6 40 CE | low = held | M | ops 03/04 address 4a |
| 46 | PD1 | U7 20 RESET# | low | H (E4: `reset 54` returns MR1 to its reset value 0x58); 10 k pull-down M | holds the encoder in reset while port D is hi-Z |
| 47 | PD2 | U3 7 PRST# | low | M; 10 k pull-down M | the FX2 owns the 1394 reset; no FPGA pad |
| 48 | PD3 | U1 11 RESET# | low | M | ops 03/04 address f2 |
| 49-52, 33 | PD4-PD7, PA0 | FPGA configuration | | M | section 3.3; unknown nets only on the Deluxe (section 8.2) |
| 54 | CLKOUT | unused | | I | IFCLK is the clock |
| 42 | RESET# | RC network (C105) | low | P | |
| 44 | WAKEUP | not traced | | | |
| 8 / 9 | D+ / D- | USB | | | |
| 4 / 5 | XTALOUT / XTALIN | Q3 24.000 MHz | | P | |

Our firmware lets the host change PA3 and PD0-PD3 only; PA1 moves only through the POWER op (`fx2fw/src/board.h`).

### 3.5 I2C bus

One bus, mastered by the FX2 (100 kHz in the vendor firmware, 400 kHz in ours):

| Device | SCL | SDA | Conf |
|---|---|---|---|
| FX2 (master) | 15 | 16 | |
| Boot EEPROM 0x51 | SCL | SDA | owner note (FX2 15/16 go to the header and the EEPROM); H (the GUID and firmware are read from it) |
| Header ST13 | S (left pin) | S (right pin, square pad) | M (FX2 15 - ST13 SCL, FX2 16 - ST13 SDA) |
| U6 SAA7113 0x4a | 24 | 23 | SDA: M (recorded against FX2 15; the adjacent pad 16 is SDA: SDA-SDA); SCL: M to U4 142 via ~50 Ω |
| U7 ADV7179 0x54 | 21 SCLOCK | 22 SDATA | SCLOCK: M (= U4 142); SDATA: H (the chip answers) |
| U4 FPGA (slave 0xf0) | **142** (input only, never driven) | **143** (open drain) | 142: M; 143: H (the slave works in every image) |

The FX2 reaches the decoder before any FPGA image is loaded (H: the vendor driver and ours read the
SAA7113 version 0x11 first). FX2 SCL to U4 142 was not measured directly: ST13 SCL to pad 142 read 500 kΩ
(unexplained, probably a bad probe contact), and FX2 16 showed no connection to 142/143 on the meter.
Electrically it is one bus (the pin monitor sees the host's I2C traffic on 142/143, and every image's 0xf0
slave answers the FX2's config ops 01/02). The pull-ups are probably the pack RN4 near the FX2 (P). The
FW3226 does not read a serial ROM on this bus (E9: no traffic after PRST# release).

### 3.6 SAA7113 video port and the shared pixel bus

| VPO bit | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|---|
| U6 pin | 22 | 21 | 20 | 19 | 15 | 14 | 13 | 12 |
| U4 pad | 52 | 50 | 48 | 47 | 49 | 51 | 53 | 55 |
| U7 pin (P bit) | 35 (P0) | 36 (P1) | 37 (P2) | 38 (P3) | 39 (P4) | 3 (P5) | 4 (P6) | 5 (P7) |

- U6 - U4: M for all eight, H (raw captures).
- Each VPO line has a **47 Ω series resistor** between the decoder and everything else: RN5 (VPO7-4) and
  RN6 (VPO3-0) (P). On the FPGA side of the packs the bus also runs to the ADV7179's P[7:0] (P: bottom-layer
  bus to the encoder corner). **P[i] = VPO[i]** (H: aplay's luma ramp, captured by a 500, is monotonic).
- So the FPGA drives pads 47-53, 55 only in playout (aplay), and only after the SAA7113's VPO outputs are
  tri-stated over I2C; capture images keep them inputs. Never enable both.
- The order is interleaved: a design must follow the table, not the pad order.

### 3.7 AC-link (EMP202)

| U4 pad | U1 pin | Signal | Dir (FPGA) | Conf |
|---|---|---|---|---|
| 93 (CLK2) | 6 | BIT_CLK 12.288 MHz | in | M (rechecked), H |
| 57 | 5 | SDATA_OUT | out | M, H |
| 59 | 8 | SDATA_IN | in | M, H |
| 61 | 10 | SYNC 48 kHz | out | M (rechecked), H; 10 k pull-down at the codec |
| - | 11 | RESET# | (FX2 PD3) | M |
| - | 2 / 3 | XTL-IN = LLC / XTL-OUT to ground | | H |

Pins 1-12 of U1 leave through a row of series resistors (several 100 Ω) below the chip (P). On the **500**,
SDATA_OUT (57) at 24 mA coupled onto LLC in about 25 % of codec starts; 4 mA on 57/61 fixed it (H): the
codec corner (2 XTL-IN, 5, 6, 8, 10) is the coupling path every board shares. U1 23/24 LINE_IN = audio in
(ST2), 35/36 LINE_OUT = audio out (ST1) (H). Unused: 39/41 HP_OUT, 37 MONO_OUT, 43/44 GPIO, 47 EAPD (0 =
amplifier on, default works), 48 SPDIFOUT, 12-22 other analog inputs.

### 3.8 PCI between the FPGA and the FW3226

The FPGA is the PCI host and the arbiter; the FW3226 is a 32-bit PCI master/target.

| Signal | U3 pin | U4 pad | Conf |
|---|---|---|---|
| AD0 - AD7 | 69, 68, 65, 64, 63, 61, 60, 59 | 67, 68, 69, 70, 71, 72, 73, 74 | AD0/AD1 M; all H |
| AD8 - AD11 | 56, 55, 54, 53 | 76, 77, 78, 79 | H |
| AD12 - AD15 | 51, 50, 49, 48 | 82, 83, 84, 85 | AD15 M; all H |
| AD16 - AD21 | 35, 34, 31, 30, 29, 28 | 103, 104, 105, 106, 107, 108 | H |
| AD22, AD23 | 26, 25 | 109, 110 | M, H |
| AD24 - AD26 | 21, 20, 19 | 112, 113, 114 | AD24 M; all H |
| AD27 - AD31 | 18, 16, 15, 14, 13 | 119, 120, 121, 122, 123 | H |
| C/BE0# | 58 | **111** | M |
| C/BE1# | 47 | 94 | M |
| C/BE2# | 36 | 91 | M |
| C/BE3# | 23 | **75** | M (rechecked: the C/BE# lines are crossed) |
| FRAME# | 37 | 100 | M |
| IRDY# | 39 | 99 | M |
| TRDY# | 40 | 98 | M |
| DEVSEL# | 41 | 97 | M |
| STOP# | 42 | 96 | M |
| PAR | 46 | 129 | M (2026-12-17); no pull-up on the board (our images add a weak one) |
| GNT# | 8 | 125 | M |
| PCLK | 11 | 92 (+ FX2 13 via ~50 Ω) | M |
| PRST# | 7 | none: FX2 PD2 (47), 10 k pull-down | M |
| **INTA#** | **6** | **126** | **H (2026-12-20, 700 + 500 on one bus: with IntMask busReset set, pad 126 went low on each bus reset and high after IntEventClear; pad 124 never moved) + P (photo trace) + B (the vendor ohci image reads 126). Open drain, pulled up on the board (the image has no pull-up); input only.** |
| REQ# | 9 | not connected (no trace leaves the pin, outward or under the chip) | P (owner, 2026-12-17) |
| IDSEL | 24 | no AD line, no FPGA pad: strapped (a config cycle with no AD line high is claimed) | H |
| PERR#, SERR# | 44, 45 | 10 k ("103") each, probably to 3.3 V; not to the FPGA | P (owner) |
| PME# | 10 | no trace seen | P |
| ROM_CLK, ROM_AD | 3, 4 | resistor row R25 / (R80 empty) / R27, 10 k; no serial ROM on the board | P, H (E9) |

- **AD order:** the vendor ohci image drives 43 pads (67-79, 82-85, 91, 94, 96-100, 103-114, 119-123, 125,
  129); minus the 11 measured control pads that leaves 32 = AD[31:0]. The bit order was solved by data on
  the 500 (pciprobe config, memory and LPS stages: 32 of 32, IDs 0x581111c1, class 0x0C0010;
  [handoff/fpga-re-data/pci-admap-500-2026-12-17.txt](handoff/fpga-re-data/pci-admap-500-2026-12-17.txt)):
  **the AD pads are in ascending order** (AD0 = 67 ... AD31 = 123, skipping the control pads). The six anchors
  measured on the 700 agree, and the dv image runs the 1394 link on the 500, 700 and Deluxe.
- **INTA#:** until 2026-12-20 the docs had INTA# on pad 124 (a photo guess, "124 = INTA# + FLAGD"). That was
  wrong: pad 124 is FX2 FLAGD only (H, 2026-12-17), and the FX2's PA7 is not on the INTA# net as far as
  measured. INTA# is pad **126** (H, 2026-12-20): the dv (HDL rev 7) and dvout (rev 3) images watch it there
  and report its edges as notices; the host services IntEvent on them ([fpga-dv.md](reference/fpga-dv.md#inta-interrupts)).
- **INTA# pull-up (inferred, not located):** INTA# is open drain, so something must pull pad 126 high. Our images
  have no pull-up on 126 (fit reports: plain input, weak pull-up off), yet it reads a steady 1 whenever INTA# is
  not asserted (dv rev 7 on the 700, 2026-12-20; pinmon without pull-ups on the 500, 2026-12-17). So the board
  has a pull-up on the INTA# net (or the FW3226 has an internal one). The resistor has not been found on the
  photos; if an image ever reads 126 floating, enable the FPGA's weak pull-up there.
- Our images: PCI pads at 24 mA fast; weak in-FPGA pull-ups on the control lines, GNT# and PAR; GNT# parked
  on the FW3226 (REQ# is not wired); parity checks off; INTA# never driven.

### 3.9 Other FW3226 (U3) pins

| Pin | Name | Board | Conf |
|---|---|---|---|
| 82-86 | TPB0-, TPB0+, TPA0-, TPA0+, TPBIAS0 | port 0: RN2 (4 x 56 Ω, "560") termination, vias to the bottom layer, two pairs plus a third track to the 1394 jack ST3 | P, H (the link works) |
| 77-81 | port 1 | no termination pack: unused | P; the vendor driver disables PHY ports 1/2 ("only port 0 is wired on the 500") |
| 93 / 94 | XI / XO | Q1 24.576 MHz | P, H |
| 95 | RESETN | RC network east of U3 (C53 / C36 / C27 group) | P |
| 5 | TEST0 | ground (via above the pad) | P |
| 1, 2, 96-98 | TEST2, TEST1, PTEST, SM, SE | straps (data sheet: TEST2 high, the others ground) | Q |
| 70 | PCI_VIOS | 3.3 V plane (AD0 once read "160 k to a plane": the probe sat on 70) | I |

The GUID comes from the FX2 boot EEPROM (op 80 03, address 0x1FE8) and is written into the FW3226's PCI
config registers 0x70/0x74 (write-once per power-up).

### 3.10 Other ADV7179 (U7) pins

| Pin | Name | Board | Conf |
|---|---|---|---|
| 13 | HSYNC# | 10 k to VAA, not to the FPGA | M |
| 14 | FIELD/VSYNC# | 10 k to VAA | M |
| 15 | BLANK# | 10 k to GND | M |
| 16 | ALSB | low (the chip answers at 0x54) | H |
| 28 / 29 / 24 | DAC B / A / C | B = CVBS -> ST4 (composite out); A = Y, C = C -> ST18 (S-video out) | H |
| 31 / 30 / 23 | RSET / VREF / COMP | 150 Ω and decoupling (R30-R35, C55-C58 row above U7) | P |
| 32 | SCRESET/RTC | not found; the SAA7113's RTCO reaches no FPGA pad, so possibly here | I |
| 33 / 34 | TTXREQ / TTX | unused (teletext off) | I |
| 20 | RESET# | FX2 PD1 (section 3.4); R84 10 k next to U7 | H, P |

The encoder runs as a subordinate in mode 0 with timing from the EAV/SAV codes (TR0 = 0x08), so HSYNC,
FIELD and BLANK are not needed. A 100 Ω "R29" sits near U7 (P; its net is not traced).

### 3.11 Other SAA7113 (U6) pins

| Pin | Name | Board | Conf |
|---|---|---|---|
| 4 | AI11 | composite in (ST6), mode 0xc0 | V, H |
| 7 / 1 | AI12 / AI22 | S-video in (ST19), mode 0xc9 | V, H |
| 43 | AI21 | unused | V |
| 31 / 32 | XTAL / XTALI | Q2 24.576 MHz | P, H |
| 25 / 26 / 27 | RTCO / RTS0 / RTS1 | reach **no FPGA pad** (E2: none of the 86 monitored pads follows them) | H |
| 16 / 18 | VSSDE1 / VDDDE1 | vias; C87 decouples 18 | P |
| 8, 36-39 | TRST, JTAG | strapped | - |

### 3.12 Headers and connectors (700)

| Ref | Type | Pins | Conf |
|---|---|---|---|
| ST5 | 2 x 5, 2.54 mm, keyed; ByteBlaster-style JTAG pattern | 1 TCK (U4 88), 3 TDO (90), 5 TMS (89), 9 TDI (95); 2 and 10 GND (thermal spokes); 4 probably VCC; 6-8 no trace. The four signal traces start at vias under U4's lower-right corner; the hop to the JTAG pads is hidden | P: trace to header pin certain; FPGA pin names a guess (pattern) |
| ST13 | 1 x 4, 2.54 mm | silkscreen S G 3 S = SCL, GND, 3V3, SDA (square pad = SDA, right) | M (SCL/SDA), P |
| ST3 | 1394 jack | U3 port 0 via RN2 | P, H |
| ST4 / ST18 | composite / S-video out (top edge) | U7 DACs | H |
| ST6 / ST19 | composite / S-video in (right edge) | U6 AI11 / AI12 + AI22 | V, H |
| ST1 / ST2 | audio out / in | U1 LINE_OUT / LINE_IN | H |

## 4. FPGA pad map (EP1C3T144, all 144 pads)

100 user I/O pads. **76 are wired** (76 measured or proven; INTA# on 126 traced on the photos and measured 2026-12-20), **24 have no
connection**: the owner checked each one on the board photos (2026-12-20) and found no trace leaving the
pad: **10, 11, 12, 25-28, 31-42, 54, 56, 58, 60, 62**. That matches every earlier test: on the 500
(2026-12-17) and the 700 (2026-12-18, E1) all of them read a steady 1 with no edges in every alt setting
(an undriven pad reads 1). Every image keeps them tri-stated inputs (`RESERVE_ALL_UNUSED_PINS "AS INPUT
TRI-STATED"`). So the FX2 PA1 is not on the FPGA (it is the power enable), the PLL1 outputs 26/27 carry
nothing (the encoder clock is LLC), and the SAA7113 RTS0/RTS1/RTCO and the ADV7179 sync pins do not land
on 54-62.

Roles below: "(U3 n)" = FW3226 pin, "(U6 n)" = SAA7113, "(U1 n)" = EMP202, "(FX2 n)" = FX2 QFN-56 pin;
"·NAME" = the pad's dedicated or dual-purpose function in the EP1C3 pin list.

| Pad | Left (bank 1) | Pad | Bottom (bank 4) | Pad | Right (bank 3) | Pad | Top (bank 2) |
|---|---|---|---|---|---|---|---|
| 1 | FD6 (FX2 24) ·INIT_DONE | 37 | **no connection** | 73 | AD6 (U3 60) | 109 | AD22 (U3 26) |
| 2 | FD5 (FX2 23) | 38 | **no connection** | 74 | AD7 (U3 59) | 110 | AD23 (U3 25) |
| 3 | FD4 (FX2 22) ·CLKUSR | 39 | **no connection** | 75 | C/BE3# (U3 23) | 111 | C/BE0# (U3 58) |
| 4 | FD3 (FX2 21) | 40 | **no connection** | 76 | AD8 (U3 56) | 112 | AD24 (U3 21) |
| 5 | FD2 (FX2 20) | 41 | **no connection** | 77 | AD9 (U3 55) | 113 | AD25 (U3 20) |
| 6 | FD1 (FX2 19) | 42 | **no connection** | 78 | AD10 (U3 54) | 114 | AD26 (U3 19) |
| 7 | FD0 (FX2 18) | 43 | GND | 79 | AD11 (U3 53) | 115 | VCCIO2 |
| 8 | VCCIO1 | 44 | VCCIO4 | 80 | GND | 116 | GND |
| 9 | GND | 45 | GND | 81 | VCCIO3 | 117 | VCCINT |
| 10 | **no connection** ·DPCLK1 | 46 | VCCINT | 82 | AD12 (U3 51) ·DPCLK5 | 118 | GND |
| 11 | **no connection** | 47 | VPO3 (U6 19) ·DPCLK7 | 83 | AD13 (U3 50) | 119 | AD27 (U3 18) ·DPCLK3 |
| 12 | **no connection** ·nCSO | 48 | VPO2 (U6 20) | 84 | AD14 (U3 49) | 120 | AD28 (U3 16) |
| 13 | DATA0 <- FX2 PD5 | 49 | VPO4 (U6 15) | 85 | AD15 (U3 48) | 121 | AD29 (U3 15) |
| 14 | nCONFIG <- FX2 PD6 | 50 | VPO1 (U6 21) | 86 | CONF_DONE -> FX2 PA0 | 122 | AD30 (U3 14) |
| 15 | VCCA_PLL1 | 51 | VPO5 (U6 14) | 87 | nSTATUS -> FX2 PD7 | 123 | AD31 (U3 13) |
| 16 | CLK0 = IFCLK | 52 | VPO0 (U6 22) | 88 | TCK | 124 | FLAGD (FX2 40) |
| 17 | CLK1 = LLC | 53 | VPO6 (U6 13) | 89 | TMS | 125 | GNT# (U3 8) |
| 18 | GNDA_PLL1 | 54 | **no connection** | 90 | TDO | 126 | INTA# (U3 6) |
| 19 | GNDG_PLL1 | 55 | VPO7 (U6 12) | 91 | C/BE2# (U3 36) | 127 | SLRD (FX2 1) |
| 20 | nCEO | 56 | **no connection** | 92 | CLK3 = PCI clock net (U3 11) | 128 | SLWR (FX2 2) |
| 21 | nCE | 57 | AC SDATA_OUT (U1 5) | 93 | CLK2 = BIT_CLK (U1 6) | 129 | PAR (U3 46) |
| 22 | MSEL0 | 58 | **no connection** | 94 | C/BE1# (U3 47) | 130 | PKTEND (FX2 39) |
| 23 | MSEL1 | 59 | AC SDATA_IN (U1 8) | 95 | TDI | 131 | FIFOADR0 (FX2 37) |
| 24 | DCLK <- FX2 PD4 | 60 | **no connection** | 96 | STOP# (U3 42) | 132 | FIFOADR1 (FX2 38) |
| 25 | **no connection** ·ASDO | 61 | AC SYNC (U1 10) | 97 | DEVSEL# (U3 41) | 133 | SLOE (FX2 35) |
| 26 | **no connection** ·PLL1_OUTp | 62 | **no connection** ·DPCLK6 | 98 | TRDY# (U3 40) | 134 | PA3 (FX2 36) ·DPCLK2 |
| 27 | **no connection** ·PLL1_OUTn | 63 | GND | 99 | IRDY# (U3 39) | 135 | VCCINT |
| 28 | **no connection** ·DPCLK0 | 64 | VCCINT | 100 | FRAME# (U3 37) ·DPCLK4 | 136 | GND |
| 29 | VCCIO1 | 65 | GND | 101 | GND | 137 | VCCIO2 |
| 30 | GND | 66 | VCCIO4 | 102 | VCCIO3 | 138 | GND |
| 31 | **no connection** | 67 | AD0 (U3 69) | 103 | AD16 (U3 35) | 139 | FLAGC (FX2 31) |
| 32 | **no connection** | 68 | AD1 (U3 68) | 104 | AD17 (U3 34) | 140 | FLAGB (FX2 30) |
| 33 | **no connection** | 69 | AD2 (U3 65) | 105 | AD18 (U3 31) | 141 | FLAGA (FX2 29) |
| 34 | **no connection** | 70 | AD3 (U3 64) | 106 | AD19 (U3 30) | 142 | SCL (U6 24 / U7 21) |
| 35 | **no connection** | 71 | AD4 (U3 63) | 107 | AD20 (U3 29) | 143 | SDA ·DEV_OE |
| 36 | **no connection** | 72 | AD5 (U3 61) | 108 | AD21 (U3 28) | 144 | FD7 (FX2 25) ·DEV_CLRn |

Device facts (EP1C3 pin list v1.2 and BSDL, Q): JTAG IR 10 bits, boundary register 339 bits (3 cells per
I/O), IDCODE 0x020810DD (computed, not read), SAMPLE/PRELOAD 0x005, EXTEST 0x000, BYPASS 0x3FF; CLK1, CLK3,
CONF_DONE, nCE, nCEO, nCONFIG and nSTATUS are not scannable; TCK 10 MHz max. All I/O is 3.3-V LVTTL; speed
grade C8.

### 4.1 Which pads an image may drive

Every own image is checked before it ships: `scripts/re/check_pins.py` (each port assigned, in the design's
allowed pads, unused pads tri-stated inputs) and `scripts/re/lint_rbf.py` (Quartus fit report and build log:
direction, drive / slew against `scripts/re/drive-table.txt`, open drain, pull-ups):

| Bus | Pads | Driven by | Drive / slew |
|---|---|---|---|
| FD | 1-7, 144 | acap / araw, dv (aplay: input) | 24 mA; fast at 48 MHz, slow at 30 MHz |
| FIFO strobes | 127, 128, 130-133 | every image (SLOE, PKTEND held low when unused) | 24 mA, as FD |
| PCI | 67-79, 82-85, 91, 94, 96-100, 103-114, 119-123, 125, 129 | dv, dvout | 24 mA fast (4 mA failed in phase 0) |
| VPO | 47-53, 55 | aplay only, after the SAA7113's VPO is off | 4 mA slow |
| AC-link | 57, 61 | acap / araw, aplay | 4 mA slow (24 mA coupled onto LLC on the 500) |
| SDA | 143 | every image with the 0xf0 slave | open drain, 4 mA slow |

Never driven: 142 SCL, 124 FLAGD, 126 INTA#, 134 PA3, the clock and configuration pads, the unconnected
pads. Background: [fpga-images.md](reference/fpga-images.md#what-the-vendor-images-use), [#drive-strength-and-slew](reference/fpga-images.md#drive-strength-and-slew).

## 5. Passives on the signal nets (700)

| Part | Value | Net | Conf |
|---|---|---|---|
| (IFCLK branch 1) | ~50 Ω | FX2 13 - U4 16 | M |
| (IFCLK branch 2) | ~50 Ω | FX2 13 - U3 11 PCLK / U4 92 | M |
| R53 | ~50 Ω | U6 17 LLC - U4 17 / U7 1 / U1 2 | M, P |
| (SCL) | ~50 Ω | U6 24 - U4 142 | M |
| RN5, RN6 | 4 x 47 Ω each | U6 VPO[7:4], VPO[3:0] - FPGA / ADV7179 bus | P |
| row below U1 | 100 Ω (several) | EMP202 pins 1-12 (AC-link, XTL-IN, RESET#) | P |
| R64 | pull-up ("103") | CONF_DONE (U4 86), FX2 PA0 on the FPGA side | M (owner note), P |
| R68 | "103" | near U4 86-90 | P |
| (PD1) | 10 k to GND | FX2 PD1 = ADV7179 RESET# | M |
| (PD2) | 10 k to GND | FX2 PD2 = U3 PRST# | M |
| (SYNC) | 10 k to GND | U1 10 / U4 61 | M |
| (ADV sync) | 10 k | U7 13, 14 to VAA; U7 15 to GND | M |
| R84 | 10 k | next to U7 (RESET#) | P |
| R29 | 100 Ω ("101") | near U7, net not traced | P |
| RN1 | 4 x 10 k | IRDY# / TRDY# / DEVSEL# side of the PCI bus | P |
| RN3 | 4 x 10 k | STOP# / PERR# / SERR# area | P |
| (PERR#, SERR#) | 10 k each | U3 44, 45 | P (owner) |
| R25, R27 (R80 empty) | 10 k | U3 3/4 ROM_CLK / ROM_AD | P |
| C88 | empty footprint | at U3 11 PCLK (a clock-termination site) | P |
| RN2 | 4 x 56 Ω | U3 port 0 cable termination | P |
| RN4 | pack | FX2 SCL / SDA, probably the I2C pull-ups | P |
| (PAR) | none | U3 46 / U4 129 has no pull-up | M (owner) |

## 6. Resets, power and start-up order

- **Power:** FX2 PA1 = 0 switches on the FPGA and analog section (500, 510 and 700 measured; the 710, the
  510's PCB, untested). The FX2 runs on USB power. Only our firmware's POWER op moves PA1. Before any FPGA load from a
  cold unit PA1 must be 0 (power up, 250 ms settle), as the vendor's `0c 01` does.
- **FPGA:** nCONFIG (PD6) low resets it; a load = nCONFIG pulse, 78,422 bytes on DCLK/DATA0, CONF_DONE on PA0.
  Inside our images: a 16-cycle power-on reset counter after configuration and the soft reset on PA3 (134).
- **SAA7113:** CE on PD0 (low = held; releasing it resets its registers).
- **ADV7179:** RESET# on PD1 (10 k pull-down: held while port D is hi-Z).
- **EMP202:** RESET# on PD3.
- **FW3226:** PRST# on PD2 (10 k pull-down); PHY RESETN (95) from an RC network.
- **FX2:** RESET# from an RC network.
- Vendor `0c 01` (measured on the 700): 253 ms; afterwards IOD 03 (PD0/PD1 high, nCONFIG held low until the
  load), IOA 74 (PA1 0, PA3 0), OEA 8a, OED 7f, IFCONFIG a3. `0c 00` returns port D to hi-Z, stops IFCLK and
  sets PA1 = 1.

## 7. Model differences

| | 500-USB (0213, Marvin-Lite) | 510-USB (0223) | 700-USB (0212, Marvin-CR) | 710-USB (0224) | MovieBox Deluxe (0206, classic) |
|---|---|---|---|---|---|
| PCB | own PCB | the 710's PCB without the video-out parts; a 2 x 4 header near the FX2 | 5101 8830-1.1, photographed and measured | the 510's PCB with the video-out parts populated (iXBT photos) | own PCB |
| FX2 | CY7C68013A QFN-56, EEPROM boot (0x51) | same | same | same | **CY7C68013-100AC** (original FX2, 8 KB), TQFP-100, RAM-loaded by the host; ID EEPROM 24C01 at 0x50 |
| FPGA wiring | = 700 (pin monitor, PCI AD solve; FD, IFCLK, LLC, BIT_CLK, PA3, 130-133, PAR checked) | = 500 (our images run) | measured | = 510 (our firmware untested); EP1C3T144C8N (iXBT) | = 500 on the FPGA side (pin monitor level-identical); configuration over UART1 / port E (section 8) |
| 1394 | FW3226, PHY port 0 only | **FW3227** | FW3226, port 0 | FW3226 (Agere LFW3226, iXBT) | **FW323-06**, 3-port PHY |
| Video out | **none** (no ADV7179; capability 0x101) | none (not populated) | ADV7179 | ADV7179 (assumed, as the 700; composite + S-video out per iXBT) | ADV7179 (answers at 0x54) |
| Codec | EMP202 | EMP202 (assumed) | EMP202 | EMP202 (iXBT) | **SigmaTel STAC9751** |
| Power enable | PA1 (measured) | PA1 (works) | PA1 (measured) | PA1 (untested, = 510) | none: FPGA and analog powered at plug-in |
| LED | none | yes (role unknown) | shows the PA1 rail | steady green while in use (iXBT), likely the PA1 rail as on the 700 | on a power rail, not controllable |
| Board quirks | SDATA_OUT couples onto LLC at 24 mA | | | | - |

710 source: the Pinnacle MovieBox Plus USB review on iXBT.com (16 April 2007,
<https://www.ixbt.com/divideo/movie-box.shtml>): board photos and the chips Altera EP1C3T144C8N, Agere LFW3226,
EMPIA EMP202, Philips SAA7113H; USB 2.0, bus-powered; Windows lists it as "Pinnacle 710-USB"; composite,
S-video and stereo audio in and out, 1394 in. It matches the 500/510/700 design.

On the 500/510 the VPO pads go only to the SAA7113. All models run the same FPGA images; aplay runs on the
700/710 and the Deluxe.

## 8. MovieBox Deluxe

Not photographed or continuity-measured. Known from the owner's board photo and checks, the vendor firmware
([fx2-firmware.md](reference/fx2-firmware.md#deluxe-board-map)), and hardware round 9
(2026-12-18): our Deluxe firmware loads every image over UART1; the pin monitor's 86-pad table is identical
level for level to the 500's (FD bus and both FIFO endpoints error-free, PA3 on 134, PCI pads high, SCL/SDA
high, LLC 27.0 MHz, BIT_CLK 12.287 MHz); dv links up over 1394 both ways; aplay plays bars and stereo audio.
So **the FPGA pad map of section 4 holds on the Deluxe** for every bus that was exercised (analog capture
into the FPGA was not run on the Deluxe).

### 8.1 Chips

| Part | Package | Notes |
|---|---|---|
| FX2 CY7C68013-100AC | TQFP-100 | original FX2, 8 KB RAM, REVID 04; no boot EEPROM (blank at power-up: the host RAM-loads our firmware, which re-enumerates) |
| FPGA EP1C3T144 | TQFP-144 | same images, same pad use |
| Agere FW323-06 | 128-pin | 1394a OHCI link + **3-port PHY** (self-ID shows three ports); GUID registers (PCI config 0x70/0x74) write-once until power loss |
| SAA7113H | QFP-44 | I2C 0x4a (version 0x11) |
| ADV7179 | LFCSP-40 (its only package) | I2C 0x54 (registers 00-07 `00 58 00 00 10 00 00 00` at power-up) |
| SigmaTel STAC9751 | 48-pin | AC'97 codec, standard AC'97 pinout |
| ID EEPROM 24C01 (ST M24C01-W) | SO-8 | I2C 0x50, 1-byte address: VID/PID (PID at 3-4), box label (0x70), GUID (0x74 low word, repeated at 0x7C; 0x78 high word `00308d12`); read-only for us |
| TSOP footprint next to the FPGA | - | unpopulated (owner, 2026-12-18) |
| Headers ST5 (2 x 5, keyed, as on the 700), ST12 and ST13 (4-pin) | - | roles not traced |

Refdes were not recorded.

### 8.2 FX2 (TQFP-100) connections

FX2 pin numbers from the FX2LP data sheet's 100-pin column (Q); roles from the vendor firmware (V) and our
firmware and images on the board (H).

| FX2 pin | Signal | Goes to | Conf |
|---|---|---|---|
| 26 | IFCLK | FPGA 16, and the PCI clock (the 1394 link works) | H |
| 34-37, 44-47 | PB0-PB7 = FD0-FD7 | FPGA 7..1, 144 | H |
| 3 / 4 | RDY0/SLRD, RDY1/SLWR | FPGA 127 / 128 | H |
| 69 | PA2 / SLOE | FPGA 133 | H (held low by every image; FD reads work) |
| 71 / 72 | PA4 / PA5 = FIFOADR0/1 | FPGA 131 / 132 | H (both endpoints) |
| 73 | PA6 / PKTEND | FPGA 130 | H |
| 54 / 55 / 56 | CTL0-2 = FLAGA-C | FPGA 141 / 140 / 139 | H |
| 74 | PA7 / FLAGD | FPGA 124 | H |
| 70 | PA3 | FPGA 134 (high = hold) | H |
| 42 | TXD1 (UART1 mode-0 clock) | FPGA 24 DCLK | H |
| 90 | PE4 / RXD1OUT | FPGA 13 DATA0 | H |
| 91 | PE5 | FPGA 14 nCONFIG (low from boot) | H |
| 93 | PE7 (in) | FPGA 87 nSTATUS | H (round 9: a BEGIN with no data leaves PE7 = 1, PE6 = 0) |
| 92 | PE6 (in) | FPGA 86 CONF_DONE | H |
| 80 | PD0 | SAA7113 40 CE | V, H (the decoder runs) |
| 81 | PD1 | ADV7179 20 RESET# | V, H (aplay) |
| 82 | PD2 | FW323-06 15 PCI_RSTN (PRST#) | V, H (dv) |
| 83 | PD3 | STAC9751 11 RESET# | V, H (released from boot: BIT_CLK runs, aplay audio) |
| 95-98 | PD4-PD7 | Deluxe only (on the 500/510/700/710 they are the FPGA configuration pins, section 3.3): the vendor firmware's "mode lines" (PD5 = alt <= 1, PD6 = alt != 1, PD4 = 0, PD7 never written): destination unknown, not the FPGA configuration pins, not the LED; forcing PD5 or PD6 low changed nothing on audio (round 9) | V |
| 68 | PA1 | input (OEA = 0x88); nothing known on it | V |
| 63 | PC6 | USB 5 V (VBUS) through a resistor divider: VBUS sense (low -> disconnect) | M (owner) |
| 79 | WAKEUP | goes somewhere unknown; never enabled by our firmware | owner |
| 29 / 30 | SCL / SDA | I2C: ID EEPROM 0x50, SAA7113, ADV7179, FPGA 142/143 | H |
| 89 | PE3 / RXD0OUT | enabled by the vendor (PORTECFG 0x18), unused | V |
| 10 / 11, 17 / 18 | XTAL, D+/D- | 24 MHz crystal (I), USB | |

### 8.3 FW323-06 pins (128-pin, data sheet)

| Signal | FW323-06 pin | FPGA pad |
|---|---|---|
| AD0 - AD7 | 84, 83, 80, 79, 78, 76, 75, 74 | 67-74 |
| AD8 - AD11 | 70, 69, 68, 67 | 76-79 |
| AD12 - AD15 | 65, 64, 63, 62 | 82-85 |
| AD16 - AD21 | 46, 45, 42, 41, 40, 39 | 103-108 |
| AD22, AD23 | 36, 35 | 109, 110 |
| AD24 - AD26 | 31, 30, 29 | 112-114 |
| AD27 - AD31 | 28, 25, 24, 23, 22 | 119-123 |
| C/BE0# .. C/BE3# | 73, 60, 47, 33 | 111, 94, 91, 75 |
| FRAME#, IRDY#, TRDY#, DEVSEL#, STOP# | 48, 51, 52, 53, 54 | 100, 99, 98, 97, 96 |
| PAR | 59 | 129 |
| GNT# | 16 | 125 |
| PCI_CLK | 20 | IFCLK; pad 92 assumed as on the 700 |
| PCI_RSTN | 15 | FX2 PD2 |
| INTA# | 14 | unknown (126 on the 700) |
| REQ#, PME#, IDSEL, PERR#, SERR# | 17, 18, 34, 57, 58 | unknown (not needed: the arbiter parks GNT#, parity off) |
| ROM_CLK, ROM_AD | 8, 9 | unknown; the GUID comes from the ID EEPROM |
| TPA/TPB ports 0-2 | 97-100, 105-108, 110-113 | 1394 jack(s) |

Chip pin numbers are data-sheet values (Q); the FPGA pads are the dv image's, which runs a working PCI link
to this chip (H for the bus; no single pin pair is measured).

### 8.4 STAC9751 (standard AC'97 pinout, Q)

2 XTL_IN, 3 XTL_OUT, 5 SDATA_OUT (FPGA 57), 6 BIT_CLK (FPGA 93), 8 SDATA_IN (FPGA 59), 10 SYNC (FPGA 61),
11 RESET# (FX2 PD3); 23/24 LINE_IN, 35/36 LINE_OUT. BIT_CLK 12.287 MHz at the FPGA (H). Whether XTL_IN takes
LLC (as the EMP202 on the 700) or a crystal is not known.

## 9. How the map was established

- **2026-12-15, bitstreams:** Quartus 11.0 as an oracle decoded the vendor images' per-pad IOE settings
  ([fpga-images.md](reference/fpga-images.md#vendor-bitstreams); tables `handoff/fpga-re-data/vendor-ioe.txt`,
  `vendor-routing.txt`): which pads are outputs, inputs and clocks in the ohci, capture and render images.
- **2026-12-15, photos:** the 700's top and bottom were stitched and registered at 50 px/mm (tools since removed; photos kept, git-ignored, in `docs/board-photos-highres/`);
  traces were followed for the FD bundle, flags, VPO packs, FW3226 orientation, ST5/ST13 and the PCI bundles.
  Most left- and right-side FPGA pads route inward to vias under the package, which the photos cannot follow.
- **2026-12-15 to 12-17, continuity:** five sessions with the meter and the net tracer web app (removed 2026-12-20)
  measured the capture side, configuration lines, clocks, PCI control lines, six AD anchors and PAR. Every
  record is in section 3 (the old export `fpga-re-data/board-connections-700usb.txt` is merged here).
- **2026-12-17, 500, pin monitor and pciprobe:** the AD bit order (32 of 32), PAR, IDSEL strapped, the FIFO
  pins, E3 (codec clock = LLC), E9 (no FW3226 serial ROM on the bus).
- **2026-12-17, 700, owner measurements:** ADV7179 CLOCK = LLC; HSYNC/FIELD/BLANK pulls; PA1 not on the FPGA;
  PERR#/SERR# 10 k; REQ# not connected.
- **2026-12-18, 700, software experiments** (runner `scripts/hw/board_map_700.py`, removed 2026-12-20): E1 all unmapped pads steady 1;
  E2 RTS0/RTS1/RTCO on no pad; E4 ADV7179 RESET# = PD1; E5 encoder bars with only I2C + LLC; then PA1 = power
  enable, pixel-bus order P[i] = VPO[i], pad 124 = FLAGD (not INTA#).
- **2026-12-18, Deluxe round 9:** section 8.
- **2026-12-20, photos (owner):** the 24 unconnected pads; INTA# (U3 6) traced to pad 126.

### 9.1 Corrections (earlier records that were wrong)

| Earlier record | Correct | How |
|---|---|---|
| INTA# (U3 6) = pad 124 [P], "124 = INTA# + FLAGD" | 124 = FLAGD only; INTA# = 126 (H 2026-12-20) | H 2026-12-17/18, owner photo 2026-12-20 |
| PRST# = 123, GNT# = 122 (photo bundle order) | PRST# = FX2 PD2; GNT# = 125; 122/123 = AD30/AD31 | M, H |
| "probe-list" records 129-FX2 39, 130-FX2 37, 131-FX2 38, 132-FX2 35, 133-FX2 34 | 130 = PKTEND (39), 131 = FIFOADR0 (37), 132 = FIFOADR1 (38), 133 = SLOE (35), 129 = PAR; FX2 34 is not on the FPGA | M, H 2026-12-17 |
| FX2 PA1 = front LED | power enable of the FPGA / analog section, active low | H 2026-12-18 |
| ADV7179 CLOCK = PLL1_OUT 26/27 (ppm hypothesis) | LLC | M + E5 |
| Pad 126 = PERR#/SERR# candidate | PERR#/SERR# go to 10 k only; 126 = INTA# | P |
| C/BE3# on 111 (bundle order) | C/BE3# = 75, C/BE0# = 111 (crossed) | M, rechecked |
| AD0 "160 k to a plane" | AD0 = 67 (the probe sat on pin 70 PCI_VIOS) | M recheck |
| PD1/PD2 "to FPGA 136/138" | 136/138 are FPGA GND pads: the records mean 10 k pull-downs | M notes |
| EMP202 BIT_CLK "from its crystal" | no crystal; XTL-IN = LLC | H |
| "ADV7171 on the 700" (early guess) | ADV7179KCPZ | photo marking |
| U3 pin 1 bottom-right | top-right | P |
| photo pad map (`chips.py`, removed) U4 pin 108 at y 3260.8 | y 3238.6 (pitch 25.15 px): right-side markers above pad ~90 were off by up to one pitch | P |
| FW3227 as the 500's 1394 chip | 500 and 700: FW3226; 510: FW3227 | photos |
| IDSEL = resistor to one AD line | strapped (no AD line) | H (pciprobe) |

## 10. Open items

1. ~~INTA# on pad 126~~: settled on hardware 2026-12-20 (section 3.8).
2. SDA continuity U6 23 / U7 22 - U4 143 not measured (works on hardware).
3. ADV7179 32 SCRESET/RTC: destination unknown (only needed for RTC genlock loop-through).
4. The 710 is untested with our firmware, but it is the 510's PCB with the video-out parts populated, so almost certainly the same.
5. Deluxe: no continuity at all; FW323-06 sideband (INTA#, REQ#, IDSEL, PERR#, SERR#), codec clock source,
   PD4-PD7, WAKEUP, PA1, ST12/ST13 unknown (PD4-PD7 and PA1 are known on the other models: FPGA configuration
   and power enable); analog capture not run.
6. ST5 JTAG: the FPGA pin names rest on the ByteBlaster pattern (the traces to the header pins are certain).
