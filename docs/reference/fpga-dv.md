# The dv and dvout images

Our two FireWire images. Both drive the board's FW3226 (Agere FW322-family OHCI 1394 link + PHY) as a PCI
host: the FPGA is the PCI bus master for configuration and register cycles (a "tunnel" the host feeds entry
by entry), the arbiter, and the "host memory" the FW3226 does DMA into. The host runs the whole OHCI stack
([host-1394.md](host-1394.md)).

| Image | Design id, tag | HDL revision | Purpose | USB |
|---|---|---|---|---|
| `dv` | 1, `D` `V` | 9 | DV / HDV capture (isochronous receive, IR), deck control | alt 3, IN on EP2 + EP6 |
| `dvout` | 5, `D` `O` | 4 | DV / HDV playout + virtual deck (isochronous transmit, IT) | alt 2, OUT on EP2 + EP6 |

Both run at IFCLK = 30 MHz with PRST# released after the load (manifest entries `dv` and `dvout`;
loading, manifest and build: [fpga-images.md](fpga-images.md)). The packet and record format and the common
registers 00-1f are in [stream-format.md](stream-format.md); the board wiring in
[../board-schematic.md](../board-schematic.md).

## Files

| Path | What |
|---|---|
| `fpga/common/pci_core.v`, `pci_master.v`, `pci_arb.v`, `pci_target.v` | the shared PCI layer (tunnel master, arbiter, target) |
| `fpga/dv/dv.v` | top level: pads, the synthesized IR descriptors |
| `fpga/dv/dv_core.v` | shared by dv and dvout: entry port, queue, feeder, the event FIFO (replies, events, notices), registers, extension ports |
| `fpga/dv/dv_ir.v` | the IR parser (region-3 writes -> records on stream type 1) |
| `fpga/dv/dv_trace.v` | optional PCI trace (`build.sh dbg`; does not fit next to the IR path) |
| `fpga/dvout/dvout.v`, `dvout_it.v` | dvout top level; the IT engine (OUT reader, ring, descriptors, block table) |
| `fpga/common/rec_fifo5k.v` | the 5 KB IR record FIFO (dv) |
| `fpga/sim/tb_dv.v`, `tb_dv_ir.v`, `tb_dvout.v`, `tb_rec_fifo5k.v`, `tb_pci.v`, `ev_drain.vh`, `pci_model.v` | benches; `ev_drain.vh` is the host side of the event drain; `pci_model.v` holds the FW3226 model (`fw3226_model`: target, master, IR and IT DMA) and the contention checker `pci_check` |
| `fpga/sim/run_dv.sh`, `run_dvout.sh`, `check_dv_ir.py`, `check_dvout.py`, `dvout_gen.c` | runners and checkers |

Host side: `src/core/p1394_transport_tunnel.{c,h}`, `src/engine/marvin_pci.h` (entry / reply codes),
`marvin_dvrec` (IR records), `marvin_itrec` (IT records and a C model of the IT engine), `marvin_dvlink`, `marvin_dvout`.

## What the dv image does

- **Alt 3 only.** IN data on EP2 + EP6 quad AUTOIN through the common packetizer `pkt_in`; PRST# is released
  by our firmware. SLOE / SLRD held 0, FD driven only while streams run; PKTEND pulses once per endpoint
  after idle ([zero-length packet](#zero-length-packet-after-idle)).
- **Commands over I2C only** (slave 0xf0; the FX2 forwards EP1 OUT): tunnel entries go into a command
  queue in M4K; the feeder hands them to `pci_core` one at a time.
- **Replies, DMA-write events and notices** go into one 512-byte event FIFO that the host reads over I2C
  ([event drain](#event-drain-over-i2c)). It is always on: it needs neither the streams nor PA3.
- **IR data** is the only USB stream (stream type 1, "1394 isochronous"): see
  [Isochronous receive](#isochronous-receive).
- **GNT# is parked on the FW3226 only when the host sets control b1**; the target answers only with b2.

## Tunnel entries and replies

An entry is 12 bytes; the host writes it over I2C ([Host interface](#host-interface)).

| Byte | Field |
|---|---|
| 0 | op: 1 PCI cycle, 2 delay (data = IFCLK cycles), 3 control write, 4 local RAM write, 5 local RAM read, 6 status read |
| 1 | b7:4 byte enables (active high), b3:0 PCI command (C/BE# in the address phase: 6 memory read, 7 memory write, a config read, b config write) |
| 2 | tag (echoed in the reply) |
| 3 | flags: b0 no auto-retry; b7:4 extra address-stepping clocks (configuration cycles) |
| 4-7 | address, u32 LE (ops 4/5: byte offset in the target RAM) |
| 8-11 | data, u32 LE |

Records in the event FIFO, in entry / bus order:

| Record | Payload |
|---|---|
| 1 reply (8 bytes) | tag, status, retries (saturating), lat (b2:0 DEVSEL# edge after the address phase: 1 fast, 2 medium, 3 slow, 4 later, 0 none; b7:3 edges to TRDY#/STOP#), data u32 LE (reads; ffffffff on master abort) |
| 2 event (9 bytes) | one FW3226 DMA write quadlet: address u32 LE, byte enables, data u32 LE |
| 3 event+ (4 bytes) | data u32 LE; address = previous event + 4, byte enables f |
| 4 notice (6 bytes) | kind, arg, u32 uptime (live, not latched: a carry may fall between the bytes). Kind 1 = INTA# changed, arg = new level; kind 2 = fault, arg = off reasons b7:4 + fault code b3:0 (only with 55 b1 fault / b2 INTA#). **Kind 3 = records were dropped here** ([FIFO full](#event-fifo-full)) |

Reply status: 0 ok, 1 master abort, 2 target abort, 3 retry limit, 4 watchdog / switched off, 5 refused
(layer off or faulted), 6 bad op, **7 no grant** (the bus was not granted within `GNT_CLKS` = 65535
clocks, 2.2 ms; nothing was driven, no fault: the host repeats the entry).

**After a loss** (notice kind 3, or an I2C read that failed after it had popped bytes) the next event may be a type 3
record whose base the host never saw: the host drops type 3 records until the next type 2.

**Control register** (op 3 data): b0 layer enabled, b1 GNT# parked on the FW3226, b2 target enabled, b3
clear the fault (pulse), b4 readback check off (debug). Reset 0. **Status word** (op 6, also registers
3c-3f): b3:0 fault code, b4 fault, b6:5 arbiter state, b7 target busy, then 8-bit target Retry / write / read
counts. Fault codes: 1 watchdog, 2 AD, 3 C/BE#, 4 FRAME#/IRDY#, 5 TRDY#/DEVSEL#/STOP# readback, 6 switched
off, 7 PAR readback.

## Host interface

| Item | Behaviour |
|---|---|
| Entry port 24-2f | the 12 bytes written there form one queue entry; a 13th byte (30, "go") is accepted and ignored. One 13-byte write = one entry; 12 bytes + a separate go write = one entry too. There is no staging copy, so nothing can be queued twice |
| Queue port a0-ff (write) | up to 8 entries (96 bytes) per I2C write; an I2C transaction that ends inside an entry drops it (counted in 8e). Our FX2 firmware takes at most 61 bytes per I2C write (5 entries) |
| 30 / 31 | 30 = entries handed to the core, 31 = replies (8 bit each). A flush (write 56) never counts, so 30 = 31 whenever nothing is queued or running: the host's "started exactly once" check |
| Queue | 32 slots of 16 bytes in one M4K (register 94 = 32) |
| Replies | in the event FIFO, in entry order, whatever the streams and PA3 do. The host waits for them by reading the drain, so nothing it has not read can block it |
| Entries at once | at most 5 per I2C write, and their replies read before the next write: the FIFO keeps 64 bytes free for replies ([FIFO full](#event-fifo-full)) |
| BAR0 | the host's choice, outside the target's 256 KB window (0x0200_0000). A config write that puts BAR0 inside the window is flagged (41 b7, until the next BAR0 write), not refused |
| Region 1 RAM | 512 bytes (128 quadlets); op 4 / 5 address = byte offset |

## Registers

dv image part (00-1f: [stream-format.md](stream-format.md)). Register 09 = A5 (common) restarts the image's
power-on reset with the bitstream kept (HDL revision 6).

| Reg | R/W | Meaning |
|---|---|---|
| 20-23 | R | `D`, `V`, HDL revision (also 03), build options: b7 trace, b6 test source, b2:0 extension streams (1) |
| 24-2f | W | entry port (reads 0) |
| 30 | W/R | W: ignored (the old "go"). R: entries handed to the core |
| 31 | R | replies (entries completed) |
| 32 | R | b0 busy (queue not empty or an entry running), b1 the last entry was dropped (queue full), b2 queue not empty |
| 3b | W/R | W any: switch the layer off. R: why (sticky since enable): b0 interlock, b1 keep-alive, b2 host, b3 GNT# readback |
| 3c-3f | R | status word LE (live) |
| 40 | R | control (op 3) |
| 41 | R | b0 interlock blocking, b1 fault, b2 GNT# driven, b3 INTA# live (pad 126; 1 = not asserted), b5 keep-alive expired, b6 drives PAR (1), b7 BAR0 inside the target window |
| 42 | R | live pins: FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT# (b5:0), sampled each clock |
| 33-3a, 43-47, 54, 90-93 | R | 0 (replies come through the event FIFO; no AD / C/BE# samples, no PAR test, no INTA# edge counter) |
| 48-53, 58-8d | | the PCI trace (only `build.sh dbg`) |
| 55 | RW | b0 reads 0, b1 fault notices, b2 INTA# notices, b3 no zero-length packet after idle (0 = ZLP on) |
| 56 | W/R | W any: flush the queue. R: entries waiting |
| 57 | W/R | W any: clear 57 and 8e. R: entries dropped (queue full, saturating) |
| 8e | R | partial entries dropped (saturating) |
| 8f | R | b0 INTA# (debounced 8 clocks), b1 streams running, b2 interlock blocking |
| 94 | R | queue capacity in entries (32) |
| 98-9c | | IR registers ([IR registers](#ir-registers)) |
| 9d-9f, a0-ff | R | the [event drain](#event-drain-over-i2c) |
| a0-ff | W | queue port |

Uptime (15-17) is read live. Registers 0e-0f / 12-13 (packets / drops, u16 only), 18-1b (no EP6 counter)
and 07/08 (no test source) follow `regs_common`'s reduced form (its `LEAN` parameter 3; the analog images use
the full form).

## Event drain over I2C

Both images put their records (types 1-4) into one FIFO (`dv_core.v`: 512 bytes, 1 M4K) that the
host reads over I2C:

| Reg | R | Meaning |
|---|---|---|
| 9d | R | committed bytes waiting, saturated at 255 |
| 9e-9f | R | bytes popped so far, u16 LE (a gap = loss: the host calls `p1394_tunnel_stream_loss`) |
| a0-ff | R | pop: each byte read is the next record byte; 0x00 (pad) when nothing is committed. Writes stay the queue port |

One I2C read from 9d of 3 + n bytes (n <= 57; the host's I2C access takes 60 bytes) gets the fill level, the
pop count before the read and n record bytes. Records are committed whole, so pad bytes never split a record.
The I2C slave loads a byte only after the master acknowledged the previous one, so a read pops exactly what it
returns. Only a reset empties the FIFO. Host side: [host-1394.md](host-1394.md#event-records-and-stream-loss).

**Why not on the USB stream (dv until revision 8):** the FX2's two IN endpoints now carry the IR data alone, commands do
not depend on it, and the logic of a second stream and of the reply copy (registers 33-3a) paid for the 5 KB IR FIFO.

### Event FIFO full

- An event or a notice is only written while 64 bytes stay free behind it: room for the replies of 6 entries.
- **No isochronous DMA** (dv: 98 b0 = 0; dvout: 60 b0 = 0): an event waits, the target answers Retry, nothing is lost.
- **While isochronous DMA runs** an event that does not fit is dropped, counted in 10-13, and one notice of kind 3 follows as
  soon as there is room again, before any other event. Reason: whether the FW3226 gets on with its isochronous DMA while one
  of its other writes is Retried is not known; its model in the bench does not, and lost 45 DV packets in 12.5 ms. So a host
  that does not read costs async events, never video.
- A dropped notice (INTA#, fault) is counted and marked the same way; the host then reads IntEvent.

## Master: the transaction tunnel

`pci_master.v`: one single-data-phase cycle per entry (FRAME# for the address clock only, IRDY# from the
first data clock, no bursts, no fast back-to-back). One pre-drive clock after the grant, plus `flags[7:4]`
address-stepping clocks for configuration cycles (PCI 2.2 3.6.3 allows stepping; default 4).

- TRDY# = ok. STOP# without TRDY# = retry, repeated automatically (up to 255, the bus released for 16
  clocks between tries): a delayed transaction must be repeated within the 2^15-clock discard timer, which
  a host round trip could miss.
- No DEVSEL# by the 5th edge = master abort. DEVSEL# with neither TRDY# nor STOP# for 255 edges
  (`WD_CLKS`) = watchdog: the master lets go and the layer faults.
- PAR is driven (pad 129): even parity over AD + C/BE#, one clock behind: the address phase; write data;
  released on reads (the target drives it one clock after its data).
- The host does configuration and all OHCI access; there is no init sequencer in the image.
- A fault kill also ends a running delay (op 2).

## Arbiter and GNT parking

REQ# is not wired, so the FW3226 can master only while its GNT# is asserted. Once the host sets control b1,
**GNT# is parked on the FW3226 whenever the tunnel is idle**; the FPGA takes the bus only for a tunnel entry
(a few µs). Parking also means the FW3226 drives AD / C/BE# on an idle bus, as PCI wants (unparked, AD and
C/BE# float at the last driven value). Taking the bus back: GNT# high, then the bus idle at `IDLE_MIN` = 4
consecutive edges with GNT# already high on the pin; our first drive is a clock after that. Reset state:
GNT# never asserted (control b1 = 0). After enable, 16 idle edges are required before anything is driven.
`pci_arb`'s `gnt_n` powers up 0, but GNT# is driven only while enabled.

## Target host memory

`pci_target.v` claims Memory Read / Write / Read Multiple / Read Line / Write-and-Invalidate with
addr[31:18] = `TGT_BASE`[31:18] (0x0100_0000; the compare is made at the address phase into one bit), medium
DEVSEL#, only while GNT# is parked and the target is enabled. Regions by addr[17:16]:

| Region | Reads | Writes |
|---|---|---|
| 0 synthesized | dv: the IR descriptors (offsets 0x000-0x0ff, the rest 0); dvout: the IT descriptor blocks (0x1000+) | dv: forwarded as events, except the IR descriptors' status writebacks below 0x100 (swallowed unless 98 b1); dvout: IT status writebacks (0x1000+) to the IT engine |
| 1 RAM | one M4K, 128 quadlets (config ROM, AT and AR descriptors, AT payloads), filled by ops 4/5 | stored **and** forwarded |
| 2 write-through | 0 | forwarded (self-ID buffer, AR buffers, raw IR) |
| 3 | dv: 0; dvout: the IT packet ring | dv: the IR sink (to `dv_ir`); dvout: forwarded as events (not expected) |

**Every data phase is the last** (TRDY# + STOP#, disconnect with data): bursts become single-quadlet
transactions, so the event path needs one quadlet slot and no burst FIFO. A write is accepted only when its
slot is free, else Retry: nothing is dropped; back-pressure reaches the FW3226. Events (regions 0-2) and IR
data have separate slots and accept conditions, so neither ever waits for the other (the FW3226 may retry
one transaction forever: a shared slot could deadlock). Reads take one wait state; PAR follows read data by
one clock. One quadlet costs ~6 PCI clocks (~20 MB/s of capacity against 3.6 MB/s of DV), so no burst path
is needed.

## Bus safety

- **Nothing is driven until observed idle**: with control 0 only GNT# (high) is driven; after enable, 16 idle
  edges first.
- **Turnaround**: AD released the clock after the address phase on reads; the target drives AD from the
  clock after that; s/t/s lines (FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#) are driven high one clock before
  release; the arbiter guarantees a dead clock between owners.
- **Readback check**: every pin we drove during the last clock must read what we drove. A mismatch (another
  driver, codes 2-5, 7) or the master watchdog (1) sets a sticky fault: every output enable off at the next
  edge, GNT# high, ops refused until the host clears it.
- **Switch-off by the PCI rules** (fault code 6; reasons in 3b): FX2 PA3 (the interlock), the keep-alive, the
  host (write 3b) and the GNT# readback switch the layer off softly. A master cycle that has reached its
  address phase runs to its normal end (TRDY#/STOP#, master abort or the watchdog), IRDY# is driven high one
  clock, then released; the reply is the real result. Before the address phase it lets go at once. The
  target makes no new claim; a claimed cycle finishes, or after 15 clocks DEVSEL#/TRDY#/STOP# are driven high
  for a clock and released. GNT# is driven high for one clock before release. Readback faults still release
  everything at the next edge. (Simulated and measured: PA3 in a target cycle releases every pad 11 clocks
  after PA3 on a normal end, 20 on a forced one; readback faults within 2 clocks.)
- **Keep-alive**: no I2C access to 0xf0 for 1.96-2.24 s (counted in uptime ticks) while the layer is on
  switches it off (reason b1). The host reads a register at least every 500 ms
  ([host-1394.md](host-1394.md#keep-alive)).
- **Interlock** (`ILOCK` = 1): streams and the PCI layer only while FX2 PA3 is low. The same signal switches
  the layer off, because an alt change may pulse PRST#. Every tool open raises PA3.
- **Cold alt 0**: no FD and no SLWR unless streams run, and streams never run while the interlock blocks.
- **IFCLK = 30 MHz, always.** IFCLK is also the FW3226's PCI clock (one FX2 net; the FW322 data sheets rate
  PCI_PCLK at 33 MHz max). The images' Fmax (38-45 MHz) would not close at 48 MHz either.
- **Simulation checker** (`pci_check` in `pci_model.v`): per edge, two agents enabling one signal group, an
  owner change without an idle clock, an s/t/s line released while asserted, X/Z on control lines, on AD /
  C/BE# in an address phase, on C/BE# with IRDY# asserted, on AD at a transfer, PAR one clock behind.
  Mutations (arbiter without the idle wait, target driving AD in the turnaround clock, master releasing IRDY#
  without driving it high, `SOFT_OFF = 0`, inverted address parity, PAR not released on reads) are each caught.
- **Driven pads** (lint allow-list, `fpga/dv/pads.sh`): FD 144/1-7, 127 SLRD, 128 SLWR, 130 PKTEND, 131/132
  FIFOADR, 133 SLOE, 143 SDA (open drain); PCI: the 32 AD pads, C/BE# 75/91/94/111, FRAME# 100, IRDY# 99,
  TRDY# 98, DEVSEL# 97, STOP# 96, GNT# 125, PAR 129. Weak pull-ups on 96-100, 125, 129. **Never driven**:
  124 (FX2 PA7/FLAGD), 126 (FW3226 INTA#), 134 (PA3), 92 (the PCI clock branch). dvout: the same minus FD.
  Drive strengths: the drive table in [fpga-images.md](fpga-images.md) (PCI 24 mA fast, FX2 strobes 24 mA
  slow, SDA 4 mA slow). PRST# is FX2 PD2, not an FPGA pad.

## PCI pins and the FW3226

Measured on the 500-USB (2026-12-17) and used by every image since:

- **AD order = pad order** of `fpga/common/marvin700_pins.qsf`: all 32 AD lines proven (configuration reads,
  OHCI register signatures, and PHY register reads with the link powered); PCI pin map complete except
  PERR#, SERR#, REQ# (not wired / not used).
- **IDSEL is strapped**: a type-0 configuration read with no AD pad high is claimed. The configuration
  address is the register number (`cfg_base` 0).
- **PAR = FW3226 pin 46 -> FPGA pad 129** (no board pull-up). Without PAR driven, the FW3226 target-aborts
  every address phase with odd parity even with Command bit 6 (parity response) off; with PAR driven every
  cycle is accepted.
- **INTA# = FW3226 pin 6 -> FPGA pad 126** (open drain, pulled up on the board; the image has no pull-up).
- **Configuration space** (whole 00-fc read): 00 581111c1 (Agere FW322), 04 02900000 after reset, 08 0c001061
  (class 0c0010, revision 61), 10 BAR0 (4 KB: sizing reads fffff000), 2c 581111c1 (subsystem), 34 44
  (capability pointer), 3c 180c0100, 44 7e020001 (power management), **70/74 and mirrors 80/84 = the GUID**
  (write-once per power-up; [host-1394.md](host-1394.md#guid)), the rest 0. Latency timer (0d): writable bits
  f8; the host sets it to 0.
- OHCI Version reads 00010000 (OHCI 1.0, GUID_ROM 0); BusID 31333934 ("1394").
- **IntMask and IntEvent are undefined after a hardware reset**: the host clears IntMask right after BAR0 /
  Command.
- DEVSEL# timing: medium (edge 2); config reads disconnect with data (TRDY# + STOP#).

## INTA# interrupts

The FW3226's INTA# reaches pad 126 (measured 2026-12-20: with IntMask = masterIntEnable | busReset a bus reset
pulled it low, IntEventClear released it; level-sensitive: further resets while low made no new edge;
IntEventSet with masterIntEnable off left it high). Both images (dv revision 7, dvout 3) have the monitor:

- 2-FF synchronizer, 8-clock debounce; 41 b3 = the synchronized live level, 8f b0 = the debounced one;
  notice kind 1 on every debounced change while 55 b2 is set. No falling-edge counter (92-93 read 0).
- The host sets IntMask at the end of link init to the events that have no DMA write of their own
  (unrecoverableError, cycleTooLong, postedWriteErr, regAccessFail) plus masterIntEnable; bus resets,
  self-IDs, AR packets and AT completion keep arriving as DMA writes and are never masked in, so a bus
  reset does not hold INTA# low. Host handling: [host-1394.md](host-1394.md#interrupt-handling).
- On dvout the notices come through the I2C event drain like every record.

## Isochronous receive

```
1394 -> FW3226 IR FIFO (4 KB) -> IR DMA, buffer-fill + isochHeader -> PCI writes to region 3
     -> pci_target (single-quadlet disconnect; Retry while dv_ir's holding register is full)
     -> dv_ir (header / CIP / payload / trailer, checks, byte serializer)
     -> rec_fifo5k (stream type 1, 5 KB = 10 M4K) -> pkt_in (512-byte packets, EP2/EP6) -> FX2 -> host
```

Decisions: buffer-fill + isochHeader mode (one context, packets written in order); **back-pressure by PCI
Retry, never by dropping in the FPGA** (the FW3226's own 4 KB IR FIFO becomes extra buffer, so loss happens
only in the FW3226 and shows as a DBC break, or in the packetizer's whole-record drop, counted); strip the
OHCI header / trailer and empty packets; check DBC and the static CIP fields in the FPGA and send the full CIP
only on a change or a break. Async traffic (AV/C, deck control) goes over I2C, so an iso backlog never
blocks it.

### IR descriptors

16 INPUT_MORE descriptors synthesized in region 0 at offsets 0x000-0x0ff (descriptor k at 16 k):

| Quadlet | Value | Meaning |
|---|---|---|
| 0 | `0x280c1000` | cmd 2 (INPUT_MORE), s = 1, i = 0, b = 3 (branch always), reqCount 4096 |
| 1 | `TGT_BASE + 0x30000 + k * 0x1000` | dataAddress in region 3 (raw mode: region 2 + 0xF000) |
| 2 | `TGT_BASE + 16 ((k + 1) mod 16) \| 1` | branchAddress, Z = 1: a ring of 16 |
| 3 | `0x00001000` | xferStatus 0, resCount 4096: always "empty" |

The ring never ends and never needs re-arming. The image only needs the writes in order, not their
addresses. The host programs `CommandPtr = TGT_BASE | 1`.

### What the FW3226 writes

Measured (2026-12-18, raw mode, PAL from a virtual deck), as OHCI 1.1 describes buffer-fill + isochHeader:

- per packet: the **isochronous header** quadlet (dataLength 31:16, tag 15:14, channel 13:8, tcode 7:4 =
  0xA, sy 3:0; e.g. `01e87fa0` = 488 bytes, tag 1, channel 63), the **payload** (quadlet-padded, **in wire
  order: AD[7:0] = the first byte on the wire** with noByteSwapData = 0), the **trailer** (xferStatus 31:16 =
  ContextControl 15:0 with run, timeStamp 15:0), then the descriptor status writeback (swallowed).
- every packet's event code is 0x11 (ack_complete; ContextControl c0008411 while running).
- **it re-reads the descriptor for every packet**, so every packet starts at buffer offset 0 (harmless).
- an IR context fetches its descriptor only when a packet for it arrives.
- **IR FIFO overflow** (the host not reading for several ms): the FW3226 cuts the packet in progress, fills
  the rest of its payload and its trailer with an xferStatus-like quadlet `0014xxxx` (run clear + time
  stamp), then drops packets whole; the context does not go dead.

### IR records

One record per non-empty packet; the 2-byte record header (type + 12-bit length) is the
per-packet tag.

| Type | Payload | When |
|---|---|---|
| 1 compact | the data blocks (dataLength - 8 bytes) | the CIP is as expected: same static fields (EOH/SID, DBS, FN, QPC, SPH, FMT, FDF), DBC = previous DBC + its data blocks |
| 2 full | the 8 CIP bytes (wire order) + the data blocks | the first record after the parser is enabled; a static-field change (DV <-> HDV, 50/60); a DBC break; after a resync |
| 3 full, previous bad | as 2 | as 2, and the previous recorded packet is damaged (its trailer was bad or its event code was not ack_complete): the host drops that packet's blocks |

Not sent: the OHCI header and trailer, SYT (a full CIP carries it), packets with dataLength 8 (CIP only) or 0.
The host keeps the last full CIP and adds each record's blocks to its DBC (blocks = bytes / (4 DBS); DBS 0 =
256). DBC check in the FPGA: blocks counted while the payload streams in (a down-counter loaded with DBS);
DV (DBS 120) +1 per non-empty packet, HDV (DBS 6, FN 3, SPH 1) +8 per 192-byte source packet. Empty packets
carry the DBC of the next data block, so skipping them never looks like a break. HDV keeps the SPH time
stamps (192-byte source packets; the host strips them).

USB loss: the image does not know what the host lost, so after a lost USB packet the host's DBC is unknown
until the next full CIP. DV frames are assembled by their DIF block IDs and HDV TS packets carry continuity
counters, so this costs nothing.

### IR parser and resync

A header must have tcode 0xA and dataLength 0 or 8-4087; a trailer must read "run, not dead" (b31:29 = 100,
b27 = 0). A bad header or a bad trailer (an FW3226 FIFO overflow) makes the parser **hunt**: it discards
quadlets until one is a header of the stream (tcode 0xA, the tag + channel of the last good header, dataLength
8-4087; the trailer slot is checked for such a header too, for a packet cut without trailer) and parses on
from it. The packet just recorded is flagged (next record type 3, full), 99 b0 is set while hunting, 9b
counts the events. No host restart is needed (HDL revision 4; before, the parser stayed desynced until the
host restarted it, which cost ~0.9 s of tape per overflow on hardware).

Host order: the parser is started (98 = 0 then 1) before the context and stopped after it.

### IR registers

| Reg | R/W | Meaning |
|---|---|---|
| 98 | RW | b0 parser on (0: region-3 writes taken and discarded, parser reset), b1 forward the descriptor writebacks as events (debug), b2 raw (bring-up: the descriptors point at region 2 + 0xF000, so the FW3226's unparsed writes come back as events, in order; parser off. The event drain is far slower than DV: only the first packets come through, then the FW3226 overflows) |
| 99 | R | b0 hunting (desync), b1 inside a packet, b2 the next record is full (the reset state reads 04) |
| 9a | R | packets seen (headers, empty ones included), u8 |
| 9b | R | desync events (bad headers and trailers: FW3226 IR FIFO overflows), u8 |
| 9c | R | back-pressure (HDL revision 8): the longest run of the holding register staying full (every region-3 write answered Retry, the FW3226's IR FIFO filling at the stream's rate) since the last read of 9c, in ticks of uptime bit 9 (1024 IFCLK = 34 us), 6 bits saturating at 63 (2.1 ms; read as u8), cleared by the read. ~33 ticks = the FW3226's 4 KB full; [device-buffers.md](device-buffers.md) |

### Buffering and back-pressure

| Stage | Size | At DV 3.6 MB/s |
|---|---|---|
| FX2 EP2 + EP6 quad buffers | 4 KB | ~1.1 ms |
| dv_ir holding register + IR record FIFO | 4 bytes + 5 KB | ~1.4 ms |
| FW3226 IR FIFO | 4 KB (part of it its working set) | ~1.1 ms |

Every packet header carries the stream FIFO's fill quartile (byte 0 b3:2, revision 8) and register 9c the
longest Retry run, the two halves of the core's "device buffer" figure ([device-buffers.md](device-buffers.md)).
A record opens only when the FIFO has room for all of it; until then the target answers Retry to every
region-3 write and the FW3226's FIFO fills. While Retrying, the FW3226 releases the bus between attempts, so
tunnel entries and AR events still get through. Simulated: FX2 full after 1.06 ms of host stall, the image's
FIFO after 2.37 ms, the first packet lost in the FW3226 after 3.50 ms (4 KB FIFO, revision 8: 3.26 ms); afterwards a full CIP with the DBC
break, nothing misaligned. On hardware 1 ms read pauses were lossless and 5 / 20 ms pauses mostly lossless
(more slack than simulated) with 1-2 overflows per run. A host that reads nothing for T ms loses DV when T
exceeds what it has queued plus ~3.5 ms; the core keeps ~500 ms of reads queued.

### IR overhead

DV steady state: 2 bytes of record header per 480 data bytes = 0.42 %, 2.83 % with the 512-byte USB packets
(12 bytes of header + CRC each); empty packets cost nothing (the vendor design: ~15 % plus the empty packets).
HDV: 1.04 % (one source packet per cycle) / 0.52 % (two) plus 2.34 %. Measured on hardware: 0.417 % / 2.827 %.
DV uses 3.70 MB/s of the alt-3 stream.

## Zero-length packet after idle

The host reads DV in 4 KiB transfers without the last records of a stream that stops waiting in a half-filled read. Packets are fixed 512 bytes with the CRC at the end, so a short data packet is
not allowed; instead the image ends the host's transfer with a **zero-length IN packet** once the streams
are idle (`pkt_in.v` parameters `ZLP` and `FLUSH_TICK`, 1 in dv only; HDL revision 5).

- Time base: uptime bit 13 (`TICK_TB`), rising edges every 16384 IFCLK = 0.55 ms.
- Pad flush: a stream with committed data and no packet is padded after the 2nd tick edge (0.55-1.1 ms).
- ZLP: once no packet has started for two tick edges, no stream is ready, and an endpoint got a data packet
  since its last ZLP, PKTEND (pad 130) is pulsed for one IFCLK with FIFOADR on that endpoint and its full flag
  clear; then FIFOADR switches (8 IFCLK settle) and the other endpoint gets its ZLP. One per endpoint per idle
  period; none on an idle link. The last record of a stream reaches the host within ~2.2 ms.
- **Both endpoints**: the host keeps reads queued on EP 0x82 and EP 0x86 and the packetizer alternates, so
  either can hold a partly filled read.
- FX2 timing (CY7C68013A data sheet): PKTEND through the same IOE register stage as SLWR, setup tSPE 14.6 ns
  (dv.sdc output delay; slack +10.28 ns), hold 0; FIFOADR stable SETTLE cycles around the pulse. PKTEND is
  never in the cycle of an SLWR and comes at least 0.55 ms after the last one, so AUTOIN has committed every
  full packet: the pulse can only make a zero-length packet, never a short one.
- The FX2 sends a ZLP for PKTEND on an empty buffer only with EPxFIFOCFG.ZEROLENIN: our firmware writes 0x4C
  (INFM1 | AUTOIN | ZEROLENIN) in alt 3 since 0.6 and advertises `FX2FW_FEAT_ZEROLENIN`; without it the core
  clamps DV reads to 512 B ([fx2-firmware.md](fx2-firmware.md), [core-runtime.md](core-runtime.md)).
- **Not only at idle**: a trickle stream below ~0.9 MB/s can get ZLPs
  between its padded packets. Harmless: a ZLP carries nothing and only ends the host's read early. While DV /
  HDV flows (a packet every ~0.14 ms) no ZLP is sent.
- With a stream ready and both endpoints full, FIFOADR toggles until one has room; harmless (no SLWR or
  PKTEND on it).
- Register 55 b3 = 1: no ZLP. dvout has no IN stream: PKTEND constant 0.

## The dvout image

### Why a separate image

The IT engine and its 5 KB ring do not fit next to dv's IR path and FIFO, so playout is its own image: dv's PCI layer (tunnel, parked arbiter,
target, events) + an IT engine. dv stays capture-only; the core loads the image for the mode (capture <->
playout). **Alt 2: EP2 + EP6 quad OUT (4 KB), no IN endpoint**: alt 2 is the only alt with 4 KB of OUT
buffer. FD is never driven (input; SLWR and PKTEND held low). Events, replies and notices go out over I2C
([event drain](#event-drain-over-i2c)); a playout's event traffic is a few KB/s at most. No firmware change
was needed.

### dvout data path

```
host file -> pout_cip (DV 61883-2 / HDV 61883-4 packets: CIP, DBC, SYT/SPH, empty packets, one per cycle)
          -> marvin_itrec (OUT records, chunks alternating EP 0x02 / 0x06) -> USB bulk OUT -> FX2 (4 KB, AUTOOUT)
          -> fx2_out_rd -> rec_out (magic / seq check) -> dvout_it writer -> packet ring (M4K, 5 KB)
FW3226 IT DMA (one context, one packet per bus cycle):
          reads descriptor block k (region 0, synthesized from the ring's next packet)
          reads the packet (region 3: the ring) -> its IT FIFO -> 1394 at the cycle
          writes the status of block k (region 0) -> dvout_it frees the packet's ring space
```

The writer takes a record only when the ring has room for it; until then the reader stops, the FX2 OUT
buffers stay full and the FX2 NAKs the host: nothing is dropped. The FW3226 sends one packet per cycle, so
the ring drains at the stream rate and back-pressure paces the host.

### OUT records

`rec_out.v` framing (as aplay): alt 2, whole 512-byte packets, chunks of C packets (C = reg 61 + 1, default
32 = 16 KB) alternating EP 0x02 / 0x06, starting with EP 0x02 after an IT reset (60 b5 = EP2 only). Records
span packets freely; pad records fill a chunk.

```
byte 0     0xA5 (magic)
byte 1     flags (tag 1: the DBC an empty packet right after this one carries; else 0)
byte 2     seq8: 0 for the first record after an IT reset, then +1 per record
bytes 3-4  u16 LE: b11:0 payload length, b15:12 tag
payload
```

| Tag | Record | Payload |
|---|---|---|
| 0 | pad | ignored |
| 1 | iso packet (one bus cycle) | the packet as on the wire: CIP (8 bytes) + data, a multiple of 4, 0..1024 bytes (DV 488, HDV 8 + 192 n, empty 8). Flags = the next DBC |
| 2 | underrun template | 8 bytes: the CIP of an empty packet of the current format; sent once after each IT reset before the first packet, and again at a format switch |
| 3-15 | reserved | read and discarded |

A wrong magic, seq8 or packet length sets a sticky framing error (64 b1, code b3:2: 1 magic, 2 sequence, 3
bad length); everything is then discarded until the IT reset. Overhead: 5 bytes per 488-byte DV packet
(1.0 %). Bulk OUT is CRC-protected by USB, so OUT packets carry no header or CRC.

### IT descriptors

A ring of 16 descriptor blocks in region 0 at offset 0x1000, block k at 0x1000 + 64 k (Z = 3, 48 bytes used):

| Offset | Quadlet | Meaning |
|---|---|---|
| 0x00 | `0x0200_0008` | OUTPUT_MORE_IMMEDIATE: cmd 0, key 2, reqCount 8 |
| 0x08 | `TGT_BASE + 0x1000 + 64 k \| 3` | skipAddress = the block itself (a lost cycle sends the same packet next cycle, as Linux) |
| 0x10 | `spd << 16 \| tag << 14 \| chan << 8 \| 0xa << 4 \| sy` | isochronous header quadlet 0 (registers 62-63) |
| 0x14 | `dataLength << 16` | header quadlet 1 |
| 0x20 | `0x180c_0000 \| reqCount` | OUTPUT_LAST: cmd 1, s = 1 (status writeback), b = 3 |
| 0x24 | `TGT_BASE + 0x30000 + ring offset` | dataAddress in region 3 (an underrun: + 0x8000, the template) |
| 0x28 | `TGT_BASE + 0x1000 + 64 ((k + 1) mod 16) \| 3` | branchAddress, Z = 3: the context never runs dry |
| 0x2c | 0 | xferStatus / timeStamp: the FW3226's status writeback lands here |

The other quadlets read 0. The host starts the context with `CommandPtr = TGT_BASE + 0x1000 | 3` after an IT
reset. Every address the FW3226 gets is inside our window, so a wrong descriptor can only read the wrong
place in the window.

### Block assignment and freeing

- A block's content is decided at the FW3226's first read of the block that is next to assign: it takes the
  next packet in the ring, or, with the ring empty, becomes an underrun block. The decision is stored in a
  16-entry block table (in the target RAM: 0x180-0x1bf; the template at 0x178), so the FW3226's re-reads return the same; the first read is answered from a
  bypass register. Reads of a block that is neither next nor in flight are counted (7e).
- The status writeback of block k (offset 0x2c) with event code ack_complete (0x11) frees the ring up to
  block k's end (blocks complete in order; a missing writeback is covered by the next). A writeback with any
  other code frees nothing and is counted (71): a packet the FW3226 sends again from the skipAddress must
  still find its bytes. Other writes in region 0 >= 0x1000 are swallowed and counted (7e).
- Measured: the FW3226 writes IT status as OHCI says (one writeback per block, 0x11 on success), and it
  honours cycleMatch (first writeback timeStamp = S). How far ahead it fetches is visible in 81.
- Region-3 and descriptor **reads are never Retried** (a Retry could make the FW3226 miss its cycle);
  writebacks are taken at once (TRDY#, never Retry). Region-3 reads have the timing of the region-1 RAM reads
  (read address at A+1, AD with TRDY# at A+2, PAR one clock later).

### Underruns and debt

- **Underrun**: a block assigned with the ring empty sends an empty packet (dataLength 8) whose data is the
  template with the DBC byte = the next DBC of the last packet taken, so the receiver sees a normal empty
  packet with a continuous DBC. Before a template arrived an underrun block is zero-length (never a CIP of
  zeros). 60 b2 = always zero-length (dataLength 0; not tried on hardware). Counted (6c) once playing.
- **Debt**: an underrun moves every later packet one cycle later than the host planned (SYT / SPH one cycle
  off), so each underrun adds one to a debt (70) and, with 60 b1, the FPGA drops the next host empty packet at
  the head of the ring while the debt is above 0 (counted, 6e). DV sends ~1 empty packet per 16 cycles, so a
  20-cycle stall is repaid in ~0.35 s; HDV faster.
- **Bus reset**: cycles stop; a lost cycle sends the context to the skipAddress, so the packet goes one cycle
  later. The plugs are cleared by the reset (IEC 61883-1): the virtual deck stops transmitting until a
  controller reconnects. Host policy: [host-1394.md](host-1394.md#isochronous-transmit-host-side).

### dvout registers

00-1f common; 20-57, 8e-94, 9d-9f and a0-ff as dv (20-21 = `D`,`O`, 22 = HDL revision 4). The host writes 60 only with the
IT context stopped (`fw-dv-out` refuses otherwise; `p1394_tunnel_it_stop` leaves 60 alone if the context does
not stop).

| Reg | R/W | Meaning (power-up) |
|---|---|---|
| 01 | R | design id 5 |
| 60 | RW | IT control (00): b0 on (0 = IT reset: ring, OUT parser, block state, counters cleared), b1 debt repay, b2 zero-length underruns, b3 reserved, b4 IT writebacks forwarded as events (debug), b5 EP2 only. PA3 high holds the engine in reset (60 keeps its value) |
| 61 | W | chunk length in packets minus 1 (1f) |
| 62 | W | b5:0 channel, b7:6 tag (7f: tag 1, channel 63) |
| 63 | W | b2:0 speed (OHCI spd), b7:4 sy |
| 64 | R | b0 on, b1 framing error (sticky), b3:2 code, b4 playing (a host packet was assigned), b5 a packet pending in the ring, b6 template received, b7 block overrun (sticky: assigned while 16 in flight) |
| 65 | R | b3:0 next block to assign, b7:4 next block to free |
| 66-67 | R | ring free quadlets, u16 (0..1280) |
| 68-69 | R | data packets assigned, u16 |
| 6c-6d | R | underrun blocks while playing, u16 |
| 6e | R | host empties dropped for the debt, u8 |
| 70 | R | debt, u8 saturating |
| 71 | R | status writebacks with an event code other than 0x11 (not freed), u8 sat. |
| 76-77, 78 | R | the first data block's writeback timeStamp (seconds b15:13, cycle b12:0); 78 b0 = it came |
| 7e | R | odd fetches / writebacks and swallowed region-0 writes, u8 sat. |
| 80 | R | rec_out's expected seq8 |
| 81 | R | blocks assigned and not yet freed, b4:0 (saturates at 31) |

6a-6b, 6f, 72-75, 79, 7a-7d, 7f read 0 (dropped to fit; `marvin_itrec_status_decode` reads them as 0).

## Build and resources

EP1C3T144C8: 2,910 LEs, 13 M4K. Quartus 11.0 on the Linux host (`fpga/dv/build.sh`, `fpga/dvout/build.sh`;
[fpga-images.md](fpga-images.md)).

| Image | LEs | M4K | Seed | Setup / hold slack at 30 MHz | Lint |
|---|---|---|---|---|---|
| `fpga/dv/out/dv.rbf` (rev 9) | 2,757 (95 %) | 13 (target RAM, event FIFO, queue, IR FIFO 10) | 4 | +10.28 / +0.82 ns | PASS crc 12e812ea |
| `fpga/dvout/out/dvout.rbf` (rev 5) | 2,850 (98 %) | 13 (target RAM with the block table and template, queue, event FIFO, ring 10) | 7 | +6.90 / +0.82 ns | PASS crc 9a9a0fa4 |

- Seeds: dv works with 4, 5, 6 of 3-6 (3 stopped at the 480 s CPU cap of the sweep); dvout with 1, 2, 3, 7 of 1-3, 7. dv
  revision 8 was at 2,893 LEs and worked with 2 of 8. What freed the logic: one USB stream instead of two, no reply copy, no
  event hold / discard logic. dv has no M4K left; `dv_dbg` (the trace, 8 M4K) does not fit.
- Judge a trim by the fitter's LE count: synthesis counts registers the fitter packs anyway.
- dvout's 5 KB ring (revision 5; 4 KB before): 1,280 quadlets, a position is {lap, index}, and a packet that would reach
  the end starts the next lap, so nothing is computed modulo 1,280. It holds 10 DV packets of 123 quadlets (~1.25 ms; 8
  before). The two blocks came from the event FIFO (1 KB before) and from the block table, which shares the target RAM:
  its reads use the RAM's read port in target cycles outside region 1, its writes fall in the target's own read cycle,
  template bytes wait for an idle target.
- The critical path of dv is an AD pad through the readback compare into the fault code (Fmax 42-45 MHz).
- Every PCI output and output enable is an IOE register; inputs are not (the layer reacts at the sampling
  edge). AD has a 2:1 mux (master / target) after its registers, so its Tco must fit in 33 ns (easy).
  IFCLK on pin 16 is the one global clock; pin 92 (the same FX2 clock on the FW3226's branch) is an unused
  input.
- Room was made for the IR path by: no INTA# edge counter, live notice uptime, no AD / C/BE# samples, no PAR
  test, `regs_common` u16 counters and no EP6 / test-source registers, the command queue as fixed 16-byte
  slots, the target's window compare at the address phase, keep-alive in uptime ticks.
  This reduced form is the only build (the `LEAN` parameter is gone from dv / dvout).
- dvout fitted with: the ring as explicit M4Ks with byte enables, a wrap marker at the ring's end, some counters dropped (see its register list),
  `CYCLONE_OPTIMIZATION_TECHNIQUE AREA`. It has no free-on-fetch fallback (not needed: the FW3226 writes IT
  status).

## Simulation

- `fpga/sim/run.sh`: the common benches (`tb_pci`, scrambled / fast / slow DEVSEL# variants).
- `fpga/sim/run_dv.sh` (`only TAG` runs one variant, so they can run side by side): `fifo5k` (`rec_fifo5k` against a model,
  random traffic), `tb_dv` (the image as built: entries, queue, every drained byte compared with what the core
  committed, the event FIFO full with ~7,200 target Retries and every event in order, drop mode with one loss notice,
  every switch-off and readback fault injected, grant timeout, IRDY# wait states, INTA# notices with a glitch filtered),
  `tb_dv_ir` (`ir`, `ir_refetch`, `ir_slow`: a 1394 source at real timing, DV / HDV mixes, DBC jumps, bad status, AR writes
  in between, the drain not read for 100 cycles, host stalls, overflow models: cut + fill + silence, extra fill, cut without
  trailer), `full` (trace + test source, ZLP delivery within the bound), `nozlp`. `check_dv_ir.py` rebuilds every packet
  from the records.
- `fpga/sim/run_dvout.sh` (8 runs): pal, pal_stall, pal_stall_zl, ntsc_reset (a 6-cycle bus reset), hdv,
  pal_blank (640 empties pre-filled), pal_badwb (bad writebacks counted, not freed), pal_evfull (the drain not read for 350
  cycles while events come: IT runs on, events dropped); the host stream is
  `dvout_gen`'s (the real `pout_cip` + `marvin_itrec`).
- The FW3226 model's target RAM starts as X in iverilog (M4K starts 0), so the benches read only quadlets
  they wrote.

## Hardware results

On the 500-USB, 700-USB, 510-USB and the MovieBox Deluxe, 2026-12-17 to 2026-12-20:

- **PCI layer**: every entry reply in order (tags +1), 0 lost /
  CRC / framing errors; queue port with up to 5 entries per write. Two-node runs with real traffic: per box
  ~9,000 entries and ~6,000 FW3226 DMA writes per 30 s run, 0 entry failures, 0 grant timeouts, 0 events
  lost with hold mode, 0 faults; 18 bus resets during reads, no fault. Parking: 3c reads 20 (parked), the
  FW3226 drives AD = ffffffff, C/BE# = f while parked; cycles while parked work (revoke / regrant).
- **Bus mastering into the target**: self-ID DMA as events (e.g. `807f8052`, its inverse, header `00010000`
  written last), config ROM served from region 1 (38 / 38 quadlets read by the other node).
- **IR** (dv revision 3, virtual deck as the source): PAL 717 frames bit-exact against the tape, NTSC 150 /
  150 identical, framing overhead 0.417 %; our root node is cycle master. Revision 4's hunt: next item.
- **dvout -> dv** (dvout from the 700, 510; dv on the 500 / Deluxe; Linux and macOS hosts): PAL, NTSC, HDV
  byte-identical; virtual deck PLAY / STOP over AV/C (max 49 ms); forced underruns lose nothing; a bus reset
  mid-stream resumes; underruns only after the last data. dvout takes root so cycle starts come.
- **INTA#** (2026-12-20, 700 + 500): the measurements of [INTA# interrupts](#inta-interrupts); a real
  unrecoverableError (an AT context started with CommandPtr outside the target window: descriptor read
  master-aborted, ContextControl 00009806 = run, wake, dead, event 06 evt_descriptor_read) raised INTA#; the
  host handled and cleared it and the stack recovered by itself. A sender killed or powered down mid-stream
  and two bus resets raised no interrupt (none of that is an OHCI error event). End to end with the shipped
  images: dvout -> capture through the app, 20 frames byte-identical, no interrupt.
- **Keep-alive**: an idle host (no I2C for > 2.2 s) had the layer switched off softly (3b = 02, notice kind 2
  arg 26); nothing else went wrong.

- **dv revision 9 + dvout revision 4** (2026-12-22, Windows, 500 and 510, each in both roles): DV PAL 542 s = 13,550 frames,
  the second half with CPU and disk load: 0 lost; every one of the 3.9 million packets started with the IR FIFO below a
  quarter, 9c never above 1 tick. Bit-identical to the source: 422 and 298 DV frames (all but the one cut at the stop), 500
  of 500 through the app, HDV 204,837 TS packets. AV/C commands answered in 91-95 ms (revision 8 on the same rig: 114 and
  392 ms). dvout started 10 of 10 times (revision 3: 13 of 18, see [host-1394.md](host-1394.md#event-records-and-stream-loss)).
  Reads paused 5 and 20 ms once a second with 1 ms queued: 26 FW3226 overflows, each resynced by the parser at the next header, 50
  and 168 packets lost per pause.
- **dvout revision 5 + the 500 ms host queue** (2026-12-22, Windows, 500 and 510, dv revision 9 capturing): DV PAL 13,593 frames
  (9 minutes, half with CPU and disk load) and HDV 182,691 TS packets, 0 lost, no underrun while data was queued; the short
  runs' frames bit-identical to the source except the one cut at the stop, in both roles and through `MarvinPlayoutDV`.
  Writer paused 300 ms once a second: 0 underruns; with a 33 ms queue 22,480 underruns and 19.5 of 25 frames / s. 14 of 14
  starts. A bus reset in mid-play: playing again by itself, 3 frames skipped, the frame under way cut.

## Not yet run on hardware

- regAccessFail, postedWriteErr and cycleTooLong as real FW3226 events (only set by software): our link runs
  with postedWriteEnable off; HCControlClear LPS does not stop SCLK on the FW3226 (HCControl stays 008a0000);
  cycleTooLong needs a cycle over 115 µs with our node as cycle master.
- HDV capture from an HDV camcorder through the dv image.
- dvout: zero-length underrun packets (60 b2), S400, a camcorder recording from our stream (SYT).
- The ZLP on a USB analyser / `usbmon`: ZLPs on both endpoints after idle only.
