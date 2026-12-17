# Phase 1: the shared PCI layer (plan and simulation status)

Date: 2026-12-17. Part of [own-bitstreams-plan.md](own-bitstreams-plan.md) (phase 1). Board facts:
[fpga-own-design.md](fpga-own-design.md) 2.7/2.8; FX2 facts: [fx2-vendor-firmware.md](fx2-vendor-firmware.md)
section 5; packet and record framing: [stream-format.md](stream-format.md). Status: **HDL written and
simulated (`fpga/common/pci_*.v`, `fpga/sim/tb_pci.v`), no image, no hardware test yet.**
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
- `pciprobe` image (I2C tunnel window, lint list above) and later the dv top level.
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
