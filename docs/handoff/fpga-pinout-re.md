# FPGA pin-out recovery for the Marvin boards (EP1C3T144): research report

Date: 2026-12-15. Scope: can we recover the board wiring of the Altera Cyclone EP1C3T144C8N so we can write our
own FPGA design for the 500/510-USB boards (FX2LP + SAA7113H + EMP202 AC'97 + Agere FW3227 1394)?

Legend: **[V]** verified here (from data/disassembly/datasheet text we hold), **[Q]** quoted from a document we
read, **[I]** inference, **[H]** hypothesis. Nothing in this file reproduces the vendor bitstreams.

## 1. Verdict

- **Yes, a full pin table is recoverable, but not from software alone.** The vendor `.rbf` tells us *which pads
  are used and how*, never *which net is on which pad*. Net names need either continuity probing or JTAG
  boundary scan. Plan on **JTAG boundary scan (SAMPLE while the vendor design runs) as the main route**, PCB
  continuity for the pins JTAG cannot see, and the bitstream only as a cross-check.
- **No FX2 firmware change is needed** for a custom FPGA design that follows the FX2's slave-FIFO setup (section 4)
  [V on the Deluxe firmware, I for the 500/510 EEPROM firmware, which we have not dumped].
- **Quartus II 11.0/11.0sp1 Web Edition (free)** is the last free toolchain with Cyclone I [Q]. It is 32-bit x86;
  run it on the x86 Linux host or a VM. Our own design needs only the pin table, not the vendor bitstream.
- **Update 2026-12-15 (section 12):** with Quartus 11.0 as an oracle the per-pad IOE configuration of the
  vendor images is decoded exactly and a third of their routing is decoded; outputs, clocks and the FX2/PCI
  pin groups are identified, inputs are partial. That is enough to start with safe input-only designs over
  USB; JTAG is no longer the main route.
- **Estimated effort:** boundary-scan pin table about one weekend once a JTAG adapter and header access exist;
  continuity for the rest a few hours; Quartus bring-up of a first blinking/streaming design a few days. A
  bit-exact decode of the vendor IOE bits (optional) is weeks.

## 2. What the board is (from the photos in `docs/images/internal-board-pcb-photos/`)

| Part | Detail | Source |
|---|---|---|
| FPGA | Altera Cyclone EP1C3T144C8N, no config flash (host loads it) | photo [V] |
| USB | Cypress CY7C68013A-56LFXC (FX2LP, QFN56) + 24 MHz crystal + 8-pin EEPROM (24LC64-class [I]) | photo [V] |
| Decoder | NXP SAA7113H, 24.576 MHz crystal | photo [V] |
| Audio | eMPIA EMP202 AC'97 codec (48-pin) | photo [V] |
| 1394 | Agere/LSI `L-FW3227-100` (510) / `LFW3226-100` (500), "1394A LNK/PHY", own 24.576 MHz crystal | photo [V] |
| No FPGA oscillator | FPGA clocks must come from SAA7113 LLC (27 MHz), FX2 IFCLK (30 MHz) and the 1394 chip | photo [V], inference [I] |
| Headers | keyed 2x5 header `ST5` near the FPGA on the 700-USB board (looks like JTAG/ByteBlaster [H]); a 2x4 header near the FX2 on the 510; a 4-pin `ST13` on the 700; the Deluxe has the same `ST5` 2x5 plus a 4-pin `ST12` and `ST13` | photos [V], purpose [H] |

**FW3227 is probably a PCI OHCI chip [Q: distributor listings "1394A PCI PHY/Link Open Host Controller"; the
documented 100-pin family member FW322 06 T100 is OHCI link + PHY with a 32-bit/33 MHz PCI bus, 24.576 MHz
crystal].** If so there is no separate link/PHY bus: the FPGA is a USB-to-PCI bridge (PCI host: PCLK, RST#,
IDSEL, REQ#/GNT#, AD[31:0], C/BE#, FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, PAR). This matches the driver
doing "OHCI register read/write at `0x10000 + offset`" (`docs/reference/protocol.md`) [I]. Verify by continuity between
FW3227 pins 13-69 and the FPGA (FW322 pin table in the research notes). This was the single biggest surprise.

## 3. FPGA pin facts that need no probing [Q: official EP1C3T144 pin list v1.2 and BSDL agree]

| Function | TQFP144 pins |
|---|---|
| JTAG | TCK 88, TMS 89, TDO 90, TDI 95 (no TRST) |
| Config | DATA0 13, nCONFIG 14, nCEO 20, nCE 21, MSEL0 22, MSEL1 23, DCLK 24, CONF_DONE 86, nSTATUS 87 |
| Dual-purpose config | INIT_DONE 1, CLKUSR 3, nCSO 12, ASDO 25, DEV_OE 143, DEV_CLRn 144 |
| Dedicated clocks | CLK0 16, CLK1 17, CLK3 92, CLK2 93 |
| DPCLK0-7 | 28, 10, 134, 119, 100, 82, 62, 47 |
| PLL1 | VCCA_PLL1 15, GNDA_PLL1 18, GNDG_PLL1 19, PLL1_OUTp 26, PLL1_OUTn 27 |
| User I/O (104) | 1-7, 10-12, 25-28, 31-42, 47-62, 67-79, 82-85, 91, 94, 96-100, 103-114, 119-134, 139-144 |
| VCCINT | 46, 64, 117, 135 |
| VCCIO | bank1 8, 29; bank4 44, 66; bank3 81, 102; bank2 115, 137 |
| GND | 9, 30, 43, 45, 63, 65, 80, 101, 116, 118, 136, 138 |

JTAG facts [Q]: IR 10 bits, boundary register 339 bits (3 cells per I/O, port names `IO<pin>`), IDCODE
0x020810DD [I computed], SAMPLE/PRELOAD 0x005, EXTEST 0x000, BYPASS 0x3FF, CONFIG_IO 0x00D. Not scannable:
CLK1, CLK3, CONF_DONE, nCE, nCEO, nCONFIG, nSTATUS. TCK is specified at 10 MHz.

## 4. How USB is connected (FX2 firmware, Deluxe `fx2-marvin.bin`, static disassembly)

Full notes: `scripts/re/` tools and the helper notes below. All **[V from the disassembly]** unless marked.

- **Slave FIFO, synchronous, 8-bit, no GPIF.** `IFCONFIG = 0xA3`: internal **30 MHz IFCLK driven out of the FX2
  to the FPGA**, sync slave FIFO. `WORDWIDE = 0`: data bus is **FD[7:0] = PB[7:0]**, port D is plain GPIO.
  So an FPGA stream is limited to 30 MB/s; the FX2 buffers only ~2 KB.
- **Control signals active-high:** SLWR, SLRD, SLOE (PA2), PKTEND (PA6); FIFOADR = PA4/PA5 (00=EP2, 01=EP4,
  10=EP6, 11=EP8); flags FLAGA/B/C (CTL0-2) and FLAGD (PA7). alt 1: fixed flags A=EP2 empty (active-low),
  B=EP4 full, C=EP6 empty (active-low), D=EP8 full. alt 2/3: A/B/C = PF/FULL/EMPTY of the FIFOADR-selected
  FIFO, active-high. AUTOIN commits 512-byte packets; short packets only by FPGA PKTEND.
- **FX2 QFN56 pins [Q datasheet 38-08032]:** RDY0/SLRD 1, RDY1/SLWR 2, IFCLK 13, SCL 15, SDA 16, FD0-7 = PB0-7
  pins 18-25, FLAGA/B/C 29/30/31, SLOE (PA2) 35, FIFOADR0/1 (PA4/PA5) 37/38, PKTEND (PA6) 39, FLAGD (PA7) 40,
  CLKOUT 54. PA3 (reset of the FPGA's I2C block) is probably pin 36 [I].
- **FPGA configuration is not via the FIFO.** In alt 0 the 8051 copies each EP2 byte to UART1 (mode 0,
  12 MHz, LSB first) = Altera passive serial, ~1 MB/s. nCONFIG = PE5 (driven low from boot until opcode 05),
  DATA0 = PE4/RXD1OUT [I], DCLK = TXD1 [I]; opcode 05 pulses nCONFIG, replies 01 if PE7 low; opcode 06 replies 01
  if PE6 high (PE7/PE6 = nSTATUS/CONF_DONE [I]). The Deluxe photo shows a **CY7C68013-100AC (100-pin TQFP)** FX2, which has port E; the 500/510 have the **QFN56**
  (no port E, no PC) so **their FPGA configuration path and PC6/PE pins must differ** from this firmware
  [V from photos, I for the consequence]. The Deluxe board also has an Agere FW323-06 (3-port), an ADV7179, a
  SigmaTel STAC9751 AC'97 codec, an **unpopulated** TSOP footprint next to the FPGA (owner, 2026-12-18: no chip fitted) and the same keyed 2x5 header `ST5`.
- **Config channel (EP1 0x01/0x81)** is 8051 code: opcodes 01/02 = hardware I2C master (100 kHz) to SAA7113 0x4a,
  EEPROM 0xA0 and an **I2C slave inside the FPGA at 0xF0**; 03/04 = reset lines (0x4a->PD0, 0x54->PD1, 0xf2->PD3
  active-low; 0xf0->PA3 active-high); 05/06 loader status; 07 = high-speed check; 08 FIFO reset; 09 reads
  8 bytes of FPGA register 8 (alt 2 only). PD2/PD4/PD5/PD6 are set per alt (mode lines to the FPGA [I]); PC6
  low makes the firmware drop off the bus (Deluxe, external power [I]).
- **Alt settings:** alt0 EP2 OUT manual; alt1 EP2/EP6 OUT AUTOOUT, EP4/EP8 IN AUTOIN 512; alt2 EP2/EP6 OUT quad
  buffered; alt3 EP2/EP6 IN quad AUTOIN 512 (video 0x82, audio 0x86).
- **Caveat:** this is the classic (Deluxe) firmware. The 500/510/700/710 EEPROM firmware answers extra opcodes
  (0c, 80, a 13-byte 09 reply) and differs in code. **Dump that EEPROM** (24LC64 at I2C 0x51 per FX2 boot
  rules [Q]; the Deluxe firmware reads the PID from 0xA0 in its own write-address notation) before trusting
  any of the above for the 510.
- **Custom stream feasibility:** a raw 27 MB/s stream on EP 0x82 in alt 3 works without FX2 changes in
  principle but is 90 % of the 30 MB/s ceiling and the FPGA must buffer (EP1C3: 13 M4K ~ 7 KB) and flag
  overflow. For 13.5 MB/s (CVBS) or a 6-bit packed Y/C stream it is comfortable.

## 5. Other chips (datasheet facts)

- **EMP202 [Q]:** XTL-IN 2, XTL-OUT 3, SDATA-OUT 5 (in), BIT-CLK 6 (out, 12.288 MHz), SDATA-IN 8 (out),
  SYNC 10 (in, 48 kHz), RESET# 11. The codec is the AC-link clock master: BIT_CLK is an input to the FPGA, which
  drives SYNC, SDATA_OUT, RESET#. It has no crystal of its own; its clock is derived from the
  SAA7113's LLC (the EMP202 takes 27 MHz on XTL-IN with XTL-OUT grounded; measured with rawcap,
  docs/reference/rawcap.md "Audio clock").
- **SAA7113H [Q]:** VPO[7:4] pins 12-15, LLC 17 (27 MHz out), VPO[3:0] pins 19-22, RTCO 25, RTS0 26, RTS1 27,
  XTALI 32, CE 40 (reset, from FX2 PD0). RTS0 strap selects I2C address 0x4a.
- **ADV7171 (700-USB) [Q]:** P7-P0 on pins 4,3,2,42,41,40,39,38 (P7..P0), CLOCK 44 (27 MHz), HSYNC 15,
  FIELD/VSYNC 16, BLANK 17, RESET 22, SCLOCK 23, SDATA 24.
- **FW322 06 T100 (proxy for FW3227) [Q]:** PCI_PCLK 11, PRSTN 7, IDSEL 24, REQN 9, GNTN 8, AD[31:0] on pins
  13-16, 18-21, 25-26, 28-31, 34-35... (complete table in the research notes); XI/XO 93/94.

## 6. The vendor bitstreams: what we decoded (script: `scripts/re/rbf_parse.py`)

**[V, all three images]** 76-byte header (16x FF, a 9-byte option block repeated three times `6A D7 FF 40 00 + 4
bytes`, `00`, 32x FF), block A (`00` + 40 bytes + CRC), 39 x `01`, 4 frames with every byte sent 4 times, **938
main frames** of 82 bytes (`00` + 79 data bytes = 632 bits + CRC-16), 36 x FF trailer. **CRC-16/MODBUS** (init
0xFFFF, little-endian, covers the 79 data bytes), all 943 CRCs verify; bit order LSB-first; **not compressed**.
Capture has `FFFFFFFF` in the option bytes where the other two have `A8 92 09 00` (=627,368, a bit length [H]).

Structure [V period, H meaning]: LAB columns repeat every 30 frames, 24 columns (12 + 12) around a middle M4K
region (13 block-config instances in frames 409-418; frames 419-536 all zero = RAM content [H]); left IOE
frames at the start (0-22), right at the end (915-937) with frames 0-2 mirroring 935-937. Per-design use of the
edge frames (counts of exclusive set bits): ohci uses the right edge heavily, capture the left, render almost
neither [V counts, H reading]: render's pins are probably on the top/bottom edges. Summary numbers in
`docs/handoff/fpga-re-data/` (offsets and counts only).

**Not found:** the top/bottom IOE bits, the count of 104 pad slots, the die-to-pin order, any bit-to-pin map.
Without Quartus-generated reference bitstreams this cannot be done. No public Cyclone I decoder exists (only
Cyclone II, `cramt/cyclone2-re`, and Cyclone IV, `14sea/Cyclone_CRAM_Mapper`; both use Quartus as an oracle).
Their per-frame CRC differs from ours (ours is MODBUS 0xFFFF; theirs init 0xFE54).

## 7. Routes, ranked

1. **JTAG boundary scan (recommended).** Find TCK 88/TMS 89/TDO 90/TDI 95 on the PCB (header `ST5`/the 2x4
   header, or solder to the pins/adjacent vias). IDCODE check (expect 0x020810DD), then SAMPLE/PRELOAD (0x005,
   339 bits) in a loop **while the vendor design runs**, and correlate toggling: SAA7113 LLC/VPO during video,
   FX2 strobes during streaming, AC'97 BIT_CLK/SYNC, PCI clock. Gives direction and activity per pin;
   names come from the correlation. Non-intrusive (SAMPLE does not drive pins). Not scannable: the config pins
   and CLK1/CLK3. Caveat [I, to verify]: SAMPLE/PRELOAD on a configured Cyclone I reads the I/O pins; the
   10 MHz TCK means statistical sampling, not capture of 27 MHz signals.
2. **PCB continuity** from the FPGA's TQFP-144 pins to the other chips' pins (FX2 QFN56, SAA7113 QFP44, EMP202
   LQFP48, FW3227 TQFP100): authoritative for nets, tedious (about 100 nets), needs fine probes. Use it to
   settle every pin JTAG leaves ambiguous and for the config pins.
3. **Logic analyzer** on the SAA7113 VPO/LLC and the FX2 FD bus while the vendor driver runs: confirms which
   FPGA pins carry them (a 24+ channel analyzer; 27 MHz needs at least 100 MS/s).
4. **Bitstream pair-diff with Quartus 11.0sp1** (optional): `scripts/re/gen_ref_designs.py` (~630 single-pin
   designs) + `rbf_pad_db.py` + `rbf_pins.py` give per-pin direction, standard, drive, pull-up of the vendor
   images; the synthetic self-test passes. It does not give net names. Do it only if exact IO settings matter.
5. **EEPROM dump** (24LC64 on the 510, clip + CH341A, or read it in-circuit): gives the real 500/510 FX2
   firmware to disassemble with `scripts/re/dis8051.py`.

## 8. Plan

1. Buy/find: FT232H or FT2232H breakout (3.3 V), or a USB-Blaster clone, a SOIC-8 clip + CH341A (EEPROM
   dump), fine multimeter probes, optionally a 16-24 channel logic analyzer (Saleae-class or sigrok-compatible).
2. Dump the 510 EEPROM first (low risk), disassemble, compare with the Deluxe firmware.
3. Locate JTAG: probe the 2x4 header on the 510 against TQFP pins 88/89/90/95 (continuity, power off). Run
   `openFPGALoader --detect` or OpenOCD to read the IDCODE. If no header is wired, solder fine wires.
4. Boundary-scan loop (OpenOCD `irscan fpga 0x005; drscan fpga 339 0`, or EByST/UrJTAG with the BSDL
   saved in the research notes) with the vendor driver in each mode (DV capture, analog capture); build a
   pin-activity table; fill the table in section 9.
5. Continuity-probe the rest (config pins, FW3227 PCI hypothesis, PD lines, reset nets).
6. Install Quartus II 11.0sp1 Web Edition on the x86 Linux host; compile a design that proves each net
   (blink an LED pin, echo FX2 FIFO data, read SAA7113 VPO), load it through the existing EP 0x02 path
   (alt 0, 78,422-byte `.rbf` generated with compression off).
7. Only then decide about the exhaustive bitstream decode.

## 9. Pin table so far

Only pins with a known confidence are listed. FPGA pin numbers for the board nets are **unknown** until step 4/5.

| Net | FPGA pin | How determined | Confidence |
|---|---|---|---|
| nCONFIG | 14 | EP1C3 pin list; driven by FX2 PE5 | pin high; net link medium [I] |
| DATA0 | 13 | pin list; FX2 UART1 RXD1OUT [I] | medium |
| DCLK | 24 | pin list; FX2 TXD1 [I] | medium |
| nSTATUS | 87 | pin list; FX2 PE7 or PE6 [I] | medium |
| CONF_DONE | 86 | pin list; FX2 PE6 or PE7 [I] | medium |
| TCK/TMS/TDO/TDI | 88/89/90/95 | pin list + BSDL | high (header link unverified) |
| FX2 IFCLK in | one of CLK0/1/2/3 (16/17/93/92) | inference (global clock) | low |
| SAA7113 LLC in | one of CLK pins | inference | low |
| FX2 FD[7:0], SLRD/SLWR/SLOE/PKTEND/FIFOADR[1:0]/FLAGA-D | unknown | FX2 pin numbers known (section 4) | FX2 side high, FPGA side none |
| SAA7113 VPO[7:0], RTS0/1/RTCO | unknown | SAA7113 pin numbers known (section 5) | FPGA side none |
| EMP202 BIT_CLK/SYNC/SDATA | unknown | EMP202 pins known (section 5) | FPGA side none |
| FW3227 PCI bus | unknown | hypothesis | low |

## 10. Risks and open questions

- 510/500 EEPROM firmware unknown (section 4 caveat): the QFN56 FX2 has no port E, so how the 510 shifts the bitstream into the FPGA is open (candidates: PA/PD bit-bang, GPIF waveform).
- FW3227 may not be PCI-based (fallback: PHY-link bus SCLK 49.152 MHz, CTL[1:0], D[7:0], LREQ).
- JTAG on a live board: never use EXTEST on pins other chips drive; SAMPLE only. EXTEST only on a powered,
  unconfigured FPGA, one pin at a time, and only with the other drivers off.
- 3.3 V signalling for adapters; bus-hold/weak pull-ups on pins can look like activity.
- Quartus 11.0sp1 is 32-bit; qemu-i386 on the arm64 VM is untested. Use the x86 Linux host.
- Redistribution: vendor bitstreams stay out of derived deliverables; the scripts take them as arguments.

## 11. Second-opinion review (Fable) folded into the plan

Accepted changes to the plan above:

- **Order of work:** (1) measure VCCIO on the four banks, buzz the header to pins 88/89/90/95 (solder to the
  pins if it is not JTAG); (2) read the real IDCODE (0x020810DD is computed, not read); (3) with the FPGA
  **unconfigured** run SAMPLE loops while other chips drive: toggle FX2 pins from a RAM-loaded test firmware
  (QFN pads are not probeable), enable SAA7113 VPO/LLC over I2C, reset the EMP202; (4) load each vendor image and
  take ~10k SAMPLE captures: per pin record the OE cell, input activity and stuck levels = direction and
  used/unused without decoding a bit; (5) continuity for FW3227 (PCI table) and the non-scannable pins
  (CLK0-3, config); (6) scope the clock pins (SAMPLE aliases, no frequencies); (7) Quartus 11.0sp1 on the x86-64
  PC (headless `quartus_sh`, 32-bit libs, skip qemu-i386): build an all-tri-stated design with one pin
  toggling and confirm by SAMPLE that Quartus pin N is BSDL `IO<N>`.
- **Pitfalls:** old Quartus defaults unused pins to "output driving ground"; set unused pins to tri-stated input
  or the design fights FX2 PD (OED = 0xFF), the flags, VPO and BIT_CLK. For EXTEST PRELOAD every OE cell
  disabled first (polarity from the BSDL), one pin at a time, other chips held in reset (PD0/PD1/PD3, PA3).
  SAMPLE/IDCODE/BYPASS do not disturb a configured device; CONFIG_IO and JTAG programming do. The host driver
  may reload images on alt-setting changes mid-scan. Measure series resistor packs in ohms, not with the beeper.
  Unverified, check in handbook ch. 3 / on the board: BST before configuration with nCONFIG low; whether OE and
  output cells show core values in SAMPLE. JTAG can also load the SRAM directly, which would make us
  independent of the FX2 loader.
- **IOCSR hypothesis:** the IO electrical settings may not be in the "edge frames" at all; the IOCSR chain is
  1989 bits = 117 x 17, so look for such a block in the five non-main frames (block A, 4 replicated frames).
- **Overclaims retracted:** "left/right edge frames" and "ohci uses the right edge" show *placement* of pad
  configuration, not pins; never derive pins from them. The FW3227 = PCI OHCI chip rests on distributor
  snippets: confirm by tracing about 50 nets or by OHCI register offsets in the Ghidra decompilation. The
  I2C slave `0xF0` (8-bit write address = 7-bit 0x78, which collides with the 10-bit address prefix) and the
  `0x54`/ADV7170 and PD2/4/5/6 "mode lines" come from the Deluxe firmware and may not exist on the 510: sniff
  the bus. EP1C3T144C8 support in Web 11.0 is unverified; check **Assignments > Device** before the 3 GB
  download matters.
- **Frame accounting (checked here):** header 76 + block A 43 + 39 + 4 replicated frames 1312 + 938 main frames
  x 82 = 76,916 + trailer 36 = 78,422 bytes. Every byte is accounted for (the "74,102" figure counts data
  bytes only).
- **Fallback with no decoding:** continuity for all QFP parts plus FX2-firmware toggling with SAMPLE for the QFN
  FX2; then bring up our own design incrementally with every pin an input until proven. This alone is
  sufficient; SAMPLE of the vendor images is a cross-check.

## 12. Bitstream decode with Quartus as oracle (2026-12-15, second pass)

Quartus II 11.0 Web Edition (Linux, `quartus_free_linux.sh` 3.2 GB, sha1 `7381f90b...`) runs in the arm64 OrbStack
VM `re` under qemu-i386 (OrbStack's binfmt): i386 multiarch libs from archive.ubuntu.com, Cyclone device data
unpacked from `devices/subscription/cyclone.qda` with `scripts/re/qda_extract.py`, the SSE check in
`adm/qenv.sh` patched out. A compile (map+fit+asm) takes ~20 s; 8 run in parallel. Quartus images have the
same 78,422-byte layout and CRCs as the vendor ones [V]. FAST FIT and LogicLock are not licensed in Web
Edition (warnings only).

**IOE bit map [V].** `gen_coded_designs.py` makes designs in which every one of the 100 user pads gets a random
mode (unused, in, out, tri-state, bidir, IOE in-register, IOE out-register, pull-up, and in/out/bidir through a
LAB register next to the pad); `solve_coded.py` finds for each config bit the one pad whose mode sequence
explains it. 88 designs: ~16.5 bits per pad, **0 wrong bits on 6 held-out designs**. Bit groups: used (3),
output driver (1), "not pure input" (6, in the replicated frames), IOE input register (~3), IOE output
register (~2), pull-up (1). Tri-state/bidir/plain output are identical in IOE bits (OE comes through routing).
The 4 replicated frames hold per-pad electrical settings (drive strength and slew: decoded 2026-12-18,
`scripts/re/rbf_drive.py`, `fpga-re-data/vendor-drive.txt`, crosstalk-audit.md section 7) and probably the input delay chains, which Quartus 11 sets and the vendor
images leave 0. Left/right-edge pads sit in frames 0-2 / 935-937; top/bottom pads in the LAB-column frames.

**Vendor quirk [V].** The vendor's old Quartus reserved unused pads as inputs, so "IN" in the IOE bits does
not mean used; pads with an output driver but no output route drive a constant.

**Routing [V on held-out designs].** `quartus_cdb --back_annotate=routing` writes `.rcf` files that name every
wire of every net. `rcf_parse.py` + `route_decode.py learn` assign config bits to routing-mux inputs from 356
designs (coded, clock, placement-pinned sets: `gen_clock_designs.py`, `gen_place_designs.py`): held-out edge
recall 0.96 / precision 0.98, pad input/output/OE routed found 92/74/92 % with **0 false positives**. But only
**~33 % of the vendor images' routing muxes decode** (90 % for our own designs): the vendor logic uses mux
inputs our designs never produced. So a mark is reliable, a missing mark proves nothing. Global-clock source
muxes decode cleanly.

Per-pad tables: `docs/handoff/fpga-re-data/vendor-ioe.txt` (`pin_table.py`: IOE + first-hop evidence) and
`docs/handoff/fpga-re-data/vendor-routing.txt` (`route_decode.py apply`: direction, fanout, clocks).

**What the vendor images say [V bits, I nets]:**

| Pads | ohci | capture | render | Likely net |
|---|---|---|---|---|
| 1-7, 144 | out + OE (+ in) by routing; IOE bits match no mode exactly | out (IOE out-reg on 3, 4, 144) | in | FX2 FD[7:0] |
| 127, 128, 130-133 | out | out | out | FX2 SLRD/SLWR/SLOE/FIFOADR[1:0]/PKTEND (6 strobes) |
| 67-79, 82-85, 91, 94, 96-100, 103-114, 119-123, 125 (42 pads) | out + OE, many in (several via IOE in-reg) | unused | unused | PCI AD/C/BE#/PAR/FRAME#..STOP# to the FW3227 |
| 124, 126 / 129 | in / out + OE | - | - | REQ#, INTA# / GNT# or RST# [H] |
| 16 (CLK0) | global clock, >= 13 LABs | global clock | global clock | FX2 IFCLK 30 MHz |
| 92 (CLK3) | global clock, no users decoded | - | - | unclear (may be a pattern coincidence) |
| 134 (DPCLK) | in (IOE in-reg) | global clock | global clock | SAA7113 LLC 27 MHz [H: could be an enable/reset] |
| 93 (CLK2) | - | global clock | global clock | EMP202 BIT_CLK 12.288 MHz |
| 47-53, 55 | - | in on 48, 49, 51, 52, 53 | out | SAA7113 VPO[7:0] (capture) / same pads driven in render: **contention hazard** |
| 57, 61 | - | out (IOE out-reg) | out | AC'97 SYNC / SDATA_OUT |
| 143 | - | in + out + OE | in + out + OE | FPGA I2C SDA? [H] |
| 59 | - | in | in | EMP202 SDATA_IN? [H] |
| 139-142 | in (141 reg) | in (142 reg) | in | FX2 flags? [H] |

Gaps: inputs are found only where the decoded third of the routing reaches them, so the SAA7113 VPO[7:0],
the FX2 flags and the PCI target-side inputs are still incomplete; the net names are inferences from pin
groups, clock use and the datasheets (FW322 07 pin table: `docs/handoff/fw322-07-pinout.md`, PCI 32-bit
33 MHz, chip is a bus master, FPGA must be the PCI host and arbiter).

Reproduce (VM, `R=scripts/re`): `gen_coded_designs.py OUT --designs 88 --seed 3`, `OUT/run_all.sh`,
`solve_coded.py solve OUT db.json --holdout 6`, `route_coded.py build OUT db.json route.json --min 0.1`,
`pin_table.py db.json route.json <images>`; for routing see the `route_decode.py` docstring.

Notes on the table: CLK1 (pin 17) is the no-bit default of the global-clock mux and can never be seen. The
two per-pad tables disagree on some OE marks; taking the union, every ohci pad in the PCI block has a dynamic
OE (as PCI needs), so "output driver without route" there is a decoder miss, not a constant driver. The
ohci pads 1-7/144 and the render "?" pads are in an IOE setting outside the reference alphabet (probably the
3.3-V PCI standard or another drive), so their IOE "IN" is the nearest match, not a verdict.

**PCI order guess [H, review].** The FPGA and FW322 sit side by side, so FW322 pins 13..69 should run along
FPGA pins 125..67 in reverse; dropping IDSEL (resistor to an AD line), PERR# and SERR# leaves exactly 42
signals for the 42 pads. Order-preserving guess (+-2): AD31-24 = 125, 123-119, 114, 113; C/BE3# 112;
AD23-16 = 111-104; C/BE2# 103; FRAME#/IRDY#/TRDY#/DEVSEL#/STOP# = 100/99/98/97/96; PAR 94; C/BE1# 91;
AD15-8 = 85-82, 79-76; C/BE0# 75; AD7-0 = 74-67. Decoded inputs cluster at 91-100 and pin 97 has the largest
fanout, as a handshake input would. PCLK: no spare ohci output, so probably not from the FPGA (IFCLK may feed
both CLK0 and FW322 pin 11): buzz it. Three or four continuity spot checks validate the whole table.

### 12.1 Next steps (review by Fable folded in)

1. Free: print mismatch counts/raw patterns for the "?" pads; add PCI standard, open drain and drive
   strengths to the code alphabet, so ohci 1-7/144 and render 47-55 classify exactly.
2. Routing coverage: dense reference designs (80-90 % LC fill, pad inputs fanned out to far LABs), or force
   each pad's first-hop options with edited `.rcf` routing constraints.
3. USB-only, no contention (needs the device):
   a. our own image that drives only pads every vendor image drives (1-7, 144, 127, 128, 130-133) with static
      binary codes (4-5 images); b. an FX2 RAM-loaded probe firmware (vendor request 0xA0) with all ports as
      inputs reading PB/PA/flags over EP0 -> FD bit order and strobe identity (check CONF_DONE: an 8051 reset
      may drop nCONFIG); c. an all-inputs FPGA image that muxes every pad (+ toggle detectors) onto FD,
      selected by FX2 lines, while we toggle FX2 lines, enable VPO over I2C, reset the codec -> flags, VPO,
      LLC, BIT_CLK, PD lines.
4. Continuity only for the PCI order spot checks, PCLK and the CLK pins.

**Safety rules for our own images:** unused pins "AS INPUT TRI-STATED"; never drive 47-62, 67-126 or 129;
run every own `.rbf` through `solve_coded.py classify`/`pin_table.py` as a lint (no output driver outside the
allow-list) before loading it; do not drive FD until SLOE is identified (strobes alone are safe while FD is
tri-stated).

### 12.2 Extended modes and board photos (2026-12-15, later)

- Reference set `codedx` (60 designs, modes U I O B R Q P + C = LVCMOS bidir, K = 12 mA output, W = minimum
  current output, S = bidir with IOE in/out/OE registers; 3.3-V PCI is not available on the EP1C3) adds
  drive-strength bit groups in the replicated frames (holdout: 1-9 of 1970 bits wrong). Exact-match
  classification (`solve_coded.py classify`) with these bits: ohci 1-7/144 = output (1 bit off: a setting
  still outside the alphabet), capture 1-7/144 = IOE-registered output, capture 47-55 = inputs (1 off),
  render 47-55 nearest to a minimum-current output (5 off: another drive/slew setting). This fits the photo
  result that 47-55 is the SAA7113 VPO bus shared with the ADV7179.
- Board photos (700-USB, top/bottom stitched and registered at 50 px/mm, `scripts/pcb/`, photos gitignored):
  partial net list in `docs/handoff/board-nets-700usb.md`: **FD7..FD0 = U4 144, 1..7** (medium-high),
  FLAGA = 141, FLAGB = 140, the 142/143 pair from the I2C side, VPO through 47-ohm packs RN5/RN6 to a bus
  shared with the ADV7179, ST5 = ByteBlaster-style JTAG. The strobe traces land on six adjacent pads in
  127..133, which conflicts with 129 not being driven in capture/render: settle by continuity.
- Continuity probe sheet: `scripts/pcb/probe_sheet.py` -> `docs/board-photos-highres/probes/` (9 groups).

## 13. Continuity results and own designs (2026-12-15)

The continuity session (`fpga-re-data/board-connections-700usb.txt`) resolved the capture-side pin map:
FX2 strobes/flags/GPIO, the FPGA configuration lines (FX2 port D: PD4 DCLK, PD5 DATA0, PD6 nCONFIG, PD7
nSTATUS, PA0 CONF_DONE), the clocks (IFCLK -> CLK0 16, LLC -> CLK1 17, BIT_CLK -> CLK2 93), the SAA7113 VPO
order and the AC'97 data lines. It agrees with the bitstream results everywhere they overlap. The pin map,
loading procedure, first designs and the items to recheck are in **`fpga-own-design.md`**; Quartus pin
assignments in `fpga/common/marvin700_pins.qsf`.

Update (five continuity sessions): the capture side and the PCI bus to the FW3226 are fully mapped (PCI
clock = FX2 IFCLK, FX2 owns the 1394 reset, FPGA is the PCI arbiter, 32 AD pads known as a set with six
anchors); nothing is left to measure before building. Details in `fpga-own-design.md` sections 2.6/2.8.
