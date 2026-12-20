# Phase 1: the shared PCI layer (plan and simulation status)

Date: 2026-12-17. Part of [own-bitstreams-plan.md](own-bitstreams-plan.md) (phase 1). Board facts:
[fpga-own-design.md](fpga-own-design.md) 2.7/2.8; FX2 facts: [fx2-vendor-firmware.md](fx2-vendor-firmware.md)
section 5; packet and record framing: [stream-format.md](stream-format.md). Status: **HDL written and
simulated (`fpga/common/pci_*.v`, `fpga/sim/tb_pci.v`); the bring-up image `fpga/pciprobe` and its host
side (`MarvinFpgaTool pci-*`, the AD discovery in `src/engine/pin_pci.c`) built, linted and simulated
(section 12); no hardware test yet.**
Guesses are marked **(guess)**.

## 1. Alt setting and USB scheme

**The dv image runs in alt 1.** PRST# (FX2 PD2) is released only in alt 1; alt 0/2/3 hold the FW3226 in
reset, and every SET_INTERFACE pulses PD2 low first, so leaving alt 1 resets the chip. Alt 1's FIFO
set-up is the firmware's and fixed:

| FX2 FIFO | Alt 1 | Our use | FIFOADR | Flag (fixed, not FIFOADR-selected) |
|---|---|---|---|---|
| EP2 OUT (0x02), 512 double, AUTOOUT, OEP1 | host commands | tunnel records in | 00 | FLAGA = EP2 empty, **active-low** |
| EP4 IN (0x84), 512 double, AUTOIN, INFM1 | replies, events (and later stream A) | IN packets | 01 | FLAGB = EP4 full, active-high |
| EP6 OUT (0x06), 512 double, AUTOOUT | (phase 3: playout data) | unused in phase 1 | 10 | FLAGC = EP6 empty, active-low |
| EP8 IN (0x88), 512 double, AUTOIN, INFM1 | (phase 2: iso data) | IN packets | 11 | FLAGD = EP8 full, active-high, on pad 124 = PA7 = **also FW3226 INTA#** |

Polarity (FIFOPINPOLAR 0x3D): SLWR, SLRD, SLOE, FF and **PKTEND active-high**, EF active-low.
(fx2-vendor-firmware.md says "PKTEND active-low" for alt 1; 0x3D has bit 5 set, so PKTEND is
active-high in every alt. Worth correcting there.) The PA3 interlock still works: PA3 = 0 in alt 1.

Consequences for the FX2 side of the dv image (not built yet; `pkt_in` / a new `fx2_rd`):

- **IN packets on EP4/EP8 instead of EP2/EP6.** `pkt_in` gets two parameters: the FIFOADR codes of
  its two endpoints (default 00/10 = alt 3; dv: 01/11) and the "full" source per endpoint (dv: FLAGB
  for EP4, FLAGD for EP8, both always valid, so no settle after a FIFOADR change). Same 512-byte
  packets, same INFM1 start rule. Alt 1 gives only 2 x 1 KB of IN buffer (EP4/EP8 are double-
  buffered), against 4 KB in alt 3.
- **FIFOADR pins (owner's re-measurement 2026-12-17)**: FPGA 131 = PA4/FIFOADR0 (measured),
  132 = PA5/FIFOADR1 (inferred, hardware test running), 130 = PA6/PKTEND (measured), 133 = PA2/SLOE
  (measured), 129 = PA1/INT1# (inferred). The old map (130/131 = FIFOADR, 132 = SLOE, 129 = PKTEND)
  explains phase 0: "130 ignored" was PKTEND, and 131 high gave FIFOADR 01 = EP4, disabled in alt 3.
  So EP4 = 01 needs only 131 (measured), EP8 = 11 also needs 132 (inferred). Phase 1 only needs
  **EP4** (replies and events). The FIFOADR codes stay parameters, and the first PCI bring-up does
  not depend on them at all (section 9: tunnel over I2C).
- **Commands are read from EP2 by the FPGA** (`fx2_rd`, small): it takes the FD bus only between IN
  packets (`pkt_in` gets a hold input and an idle output), sets FIFOADR = 00, releases FD, waits two
  clocks, asserts SLOE, and while FLAGA says "not empty" reads one byte per few clocks (sample FD,
  pulse SLRD, wait 3 clocks for the flag). SLOE goes low two clocks before `pkt_in` may drive FD
  again. FD is never driven while SLOE is asserted.
- **OEP1** (EP2FIFOCFG 0x30): the empty flag asserts with one byte still in the FIFO **(datasheet
  reading; check)**. So a reader that only reads while "not empty" leaves the last byte behind. Fix:
  the host appends one 0x00 byte to every OUT transfer, and the command parser (`rec_out`, new
  parameter PAD0) skips 0x00 at a record boundary. The left-over byte is then always a pad, read
  out by the next transfer. Commands use the `rec_out` framing (magic, seq8, length/tag), tag 1 =
  tunnel entries.
- **PKTEND (pad 130)**: never used, but active-high. Phase 0 images drove 130 as "FIFOADR0" (low,
  except in the FIFOADR experiments, where 130 high = PKTEND asserted). The dv image drives 130
  **low** (inactive). **Pad 129 is PA1/INT1# (inferred): never driven** (input only).
- **SLOE (pad 133)**: active-high in alt 1; the dv image drives it (low except while reading EP2).
  Phase-0 images left 133 undriven and drove 132 (now FIFOADR1) low as "SLOE".
- **FLAGD/INTA# (124)**: input only. The FX2 drives this net as FLAGD in alt 1, so the FW3226 must
  never pull INTA# (IntMask stays 0: section 6).
- The host only enables streams (reg 04 b0) of the dv image in alt 1, and clears the PCI control
  register before it leaves alt 1. The FPGA cannot see PRST#.

## 2. Records

**OUT, tunnel entries** (payload of a `rec_out` record with tag 1, n x 12 bytes; the FPGA restarts
entry assembly at each record header):

| Byte | Field |
|---|---|
| 0 | op: 1 PCI cycle, 2 delay (data = IFCLK cycles), 3 control write, 4 local RAM write, 5 local RAM read, 6 status read |
| 1 | b7:4 byte enables (active high), b3:0 PCI command (C/BE# in the address phase) |
| 2 | tag (echoed) |
| 3 | flags: b0 no auto-retry; b7:4 extra address-stepping clocks (configuration cycles) |
| 4-7 | address, u32 LE (op 4/5: byte offset in the RAM) |
| 8-11 | data, u32 LE |

**IN, stream type 2 ("1394 async/event")**, one reply per entry, in entry order:

| Record type | Payload |
|---|---|
| 1 reply (8 bytes) | tag, status (0 ok, 1 master abort, 2 target abort, 3 retry limit, 4 watchdog/fault, 5 refused: PCI off or faulted, 6 bad op), retries (saturating), lat (b2:0 DEVSEL# edge after the address phase: 1 fast, 2 medium, 3 slow, 4 later, 0 none; b7:3 edges to TRDY#/STOP#), data u32 LE (reads; 0xffffffff on master abort) |
| 2 event (9 bytes) | one DMA write quadlet of the FW3226: addr u32 LE, byte enables, data u32 LE |
| 3 event+ (4 bytes) | data u32 LE; address = previous event + 4, byte enables 0xf (after a lost packet the host drops type-3 records until the next type 2) |

**Control register** (op 3 data; status word op 6): b0 PCI layer enabled, b1 GNT# parked on the
FW3226, b2 target enabled, b3 clear the fault (pulse), b4 readback check off (debug). Reset 0.
Status word: b3:0 fault code (1 watchdog, 2 AD, 3 C/BE#, 4 FRAME#/IRDY#, 5 TRDY#/DEVSEL#/STOP#
readback), b4 fault, b6:5 arbiter state, b7 target busy, then 8-bit target retry / write / read counts.

## 3. Master: the transaction tunnel (`pci_master.v`)

- **One single-data-phase cycle per entry**: FRAME# for the address clock only, IRDY# from the first
  data clock, no bursts, no fast back-to-back. One pre-drive clock after the bus is granted, plus
  the `flags[7:4]` stepping clocks for configuration cycles (IDSEL is resistively coupled; PCI 2.2
  3.6.3 allows stepping; default 4 clocks).
- **Results**: TRDY# = ok; STOP# without TRDY# = retry: repeated automatically (up to 255, bus
  released for 16 clocks between tries so the FW3226 can finish whatever it needs), because a
  delayed transaction must be repeated within the 2^15-clock discard timer, which a host round trip
  could miss; no DEVSEL# by the 5th edge = master abort; DEVSEL# with neither TRDY# nor STOP# for 255
  edges = **watchdog**: the master lets go and the layer faults (a target still driving must not meet
  our next cycle). The host does configuration and all OHCI access; there is no init sequencer.
- PAR is **not driven** (pad 126 is probably PAR or REQ#; it stays an input). The FW3226's parity
  (Command bit 6) and SERR# (bit 8) responses stay off: the host never sets them.
- Host timing: PCI 2.2 Trhfa = 2^25 clocks (1.1 s at 30 MHz) from PRST# release to the first config
  access. Start with that; shorten only after it is shown to work.

## 4. Arbiter (`pci_arb.v`): GNT# parked on the FW3226, decided

REQ# is not wired, so the FW3226 can only master while its GNT# is asserted. Therefore, once the host
enables it (control b1), **GNT# is parked on the FW3226 whenever the tunnel is idle**; the FPGA takes
the bus only for a tunnel entry (a few µs). Parking also means the FW3226 drives AD/C/BE# on an idle
bus, as PCI wants. Taking the bus back: GNT# high, then the bus (FRAME#, IRDY#, TRDY#, DEVSEL#,
STOP#) idle at **two consecutive edges with GNT# already high on the pin**; the FW3226 cannot start
after the first, and its parked AD drivers are off one clock later; our first drive is a clock after
that. Reset state and during the AD-order discovery: **GNT# never asserted** (control b1 = 0), so the
FW3226 cannot master whatever a scrambled config write did to its Command register. After enable,
16 idle edges are required before anything is driven.

## 5. Target, "host memory" (`pci_target.v`)

Claims Memory Read/Write/Read Multiple/Read Line/Write-and-Invalidate with addr[31:18] =
TGT_BASE[31:18] (default 0x0100_0000), medium DEVSEL#, only while the FW3226 may be mastering and
the target is enabled. Regions by addr[17:16]:

| Region | Reads | Writes |
|---|---|---|
| 0 synthesized | from the image (`syn_addr` / `syn_data`: descriptors made of constants and registers; phase 2: the IR rings) | forwarded as events (descriptor status writebacks) |
| 1 RAM | one M4K, 128 quadlets (AT descriptors + packet, AR descriptors, config ROM); the host fills it with ops 4/5 | stored **and** forwarded |
| 2 write-through | 0 | forwarded (self-ID buffer, AR buffers, everything else) |
| 3 | not claimed: the FW3226 gets a master abort | |

**Every data phase is the last** (TRDY# + STOP#, disconnect with data): bursts become single-quadlet
transactions, so the event path needs one quadlet slot and no burst FIFO. A write is accepted only
when the slot is free, else Retry: nothing is ever dropped; back-pressure reaches the FW3226. Reads
take one wait state. This is enough for async (phase 1); phase 2 adds a burst write path for iso data
into M4K.

## 6. No interrupts

IntMask = 0 and masterIntEnable = 0 always. INTA# shares the net with FX2 FLAGD (driven by the FX2
in alt 1), so an asserting FW3226 would fight the FX2. The host learns of bus resets from the
forwarded self-ID writes and polls IntEvent through the tunnel.

## 7. AD bit-order discovery

C/BE#, the control lines and AD0/1/15/22/23/24 are measured; the other 26 AD pads are known as a set.
The discovery image assigns them in an arbitrary pad order; the host works in pad order and
unscrambles. Steps (all reads, except BAR0):

1. **IDSEL scan**: a type-0 config read of register 0 with a one-hot address on each pad (32 reads).
   Exactly one pad answers with DEVSEL# (the IDSEL resistor's AD line); the rest master-abort. A
   one-hot address leaves the register bits zero unless the pad is AD2-7, so the answer is the ID
   register.
2. **Register-number pads**: with the IDSEL pad set, add a one-hot on each other pad: the pads that
   reach AD2-7 return other registers (class code 0x0C0010xx at 0x08, BAR0 at 0x10, ...).
3. **Signatures**: each pad's bit across known values (IDs, class/revision, status, the BAR0 size
   mask 0xFFFFF800 after writing all ones, capability pointers, then OHCI registers through BAR0:
   Version 0x01010010, BusID "1394", GUID from the EEPROM) must be unique; a host script solves the
   permutation and checks it against the six anchors. Note: walking ones through a read/write
   register prove nothing about the order (write and read go through the same permutation); only
   known constants and **address** decoding do. Memory reads at one-hot offsets inside BAR0 confirm
   AD2-10.
4. Put the full map into `marvin700_pins.qsf`, rebuild, and repeat step 1: the answers must now be
   unscrambled. Every later image uses the fixed order (the target decodes addresses, so it needs it).

Simulated: `tb_pci` with SCRAMBLE = 1 wires the pads to the model in a random order (anchors kept);
the scan finds the IDSEL pad, the IDs and class code unscramble correctly, BAR0 sizing works through
the scrambled pads.

## 8. Bus safety

- **Drive nothing until observed idle**: control register 0 after configuration, so only GNT# (high)
  is driven; after enable, 16 idle edges first.
- **Turnaround**: AD released the clock after the address phase on reads; the target drives AD from
  the clock after that; sustained tri-state lines (FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#) are driven
  high one clock before release; the arbiter guarantees a dead clock between owners.
- **Readback check in the FPGA**: every pin we drove during the last clock must read what we drove;
  a mismatch (another driver), or the master watchdog, sets a sticky fault: every output enable off at
  the next edge, GNT# high, PCI ops refused until the host clears it. Fault code in the status word.
- **Contention checker in simulation** (`fpga/sim/pci_model.v`, `pci_check`): per edge, two agents
  enabling one signal group, an owner change without an idle clock, an s/t/s line released while
  asserted, X/Z on control lines, on AD/C/BE# in an address phase, on C/BE# with IRDY# asserted, on AD
  at a transfer. Mutations (arbiter without the idle wait, target driving AD in the turnaround clock,
  master releasing IRDY# without driving it high) are each caught.
- **Lint allow-list of the dv image** (pin roles as corrected 2026-12-17): FD 144/1-7, 127 SLRD,
  128 SLWR, 130 PKTEND (held low), 131 FIFOADR0, 132 FIFOADR1, 133 SLOE, 143 (open drain); PCI: the 32 AD pads, C/BE# 75/91/94/111, FRAME# 100, IRDY# 99,
  TRDY# 98, DEVSEL# 97, STOP# 96, GNT# 125. Never: 129 (PA1), 124 (INTA#/FLAGD), 126, 92, 134.
- Outputs 24 mA LVTTL as in every image (4 mA failed in phase 0). Pull-ups: RN1/RN3 (10 k) probably
  sit on the control lines **(guess)**; the `pinmon_pu` check in alt 1 settles it. If they are
  missing, the dv image enables the Cyclone weak pull-ups on FRAME#..STOP#.
- **Clock**: one global, IFCLK on pin 16 (the proven one) for FX2 and PCI; pin 92 (the same FX2 clock
  on the FW3226's PCLK branch) stays an unused input. At 30 MHz the skew between the two branches is
  irrelevant. All PCI outputs and enables are registers; only AD has a 2:1 mux (master / target)
  after its registers, so it cannot use the IOE register: its Tco must fit, which at 33 ns is easy.

## 9. Hardware test sequence (each step read-only or minimal)

0. **Prerequisites**: the FIFOADR1 = 132 confirmation (running) and `pinmon` / `pinmon_pu`
   in alt 1: PCI clock on 92, PCI pads with PRST# released (control lines high = pull-ups present?),
   nothing toggling (the FW3226 cannot master: Bus Master Enable is 0 after reset and GNT# floats).
1. **`pciprobe` image** (design id to assign): pci_core with the tunnel reachable **over I2C**
   (entry registers, go, reply registers) as well as USB, so the first PCI test depends neither on
   the FIFOADR pins nor on the alt-1 FIFO set-up. Load, alt 1, wait Trhfa; control = 0: status shows nothing
   driven, no fault. Control = 1 (GNT# not parked, target off).
2. IDSEL scan (32 config reads), then the register-pad and signature reads (section 7); one BAR0
   write of all ones. Status word after every step (fault, retries).
3. Fixed pin map, rebuilt image, scan again (now unscrambled). Config: BAR0, latency timer, Command =
   memory enable only. OHCI reads: Version, BusID, GUID (compare with the EEPROM GUID).
4. Tunnel over USB (EP2 in, EP4 out): the same reads; replies as records.
5. Link bring-up by the host through the tunnel (soft reset, LPS, PHY via PhyControl), still without
   bus mastering. Then config ROM + AR descriptors into the RAM (op 4), Command = memory + bus master,
   control = 7 (GNT# parked, target on): the first time the FW3226 can master. Expect the config ROM
   fetch, self-ID writes and AR events. With the other box on the cable: self-ID with 2 nodes, read
   its config ROM (AT/AR round trip), a forced bus reset during traffic.

## 10. What is left in phase 1 after the HDL blocks

- FX2 side: `pkt_in` parameters (FIFOADR codes, fixed flags, hold/idle), `fx2_rd`, `rec_out` PAD0.
- ~~`pciprobe` image~~ (done, section 12) and later the dv top level.
- Host: pure C in `src/engine` (entry encoding, reply/event parsing, the AD-order solver) with tests
  in `tests/engine`; USB transport in `src/core`; `MarvinFpgaTool pci ...` commands for the steps of
  section 9; then `pinnacle_1394.c` behind a transport interface (vendor messages today, tunnel
  next: register read/write, RAM write, PHY access through PhyControl, AR/self-ID from event records).

## 11. Simulation results (2026-12-17)

`fpga/sim/run.sh`: all phase-0 benches still pass; `tb_pci_scramble`, `tb_pci` (medium DEVSEL#,
1 wait state), `tb_pci_fast` (fast, 0) and `tb_pci_slow` (slow, 3) pass with 0 checker errors.
Covered: nothing driven before enable, refusal while off, IDSEL scan + unscrambling, config read/
write, BAR0 sizing, OHCI register read/write with byte enables, auto-retry (3 retries) and the
no-retry flag, master abort on config and memory, local RAM ops, DMA reads from RAM and the
synthesized region (one transaction per quadlet), DMA writes as type 2/3 event records (first quadlet
with partial byte enables), RAM written by DMA, region 3 unclaimed, 40 DMA quadlets interleaved with
10 tunnel reads (arbiter hand-over both ways), back-pressure (record FIFO full: ~500 target retries,
no event lost), watchdog fault on a hung target (pins released, ops refused, recovery), readback
fault on a forced IRDY# conflict (code 4, recovery).

Synthesis check (Quartus 11.0, EP1C3T144C8, pci_core in a test wrapper with real PCI pads and the
other ports behind a shift register): **1,257 LEs (43 %), one M4K** (the RAM is an `altsyncram`
with byte enables for Quartus, a behavioural model for iverilog), worst setup slack 17.7 ns at
30 MHz (register-to-register; the I/O timing still needs SDC constraints in the image).

## 12. The pciprobe image and host tool (2026-12-17)

Built: `fpga/pciprobe` ([README](../../fpga/pciprobe/README.md): pads, registers, trace format),
design id 0xE with tag `PC`. `pci_core` got three parameters/ports for it: `HAS_TARGET = 0` (no target:
TRDY#/DEVSEL#/STOP# are inputs, no M4K), `ALLOW_PARK = 0` (control b1 ignored: GNT# is never asserted,
the FW3226 can never master), an `off` input (FX2 PA3 high, a 2.2 s host keep-alive, a host "off"
register, GNT# readback: master released at the next edge, control b0 cleared, fault code 6) and a
`dbg` port for the trace. Tunnel over I2C (entry 24-2f, go 30, reply 33-3a), a 512 x 72 trace (8 M4K)
of every PCI pin, our output enables and the master/arbiter state, every clock or change-only, with a
trigger and pre-trigger history.

- **Lint:** PASS, allow = 127, 128, 130-133, the 32 AD pads, C/BE# 75/91/94/111, IRDY# 99, FRAME#
  100, GNT# 125; od 143; pull-ups 96-100, 125 (seed 2). The host refuses to load a design e image
  whose `.lint` lists go beyond that, `--force` or not.
- **Resources / timing:** 1,999 LEs (69 %), 8 M4K; setup slack 9.8 ns, hold 0.82 ns at 30 MHz with
  PCI 2.2 I/O constraints (Tval 2-11 ns, Tsu 7 ns, Th 0: the FW322 data sheets give none). Every PCI
  output and output enable sits in an IOE register; inputs do not (the layer reacts at the sampling
  edge; an input register would cost a clock and change the protocol).
- **Simulation:** `tb_pciprobe` (fpga/sim/run.sh): the whole image over I2C, scrambled AD pads,
  `pci_check` on every edge; 0 checker errors (list in the README).
- **Host:** `src/engine/pin_pci.{c,h}` (entries, replies, status word, trace samples, the pciprobe lint
  rule, the AD map solver and the discovery procedure; `tests/engine/test_pin_pci.c` runs it 400 times
  against an emulated FW322 with random pad permutations), `src/core/pinnacle_pciprobe.{c,h}` (tunnel
  over I2C with a start-count check against repeated I2C writes, the session: checks, alt 1, Trhfa,
  enable / off, alt 3), `MarvinFpgaTool pci-status | pci-off | pci-scan | pci-discover [--mem] | pci
  OP.. | pci-trace` ([../fpga-tool.md](../reference/fpga-tool.md)).

**Findings while building the discovery (from the FW322 07 T100 / 06 data sheets):**

- **BAR0 is 4 KB** (sizing reads 0xFFFFF000; the OHCI registers in the lower 2 KB, vendor registers
  above), not 2 KB as `pci_model.v` has it. The discovery takes the size from the number of zero bits.
- **Configuration reads alone fix only 15-19 pads** in simulation (AD2-7 by address decoding, the rest
  where the IDs, status, class code, capability pointer and BAR sizing give unique signatures). With the
  memory stage (`--mem`: IntMaskClear, OHCI constants, writable-bit masks, per-byte-lane writes, the
  AD9/AD10 echo test) 28-32. **AD17/AD21 and AD18/AD19 cannot be told apart before the link is powered**:
  they have the same value in every register readable or writable without LPS (all constants, all
  writable masks, and they share a byte lane). The tool then offers the pad-order guess (the bundle order
  of the board photos) for them, marked GUESS; it is checked in step 5 (PHY register reads through
  PhyControl return rdAddr in bits 27:24 and rdData in 23:16) or by any DMA address later.
- **IntMask and IntEvent are undefined after a hardware reset** ("XXXX 0XXXh"). INTA# shares the net
  with the FX2's FLAGD output in alt 1, so the FW3226 might pull it low as soon as PRST# is released,
  whatever we do. The memory stage clears IntMask first thing; the dv image must do the same right
  after BAR0 / Command (or set the Command register's Interrupt Disable bit 10 once its pad is known).
- **Status bit 15 (detected parity error)** will probably set: PAR is never driven. Harmless while
  Command bit 6 stays 0; the discovery does not rely on that bit.
- **Pad 124 in alt 1 is the FX2's FLAGD = EP8 full (active-high, expected 0)**, so the FPGA cannot see
  INTA#. The only view of a pending FW3226 interrupt is configuration Status bit 3 (INT_STATUS, dword
  bit 19): `pci-discover` prints it once AD2 and AD19 are known (AD19 possibly from the guess). The
  discovery model treats that bit as unknown (live, undefined after reset).
- **`pci_master`'s kill does not end S_DELAY** (op 2): a running delay cannot be stopped. The host caps
  delays at 2^24 IFCLK; the next build should let kill end S_DELAY too (not changed in revision 1).
- **Cold alt 0:** FIFOPINPOLAR resets to active-low until the first alt 1/2/3, so in alt 0 after a cold
  start the FX2 strobes pciprobe holds at 0 count as asserted. The FX2 is the bitstream loader there and
  pciprobe drives no FD; the dv image must not drive FD in alt 0 either (it streams only in alt 1).
- `pci_arb`'s `gnt_n` powers up 0 (ALLOW_POWER_UP_DONT_CARE OFF): harmless in pciprobe (GNT# is only
  driven while enabled), but an image that always drives GNT# needs it gated the same way or a
  power-up-high register.

### Hardware test sequence for pciprobe (recommended)

500-USB (or 700), FireWire unplugged, the other box disconnected. After every step `MarvinFpgaTool
pci-status` must show control 00, no fault, GNT# not driven. **Abort at once** on fault codes 2-5
(readback: another driver on a line we drive; keep the trace, do not repeat), code 1 (watchdog), code 6
with off reason b3 (GNT# readback: pad 125 is not GNT#), or any USB / enumeration error (power cycle).

1. `load fpga/pciprobe/out/pciprobe.rbf` -> "Pad lists are within pciprobe's own", design e, HDL
   revision 1. `regs`: uptime counting. `pci-status`: control 00, PA3 0, FRAME#..STOP# and GNT# read 1.
   Abort: other design, control lines low.
2. `pci status` (a session with no bus cycle: alt 3 for 10 ms, alt 1, Trhfa, PA3 low and all six
   control lines (FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT#) high checked,
   layer on, op 6, off, alt 3). Expect "layer enabled", status word with fault 0, "At the end: control
   01, no fault", "PCI session ended". This is the first time GNT# is driven (high). Abort: begin
   refused (PA3 high in alt 1, a control line low), off reason b3.
3. `pci cfgrd 00000004 --trace /tmp/first.txt` (one configuration read with only pad 2 high: almost
   certainly not IDSEL) -> "master abort (no DEVSEL#)", end edge 5, data ffffffff, no fault. The trace:
   FRAME#/IRDY#/AD/C/BE# driven high-then-address for 5 clocks (4 stepping), FRAME# low one clock with
   C/BE# = a, IRDY# low, DEVSEL#/TRDY#/STOP# high throughout, everything released, IRDY# driven high
   one clock before release. Abort: any fault, any DEVSEL#/TRDY#/STOP# low (pad 2 would then be IDSEL:
   fine, but look at the trace first).
4. `pci-scan --trace /tmp/scan.vcd` -> exactly one pad answers (DEVSEL# edge 2, medium, per the data
   sheet's status), the others master-abort, no retries; its data has 10 one bits and the anchors read
   AD0 = 1, AD1 = AD15 = AD22 = AD23 = AD24 = 0 (0x581111C1). Abort: none or several answer, retries,
   any fault.
5. `pci-discover --out /tmp/admap-cfg.txt` (configuration reads + one BAR0 all-ones write) -> 6
   register-number pads, 3 (or 0) function pads, "AD2-7 ... " (unique), "BAR0 sizing: 4 KB", 15-19 of 32
   solved, exit 4 (expected). Abort: "discovery FAILED" (the chip differs from the data sheet model:
   keep the output, no guessing), any fault.
6. `pci-discover --mem --out /tmp/admap.txt --trace /tmp/disc.txt --trig fault,off` -> 28-32 solved,
   the AD9/AD10 echo line, the open bits (AD17/21, AD18/19) with GUESS lines. "does not fit, ignored"
   lines mean an OHCI register did not answer as the data sheet says (probably a link-core register
   without SCLK): note which. Abort: any fault (the trace then shows it), FAILED.
7. Put the solved (and guessed) lines into `fpga/common/marvin700_pins.qsf`, rebuild pciprobe with that
   order (pciprobe.qsf), lint, load; `pci-scan` must now return 581111c1 directly and `pci-discover
   --mem` must solve every non-guessed bit as identity. Then step 3 of section 9 (Command, OHCI reads
   in true order) with `pci` ops.

### First hardware results on the 500 (2026-12-17, pciprobe crc 6cdaf023, FireWire unplugged)

Every session ended clean (no fault, control 01 at the end, back to alt 3); the six control lines idle
high, pad 124 (FLAGD) 0. The first configuration read ever (`cfgrd 00000004`) returned 02900000
(Status 0290, Command 0) with DEVSEL# at edge 2 and TRDY# + STOP# together (disconnect with data):
a textbook trace. Then, over several sessions, the same addresses alternated between ok and **target
abort** (DEVSEL# at edge 2, then STOP# without TRDY#, AD not driven by the chip): e.g. 00000004 TA,
00000000 ok 581111c1, 80000004 ok, 80000008 ok 0c001061, 80000010 ok 00000000.

**Interpretation (fits every read):**

- **Address parity.** PAR is not driven. Every result fits "the FW3226 target-aborts when AD + C/BE#
  + PAR of the address phase has odd parity" (Command bit 6 is 0, so per PCI 2.2 it should ignore it;
  it does not), with PAR keeping the level the FW3226 last drove: after an ok read, parity(data) (C/BE#
  of the data phase 0000). Session E checked step by step: start PAR 0; 80000004 (even) ok, data
  02900000 -> PAR 1; 80000000 (odd) ok -> 581111c1 -> PAR 0; 00000000 ok; 80000008 ok (0c001061 -> 0);
  80000010 ok (0 -> 0); 00000004 (odd) TA. Sessions C/D the same. `tests/engine/test_pin_pci.c`
  replays these against the model. Bit 31 is not special: it only flips the parity.
- **IDSEL is not on an AD line we drive**: 00000000 (no AD pad high) is claimed. It is strapped or
  driven from elsewhere, so a type 0 configuration cycle is always selected; there is no IDSEL scan to
  do. The discovery now starts with that read and only scans when it master-aborts.
- **All 32 pads are AD lines** driven by the FW3226 in read data phases: each reads 0 in some ok read
  (581111c1 has 22 zeros), while an undriven pad reads 1. So 123 is not PRST# (high in alt 1) and not a
  directly driven IDSEL.
- **The AD order:** every ok read came back exactly as the data sheet value in pad order. With the
  address decoding (pads 2/3/4 select registers 04/08/10) that proves AD0-4, AD15, AD20, AD22-25 and
  leaves the rest consistent with the pad-order guess; the discovery solves the rest.
- **PAR has to be driven** for the dv image: memory cycles have fixed addresses (no filler bit), the
  FW3226 as a master checks our target's read data, and the floating-PAR trick depends on charge being
  held for milliseconds. The PAR pad is not known: 126 is the candidate (input in the vendor image).
  Check in a pciprobe trace: in the clock after a successful read's data phase, `p126` should equal the
  data's parity (581111c1 -> 0, 02900000 -> 1) and keep it. Driving it needs a new image with 126 in the
  allow-list, a review, and the lint.

**Host changes:** `pin_pci_par_cycle` (src/engine/pin_pci.c) predicts PAR and makes each configuration
address match it with a filler pad (AD15, else AD22/23/24), retries once with the other parity after a
target abort, and puts "setter" configuration reads before memory cycles. `pci-scan` (rewritten: no-pad
read, per-pad ok/TA/MA counts, `--repeat`, `--no-par`), `pci-discover` (IDSEL strapped or scanned) and
`pci --par` use it.

**Next read-only steps (no write, no memory cycle):**

1. `pci cfgrd 0 cfgrd 8000 cfgrd 0 cfgrd 4 cfgrd 8004 cfgrd 4 cfgrd 8004 cfgrd 0 cfgrd 8000 cfgrd 8 cfgrd 8008
   --trace /tmp/par.txt --post 500 --change`: raw, pad 15 (AD15, ignored by the decode) as the parity
   flip. The rule to check: an address phase is accepted iff parity(address) = PAR (C/BE# 1010 is even),
   and after an ok read PAR = parity(its data). So: exactly one of the first two is ok (PAR 0 after
   either); `0` ok; `4` TA; `8004` ok, with Status bit 11 (signaled target abort) now probably set:
   0a900000 (even: PAR 0) -> the next `4` TA again (with 02900000 it would be ok); `8004` ok; `0` ok;
   `8000` TA; `8` TA; `8008` ok 0c001061. Every line must follow from the one before it by the rule.
   In the trace, check p126 one clock after each ok read's data phase (= that data's parity if 126 is PAR).
2. `pci-scan --repeat 3 --trace /tmp/scan.txt --change`: "no pad" ok; pads 2-7 "another register",
   pads 8-10 master abort (function number) or IDs, the rest IDs; 0 target aborts left after the retries.
3. `pci-discover --out /tmp/admap-cfg.txt --trace /tmp/disc.txt --trig fault,off` (configuration reads
   plus the one BAR0 all-ones write the plan allows; `--mem` only after review).

### 12.x Hardware results, 2026-12-17 (500-USB, FireWire unplugged, pciprobe crc 6cdaf023)

- Every session ended clean: no fault, layer off, alt 3. Waveforms in the trace follow PCI 2.2 (DEVSEL#
  on edge 2 = medium decode, TRDY# + STOP# together = disconnect with data, AD turnaround correct).
- **FW3226 identity:** register 0 = 0x581111C1 (Agere FW322), 08 = 0x0C001061 (class 0C0010, revision
  0x61), 04 = 0x02900000 after reset, BAR0 = 0 before sizing.
- **IDSEL is strapped:** a type-0 read with no AD pad high is claimed. No IDSEL pad exists.
- **Address parity:** PAR is never driven by us, and the FW3226 target-aborts every address phase
  with odd parity (even with Command bit 6 off; Status then shows bits 15 and 11, 0x8A90). The PAR
  line holds the level the FW3226 last drove (the parity of its last read data; 0 after a target
  abort). Pad 126 stays 1 through odd-parity data, so **126 is not PAR**; PAR probably does not
  reach the FPGA at all (the vendor image never drives it either). The host predicts PAR and fixes
  config addresses with an ignored filler bit (AD15/22-24); memory cycles need setter reads.
  Raw test (11 reads) and `pci-scan --repeat 3` (93 cycles, 0 mispredictions) confirm the rule.
- **AD order:** the scan matches the pad-order guess exactly (pads 2-7 register bits, 8-10 function
  bits = master abort, 11-31 ignored). `pci-discover` (config only) proves 19 of 32 AD lines; the
  other 13 are pad-order guesses, consistent with every read so far.
- Open: `pci-discover --mem` (writes OHCI scratch registers, restores them; needs the owner's OK)
  to prove the rest; for the dv image, data parity on DMA reads from our target is ignored by the
  FW3226 while Parity Error Response is off, so not driving PAR is workable.

### pciprobe revision 2: PAR driven (2026-12-17)

The owner measured **FW3226 pin 46 (PCI_PAR) -> FPGA 129** (no pull-up on the board). 129 had been
taken for FX2 PA1/INT1# (inferred); PA1's FPGA pad is now unknown. 126 is not PAR (it stayed 1 through
odd-parity read data). Revision 2 (crc d5b536b6, seed 1, lint PASS with 129 in allow, pull-up and
tristate):

- `pci_master` drives PAR (even parity over AD + C/BE#, one clock behind): address phase A..A+1;
  writes A+1..D+1 with the data's parity; reads release it at A+1 (the target drives it one clock after
  its data). Its fault kill now also ends a delay (op 2). `pci_target` (dv image) drives PAR for its read
  data. `pci_core`: PAR readback is fault code 7.
- Simulation: `fw3226_model` checks address parity (target abort, like the chip) and write-data parity,
  drives PAR on its read data; `pci_check` checks PAR one clock behind AD/C/BE# plus contention and
  turnaround. Two mutations (inverted address parity; PAR not released on reads) are caught. All benches
  pass with 0 parity errors.
- Host: register 41 b6 = 1 (revision 2) turns the parity workaround off (`pin_pci_par_t.off`):
  `pci-scan`, `pci-discover` and `pci --par` then run every cycle exactly as asked (0 filler flips,
  retries, setter reads). Revision 1 is still handled as before.
- 2,025 LEs (70 %), 8 M4K, setup slack 12.7 ns, hold 0.82 ns.

**Commands for revision 2 (500, FireWire unplugged):**

1. `MarvinFpgaTool load fpga/pciprobe/out/pciprobe.rbf` (design e, HDL revision 2), `pci-status`: live
   b6 "image drives PAR 1", control 00.
2. `MarvinFpgaTool pci cfgrd 0 cfgrd 4 cfgrd 8 cfgrd c cfgrd 10 cfgrd 8000 cfgrd 8004 --trace /tmp/par2.txt
   --post 500 --change`: every read ok (581111c1, 0290xxxx, 0c001061, 00000000, 00000000, 581111c1,
   0290xxxx), no target abort, no fault. In the trace: PAR (p) driven one clock after each address phase,
   then released; the FW3226 drives PAR one clock after its data (= that data's parity).
3. `MarvinFpgaTool pci-scan --repeat 3 --trace /tmp/scan2.txt --change`: "PAR driven by the image", every
   pad ok or master abort, no target aborts, the `parity:` line all zeros (no handling).
4. `MarvinFpgaTool pci-discover --out /tmp/admap-cfg2.txt --trace /tmp/disc2.txt --trig fault,off`
   (configuration reads + the one BAR0 all-ones write): 0 filler flips / retries / setter reads in its
   summary line, the same 19-ish solved pads as with revision 1.
5. Only after that and a review: `pci-discover --mem` (writes, restored) for the remaining pads.

Abort on: any fault (code 7 = PAR readback: something else drives 129), a target abort (now a real
error, not parity), off reason b3.

### 12.y Revision 2 on hardware (2026-12-17, 500-USB, crc d5b536b6): PAR driven on pad 129

PAR = FW3226 pin 46 -> FPGA 129 (owner's measurement). With PAR driven, every config read is ok with
no target abort (raw: 00, 04, 08, 0c, 10, 8000, 8004). Trace: we drive PAR one clock after the address
phase (0 for address 0x00, 1 for 0x04) and release it; the FW3226 drives PAR one clock after its read
data (1 after 0x02900000, 0 after 0x581111C1 / 0x0C001061). `pci-scan --repeat 3`: 93 cycles, 0 target
aborts, no parity handling; `pci-discover` (config only): 90 cycles, BAR0 = 4 KB, 19 of 32 AD lines
proven (the rest still pad-order guesses), no fault.

### 12.z `pci-discover --mem` on hardware (2026-12-17, 500-USB, rev 2, owner-approved)

129 PCI cycles, no fault, no target abort, layer off and alt 3 at the end; touched registers restored
(and PRST# on the way to alt 3). **24 of 32 AD lines proven**; the pad-order guess fits the other 8,
which fall into two groups the chip cannot tell apart before link power: {AD13, AD17, AD21, AD29} on
pads {83, 104, 108, 121} and {AD14, AD18, AD19, AD31} on pads {84, 105, 106, 123}. AD9 confirmed by the
IR ContextMatch echo. BusOptions / ConfigROMhdr read ffffffff (link-core registers, need SCLK / LPS),
IntEvent read 4ffb033f (more settable bits than the model expects): both ignored by the solver.
Map: [fpga-re-data/pci-admap-500-2026-12-17.txt](fpga-re-data/pci-admap-500-2026-12-17.txt). The last 8
need a step with LPS on (PHY register reads), to be done in the dv image bring-up.

### 12.z2 The LPS stage (`pci-discover --lps`, host only, 2026-12-17)

Without SCLK the link-core registers read ffffffff and ignore writes (BusOptions, ConfigROMhdr on the
500), so `--mem` left {AD13, AD17, AD21, AD29} (pads 83, 104, 108, 121) and {AD14, AD18, AD19, AD31}
(pads 84, 105, 106, 123) open. The owner approved powering the link. `--lps` (implies `--mem`; runs
after the memory stage while Command = memory enable, before Command = 0):

| Step | Register (offset) | Write / read | Separates |
|---|---|---|---|
| 1 | HCControlSet (050) | write: the pads that may be AD19 (LPS). Refused when one of them may be AD16 (softReset) or AD17 (linkEnable); the others it can hit are harmless with the link disabled: postedWriteEnable (18), BIBimageValid (31), a reserved bit (14) | - |
| 2 | HCControl (050) | read (logged) | - |
| 3 | BusOptions (020) | read until not ffffffff (SCLK), at most 40 | - |
| 4 | ConfigROMhdr (018) | read; per byte lane 1..3: write 0, write ff in that lane only, read; write the old value | 13/14 (lane 1) from 17-21 (lane 2) from 29/31 (lane 3) |
| 5 | PhyControl (0EC) | per PHY register 1-5: write rdReg + address, read: rdDone 1 (bit 31), rdAddr (27:24), rdData (23:16) = 3F, E2, 40, 80/81 (PC2), Pwr_fail/Timeout open | 31 (rdDone) from 18/19; 29 = 0 |
| 6 | PhyControl (0EC) | PHY register 7 = 20 (page 1); registers 8-15 read: 01 00 00 60 1D 03 22 7x; register 7 = 00 | 17 from 21 (60, 03, 7x) |
| 7 | PhyControl (0EC) | only if AD18/19 are still open: PHY register 4 Pwr_class bit 2 set, read, old value back | 18 from 19 |
| 8 | HCControlClear (054) | write: the same pads (LPS, postedWriteEnable, BIBimageValid off) | - |

Never written: HCControl softReset/linkEnable, any context's ContextControl, LinkControl, NodeID, PHY
registers 1 (RHB, IBR, gap count) and 5, any port register. A FireWire cable stays unplugged. PRST# on
the way back to alt 3 resets everything else. Every check is soft (a value that does not fit is logged
and ignored). In the emulated chip (`test_pin_pci`: link core dead until LPS, PHY registers as in the
data sheet) the LPS stage solves all 32 pads in every run (200 random permutations, and the 500's case:
identity order, memory stage 26 of 32, LPS 32 of 32 in 172 cycles). Also widened: the IntEvent model
(bits 29, 18, 15 did not set on the 500: unknown now).

Command (500, FireWire unplugged, pciprobe revision 2 loaded):

`MarvinFpgaTool pci-discover --lps --out /tmp/admap-lps.txt --trace /tmp/lps.txt --trig fault,off`

Expect: the memory-stage lines as before, then "lps: HCControlSet with pads 800c4000" (pads 84, 105, 106,
123 in pad order: pad indices 14, 18, 19, 31), "lps: SCLK after n reads", no
"does not fit" for the PHY registers, "lps: LPS off; solved 32 of 32", the three verify lines, exit 0,
no fault. Abort on any fault or "lps: skipped".

### 12.z3 `pci-discover --lps` on hardware (2026-12-17, 500-USB, rev 2, owner-approved)

**All 32 AD lines proven; the map equals the pad-order assignment in `marvin700_pins.qsf`** (no
change needed). LPS set by HCControlSet with one pad (AD19, already solved by the memory stage),
HCControl read 0x00880000, SCLK at once (BusOptions 0x0000A002), PHY reads matched, LPS off at the end,
verify reads 00 = 581111C1, 08 = 0C001061, 34 = 00000044 (capabilities pointer). No fault, layer off,
alt 3. Still ignored: ConfigROMhdr byte lanes (ffffffff even with SCLK) and PHY page 1 registers 14/15
(8E230E00 / 8F610F00). The AD order is closed; the PCI pin map is complete except PERR#, SERR#, REQ#
(not used by the design).
