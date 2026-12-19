# The dv image (design id 1, tag `DV`): phase 1, the shared PCI layer; phase 2, isochronous receive

Date: 2026-12-18. Status: **HDL revision 2 (PCI-safety review fixes, section 7) tested on hardware
(sections 8-11, `out/dv.rbf` crc 9fd63f9d). HDL revision 3 (phase 2: IR into the image, section 12)
written, simulated, built and linted as `out/dv_p2.rbf`; not on hardware yet** (it is not in the image
manifest: load it with `--dev-image`, or promote it, section 12.5).
Plan: [handoff-2026-12-17.md](handoff-2026-12-17.md) 6.1 items 2-4 and 8.7; PCI layer:
[phase1-pci.md](phase1-pci.md); packets and records: [stream-format.md](stream-format.md); host side:
[host-1394-transport.md](host-1394-transport.md). Guesses are marked **(guess)**.

Files: `fpga/dv/dv.v` (top level: pads, the synthesized IR descriptors), `fpga/dv/dv_core.v` (everything
else, with the extension ports for phases 2/3), `fpga/dv/dv_ir.v` (phase 2: the IR parser),
`fpga/dv/dv_trace.v` (pciprobe's trace as a module),
`dv.qsf` / `dv.sdc` / `pads.sh` / `build.sh` / `seed_search.sh`; bench `fpga/sim/tb_dv.v`, runner
`fpga/sim/run_dv.sh`. The common modules (`pci_core` with `HAS_TARGET = 1`, `ALLOW_PARK = 1`,
`SOFT_OFF = 1`, `IDLE_MIN = 4`, `GNT_CLKS = 65535`; `pkt_in`, `rec_fifo`, `regs_common`, `testsrc`)
are shared; the revision-2 parameters default to pciprobe's proven behaviour (section 7).

## 1. What it is (own FX2 firmware, handoff 8.7)

- **Alt 3 only.** IN data on EP2 + EP6 quad AUTOIN through `pkt_in` (as pinmon), PRST# released by
  our firmware. No alt-1 FIFO path, no FD reads, SLOE/SLRD held 0; PKTEND pulses once per endpoint after
  an idle period (revision 5, section 15: the zero-length packet that ends the host's read).
- **Commands over I2C only** (slave 0xf0, from the FX2, which forwards EP1 OUT): tunnel entries go
  into a command queue (M4K, 42 entries); the feeder hands them to `pci_core` one at a time.
- **Replies, DMA-write events and notices** go out as records on stream 0 (stream type 2) in the
  common packet format (CRC, sequence, design id 1). The last reply is also readable over I2C (33-3a),
  so the image works with streams off (bring-up, pciprobe-style host code).
- **Target ("host memory")** at `TGT_BASE` = 0x0100_0000, regions by addr[17:16]: 0 synthesized
  (phase 1: `0x5A000000 | offset`, a pattern the host can check; phase 2: the IR descriptors), 1 RAM
  (one M4K, 128 quadlets, filled with ops 4/5; DMA writes stored and forwarded), 2 write-through
  (forwarded, reads 0), 3 not claimed. Single-quadlet disconnect, Retry for back-pressure, PAR one
  clock after read data (all `pci_target`).
- **GNT# parked on the FW3226 only when the host sets control b1** (op 3); target only with b2.

## 2. Host interface decisions (reconciled with host-1394-transport.md 5)

| Item | dv image | Host transport |
|---|---|---|
| Entry + go | **24-2f are the entry port**: the 12 bytes written there form one queue entry; the 13th byte (go, 30) is accepted and ignored. One 13-byte write = **one** entry; 12 bytes + a separate go write = one entry too. Simulated with the host's exact check (30 = 31 after each entry). There is no staging copy, so nothing can be queued twice | either mode works; `use_port` not needed |
| Queue port | a0-ff: up to 8 entries (96 bytes) per I2C write; an I2C transaction that ends inside an entry drops it (8e counts) | `use_port = 1` writes there |
| 30 / 31 | 30 = entries **handed to the core** (8 bit), 31 = replies (8 bit). A queue flush (write 56) never counts, so 30 = 31 whenever nothing is queued or running | the "started exactly once" check holds |
| 32 | b0 busy (queue not empty or an entry running), b1 the last entry was dropped (queue full), b2 queue not empty | - |
| Events while streams are off | **discarded and counted** (90-91, u16) by default; register 55 b0 = hold them instead (the target answers Retry until streams run; nothing lost, but a tunnel reply queued behind a held event waits too, so the I2C-only path can stall) | enables alt 3 + streams before link init. Before control b1 (park) the FW3226 cannot master at all, so no event can exist before the host has streams on; the counter shows any that were lost. Hold mode is for the host to choose once its stream reader is proven |
| After a lost packet | the core's serializer may continue with a type 3 record (address = previous + 4). **The host must drop type-3 records until the next type 2** (phase1-pci.md 2). The same happens after events were discarded with streams off | §5 row "after a stream loss: the next event is a type 2" is **wrong**: change it to "skip type 3 until a type 2" |
| Records on stream 0 | 1 reply (8 B), 2 event (9 B), 3 event+ (4 B), **4 notice** (6 B: kind, arg, u32 uptime): kind 1 = INTA# (pad 124) changed, arg = new level; kind 2 = fault, arg = off reasons b7:4 + fault code b3:0. Notices only with 55 b1 (fault) / b2 (INTA#) and streams on | ignores 1 and 4 (fine) |
| BAR0 | host's choice; anything outside `TGT_BASE`'s 256 KB window (0x0200_0000 is fine). A config write that puts BAR0 inside the window is flagged (41 b7, until the next BAR0 write), not refused | agrees |
| Region 1 RAM | 512 bytes (RAM_AW 7); op 4/5 address = byte offset | agrees |

## 3. Registers (image part; 00-1f common, stream-format.md 4)

| Reg | R/W | Meaning |
|---|---|---|
| 20-23 | R | `D`, `V`, HDL revision (2; also common 03), build options: b7 trace, b6 test source, b2:0 extension streams |
| 24-2f | W | entry port (12 bytes = one entry; read 0) |
| 30 | W/R | W: ignored (pciprobe's go). R: entries handed to the core |
| 31 | R | replies (entries completed) |
| 32 | R | b0 busy, b1 last entry dropped (queue full), b2 queue not empty |
| 33-3a | R | the last reply: tag, status (0 ok, 1 master abort, 2 target abort, 3 retry, 4 watchdog / switched off, 5 refused, 6 bad op, **7 no grant**: the bus was not granted within `GNT_CLKS`), retries, lat, data LE |
| 3b | W/R | W any: switch the layer off. R: why (sticky since enable): b0 interlock, b1 keep-alive, b2 host, b3 GNT# readback |
| 3c-3f | R | status word LE (live; pci_core: fault code, fault, arbiter, target busy, target retry/write/read counts) |
| 40 | R | control (op 3): b0 layer, b1 GNT# parked, b2 target, b4 readback check off |
| 41 | R | b0 interlock blocking, b1 fault, b2 GNT# driven, b3 pad 124 (INTA#), b5 keep-alive expired, b6 drives PAR (1), **b7 BAR0 inside the target window** (the last BAR0 config write) |
| 42-47 | R | live pins: FRAME#..STOP#, GNT# (42), C/BE# (43), AD LE (44-47), sampled each clock |
| 48-53, 58-8d | | the trace (only `build.sh dbg`; layout as pciprobe, sample bit 43 = our target drives, trigger mask b4 = target starts driving) |
| 54 | RW | test only: invert the next entry's address (b0) / write-data (b1) PAR, as pciprobe rev. 3 |
| 55 | RW | b0 hold events while streams are off, b1 fault notices, b2 INTA# notices, **b3 no zero-length packet after idle** (revision 5; 0 = ZLP on, section 15) |
| 56 | W/R | W any: flush the queue. R: entries waiting |
| 57 | W/R | W any: clear 57 and 8e. R: entries dropped (queue full, saturating) |
| 8e | R | partial entries dropped (saturating) |
| 8f | R | b0 INTA# (debounced), b1 streams running, b2 interlock blocking |
| 90-91 | W/R | events lost to streams off, u16 (W 90: clear): discarded while off, and the one being written when streams stop (either mode) |
| 92-93 | R | INTA# falling edges, u16 |
| 94 | R | queue capacity in entries (42) |
| 98-9f | | extension registers (phases 2/3: `x_wr` / `x_rd_data` ports) |
| a0-ff | W | queue port (8 entries per write) |

Keep-alive (2^26 IFCLK without any I2C access to 0xf0 while the layer is on: 2.2 s at 30 MHz), host
off, GNT# readback and the interlock switch the layer off (fault code 6), since revision 2 **by the PCI
rules** (section 7): a master cycle that has reached its address phase runs to its end, s/t/s lines
are driven high for a clock before release, the target finishes (or after 15 clocks abandons, lines
high first) a claimed cycle. Readback faults (codes 2-5, 7) still let go at once. GNT# is driven high
for one clock before it is released when the layer goes off while parked.

## 4. Policies

- **Interlock (`ILOCK` parameter):** 1 (default) = the vendor firmware's rule, streams and the PCI layer
  only while FX2 PA3 is low; 2 = PA3 high allows; 0 = none. Our firmware may signal "streaming allowed"
  differently: **owner/firmware decision**. The same signal switches the PCI layer off (an alt change
  may pulse PRST#).
- **INTA# (pad 124):** never driven. The host clears IntMask right after BAR0/Command (simulated) and
  polls IntEvent. The image debounces pad 124 (8 clocks), counts falling edges (92-93) and can send a
  notice; useful only if our firmware leaves PA7 an input (in the vendor's alt 1 it is FLAGD).
  **Firmware decision**: PA7 as input in alt 3, then INTA# could replace polling later.
- **Cold alt 0:** no FD, no SLWR unless streams run, and streams never run while the interlock blocks.
- **IFCLK = 30 MHz in the dv mode, always.** IFCLK is also the FW3226's PCI clock (one FX2 net,
  measured: fpga-own-design.md), and the FW322 data sheets rate PCI_PCLK at 33 MHz max. So the FX2
  firmware must set IFCLK to 30 MHz before the dv image is used, even if it starts the other modes at
  48 MHz (an IFCONFIG change per mode; **firmware item**). Revision 1 also closed timing at 48 MHz;
  revision 2's Fmax is 45.3 MHz (the pad-to-readback-fault path, section 7), so a 48 MHz IFCLK is now
  out of spec for the image too, not only for the bus.

## 5. Phases 2/3: where they plug in

`dv_core` parameters `NX` (0-5 extension streams), `X_STYPES`, `X_AWS` (stream type and FIFO size
each) and ports `x_start/x_len/x_ok/x_en/x_data/x_commit/x_abort/x_drop/x_clr` (rec_fifo producer
ports, flattened); streams 1..NX sit after stream 0 (lower index = higher priority; swap if IR must
win). `syn_addr`/`syn_data` give the synthesized region (IR/IT descriptors). Registers 98-9f go out
on `x_wr/x_addr/x_wdata/x_ptr/x_rd_data`. M4K allocation: target RAM `RAM_AW`, stream 0 `EV_AW`,
queue `Q_AW`, test source `TEST_AW`, trace `TRACE_AW`. A burst write path for iso data into M4K
(phase 2) needs a change in `pci_target` (a new region or a sink port): that is a common-module change.

## 6. Results (2026-12-18, HDL revision 1; superseded by section 7)

**Simulation** (`fpga/sim/run_dv.sh`, ~6 min; `quick` = the default variant only): `tb_dv` with the
image as built (no trace, no test source), the same at IFCLK 48 MHz, with trace + test source, and
with the model at fast DEVSEL# / 0 wait states and slow / 3 wait states. All PASS with 0 pci_check
errors, 0 parity errors, 0 fx2_model errors; per variant `check_stream.py` (every committed record in
CRC-checked packets, sequence/offset/first flag; design id 1) and a check that the write-through
events (TB + 0x20040.., first quadlet BE 0x3) are in the packets. Covered: see the header of
`tb_dv.v`; numbers: 8 DMA reads of RAM = 8 transactions (disconnect each); 40 DMA writes + 10 queued
reads interleaved; back-pressure (USB host stalled, 4 x 200 quadlets): ~3,400 target Retries, 800/800
events in order; held mode: ~4,300 Retries, 3/3 events once streams run; queue: 42 entries waiting, the excess
dropped and counted, partial entry counted, flush; PA3 high during DMA: every PCI pad released within
4 clocks, GNT# driven high before release; keep-alive, host off, watchdog, recovery.
Note: iverilog's model of the target RAM starts as X (the M4K starts as 0), so the bench only DMA-reads
quadlets it has written.

**Build** (Quartus 11.0, VM `re`, `fpga/dv/build.sh`):

| Image | IFCLK | LEs | M4K | Setup / hold slack | Fmax (reg-reg) | Lint |
|---|---|---|---|---|---|---|
| `out/dv.rbf` (seed 7) | 30 MHz (the dv mode) | 2,545 / 2,910 (87 %) | 3 / 13 (target RAM, stream 0, queue) | **12.0 / 0.82 ns** | 47.0 MHz | PASS, both gates + tristate, crc 0e388406 |
| `out/dv_48.rbf` (`MHZ=48`, seed 2) | 48 MHz (margin check only) | 2,543 | 3 | 2.3 / 0.82 ns | 54.0 MHz | PASS, crc b700d4ba |
| `build.sh dbg` (trace) | - | does not fit (~3,500 before packing; the trace costs ~360 LEs, 8 M4K) | | | | |

No unconstrained paths. The lint is seed-sensitive as for pciprobe: at 30 MHz seeds 3 and 7 of 2-9
are clean (the others fail on pad 50, unused, 1 bit off); at 48 MHz seeds 2, 4, 5 of 1-8.
Resource notes: the first draft (staged entry registers + copy, reply buffer, latched status, trace
and test source) needed 3,506 LEs; the trace and the test source (~400 LEs with its stream) are now
build options, off by default. 10 M4K are free for phase 2 (IR buffer); ~365 LEs are free, which is
tight for the IR path (header strip, CIP/DBC checks, a burst write path): phase 2 will need the space
back from somewhere (candidates: `regs_common` 32-bit counters, the reply registers once the host
reads replies from the stream only, the I2C-only bring-up path).

**Not tested (needs hardware):** everything. First steps for the bring-up, in order: load (design 1)
with the vendor firmware in alt 3 and PRST# released by the op-01 override or our firmware; `regs`;
the pciprobe sequence (cfg reads, BAR0, Command, IntMask clear) through 24-30; streams on and the
same through the queue port with replies from the stream; then control 7 and the host transport's
link bring-up (self-ID as write-through events). Unknowns: whether 124 is usable as INTA# in alt 3
(firmware), the FW3226's behaviour on single-quadlet disconnects for its DMA (simulated with our
model only), Retry storms under real back-pressure.

## 7. Revision 2: PCI-safety review fixes (2026-12-18, HDL revision 2)

An independent PCI-safety review of revision 1 found the items below. The shared modules take every
behaviour change as a `pci_core` parameter whose default is pciprobe's proven behaviour
(`SOFT_OFF = 0`, `IDLE_MIN = 2`, `GNT_CLKS = 0`); `pciprobe.rbf` is not rebuilt, and `run.sh` (tb_pci,
tb_pciprobe, all base benches) passes unchanged.

| # | Finding | Fix |
|---|---|---|
| 1 | A switch-off (`off`: PA3, keep-alive, host, GNT# readback) released asserted lines without driving them high; `off` in S_DATA left IRDY# floating low with AD released, so the FW3226 could complete a write with undriven AD | `pci_core` `SOFT_OFF = 1` splits `off` (and the code 6 it leaves) from real faults. **Master** (`pci_master.v`): before the address phase (S_BUS, S_STEP: FRAME#/IRDY# already driven high for a clock) let go at once; from the address phase on the cycle runs to its normal end (TRDY#/STOP#, master abort or the `WD_CLKS` limit), IRDY# driven high one clock, then released; no Retry repeated; reply = the real result (4 if it ended by the limit; no `wd_fault`); new entries refused (5). **Target** (`pci_target.v`): no new claim (a cycle in decode is left: master abort for the FW3226); a claimed cycle finishes normally, or after `OFF_CLKS` = 15 clocks DEVSEL#/TRDY#/STOP# are driven high for a clock and released. Readback faults (codes 2-5, 7) still release everything at the next edge and may replace code 6 during a soft end. The GNT# readback counts as a switch-off (soft): it shows a driver on GNT#, not on the lines the soft end drives (a mismatch there becomes hard) |
| 2 | Bench gaps: the PA3 test masked the checker; no kills in S_ADDR/S_DATA; no readback-fault or GNT# readback tests; the model never drove PAR as master or parked and never delayed IRDY# | tb_dv: checker on through every switch-off (`pci_check.inj_quiet` waives only the s/t/s and PAR rules while a fault is injected); PA3 aimed at a target cycle (IRDY# 8 and 24 clocks late: normal end / forced end after 15); soft off aimed at S_STEP, S_ADDR (the read completes) and S_DATA (a write held by a hanging target; monitor: AD never released under our IRDY#); readback faults injected by a stronger third driver: codes 2, 3, 4, 7 (tunnel cycles), 5 (our DEVSEL# in a DMA read), GNT# (code 6, reason b3). `fw3226_model`: PAR one clock behind any AD it drove (target, master, parked); `irdy_wait` = IRDY# wait states (FRAME# held until IRDY#); master abort now deasserts FRAME# before IRDY#. Mutation: the same bench with `SOFT_OFF = 0` fails (s/t/s on TRDY#/DEVSEL#/STOP#, FRAME#, IRDY#; address parity) |
| 3 | Parked-GNT# revoke margin `IDLE_MIN = 2` | `pci_core` parameter `IDLE_MIN`; **4 in dv** (dv.v / dv_core.v), 2 in pciprobe |
| 4 | The master waited for a grant forever if the bus never went idle | `GNT_CLKS` (dv: 65535 = 2.2 ms): an entry in S_BUS/S_LOC that is not granted gives up, reply **status 7**, nothing driven, no fault. Host: treat 7 like a failed op (bus stuck: read 42, 3c-3f) |
| 5a | BAR0 inside the TGT_BASE window not detected | 41 b7 = the last config write to function 0 register 0x10 put BAR0 inside `TGT_BASE[31:18]` (flag only, cleared by the next BAR0 write) |
| 5b | Hold mode lost an event uncounted when streams stopped while its record was being written | counted in 90-91 (either mode): streams stop while an event record is in progress |

**Simulation** (`run.sh` all + `run_dv.sh` all five variants): PASS, 0 pci_check / model / fx2 errors.
New results in the default variant: PA3 in a target cycle: pads released 11 clocks (normal end) / 20
clocks (forced end) after PA3; soft off in S_STEP: status 4, nothing on the bus; in S_ADDR: the read
completes (status 0); in S_DATA: status 4, fault code 6 (not 1); readback codes 2, 3, 4, 7, 5 each
seen with every pad released within 2 clocks; GNT# readback: code 6, reason b3; grant timeout: status 7,
layer still usable; IRDY# wait states 1-3: reads and writes correct; the cut event counted (+1).

**Build** (Quartus 11.0, VM `re`, seed 3; the lint is seed-sensitive as before: seeds 2, 3, 4, 6 clean,
5, 7, 8 fail on pad 50, unused, 1 bit off):

| Image | IFCLK | LEs | M4K | Setup / hold slack | Fmax | Lint |
|---|---|---|---|---|---|---|
| `out/dv.rbf` rev 2 (seed 3) | 30 MHz | 2,592 / 2,910 (318 free; rev 1: 2,545) | 3 / 13 | 11.3 / 0.82 ns | 45.3 MHz | PASS, both gates + tristate, **crc 9fd63f9d** |

No unconstrained paths. Critical path: an AD pad through the readback compare into `fault_code`.
`out/dv_48.rbf` is not rebuilt (it is revision 1); at 45.3 MHz revision 2 would not close at 48 MHz.
The earlier note that `out/dv.rbf` was older than `dv.v` is settled by this build.

**Step-1 watch list** (first load on hardware, layer enabled with control 1, before parking): register
**40 = 00** before the first op 3 (nothing driven but GNT# high); **41 b2 = 0** (GNT# not driven) until
control b0; after control 1: **42 = all control lines and GNT# high** (bits 0-5 = 1: FRAME#, IRDY#,
TRDY#, DEVSEL#, STOP#, GNT#); **3c-3f: no fault** (3c b4 = 0, code 0); **06: PA3 low** (the
interlock; 8f b2 = 0). Any fault: read 3b (reasons) and 3c (code) before clearing.


## 8. Hardware results (2026-12-18, HDL revision 2, `out/dv.rbf` crc 9fd63f9d, FireWire unplugged)

Raw output: `build/hw-tests-2026-12-18/05-*`, `10-*` .. `14-*` (not in git). Register reads are
`rd` (vendor firmware) or `fw-i2c-rd f0 N SUB`; entries are 12-byte writes to 24 (`fw-i2c-wr f0 24 ...`),
each followed by a read of 30-3a.

**Step 1, 500-USB, vendor firmware, alt 3 (PRST# held), control 0:** `load --design 1`: lint ok, pad
lists within dv's own, FPGA up in ~1 s, design 1 format 1 HDL revision 2. Watch list: **40 = 00, 41 = 40**
(b6 drives PAR, b2 GNT# not driven), **42 = 3f** (FRAME#..STOP#, GNT# high), 43 = 0f, AD ffffffff,
**3b-3f = 0** (no fault, no off reason), 8f = 00 (interlock not blocking, PA3 low), 90-91 = 0, 92-93 = 1
(one INTA# edge at start-up), 94 = 2a (42 entries). Register 06 = 04 (FLAGC only). **PASS.**

**Step 1 again, 700-USB, our firmware 0.2 (`fw-fpga-load`, PRST# released, PA3 low):** the same values
(92-93 = 2). **PASS.** Then, each step clean before the next (owner's go-ahead, 2026-12-18):

| Step | Entry | Result |
|---|---|---|
| Layer on | op 3 data 1 | 40 = 01, **41 = 44** (GNT# driven), 42 = 3f, no fault |
| Config read 00 | op 1, cmd a, BE f, 4 stepping clocks | **581111c1**, status 0, lat 1a (DEVSEL# medium) |
| Config read 08 | | **0c001061** (class 0c0010, rev 61) |
| Config read 04 | | 02900000 (status 0290, Command 0) |
| Config read 10 (BAR0) | | 00000000 |
| BAR0 := 02000000 | cmd b | ok; read back 02000000; **41 b7 = 0** (outside the target window) |
| Command := 0002 (memory) | cmd b, BE 3 | ok; read back 02900002 |
| Mem read 000 Version | cmd 6 | **00010000** (OHCI 1.0, GUID_ROM 0), lat 42 |
| Mem read 004 / 01c / 024 / 028 | | 0 / **31333934 ("1394")** / 0 / 0 (GUID registers empty before a load) |
| Mem write 08c IntMaskClear ffffffff | cmd 7 | ok (lat 12); IntMaskSet (088) reads 0 |
| Mem read 080 IntEventSet / 050 HCControlSet | | 40000000 / 00800000 (programPhyEnable; LPS off) |
| Park | op 3 data 3 | 40 = 03, **42 = 1f** (GNT# low to the FW3226), 3c = 20 (arbiter state parked), the FW3226 drives AD = ffffffff, C/BE# = f while parked; no fault |
| Cycles while parked | cfg 00, mem 01c | 581111c1, 31333934: the revoke/regrant works |
| Target on | op 3 data 7 | 40 = 07, no fault; mem read 000 still 00010000 (Bus Master Enable stays 0: no DMA yet) |
| Layer off | op 3 data 0 | 40 = 00, 41 = 40, 42 = 3f; 3b-3f 0, 57/8e/90 0 throughout |

Observations: with the layer on but not parked, AD and C/BE# float at the last driven value (read 00 /
00008000 after cycles), which is why parking matters. Every reply had retries 0. The keep-alive was
never tripped (one shell loop, ~0.1 s per tool call). Not done yet: streams on + the queue port with
replies from the stream, Command bus-master, LPS / link bring-up (the host transport), anything with
FireWire connected. End state on the 700: dv at control 0, PRST# held.

## 9. Hardware results, streams on (2026-12-18, 700-USB, fw 0.3 without the LED engine; raw output `build/hw-tests-2026-12-18-r2/` 22-23)

`fw-fpga-load dv.rbf` (30 MHz, PRST# released), then `MarvinFpgaTool fw-stream --alt 3 --pa3-low
--transfer-kb 0 --transfers 64 --script FILE`: streams on (512-byte reads, so every reply packet arrives at
once), the script's entries through the entry port 24 (reply read back over I2C 30-3a) or the queue port
a0, the layer switched off at the end (control 0 + 3b). Each step clean before the next:

- **Replies on stream 0:** every entry's type-1 record arrived, tags strictly +1 (30 and 192 entries in two
  runs), data equal to the I2C copy; 0 lost / CRC / framing errors.
- **Queue port:** 5 / 3 / 4 entries in one I2C write each (61 bytes is the most our firmware's I2C write
  takes: 1 + 5 x 12; 73 bytes were refused): all executed in order, 30 = 31 after each, 57 / 8e = 0.
- **Latency timer (config 0x0D):** writable bits f8 (0xff read back f8); **set to 0** and read back 0.
- **Command = 0006** (memory + bus master): 02900006.
- **OHCI bring-up without a cable:** softReset done in < 3 ms; LPS: HCControl 00880000, BusOptions a002 at
  once; PHY registers through PhyControl: 1 = 3f, 2 = e2, 4 = 80, 5 = 10, rdDone in < 4 ms; **register 0
  never gives rdDone** (3 tries; the transport never reads it). SelfIDBuffer := 01020000 (the target's
  write-through region), LinkControl rcvSelfID, linkEnable: NodeID c000ffc0 (iDValid, root, node 0).
  PHY register 1 := 7f (IBR): SelfIDCount 0001000c (generation 1, 3 quadlets), IntEvent 00030000 (busReset
  + selfIDComplete).
- **Bus mastering into our target works:** the FW3226's self-ID DMA arrived as events on stream 0: type 2
  `01020004 = 807f8052` (self-ID packet: node 0, link active, gap 3f, S400), type 3 `7f807fad` (its
  inverse), type 2 `01020000 = 00010000` (header, generation 1, written last); target write count 3
  (3c-3f = 20 01 03 00), events lost 0.
- Cleanup: linkEnable and LPS cleared, control 0, 3b; PRST# held at the end.
- Pad 124 counted 182 falling edges (92-93) with IntMask 0: FX2 FLAGD, not INTA# (board-unknowns.md 8).
- **Next needs the FireWire cable:** a second node's self-ID, AR/AT, the config ROM, a camera.


## 10. Hardware results, round 3 (2026-12-18, fw 0.4; raw output `build/hw-tests-2026-12-18-r3/` 08-10)

- **The FireWire cable was not connected** (or no PHY at the other end): on both boxes the PHY port
  registers (page 0) read port 0 = f8, port 1 = f8 (child, **not connected**, no bias), port 2 = 00 (reg 2
  = e2: 2 ports); with both boxes' FW3226 out of reset and both running the bring-up at the same time,
  each is alone: NodeID c000ffc0, SelfIDCount 0002000c (one self-ID). The 2-node steps (config ROM read,
  AR/AT, bus reset during traffic) are still open.
- **dv on the 500 with our firmware:** the whole link bring-up (latency timer 0, BAR0, bus master, soft
  reset, LPS, PHY reads, self-ID DMA into the target, IBR) runs as on the 700: identical values, 0 lost /
  framing errors, reply tags strictly +1.
- **PHY register 0:** the read request is taken (PhyControl rdReg clears, rdAddr keeps the previous
  register: reads 08000000 / 013f0000) but rdDone never comes (515 ms, before and after a working reg 1
  read). Likely the FW3226's link consumes a status transfer for register 0 as the PHY-ID update (NodeID)
  instead of a register-read completion. Not needed: Physical_ID / root come from NodeID (c000ffc0).
  The transport must never poll rdDone for register 0 (it doesn't).


## 11. Hardware results, round 4: FireWire connected, dv on both boxes (2026-12-18, fw 0.4; raw output `build/hw-tests-2026-12-18-r4/` 09-30)

Details and the host-side findings: [host-1394-transport.md](host-1394-transport.md) section 10. The image
side:

- **Two-node bus works with the image unchanged (rev 2, crc 9fd63f9d).** Cable on PHY port 0 of each box
  (page 0 reg 8 = fe / f6: connected, bias). Self-ID: 2 nodes on both, identical self-ID buffers in the
  target (DMA into region 2), NodeID / root consistent.
- **Bus mastering under real traffic:** per box ~8,900-9,800 tunnel entries and ~5,600-6,200 FW3226 DMA
  writes per 25-35 s run (AR packets, descriptor writebacks, AT xferStatus, self-IDs); **0 entry failures,
  0 grant timeouts, 0 retries reported as faults, events lost (90-91) 0 with hold mode (55 = 03), 0 stream
  loss / CRC / framing errors**, 3c b4 = 0 and 3b = 00 at the end of every run.
- Config ROM reads both ways (the FW3226 serves the ROM from our target RAM, region 1): 38 / 38 quadlets,
  identical to the host's ROM once the GUID is set through PCI config 70/74.
- 18 bus resets during reads: no fault, no lost event.
- **Keep-alive works as designed:** an idle host (no I2C for > 2.2 s) had the layer switched off softly
  (3b = 02, notice kind 2 arg 26); nothing else went wrong. The host must poll a register.
- **PCI config space of the FW3226** (whole 00-fc read through the tunnel): 00 581111c1, 04 02900006,
  08 0c001061, 10 BAR0, 2c 581111c1 (subsystem), 34 44 (capability pointer), 3c 180c0100, 44 7e020001
  (power management capability), **70/74 and 80/84 = the GUID** (write-once per power-up), the rest 0.
- End state: both boxes fw 0.4, dv loaded, layer off (40 = 00, 41 = 40, 42 = 3f), PRST# released, 30 MHz.


## 12. HDL revision 3: phase 2, isochronous receive (2026-12-18; plan and details: [phase2-dv-capture.md](phase2-dv-capture.md))

### 12.1 What changed

- **IR path** (`HAS_IR = 1`): the FW3226's IR DMA (buffer-fill + isochHeader) reads 16 INPUT_MORE
  descriptors that `dv.v` synthesizes in region 0 (offsets 0x000-0x0ff; the phase-1 test pattern
  `0x5A000000 | offset` is gone, the rest of region 0 reads 0) and writes into **region 3, now the IR
  sink** (`pci_target` parameter `IR_SINK`; pciprobe and `tb_pci` unchanged): a region-3 write goes to
  `dv_ir.v` through its own holding register, accepted only while it is free (else Retry),
  independently of the event slot, so events never wait for IR data or the other way round. Reads of
  region 3 return 0 (phase 3: the IT data source). With `IR_SINK`, region-0 writes below 0x100 (the
  descriptors' status writebacks) are swallowed unless 98 b1. `dv_ir` writes one record per non-empty
  packet into **stream 1 (stream type 1, 4 KB = 8 M4K)**: type 1 compact (data only), 2 full CIP +
  data, 3 full + "the previous packet's status was bad". Formats: phase2-dv-capture.md section 3.
- **LEAN = 1** (dv.v default; the room for the IR path): no INTA# monitor (92-93 read 0, 41 b3 = 0,
  8f b0 = 1, 55 b2 ignored: pad 124 is FX2 FLAGD in alt 3, section 9); notices carry the live uptime
  (not latched; a carry may fall between the 4 bytes); no live AD / C/BE# samples (43-47 read 0; 42
  stays); register 54 (PAR test) inert; keep-alive counted in 2^23-IFCLK ticks (switch-off 1.96-2.24 s
  after the last I2C access instead of exactly 2.24 s); `regs_common` LEAN 3: packets sent / records
  dropped u16 (0e-0f, 12-13 read 0), no EP6 counter (18-1b read 0), no test-source registers (07/08
  read 0). `LEAN = 0` builds all of it again (the `full` sim variant does).
- **Command queue** as 32 fixed 16-byte slots in its M4K instead of a `rec_fifo` (register **94 = 32**,
  was 42): the same entry port / queue port / partial-entry / overflow / flush behaviour, ~80 LEs less.
- LEAN also: the events-lost counter 90-91 is u8 (91 reads 0) and uptime 15-17 are read live (no latch).
- **pci_target**: the window compare (AD[31:18] = TGT_BASE) is made at the address phase into one bit,
  so the stored address and the event address carry constant upper bits (~20 LEs less; behaviour
  identical, pciprobe has no target).
- HDL revision **3** (registers 03 / 22); register 23 = 01 (one extension stream).

### 12.2 Registers (new / changed)

| Reg | R/W | Meaning |
|---|---|---|
| 98 | RW | IR parser: b0 on (0 = region-3 writes taken and discarded, parser reset), b1 forward the descriptor writebacks as events (debug), **b2 raw** (bring-up: the descriptors point at region 2 + 0xF000, so the FW3226's unparsed writes come back as events on stream 0, in order; parser off) |
| 99 | R | b0 desync (header tcode not 0xA, dataLength 1-7 or > 4087, trailer b31 clear: restart = stop the context, 98 = 0, 1; **revision 4: live, the parser hunts for the next header by itself, section 14**), b1 inside a packet, b2 the next record is full |
| 9a | R | packets seen (header quadlets, empty ones included), u8 |
| 9b | R | (revision 4) desync events: bad headers and bad trailers (FW3226 IR FIFO overflows), u8 |
| 94 | R | queue capacity: 32 |
| 07/08, 0e-0f, 12-13, 18-1b, 43-47, 54, 92-93 | R | 0 (LEAN) |

### 12.3 Simulation (`fpga/sim/run_dv.sh`: tb_dv 5 variants + tb_dv_ir 3 variants; `run.sh` all)

`tb_dv` (the image as built, LEAN, HAS_IR) passes as before, with the IR descriptor reads and the
region-3 read replacing the pattern / unclaimed checks, queue capacity 32, LEAN expectations (one
notice, 92 = 0); the `full` variant builds LEAN = 0 (INTA# notices etc. still tested). `tb_dv_ir`: see
phase2-dv-capture.md section 10.

### 12.4 Build (Quartus 11.0, VM `re`, `IMG=dv_p2 fpga/dv/build.sh`, dv.qsf SEED 4)

**2,851 / 2,910 LEs (98 %), 11 / 13 M4K, slack 9.98 / 0.82 ns at 30 MHz (Fmax 42.8 MHz), lint PASS
crc 0c5ee4a4** (`out/dv_p2.rbf`, seed 7; seeds 2, 4, 7 lint-clean). Trim history and per-entity
numbers: phase2-dv-capture.md section 11.

### 12.5 Promoting it

**Done (2026-12-18):** revision 3 is now `out/dv.rbf` and the manifest's `dv` (sha256 4aa8f8f8...,
lint crc 0c5ee4a4, re-linted: PASS); revision 2 is `out/dv_rev2.rbf` (out of the manifest). Details:
phase2-dv-capture.md section 11. dv.qsf has SEED 7 (the seed the promoted image was built with), not 4.
What follows is the recipe as planned.

`out/dv.rbf` is still revision 2 (crc 9fd63f9d, hardware-tested, in the manifest). To make revision 3 the
dv image: `fpga/dv/build.sh` (writes `out/dv.rbf` with seed 4), `python3 -I scripts/images-manifest.py`,
rebuild the tools. Until then `MarvinFpgaTool --dev-image fpga/dv/out/dv_p2.rbf` loads it (its .lint
passes). The host transport's identity check does not look at the revision, and the I2C reply copy
(33-3a) is kept, so `fw-1394` / `fw-script` run unchanged on revision 3.

## 13. Hardware results, round 7: revision 3 on the 500 (2026-12-18; raw output `build/hw-tests-2026-12-18-r7/`)

Details: [phase2-dv-capture.md](phase2-dv-capture.md) section 13. The 700 was not on USB or FireWire, so
only the one-box steps ran. `out/dv.rbf` (rev 3, crc 0c5ee4a4) loads on the 500 (fw 0.4, after `fw-power
cycle`): 20-23 = 44 56 03 01, 94 = 20 (32-slot queue), 98-9a = 00 04 00, 3b = 00, 90 = 00. Link-up through
the tunnel works with the LEAN image (108 entries, 0 failed / grant timeouts; keep-alive reads keep the
layer on); the IR context starts (c0008400) and stops cleanly with no source, 0 records, 0 faults. The
two-box regression of round 4/5 with revision 3 (LEAN trims, slot queue, coarser keep-alive) is still open.

## 14. HDL revision 4: the IR parser resyncs by itself (2026-12-18; details [phase2-dv-capture.md](phase2-dv-capture.md) section 14)

Hardware round 8: when the FW3226's IR FIFO overflows it cuts a packet, fills the rest of its payload
and its trailer with an xferStatus-like quadlet (`0014xxxx`, run clear); revision 3 desynced there and
stayed so until the host's restart. Revision 4 (`dv_ir.v`): a bad header or a bad trailer (not b31:29 =
100 with b27 = 0) makes the parser hunt for the next header with the stream's tag + channel (also in
the trailer slot), the packet just recorded is flagged (next record type 3, full), 99 b0 is live (hunting),
**9b counts the events**. Registers 03 / 22 = 04. Build: 2,876 / 2,910 LEs (99 %), slack 8.02 / 0.82 ns at 30 MHz, lint PASS crc f70c41d6, dv.qsf SEED 1;
`out/dv.rbf` (manifest sha256 4cd12769...), revision 3 kept as `out/dv_rev3.rbf`. Simulated with a FW3226 overflow
model (cut + fill + silence, extra fill, cut without trailer): no lasting desync, the damaged packet
flagged, the loss a DBC break.

## 15. HDL revision 5: zero-length packet after idle (2026-12-19, owner's decision; simulated, not on hardware)

**Why.** The owner wants larger DV USB reads (4-16 KiB) without an event record (AV/C response, an FCP
write of the camera) waiting in a half-filled read. Packets are fixed 512 bytes with the CRC at 508-511
(stream-format.md), so a short data packet is not allowed. Instead the image ends the host's transfer
with a **zero-length IN packet (ZLP)** once the streams are idle.

**Design** (`fpga/common/pkt_in.v` parameters `ZLP` and `FLUSH_TICK`, both 0 by default: every other image
is unchanged and was not rebuilt; the dv image sets both to 1):
- Time base: uptime bit 13 (`TICK_TB`), rising edges every 16384 IFCLK = 0.55 ms at 30 MHz.
- Pad flush (`FLUSH_TICK`): a stream with committed data and no packet is padded after the 2nd tick edge,
  i.e. after 0.55-1.1 ms (was exactly 1 ms with a 16-bit timer per stream; the 2-bit counters free the LEs
  the ZLP needs).
- ZLP rule: once no packet has started for two tick edges (0.55-1.1 ms), no stream is ready, and an
  endpoint got a data packet since its last ZLP, PKTEND (pad 130) is pulsed for one IFCLK with FIFOADR on
  that endpoint and its "full" flag clear. One ZLP per endpoint per idle period (a per-endpoint flag set
  by each data packet, cleared by the ZLP). Worst-case delivery of a lone event record: 1.1 ms pad + 1.1 ms
  idle + the host = about 2.2 ms (sim: 6.4-8.0 k cycles at a 4x shorter time base, i.e. within the bound).
- **Which endpoint:** both. The host keeps reads queued on EP 0x82 and EP 0x86 at the same time, and the
  packetizer alternates (or takes whichever has room), so either endpoint can hold a partly filled read.
  The ZLP goes first to the endpoint FIFOADR is on (after the last packet: the other one), then FIFOADR
  switches (SETTLE = 8 IFCLK) and the second endpoint gets its ZLP. An endpoint with no data packet since
  its last ZLP gets none (no empty completions on an idle link).
- FX2 timing (values as recorded in crosstalk-audit.md 8.2 from the CY7C68013A data sheet, Table 23;
  docs/datasheets was missing today): PKTEND goes through the same IOE register stage as SLWR (FAST_OUTPUT_REGISTER,
  24 mA slow per the drive table), setup tSPE 14.6 ns (dv.sdc: output delay 14.6 ns), hold 0 ns.
  FIFOADR is stable for SETTLE cycles before and after the pulse (tSFA 25 ns / tFAH 10 ns as for SLWR).
  PKTEND is never in the cycle of an SLWR (a ZLP needs no stream ready, a packet needs one, and SETTLE
  cycles follow both) and comes at least 0.55 ms after the last SLWR, so AUTOIN has long committed the
  last full packet and the write side of the FIFO is empty: the pulse can only make a zero-length packet,
  never a short one. (From memory of the TRM, slave FIFO chapter: PKTEND with an empty buffer commits a
  ZLP only when EPxFIFOCFG.ZEROLENIN = 1; with 0 it is ignored. To re-check against the TRM once
  docs/datasheets is back.)
- **Firmware:** our firmware writes EP2FIFOCFG = EP6FIFOCFG = 0x48 in alt 3 (INFM1 + AUTOIN, ZEROLENIN
  clear: the vendor's value). It must become 0x4C; pending, fx2-own-firmware.md section 19. Until then the
  FX2 ignores the pulses. That is harmless for 512-byte reads, but a larger read then waits for the next
  packets and LOSES data at idle (pin_fpkt gives up an unfinished packet after 1 s; review S2). So the core
  checks at run time: the firmware advertises `FX2FW_FEAT_ZEROLENIN` (0x80) in its PROBE reply, and
  without it `pin_dvlink` clamps DV reads to 512 B (`pinnacle_mode_usbq_fw`; log line
  `dvlink: DV reads .. -> 512 B`), whatever the table or `[USB] dv_transfer_bytes` says. MarvinFpgaTool
  clamps a dv stream's `--transfer-kb` the same way.
- **Not only at idle (review S3).** "No packet started for two tick edges and nothing ready" also happens
  between the padded packets of a TRICKLE stream: below ~0.9 MB/s (500 bytes per 0.55 ms) a stream can be
  padded, then idle long enough for a ZLP, then padded again. So ZLPs can come between data packets of a
  slow stream (event records only, a stopped deck). That is harmless to the format (a ZLP carries nothing
  and only ends the host's read early), so no HDL change (dv at 98 % LEs). While DV / HDV flows at rate
  (~3.6 MB/s, a packet every ~0.14 ms) no ZLP is sent.
- **FIFOADR while both FIFOs are full and idle (review nit; document only).** With a stream ready and both
  endpoints full, the packetizer toggles FIFOADR every SETTLE + flag time (pkt_in.v, "any && full_r") until
  one has room. FIFOADR is only an address: with SLWR and PKTEND low the FX2 does nothing on it (tSFA /
  tFAH apply only around SLWR / PKTEND, and both keep SETTLE cycles). The toggling costs only pad switching
  (FIFOADR is 2 pads at the drive table's slow rate). No HDL change.
- Only while streams run (`en`): PKTEND is cleared with FD/SLWR; the lint allow-list already had 130.

**Register 55 b3** = 1: no ZLP (reset 0 = ZLP on). Registers 03 / 22 = **05**.

**Host:** `pinnacle_fpkt_read_loop` counts reads that complete with no data (`zero_length`) or short
(`short_transfers`) and resubmits them; `pin_dvlink` logs both in its summary and exposes them
(`usb_zero_length`, `usb_short`). The DV queue's table value is 4 KiB x 500 ms; it runs only with a
firmware that advertises ZEROLENIN, else 512 B x ~1800 (same time; app-integration.md section 9). AV/C round trips are logged per command
(`p1394: AV/C response .. in N ms (max ..)`), for the round-13 `usbab` A/B.

**Simulation** (`fpga/sim/run_dv.sh`, fx2_model now models PKTEND: ZLP commits an empty buffer only with
the write side empty; errors on PKTEND with SLWR, with a partial packet, into a full FIFO, FIFOADR
setup/hold, or fewer than ZLP_GAP cycles after the last SLWR; the host model reads XFER-packet transfers,
a transfer ends at XFER packets or a ZLP):
- tb_dv (host reads 4 KiB): three tunnel replies on an idle link, each delivered (transfer ended) 6.4-8.0 k
  cycles after its commit at a 2048-cycle time base (bound: 2 x 4096 + host), one ZLP each, no repeat
  while idle; 55 b3 = 1 leaves the transfer open, back to 0 ends it at once. All other tb_dv checks
  unchanged. Variant `nozlp` (ZLP = 0, 512 B reads): PKTEND constant 0, every old check passes.
- tb_dv_ir (4 KiB reads, real time base): 0 ZLPs while DV / HDV streamed, including the 1 ms and the long
  host stalls; every transfer ended at the end; CRC / sequence / records exact (check_stream, check_dv_ir).

**Build** (Quartus 11.0, VM `re`, `fpga/dv/build.sh`): 2,859 / 2,910 LEs (98 %; revision 4: 2,876: the
2-bit flush counters saved more than the ZLP costs), setup slack +5.80 ns (PCI DEVSEL# input to the
master, seed-dependent; revision 4 had +8.02), hold +0.82 ns, PKTEND output +10.28 ns against tSPE
14.6 ns, lint PASS crc **8b98a422** (both gates, --tristate, drive table dv: PKTEND 24 mA slow),
`out/dv.rbf` sha256 d150215b164f5faf... **dv.qsf SEED 3 -> 2**: with PKTEND in its IOE register, seed 3
did not route (LAB local interconnect congestion); seed search 1 2 4 5 6: 1 and 2 clean, 4 and 6 left
pad 50 in a state the bitstream gate rejects. The manifest is the lead's to regenerate.

**dvout:** no IN stream (events go out over the I2C drain), PKTEND constant 0: nothing changes there; it
compiles the same `pkt_in.v` with ZLP = 0 / FLUSH_TICK = 0 (identical logic).

**Needs hardware (round 13):** the firmware with ZEROLENIN (0x4C) loaded; `usbab`: idle AV/C round trips at
4 KiB / 16 KiB within ~5 ms of 512 B's, no AV/C timeout; a capture at 4 KiB as clean as 512 B; the dvlink
summary shows reads ended by ZLPs on an idle link and none while DV / HDV flows at rate (bar the start /
end; a trickle stream before PLAY may get them between padded packets, which is fine). Also check on a USB
analyser or with `usbmon` (Linux host) that the ZLPs appear on both endpoints, after idle or between the
packets of a slow stream only.
