# Phase 2: DV/HDV isochronous receive into the dv image (plan and status)

Date: 2026-12-18. Part of [own-bitstreams-plan.md](own-bitstreams-plan.md) (phase 2) and
[handoff-2026-12-17.md](handoff-2026-12-17.md) §6.2. Builds on phase 1 ([dv-image.md](dv-image.md),
[phase1-pci.md](phase1-pci.md)), the packet format ([stream-format.md](stream-format.md)) and the host
transport ([host-1394-transport.md](host-1394-transport.md)). Guesses are marked **(guess)**.
Status: **plan (sections 1-8) written first, then built: HDL (dv revision 3, `fpga/dv/dv_ir.v`),
simulation (`tb_dv_ir`), host side (IR context programming in the tunnel transport, the record parser
`pin_dvrec`), Quartus build + lint (sections 9-12); revision 3 promoted to THE dv image
(`fpga/dv/out/dv.rbf`, in the manifest; section 11); the test tool `MarvinFpgaTool fw-dv-capture`
(section 12).** Nothing tested on hardware (no device in this session); the hardware test plan is section 12.

## 1. Goal and the decisions it rests on

The FW3226's isochronous receive (IR) DMA writes DV (IEC 61883-2) or HDV (61883-4, MPEG-2 TS) packets
into our PCI target; the image turns them into records on their own stream with **minimal framing
overhead** (owner's priority) and the host rebuilds the DIF block stream / the transport stream and
reports 1394-side loss (DBC breaks). Phase 3 (IT / playout, virtual deck) stays out, but the address
map, the target and the M4K budget leave room for it (section 7).

Fixed by the handoff / owner:
- IR mode **buffer-fill + isochHeader** first (known to work on this chip), whole packets committed;
  packet-per-buffer later if it saves logic.
- **Back-pressure by PCI Retry**, never by dropping in the FPGA: the FW3226's own 4 KB IR FIFO (data
  sheet: 4 KB IR, 4 KB IT, 2 KB AR, 2 KB AT) becomes extra buffer. Loss happens only in the FW3226
  (its FIFO overflows: the packets are gone on the 1394 side and show up as a DBC break) or in the
  common packetizer's whole-record drop (counted in the packet header) — never as misalignment.
- **Strip** the OHCI header/trailer and the empty (CIP-only) packets; the FPGA checks DBC continuity
  and FMT/DBS itself and sends the full CIP header only on a change or a break.
- Async (AV/C, deck control) stays on stream 0 (events), so a backlog of iso data never blocks it.

## 2. Data path

```
1394 -> FW3226 IR FIFO (4 KB) -> IR DMA, buffer-fill + isochHeader -> PCI writes to region 3
     -> pci_target (single-quadlet disconnect; Retry while dv_ir's holding register is full)
     -> dv_ir (parse header / CIP / payload / trailer, checks, byte serializer)
     -> rec_fifo of stream 1 (stream type 1 "1394 isochronous", 4 KB = 8 M4K)
     -> pkt_in (512-byte packets, EP2/EP6) -> FX2 (4 KB) -> host
```

### 2.1 The target: region 3 becomes the IR sink

`pci_target` decodes `addr[17:16]` (0 synthesized, 1 RAM, 2 write-through, 3 unclaimed). New parameter
**`IR_SINK`** (default 0 = unchanged; pciprobe has no target at all): region 3 is claimed; a write
there goes to an **IR port** (`ir_we` pulse + `ir_data`, accepted only while `ir_ready`, otherwise
Retry), not to the event slot; reads of region 3 return 0 (phase 3: the IT data source). Events
(regions 0-2) and IR data have **separate accept conditions**, so an event waiting for stream 0 never
blocks IR data and vice versa (no shared-slot deadlock: the FW3226 may retry one transaction
forever). With `IR_SINK`, region-0 writes at offsets below 0x100 (the IR descriptors' status
writebacks: one per packet) are swallowed instead of becoming events (register 98 b1 forwards them
for debugging). No burst write path: the single-quadlet disconnect costs ~6 PCI clocks per quadlet
(~20 MB/s of capacity against 3.6 MB/s of DV), so a burst path is not needed (section 8).

### 2.2 Synthesized IR descriptors (region 0)

16 INPUT_MORE descriptors at region-0 offsets 0x000-0x0ff, made of constants and the address bits:

| Quadlet | Value | Meaning |
|---|---|---|
| 0 | `0x280c1000` | cmd 2 (INPUT_MORE), s = 1, i = 0, b = 3 (branch always), reqCount 4096 |
| 1 | `TGT_BASE + 0x30000 + k * 0x1000` | dataAddress: region 3 |
| 2 | `TGT_BASE + 16 * ((k + 1) mod 16) | 1` | branchAddress, Z = 1 (a ring of 16) |
| 3 | `0x00001000` | xferStatus 0, resCount 4096 (always "empty") |

The ring never ends and never needs re-arming: whenever the FW3226 (re)reads a descriptor it finds an
empty buffer. The image does not care at which addresses in region 3 the data lands; it only needs the
writes **in order** (PCI keeps them in order; the FW3226's IR DMA is one context, one packet at a time).
If the FW3226 re-reads resCount per packet (its data sheet says it fetches a descriptor block per packet,
§3.4.2), every packet lands at the start of a buffer: also fine. The host programs `CommandPtr = TGT_BASE
| 1`. Offsets 0x100 and up are free for phase 3's IT descriptors (the phase-1 test pattern goes).

### 2.3 What the FW3226 writes (buffer-fill + isochHeader, OHCI 1.1 §10.6 and the FW322 data sheet table 57)

Per packet, in order: the **isochronous header quadlet** (a value: dataLength 31:16, tag 15:14, channel
13:8, tcode 7:4 = 0xA, sy 3:0), the **payload** (dataLength bytes, quadlet-padded; with
HCControl.noByteSwapData = 0, as the transport sets it, in wire order: AD[7:0] = the first byte on the
wire **(guess, but AT/AR payloads behave so on hardware)**), then the **trailer** (a value: xferStatus
31:16 = ContextControl 15:0 at the end of the packet, so b31 = run; timeStamp 15:0). Then (s = 1) a
status writeback to the descriptor (swallowed).

## 3. Record format (stream 1, stream type 1, design id 1)

One record per non-empty packet. The 2-byte record header of the common format **is** the per-packet
tag (type + 12-bit length), so a packet that continues the previous one costs 2 bytes and nothing else.

| Record type | Payload | When |
|---|---|---|
| 1 compact | the data blocks (dataLength - 8 bytes) | the CIP is what the image expected: same static fields (EOH/SID, DBS, FN, QPC, SPH, FMT, FDF), DBC = the previous record's DBC + its data blocks |
| 2 full | the 8 CIP bytes (wire order) + the data blocks | the first record after the parser is enabled; any static-field change (DV <-> HDV, 50/60, ...); a DBC break (1394-side loss, or the FW3226's FIFO overflowed); after a skipped packet or a desync recovery |
| 3 full, previous bad | as 2 | as 2, and the previous recorded packet's xferStatus event code was not ack_complete (0x11) **(guess: which codes the FW3226 reports for a received iso packet)**: its data may be damaged |

Not sent: the OHCI header and trailer, SYT (time stamps: not needed for capture; a full CIP carries
it), packets with dataLength 8 (CIP only = empty), packets with dataLength 0. A packet with
dataLength 1-7 or > 4087 is treated as a desync (below; built: skipping it cost LEs). The **host** keeps the last full CIP,
adds the data blocks of each record to its DBC (blocks = bytes / (4 * DBS); DBS 0 = 256) and so
reconstructs every CIP except SYT.

The image's DBC check: blocks are counted while the payload streams in (a down-counter loaded with
DBS, no divider); expected DBC = this record's DBC + its blocks. For DV (DBS 120, FN 0) that is +1 per
non-empty packet; for HDV (DBS 6, FN 3, SPH 1) +8 per 192-byte source packet. Empty packets carry the
DBC of the next data block, so skipping them never looks like a break.

**Desync:** the header must have tcode 0xA and dataLength 0 or 8-4087, the trailer b31 (run) set; otherwise the parser stops
(register 99 b0), takes and discards everything until the host restarts it (register 98 b0 = 0, 1),
which it does only with the context stopped. The host starts the parser before the context and stops
the context before the parser, so a mid-packet start never happens in normal operation.
**Revision 4 (section 14):** a desync no longer stops the parser: it hunts for the next header of the
stream and resyncs by itself; a bad trailer flags the packet just recorded (the next record is type 3).

### 3.1 Overhead (per 512-byte USB packet: 12 bytes = 2.34 %)

| Stream | Packet | Record | Ours | Vendor (§6.2) |
|---|---|---|---|---|
| DV 25 (PAL/NTSC) | 488 bytes (CIP 8 + 480), ~7500 per s, ~500/s empty | 2 + 480 | 0.42 % records + 2.34 % packets = **2.77 %** total over the DIF bytes; empties cost 0 | ~15 % plus the empty packets |
| HDV (61883-4) | 8 + n x 192, n = 1-3 typ. | 2 + n x 192 | 1.04 % (n = 1) / 0.52 % (n = 2) records + 2.34 % | - |

A full CIP adds 8 bytes per break or change (normally only the first record). DV at 3.6 MB/s uses
3.70 MB/s of the 30 MB/s alt-3 stream.

## 4. Buffering and back-pressure

| Stage | Size | At DV 3.6 MB/s |
|---|---|---|
| FW3226 IR FIFO | 4 KB (data sheet; part of it is its working set) | ~1.1 ms |
| dv_ir holding register + stream-1 rec_fifo | 4 bytes + 4 KB (AW 12 = 8 M4K) | ~1.1 ms |
| FX2 EP2 + EP6 quad buffers | 4 KB | ~1.1 ms |

A record opens only when the rec_fifo has room for all of it (`wr_ok`); until then the parser holds the
packet's second CIP quadlet and the target answers Retry to every further region-3 write, so the
FW3226's FIFO fills instead of anything being dropped. **Simulated (section 10): the time from a host
stall to the first packet lost in the FW3226 model's FIFO.** Expected ~3 ms in total, so 1 ms host
stalls must be lossless and 5/20 ms stalls must give whole, counted packet loss (a DBC break, a full
CIP record), never misalignment. While Retrying, the FW3226 releases the bus between attempts, so the
tunnel master (parked-GNT# revoke) and AR events still get through.

## 5. Host side

- **IR context programming over the tunnel** (`p1394_transport_tunnel.c` `ir_start` / `ir_stop`, IR
  context `cfg.ir_context`, default 0): stop the context (ContextControlClear all, wait for !active);
  dv register 98 = 0 then 98 = 1 (parser reset + enable: needs streams on); IsoRecvIntMaskClear;
  ContextMatch = tag1 (CIP, bit 29) | channel; CommandPtr = TGT_BASE | 1; ContextControlSet =
  bufferFill | isochHeader, then run; read back (run set, not dead). Stop: ContextControlClear run,
  wait for !active (bounded), 98 = 0. dv register writes need an `io.reg_write` (new, filled by the I2C
  io).
- **Record parser** `src/engine/pin_dvrec.{c,h}` (+ `tests/engine/test_pin_dvrec.c`): records of stream
  type 1 in, payload bytes out (DV: the 480-byte DIF block groups; HDV: 192-byte source packets, SPH
  kept or stripped), with per-record events: format (FMT/FDF/DBS from each full CIP), DBC breaks with
  the number of data blocks lost (mod 256), packets with a bad status, records lost on USB (packet
  header drop counts: the host must call `pin_dvrec_loss()` from its packet layer), byte-order check of
  the CIP (EOH bits), and a DV frame assembler (a frame = 12 or 10 DIF sequences x 150 blocks starting at
  the header block of sequence 0; partial frames reported).

## 6. LE budget (dv revision 2: 2,592 / 2,910 LEs, 318 free; 3 / 13 M4K)

New logic (estimates before the build; measured numbers in section 11):

| Item | LEs (est.) |
|---|---|
| Stream 1 in `pkt_in` (FIFO pointers AW 12, sequence, flush timer, record tracking, stream mux) | ~180-200 |
| `dv_ir`: holding/shift register 32, state, byte counter 12, CIP compare 40 + DBC 8 + DBS counter 8, header mux, registers 98-9d | ~200 |
| `pci_target` IR port + region-0 swallow, synthesized descriptors | ~30 |
| **Total** | **~420**, i.e. ~100 over |

Trim candidates in dv_core (cost = LEs freed, estimates; what is lost):

| # | Trim | Frees | Loss |
|---|---|---|---|
| T1 | INTA# monitor on pad 124 (debounce, falling-edge counter 92-93, notice kind 1, 55 b2): measured to be FX2 FLAGD in alt 3, not INTA# (dv-image.md 9) | ~30 | nothing useful (92-93 and 41 b3 read 0) |
| T2 | Notice time stamp latched (32 bits) -> the live uptime bytes | ~32 | the 4 uptime bytes of a notice may straddle a carry (one notice per fault) |
| T3 | Live AD / C/BE# samples (43-47) | ~40 | 42 (control lines + GNT#, the step-1 watch list) stays |
| T4 | Parity test register 54 (`par_flip`) | ~5-10 | the PAR-error injection test on hardware (done in round 1) |
| T5 | I2C reply copy 33-3a (64 bits + snoop) | ~80 | the I2C-only tunnel path (`p1394_tunnel_io_i2c`, used by `fw-1394` today): **not trimmed** unless nothing else is left; replies are on stream 0 anyway |
| T6 | `regs_common` EP6 packet counter 18-1b (64 bits) | ~70 | common module change (a parameter, default kept): only if needed |

Order: T1-T4 first (in dv_core, parameters), then T6, T5 last.

## 7. Room for phase 3

Region 3 reads (IT data source), region-0 offsets 0x100+ (IT descriptors), 2 M4K left after the IR
FIFO (the IT ring would take the IR FIFO's M4K by mode, as planned), `NX` stream slots, registers
9e-9f. Nothing in dv_ir is IR-only except the parser.

## 8. Open questions

1. Does the FW3226 honour buffer-fill + isochHeader exactly as OHCI 1.1 describes (header value, trailer
   with xferStatus in the first doublet)? First hardware test: register 98 b1 (writebacks forwarded) +
   a capture of the raw region-3 writes (the parser's desync bit tells at once).
2. Payload byte order with noByteSwapData = 0 (assumed wire order on AD[7:0]); the host parser checks
   the CIP's EOH bits and reports swapped order.
3. Which xferStatus event codes the FW3226 writes for good / damaged packets (type 3 records).
4. What the FW3226 does when its IR FIFO overflows under a long Retry back-pressure: drop packets
   (expected), or mark the context dead (then the host restarts it; the parser resyncs with a full CIP).
5. Does it re-read the descriptor per packet (data sheet 3.4.2) — harmless either way (2.2).
6. Dual-buffer mode (FW322 table 57 b27) could separate header+CIP from the data by address; not needed.
7. HDV: SPH time stamps kept in the records (192-byte source packets); the host strips them to 188.

8. **USB loss and the DBC:** the image does not know what the host lost on USB, so after a lost USB
   packet the host's DBC is unknown until the next full CIP, which normally comes only on a change.
   DV frames are assembled by their DIF block IDs anyway (pin_dvrec), and HDV TS packets carry their
   own continuity counters, so this costs nothing today. If wanted: a full CIP every 256 records
   (~10 LEs, 0.007 %).
9. No packet-per-buffer and no dual-buffer variant was tried: buffer-fill + isochHeader fitted.

## 9. What was built

| Part | Files |
|---|---|
| Plan | this file |
| HDL | `fpga/dv/dv_ir.v` (new), `fpga/dv/dv.v` (descriptors, raw switch, NX = 1, HAS_IR, LEAN), `fpga/dv/dv_core.v` (IR ports, LEAN trims, slot queue), `fpga/common/pci_target.v` + `pci_core.v` (`IR_SINK`, window compare at the address phase), `fpga/common/regs_common.v` (`LEAN`, default unchanged), `fpga/common/pkt_in.v` (one shared sequence adder: identical behaviour) |
| Simulation | `fpga/sim/tb_dv_ir.v` (new), `fpga/sim/pci_model.v` (the FW3226 IR DMA engine + IR FIFO + IR context registers), `fpga/sim/check_dv_ir.py` (new), `fpga/sim/run_dv.sh` (3 IR variants), `tb_dv.v` (revision 3) |
| Build | `fpga/dv/build.sh` (`IMG=` output name, dv_ir.v), `dv.qsf` (dv_ir.v, SEED), `seed_search.sh`; output `fpga/dv/out/dv_p2.rbf` (dv.rbf = revision 2 untouched) |
| Host | `src/core/p1394_transport_tunnel.{c,h}`: `ir_start` / `ir_stop` (section 5), `io.reg_write` (the I2C io fills it), `p1394_tunnel_ir_status`, raw mode (`cfg.ir_raw`, `ir_raw_fn`); `tests/p1394_ohci_model.{c,h}` (IR context registers, dv 98-9a) + `test_p1394_tunnel.c` (`test_ir`) |
| Parser | `src/engine/pin_dvrec.{c,h}` + `tests/engine/test_pin_dvrec.c` (also runs on the simulation's packets: `test_pin_dvrec fpga/sim/out/dv/ir/dv_packets.txt`) |

**Raw mode (98 b2, `cfg.ir_raw`)**, added for the bring-up: the synthesized descriptors point at
region 2 + 0xF000 (one 4 KB write-through buffer) instead of region 3, so every IR write of the
FW3226 (header, payload, trailer) comes back as an event record on stream 0, in order, and the
transport hands each quadlet to `ir_raw_fn`. That answers open questions 1-3 on hardware before the
parser is trusted (~5 LEs).

## 10. Simulation results (`fpga/sim/run_dv.sh`; all of `fpga/sim/run.sh` passes)

`tb_dv_ir` runs the whole image (dv.v as built) against `fw3226_model`'s IR DMA (it reads the
synthesized descriptors and checks INPUT_MORE / b = 3 / Z itself) with a 1394 source at real timing
(one packet per 125 us cycle = 3,750 IFCLK; DV 488-byte packets with an empty one every 16th cycle;
HDV 1-3 source packets), the FX2 model and the PCI contention checker; `check_dv_ir.py` rebuilds every
packet from the stream-1 records and checks payload and record type against the rules of section 3;
`check_stream.py` checks the packet layer. Variants: `ir` (default), `ir_refetch` (the model re-reads
the descriptor for every packet, taking resCount from it), `ir_slow` (slow DEVSEL# + 3 wait states).

Default variant (`ir`), all checks pass, 0 contention / parity / FX2 errors, IR context never dead:

| Scenario | Result |
|---|---|
| DV, 40 cycles, then a 1394-side DBC jump, a bad xferStatus, AR-like writes into region 2 between the packets (every 3rd) with 8 tunnel reads queued meanwhile, HDV 40 cycles, DV 20 | 133 / 133 packets as records, byte-exact; 24 AR events in order; the 8 replies ok; 10 IR Retries; the model's IR FIFO peaked at 147 of 1024 quadlets |
| Host stall 1 ms (FX2 `stall_all`) | 0 lost, 0 Retries (the FX2 buffers absorb it) |
| Long host stall (DV) | **FX2 buffers full after 1,055 us, the image's 4 KB FIFO full (first IR Retry) after 2,139 us, first packet lost in the FW3226 model's 4 KB IR FIFO after 3,263 us**; 16 lost in 5.3 ms of stall; afterwards a full CIP with the DBC break, nothing misaligned, 0 pkt_in record drops |
| Bad tcode in a header | desync (99 = 03) at once; the host's restart (stop context, 98 = 0, 1, start) resumes with a full CIP |
| Parser off (98 = 0) with the context running | 872 quadlets taken and discarded, no Retry |
| 98 b1 | the descriptors' status writebacks arrive as events |
| 98 b2 (raw) | 372 IR write quadlets as events in order: header 01e845a0 (488 bytes, tag 1, channel 5, tcode A), CIP quadlet 0 c5007801 |
| Totals | 261 packets sent (16 lost in the model's FIFO), 25 empty (no record), 249 records (241 compact, 7 full, 1 full after a bad status), 0 pkt_in drops |

**Overhead measured** (`check_dv_ir.py` on the run above, a DV/HDV mix with 8 full CIPs): record
framing 0.483 % of the data, 2.909 % with the 12-byte packet header + CRC (682 flush pad bytes at the
pauses excluded; 3.50 % with them). **DV steady state: 2 bytes per 480 = 0.42 %, 2.83 % with the USB
packets**, 0 for the ~500 empty packets per second. Vendor (§6.2): ~15 % plus the empty packets.

The host parser `pin_dvrec` on the same HDL output (`test_pin_dvrec fpga/sim/out/dv/ir/dv_packets.txt`):
249 records (241 compact, 8 full, 1 after a bad status), 0 bad records, byte order ok, 4 DBC breaks
(26 blocks: the source's jump, the long stall's 16 packets, and the two restarts the file mode does not
know about), 2 format changes (DV -> HDV -> DV).

## 11. Build (Quartus 11.0, VM `re`, `IMG=dv_p2 fpga/dv/build.sh`, 30 MHz)

| Image | LEs | M4K | Setup / hold slack (30 MHz) | Fmax | Lint |
|---|---|---|---|---|---|
| `out/dv_p2.rbf` (revision 3, seed 7) | **2,851 / 2,910 (98 %, 59 free)** | **11 / 13** (target RAM 1, stream 0 1, queue 1, **IR FIFO 8**) | 9.98 / 0.82 ns | 42.8 MHz | PASS, both gates + tristate, **crc 0c5ee4a4** |

Per entity: pkt_in 763 (two streams; the IR stream's 4 KB rec_fifo 136), pci_core 1,044 (target 186),
regs_common 355, dv_ir 238, dv_core's own 439. No unconstrained paths, no critical warnings. Seeds
(lint, pad 50 one bit off as before): 2, 4, 7 clean, 3, 5, 8, 9 not; seed 4 failed to route one netlist
variant at 2,9xx LEs, so the trims below leave ~60 LEs of routing room. `out/dv.rbf` (revision 2,
crc 9fd63f9d) was untouched by the build.

**Promoted (2026-12-18, owner's rule: no revisions, the core ships exactly one dv image):** the lint was
run again on `dv_p2.rbf` (both gates + tristate with `fpga/dv/pads.sh`: PASS, crc 0c5ee4a4, pad lists
identical to revision 2's), the build outputs `dv_p2.*` renamed to `out/dv.*` (dv.qsf already has SEED 7,
so `fpga/dv/build.sh` builds the same netlist), `python3 -I scripts/images-manifest.py` (only the dv entry
changed: sha256 4aa8f8f8..., 78,422 bytes). Revision 2 is kept as `out/dv_rev2.rbf` (not in the manifest:
`--dev-image` loads it for a regression comparison). All 130 ctests pass.

Trim history (fitter LEs; revision 2 = 2,592 / 2,910):

| Step | LEs | What it cost / freed |
|---|---|---|
| IR path, no trims | 3,261 (does not fit) | stream 1 in pkt_in +349 (its 4 KB rec_fifo 136 of it), dv_ir ~310, target / descriptors ~20 |
| LEAN: INTA# monitor, notice time stamp latch, AD / C/BE# samples, PAR test register; regs_common u16 counters, no EP6 counter; dv_ir slimmer (lengths it cannot record become a desync, the record length check uses dataLength + 2) | 3,038 | -223 (regs_common -101, dv_core -81, dv_ir ~-60) |
| Command queue as 16-byte slots (no rec_fifo), dv_ir packet counter u8 | 2,947 | -91 |
| pci_target window compare at the address phase, regs_common without test-source registers, keep-alive in 2^23 ticks | 2,867 (fits; seed 4 routes) | -80 |
| raw mode (98 b2) | (2,9xx: routing failed at 98.5 %) | +~5 |
| uptime 15-17 live, events-lost counter (90) u8 (LEAN) | 2,851 | -~20 (a shared sequence adder in pkt_in was tried: no gain, reverted) |

Not trimmed (kept for the hardware path): the I2C reply copy 33-3a (~65 LEs; `fw-1394` / `fw-script`
read replies there), the 4 KB IR FIFO (2 KB would free ~15 LEs and halve the image's share of the
stall buffer).

## 12. Hardware test plan (owner's DV camcorder / deck as the source; HDV only if a source exists)

The tool: `MarvinFpgaTool fw-dv-capture` (docs/reference/fpga-tool.md "fw-dv-capture"; pure parts in
`src/engine/pin_dvcap.{c,h}` + `tests/engine/test_pin_dvcap.c`): link up as `fw-1394 up`, the source
(first other node with an oMPR, or `--node`) connected on its oPCR[0], `p1394_ir_start` on the oPCR's
channel (else 63; `--channel N`), stream 1 through `pin_fpkt` into `pin_dvrec` (`pin_dvrec_loss` on
stream-1 loss), `PATH.dv` / `PATH.m2t` (`--out`), `--play` (AV/C PLAY, STOP at the end), a status line
a second (99, 9a, ContextControl; desync / dead context -> IR restart), the summary (frames, DBC breaks
vs USB loss, empty packets, framing overhead, throughput); `--pause-ms N` forced read pauses; `--raw
FILE` = `cfg.ir_raw`, the `ir_raw_fn` quadlets dumped and decoded (Q1-Q3, Q5); `dv-raw FILE` decodes a
dump offline. Before each step: `fw-power cycle` frees the GUID (fw-1394 notes), so a step is:

```
T=build/<dir>/MarvinFpgaTool          # the box with the camera on its FireWire port
$T fw-power cycle
$T fw-dv-capture fpga/dv/out/dv.rbf --raw raw1.txt --play          # step 4 (loads the image)
$T fw-dv-capture --play --secs 60 --out tape1                      # step 5 (the image still loaded)
$T fw-dv-capture --play --secs 20 --pause-ms 1 --out p1            # step 6: 1 / 5 / 20
$T fw-dv-capture --play --secs 3600 --out soak                     # step 7
```

The second box may stay on the bus: with its link off it is only a repeater, and our host stack answers
no read requests, so `p1394_find_camera` (oMPR reads) passes over it (one read timeout); a box running
MarvinPlayoutDV's virtual deck does answer: unplug it or give `--node N` (the node numbers are printed
with the topology).

1. **Load and identity** (`fw-fpga-load fpga/dv/out/dv.rbf`, revision 3 since the promotion):
   20-23 = 44 56 03 01, 94 = 20, 98-9a = 00; the step-1 watch list of dv-image.md 7.
2. **Phase-1 regression**: round 4 again (`fw-1394`, two boxes): link-up, config ROM 38/38, bus resets,
   0 entry failures / grant timeouts / lost events (the LEAN trims and the slot queue must not show).
3. **IR context alone** (camera off): `ir_start` -> ContextControl reads c0008400 (bufferFill,
   isochHeader, run, active), 99 = 00, 9a = 00; `ir_stop` -> active clears.
4. **Raw bring-up** (camera in VTR play or camera mode; `--raw` for ~0.2 s): check the header quadlet
   (0x01e8_4?a0 for DV: 488 bytes, tag 1, channel), the CIP byte order (open question 2), the trailer
   (b31 run, the event code for good packets: question 3), empty packets (0x0008...), and with 98 b1 the
   descriptor writebacks (question 5: does it re-read resCount). Any surprise: stop here.
5. **Parsed capture**: 1 minute of tape; frames whole, 0 DBC breaks, 0 desync, 9a counting; then the
   same tape section captured with the vendor image, frames byte-compared by timecode.
6. **Back-pressure**: forced read pauses of 1 / 5 / 20 ms: 1 ms lossless; 5 and 20 ms give DBC breaks
   with counted blocks and partial frames, never misalignment; the context never goes dead (question 4:
   what the FW3226 does when its IR FIFO overflows); AV/C (deck STOP/PLAY) still answers during the pauses.
7. **Soak**: 1 hour of DV; 0 desync, breaks only where the tape has them.
8. **HDV / switch** (if an HDV source exists): TS packets with sync 0x47 and continuity, a DV/HDV switch
   on tape gives one full CIP and a format event.

## 13. Hardware results, round 7 (2026-12-18; raw output `build/hw-tests-2026-12-18-r7/`)

Tool from HEAD f476705 (Release, worktree), dv revision 3 (`out/dv.rbf`, crc 0c5ee4a4), our fw 0.4 full.
**Only the 500 (0213, `usb:0-1`) was present:** the 700 (0212, `usb:1-1.3` behind the hub) was gone from
USB (not enumerated, hub port 3 empty) and from the FireWire bus (self-ID: 1 node), so steps 2 (two-box
regression) and the transmit stand-in (700 on the vendor firmware + MarvinPlayoutDV) were **not run**.

- **Step 1, load and identity (02): pass on the 500.** `fw-power cycle`, `fw-fpga-load dv.rbf`: manifest
  + lint ok, 30 MHz, PRST# released, CONF_DONE. Registers: 00-03 = 4d 01 01 03, 20-23 = **44 56 03 01**,
  **94 = 20**, 98 = 00, **99 = 04** (b2 "next record full": the reset state, as designed), 9a = 00, 3b = 00,
  40-42 = 00 48 3f (layer off), 90 = 00.
- **Step 3, IR context with no source (03, `fw-dv-capture --secs 5`, no `--play`): pass.** Link-up 286 ms,
  1 node (us, root), GUID published in IEEE order; "no other node answers an oMPR read", channel 63;
  **ContextControl c0008400** (bufferFill, isochHeader, run, active), 99 = 04, 9a = 00 for 5 s; 0 records,
  0 entry failures / grant timeouts, 0 notices / faults, keep-alive 6 reads, 90 = 0, 0 stream loss / CRC /
  framing; "IR stop ok", 99 / 9a unchanged. Exit 4 / `RESULT: CHECK` only because 0 packets counts as not
  ok in `pin_dvcap_summary` (no loss or damage was reported); a "no data" result would read better.
- **Step 4 without a source (04, `--raw`, 2 s): pass, nothing to see.** Raw mode started (c0008400), 0 raw
  quadlets, 0 packets, stop clean. Not even empty packets: alone on the bus nobody talks, and whether our
  root node is cycle master was not checked (with the playout box as root, playout.md "No cycle master",
  the source is the cycle master).

### 13.1 Hardware round 8 (2026-12-18; raw output `build/hw-tests-2026-12-18-r8/`)

Tool from HEAD 64ae8ed (Release, worktree), dv revision 3 (crc 0c5ee4a4), our fw 0.4 full on the 500 (0213,
`usb:0-1`). **Source: a MovieBox Deluxe** (0206, `usb:1-1.3`, vendor FX2 firmware RAM-loaded by the core)
running the vendor-path `MarvinPlayoutDV` virtual deck (`MarvinPlayoutDV -d usb:1-1.3 FILE`, no actions) with
`pal60.dv` (1,500 frames) and `tests/data/dv-ntsc-32k.dv` (150 frames). The 500 found it as the source
(oMPR 3f000001, vendor id `ffff01`), connected p2p on oPCR[0] (channel 63, S100, payload 122 quadlets) and
drove it with AV/C PLAY / STOP (ACCEPTED in 65-90 ms). Files: `08` raw, `10`-`12` parsed, `13`/`16` pauses;
`*-compare.txt` = per-frame MD5 against the source file.

- **Step 4, raw bring-up (`--raw`, 0.2 s, PAL): `RESULT: raw layout as assumed`.** 1,637 packets (1,535 DV of
  488 bytes, 102 empty of 8), 0 gaps. **Q1:** header `01e87fa0` (len 488, tag 1, ch 63, tcode a, sy 0), trailer
  = xferStatus 31:16 with run + timeStamp 15:0 (first `84110261`), as assumed. **Q2:** payload in wire order
  (AD[7:0] first): 1,535 / 1,535 CIPs and DIF IDs as written, 0 byte-reversed. **Q3:** every packet's event code
  is `11` ack_complete (ContextControl c0008411 while running). **Q5:** every packet starts at buffer offset 0
  (the FW3226 re-reads the descriptor per packet; harmless). 0 DBC breaks, one packet per cycle. CIP from the
  playout: `01 78 00 dbc 80 80 ff ff` (SID 1, DBS 120, FMT 00, FDF 80 = 625/50, SYT ffff).
- **Step 5, parsed captures: bit-exact.**
  - PAL, 30 s (`10-pal`): 717 frames, 25.01 / s, 3.600 MB/s; **frames 0-715 identical to tape frames 0-715**;
    frame 716 is the one cut by the stop (1,200 of 1,800 blocks, the rest zero-filled; it is what makes the
    result `CHECK`). 0 DBC breaks, 0 USB loss, 0 damage; framing overhead **0.417 %** (2.827 % with the USB
    packets), as simulated.
  - PAL again in the same playout session (`11`, 10 s): 216 frames = tape 728-943 identical, last one cut.
  - **NTSC (`12`, 9 s): 150 / 150 frames identical, `RESULT: OK`** (29.96 / s; the tape end stops the stream,
    nothing repeated, the last tape frame arrives too).
  - **Cycle master:** in the `10`/`11` session the 500 (our image) was root (Deluxe `NodeID 0x8000ffc0`) and the
    stream ran: our root node is cycle master (round 7's open point). In `08`/`12`/`13` the Deluxe was root.
- **Step 6, forced read pauses** (`--pause-ms N`, once a second):
  - **1 ms (`13-pause1`, 15 s): lossless** (342 frames = tape 0-341, last one cut; 0 DBC breaks; 9a counting).
  - **5 ms (`13-pause5`, `16-pause5b`) and 20 ms (`13-pause20`): mostly lossless, but 1-2 times per run the
    image's parser desyncs (99 b0).** Pattern every time: the record rate drops to ~1,100 / s for about 0.85 s,
    then 99 = 03, the tool restarts IR, a full CIP comes and the stream is clean again; the other pauses (5 ms
    and 20 ms alike) lose nothing. Events: 5 ms at 3.15 s and 7.2 s; 5 ms (second run, 25 s) only at 3.15 s;
    20 ms at 3.16 s and ~10.4 s. Each costs **~23 frames (0.9 s)** of tape (16-pause5b: tape 22-45; 13-pause20:
    730-752 and 933-954), once only ~1.5 frames (13-pause5 at 7.2 s). The 8-bit DBC hides it: the summary
    counts only one break of 129-225 blocks.
  - **Alignment:** every DIF block in every captured frame is at its right place (block-by-block search over the
    source: 0 foreign blocks) **except one block per desync**: its first 4-24 bytes are right, the rest is a
    repeated quadlet `0014xxxx` (`00144233`, `0014d2ed`: looks like an xferStatus with run clear + time stamp)
    and is not flagged (0 bad records). So **Q4: when the FW3226's IR FIFO overflows the packet is cut, the
    record's tail is filled with that quadlet, and the context then delivers nothing for ~0.85 s until the
    image's desync**; it does not go dead (ContextControl stays c0008411) and the restart recovers it. A raw
    dump of the event was not possible (`--raw` refuses `--pause-ms`).
  - **pin_dvrec merges frames across the gap:** the frame open at the desync is completed with blocks of the
    first frame after it (13-pause5 frame 24 = tape 377 + 399; 13-pause20 frame 23 = 730 + 752; 204 = 933 +
    954): a frame boundary is missed when more than a frame is lost. After an IR restart the reassembler should
    flush the open frame.
  - **Tool hang:** every run that had an IR restart hung at the end in `f1394_end` -> `f1394_stream_off` ->
    `pthread_join` (the USB thread stays in `libusb_handle_events` inside `pinnacle_fpkt_read_loop`; SIGINT does
    not help); killed, so the summaries of `13-pause5` / `13-pause20` are missing and their `.dv` files end at
    40 MiB (unflushed). `16-pause5b` ran under `script` (line-buffered) up to the hang. Runs without a restart
    end normally. `fw-power cycle` brought the 500 back each time.
- **Playout side (vendor `MarvinPlayoutDV` on the Deluxe):** once, the second connection of one playout session
  failed: the 500 connected oPCR[0], the deck said "transmitting", then `EP 0x06 write failed (-1 of 26820 bytes,
  usb -7)` and the program exited (the Deluxe was root, `0xc000ffc1`); the 500's AV/C PLAY then got no answer
  (`09-pal`, 0 records). Not reproduced in the next session (two captures in a row fine, the 500 root then).
  playout.md "Hardware test results" has the same failure from its first session.

## 14. Round-8 fixes: dv HDL revision 4 and the host (2026-12-18; no device in this session)

**What the round-8 logs actually show:** the "~0.85 s of silence" after an overflow was not the FW3226:
revision 3's parser desynced at the cut packet (its fill trailer has b31 clear) and then discarded
everything until the tool's next **1 s** status poll restarted it (`16-pause5b.out`: 99 = 03 already at
3.1 s, records 2.1-3.1 s = 1,046 = 0.14 s of data; ContextControl c0008411 all along). The context
itself never stopped.

**HDL (dv revision 4, `fpga/dv/dv_ir.v`; registers 03 / 22 = 04):**
- A bad header (tcode, dataLength) or a bad trailer (xferStatus not "run, not dead": b31:29 = 100,
  b27 = 0) makes the parser **hunt**: it discards quadlets until one is a header of the stream (tcode
  0xA, the tag + channel of the last good header, dataLength 8-4087) and parses on from it; the trailer
  slot is checked for such a header too (a packet cut without trailer). No host restart needed.
- A bad trailer flags the packet just recorded: the next record is **type 3** (the host drops the
  damaged packet's blocks) and full (its DBC break shows the loss). 99 b0 = hunting (live, was sticky);
  **9b** = desync events (u8), read by the host as the overflow count.
- Build (`fpga/dv/build.sh`, dv.qsf SEED 1; seeds 1, 5, 10, 12 lint-clean, 3 not, 11 / 13 did not route):
  **2,876 / 2,910 LEs (99 %, 34 free; +25)**, 11 / 13 M4K, slack 8.02 / 0.82 ns at 30 MHz (Fmax 39.5 MHz),
  lint PASS crc **f70c41d6**; promoted to `out/dv.rbf` (manifest sha256 4cd12769..., 78,422 bytes; only the
  dv entry changed), revision 3 kept as `out/dv_rev3.rbf` (crc 0c5ee4a4).

**Simulation** (`fpga/sim/pci_model.v` `ir_ovf_mode`: 1 = the hardware behaviour: the packet that
overflows is cut, the rest of its payload and its trailer filled with `{0014, timeStamp}`, then
`ir_ovf_silence` packets lost whole; extra fill quadlets after the trailer; 2 = cut, no fill, no
trailer). `tb_dv_ir` adds three overflow runs and the bad-tcode case now expects a self-resync;
`check_dv_ir.py` checks that every cut packet's record is followed by a type 3 full record with the
right data (a packet swallowed by the hunt in mode 2 is allowed). Results (`run_dv.sh`, all variants
pass, `run.sh` all pass):

| Case | Result |
|---|---|
| cut + fill + fill trailer, 8 packets silence | 1 cut, 8 lost whole; 99 = 00 after, 9b +1; next record type 3, data exact |
| cut + fill + trailer + 5 more fill quadlets | 1 cut, 1 lost; resynced, 9b +1, type 3 |
| cut, no fill, no trailer | 1 cut, 1 lost, 1 packet swallowed by the hunt; resynced, type 3 |
| bad tcode | resynced at the next header (99 b0 clear), 9b +1, next record full |
| totals | 438 packets, 25 lost in the model FIFO, 3 cut, 428 records (4 type 3), 0 pkt_in drops, never dead |

**Mutation check:** the same bench against revision 3's `dv_ir.v` reproduces the hardware symptom:
99 = 03 stays after the first cut, 9b does not count, 413 of 684 expected records missing.

**Host:**
- `pin_dvrec`: type 3 un-places the previous record's DIF blocks (frame partial, `damaged_packets`);
  a block at or before the last placed position starts a new frame; at a DBC break the true loss is
  solved past the 8-bit DBC from the DIF positions (`packets_lost`, `frames_lost`, unique within
  2.56 s PAL / 4.3 s NTSC; unresolved: the frame is closed anyway); `pin_dvrec_reset` delivers the open
  frame. Test: frames 2-24 lost (6,550 packets PAL) resolve exactly, frame 2 not merged (the round-8
  merges 377 + 399 etc.).
- `pin_dvcap_wd` (pure, tested): restart on a desync lasting two 100 ms polls (revision 3: the first),
  a dead context, or silence (data came, then 300 ms with no record and no packet; doubling), at most
  one per 2 s and 20 in all. fw-dv-capture polls 99/9a/9b every 100 ms (was 1 s) and prints 9b steps.
- Raw decoder: Q4 = packets cut and filled (`fill_packets`, `CUT+FILL at byte N`); `--raw` now takes
  `--pause-ms`.
- **Exit hang:** `pinnacle_fpkt_read_loop` returns within 2 x 1 s of a stop even when libusb never
  completes a cancelled transfer (they are left behind, counted: `stuck_transfers`, `cancel_failed`);
  the tool waits at most 5 s for the reader; Ctrl-C works (1st clean end, 2nd stops the reader too, 3rd
  exits). The root cause (why the cancelled reads did not come back after an IR restart) is not known
  without the device: the counters will show it.

**Buffering / tolerance:** a host that reads nothing for T ms loses DV when T exceeds what is queued
plus ~3.3 ms (simulated: FX2 4 KB 1.06 ms, image 4 KB to 2.14 ms, FW3226 4 KB to 3.26 ms). fw-dv-capture
now queues **256 x 512 bytes per endpoint** (256 KB, ~70 ms of DV; was 64 = ~17 ms); `--pause-ms` keeps 4
(~1.1 ms) so the stall test still bites. The core's default (`pinnacle_fpkt_read_loop`: 16 x 64 KB per
endpoint) covers ~0.5 s. Measured in round 8 (4 reads queued): 1 ms pauses lossless; 5 and 20 ms pauses
mostly lossless too (more slack than simulated; not explained: the FX2 or the FW3226 may hold more), with
1-2 overflows per run. The summary now prints the reads queued and the longest time with none queued.

**Hardware recheck** (500 with our fw, Deluxe running `MarvinPlayoutDV -d <Deluxe> pal60.dv`):

```
T=build/<dir>/MarvinFpgaTool
$T fw-power cycle
$T fw-dv-capture fpga/dv/out/dv.rbf --secs 3                       # loads rev 4: 20-23 = 44 56 04 01, 9b = 00
$T fw-dv-capture --play --secs 30 --pause-ms 5 --out p5            # resyncs printed, 0 IR restarts, no merged frames
$T fw-dv-capture --play --secs 30 --pause-ms 20 --out p20          # same; the tool exits with its summary
$T fw-dv-capture --play --secs 5 --pause-ms 20 --raw ovf.txt       # an overflow raw (Q4: CUT+FILL), maybe 2-3 tries
$T fw-dv-capture --play --secs 60 --out clean                      # 256 reads queued: lossless, RESULT OK
```
Compare each `.dv` per frame against the source as in round 8: expected one partial frame (6 blocks
missing) per event plus the frames whose packets the FW3226 lost, no foreign blocks, no merges.
