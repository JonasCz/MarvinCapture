# Phase 3: DV/HDV playout + virtual deck in the dvout image (plan and status)

Date: 2026-12-19. Part of [own-bitstreams-plan.md](own-bitstreams-plan.md) (phase 3) and
[handoff-2026-12-17.md](handoff-2026-12-17.md) §6.3 / §8.8. Builds on the dv image ([dv-image.md](dv-image.md),
[phase2-dv-capture.md](phase2-dv-capture.md)), the host transport ([host-1394-transport.md](host-1394-transport.md)),
the packet format ([stream-format.md](stream-format.md)) and the vendor-path playout that already works on
hardware ([../playout.md](../reference/playout.md): packetizer `pout_cip`, AV/C target `pout_avc`, deck `pout_deck`,
plug registers `pout_csr`). Guesses are marked **(guess)**. Status: **plan written first, then built offline: HDL,
simulation, Quartus build + lint, host side, tool command, hardware script (sections 11-14). Nothing on
hardware.** No device was attached.

## 1. Decisions this rests on

- **Separate image `dvout`** (owner, 2026-12-19): the dv image has ~1 % LEs left. dvout = the dv image's PCI
  layer (tunnel, parked arbiter, target, events) + an isochronous transmit (IT) engine + the AT response path
  for the virtual deck. `dv` stays capture-only and unchanged; the core reloads the image on a mode switch
  (capture <-> playout), as it does between acap and aplay.
- **Design id 5, tag `D`,`O`** (registers 01, 20-21). Ids in use (stream-format.md, pin_fpkt.h): 1 dv,
  2 acap, 3 aplay, 4 araw, D pinmon, E test; 5 is the next free one. **To reconcile:** if another package
  took 5 in parallel, dvout moves; the id is one parameter (`DESIGN_ID` in `fpga/dvout/dvout.v`) and one
  constant on the host (`PIN_ITREC_DESIGN_DVOUT`).
- **IFCLK 30 MHz, PRST# released** (the FW3226 takes IFCLK as PCLK, <= 33 MHz), as dv. Manifest entry to add
  (lead): `("dvout", 0x5, "fpga/dvout/out/dvout.rbf", 30, 1)`.
- **Alt 2 of our FX2 firmware: EP2 + EP6 quad OUT (4 KB), no IN endpoint.** The FPGA never drives FD in
  dvout (FD is an input; SLWR and PKTEND are held low). Events, tunnel replies and notices do **not** go out
  over USB bulk: they are read over I2C from a drain port (section 6). Why: alt 2 is the only alt with 4 KB of
  OUT buffer, and the event traffic of a playout is small (AV/C, plug locks, self-IDs, AT status: a few KB/s at
  the very most), while the iso data needs the OUT bandwidth. **No firmware change is needed:** our firmware's
  alt handlers do not touch PRST# / PA3 (fx2-own-firmware.md §6), the host releases PRST# with LINE after the
  load (manifest policy), and the 48 MHz interlock does not apply at 30 MHz. Alt 1 (2 OUT + 2 IN, 2 KB each, the
  vendor's 1394 alt) would carry events on EP4/EP8 but is refused by our firmware by owner decision (8.9) and
  would need FD-bus sharing (`fx2_bus_arb`): kept as an open option (question 1).

## 2. Data path

```
host file -> pout_cip (DV 61883-2 / HDV 61883-4 packets: CIP, DBC, SYT/SPH, empty packets, one per cycle)
          -> pin_itrec (OUT records, rec_out framing, chunks alternating EP 0x02 / 0x06)
          -> USB bulk OUT -> FX2 EP2/EP6 quad (4 KB, AUTOOUT) -> FD bus (SLRD, FIFOADR, SLOE)
          -> fx2_out_rd -> rec_out (magic/seq check) -> dvout_it writer -> packet ring (M4K, 4 KB)
FW3226 IT DMA (one context, one packet per bus cycle):
          reads descriptor block k (region 0, synthesized by dvout_it from the ring's next packet)
          reads the packet (region 3: the ring) -> IT FIFO (4 KB) -> 1394 at the cycle
          writes the status of block k (region 0) -> dvout_it frees the packet's ring space
```

Flow control: the writer takes a record's payload only when the ring has room for it; until then rec_out and
fx2_out_rd stop (no SLRD), the FX2 OUT buffers stay full and the FX2 NAKs the host's bulk OUT, so nothing is
ever dropped on the OUT side. Pacing is the 1394 cycle clock: the FW3226 sends one packet per cycle, so the ring
drains at exactly the stream rate and back-pressure paces the host (as on the vendor path, playout.md).

## 3. OUT records (host -> FPGA; `fpga/common/rec_out.v` framing, as aplay)

Transport as aplay (aplay-image.md 3.1): alt 2, only whole 512-byte packets, chunks of C packets (C = reg 61 +
1, default 32 = 16 KB) alternating EP 0x02 / 0x06 starting with EP 0x02 after an IT reset; reg 60 b5 = EP2 only.
Records span packets freely; pad records fill a chunk.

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
| 1 | **iso packet** (one bus cycle) | the packet as on the wire: CIP header (8 bytes) + data, a multiple of 4 bytes, 0..1024 (DV 488, HDV 8 + 192 n, empty 8). Flags = the "next DBC" (DBC of this packet + its data blocks; for an empty packet its own DBC) |
| 2 | **underrun template** | 8 bytes: the CIP of an empty packet of the current format (wire order). The FPGA sends it, with the DBC byte replaced by the flags of the last packet it took, for a cycle the host did not fill (section 5). Sent once after each IT reset, before the first packet, and again at a format switch |
| 3-15 | reserved | read and discarded |

A wrong magic or seq8 sets a sticky framing error (as aplay; reg 64 b1, code b3:2: 1 magic, 2 sequence,
**3 bad packet length** (not a multiple of 4, or > 1024)); from then on every byte is read and discarded until
the IT reset. Overhead: 5 bytes per 488-byte DV packet (1.0 %); USB packets carry no header (the OUT path has
no CRC: bulk OUT is CRC-protected by USB itself).

## 4. IT descriptors synthesized from logic (OHCI 1.1 §9; Linux firewire-ohci's layout)

A ring of K = 16 descriptor blocks in region 0 at `IT_BASE` = offset 0x1000, block k at 0x1000 + 64 k (Z = 3,
48 bytes used, 64-byte stride). Values are PCI (little-endian) quadlets as in the IR descriptors of dv.v:

| Offset | Quadlet | Meaning |
|---|---|---|
| 0x00 | `0x0200_0008` | OUTPUT_MORE_IMMEDIATE: cmd 0, key 2, reqCount 8 (the isochronous header) |
| 0x04 | 0 | |
| 0x08 | `TGT_BASE + 0x1000 + 64 k \| 3` | skipAddress = the block itself (a lost cycle retries the same packet next cycle, as Linux) |
| 0x0c | 0 | |
| 0x10 | `spd << 16 \| tag << 14 \| chan << 8 \| 0xa << 4 \| sy` | isochronous header quadlet 0 (registers 62-63) |
| 0x14 | `dataLength << 16` | header quadlet 1: the packet's length (0 / 8 for an underrun, see 5) |
| 0x18, 0x1c | 0 | |
| 0x20 | `0x180c_0000 \| reqCount` | OUTPUT_LAST: cmd 1, s = 1 (status writeback), key 0, i = 0, b = 3, reqCount = length |
| 0x24 | dataAddress | region 3: `TGT_BASE + 0x30000 + byte offset in the ring` (0x000-0xfff); an underrun: + 0x8000 (the template) |
| 0x28 | `TGT_BASE + 0x1000 + 64 ((k + 1) mod 16) \| 3` | branchAddress, Z = 3: the ring never ends, **the context never runs dry** |
| 0x2c | 0 | xferStatus / timeStamp: the FW3226's status writeback lands here |

The host starts the context with `CommandPtr = TGT_BASE + 0x1000 | 3` after an IT reset (block 0 first).

**Assignment.** A block's content is decided at the FW3226's first read of any quadlet of the block whose number
is the next to assign (`asg`): it takes the next packet in the ring (a data or a host empty packet), or, when the
ring has none, becomes an **underrun block**. The decision is stored in a 16-entry block table (one M4K) and
every later read of that block (the FW3226 re-reads descriptors, phase2 Q5) returns the same. The first read is
answered from a bypass register (the table write and the read are in the same clock). Reads of a block that is
neither the next nor in flight are counted (reg 7e) and answered from the table as it is.

**Freeing.** The status writeback of block k (a write to offset 0x2c of the block) with event code
`ack_complete` (0x11) frees the ring up to block k's end and advances the free pointer (blocks complete in
order; a missing writeback is covered by the next one; an underrun block's end is the ring position after
everything taken before it, so host empties dropped for the debt are freed too). **A writeback with any other
event code frees nothing** and is counted (reg 71): a packet the FW3226 sends again from the skipAddress must
still find its bytes (review S3). Writes in region 0 >= 0x1000 that are not a status write (another offset of a
block, 0x1400-0xffff) are swallowed by the target and counted in reg 7e. The fallback "free block k when k + 2
is fetched" (reg 60 b3) was **not built** (LE budget): if the FW3226 writes no IT status, it needs a rebuild
(owner: wait for the hardware; fw-dv-out reports the case, section 15 Q3). The first data block's timeStamp
(76-77, 78 b0 = seen) is kept: a timeStamp is the cycle the packet went out in (seconds b15:13, count b12:0).
`ack_complete` as the IT success code is from OHCI 1.1 (memory; the standards folder is empty): if the FW3226
writes another code on success, reg 71 counts every writeback and nothing frees, which fw-dv-out reports.

## 5. Underruns, cycleMatch, timing

- **Underrun:** a block assigned with the ring empty sends an empty packet: dataLength 8, reqCount 8, the
  data from region 3 + 0x8000 = the underrun template (tag 2 record) with the DBC byte = the flags (next DBC) of
  the last packet taken, so the receiver sees a normal empty packet with a continuous DBC. **Before a template
  arrived** (after an IT reset) an underrun block is zero-length, never a CIP of zeros (review nit). Reg 60 b2 = send a
  zero-length packet instead (dataLength 0, no CIP; **(guess)** whether receivers accept it; reqCount 0 on an
  OUTPUT_LAST is untested on the FW3226). Counted (reg 6c), but only once the first data block has been assigned
  ("playing", reg 64 b4).
- **Debt:** an underrun moves every later packet one cycle later than the host planned, which would put the
  SYT / SPH time stamps one cycle off. So each underrun adds one to a debt (reg 70), and while the debt is
  above 0 the FPGA drops the next host empty packet at the head of the ring (counted, reg 6e): DV sends 20 empty
  packets per PAL frame (16.9 NTSC), HDV many more, so the stream is back on the host's cycles within a few ms.
  Reg 60 b1 = repay on (power-up off; the host sets it with b0). Measured in simulation: the repay runs at the
  host's empty-packet rate (PAL / NTSC about 1 per 16 cycles), so a 20-cycle stall is repaid in ~0.35 s; HDV
  repays faster. Long stalls take longer (the subagent's C model: 66 underruns ~ 1,000 cycles).
- **cycleMatch start** (FW322 data sheet Table 55, "the packet described by the context's first descriptor block
  is transmitted in the cycle whose number is in cycleMatch"; **(guess)** that the FW3226 honours it exactly as
  documented): the host reads the cycle timer, picks a start cycle S ~250 ms ahead, sets `pout_cip_set_cycle(S)`,
  sends the template and pre-fills (ring 4 KB + FX2 4 KB + its queued transfers), then writes
  `ContextControlSet = run | cycleMatchEnable | (S mod 32768) << 16`. The first data writeback's timeStamp
  (reg 76-79) must show cycle S (seconds low 3 bits + cycle). If the start was late (CycleTimer already past S
  when the start entry completed), the host stops and restarts with a later S (the context would otherwise wait
  up to 4 s for the 2-bit seconds to come round).
- **Bus reset:** isochronous cycles stop during the reset; a lost cycle sends the context to the skipAddress =
  the same block, so the packet goes one cycle later (the debt does not see this: SYT one cycle late per lost
  cycle **(guess)**: harmless for DV receivers, which re-time on the frame start). The plugs are cleared by the
  reset (IEC 61883-1): the virtual deck stops transmitting until a controller reconnects (pout_session's rule).

## 5a. Registers (I2C 0xf0; 00-1f common, 20-57 / 8e-94 as the dv image, dv-image.md section 3)

| Reg | R/W | Meaning (power-up) |
|---|---|---|
| 01 | R | design id 5 |
| 20-23 | R | `D`, `O`, HDL revision 1, build options |
| 60 | RW | IT control (00): b0 on (0 = IT reset: ring, OUT parser, block state, counters cleared), b1 debt repay, b2 zero-length underrun packets (else CIP-only from the template), b3 reserved (free on fetch k + 2: not built), b4 IT writebacks forwarded as events (debug), b5 EP2 only. FX2 PA3 high holds the engine in reset (reg 60 keeps its value). **Written only with the IT context stopped** (the host enforces it: fw-dv-out refuses, `p1394_tunnel_it_stop` leaves 60 alone when the context does not stop) |
| 61 | W | chunk length in packets minus 1 (1f); reads 0 |
| 62 | W | b5:0 channel, b7:6 tag (7f: tag 1, channel 63); reads 0 |
| 63 | W | b2:0 speed (OHCI spd), b7:4 sy (00); reads 0 |
| 64 | R | b0 on, b1 framing error (sticky), b3:2 code (1 magic, 2 sequence, 3 bad packet / template length), b4 playing (a host packet was assigned), b5 a packet pending in the ring (head position != committed position), b6 template received, b7 block overrun (sticky: assigned while 16 in flight) |
| 65 | R | b3:0 next block to assign, b7:4 next block to free |
| 66-67 | R | ring free quadlets, u16 (0..1024) |
| 68-69 | R | data packets assigned, u16 |
| 6c-6d | R | underrun blocks while playing, u16 |
| 6e | R | host empties dropped for the debt, u8 |
| 70 | R | debt (u8, saturating) |
| 71 | R | status writebacks whose event code is not 0x11: not freed (u8, sat.) |
| 76-77, 78 | R | the first data block's writeback timeStamp; 78 b0 = it came |
| 7e | R | odd fetches / writebacks (a block neither next nor in flight) and swallowed writes (region 0 >= 0x1000, not a block's 0x2c) (u8, sat.) |
| 80 | R | rec_out's expected seq8 |
| 81 | R | blocks assigned and not yet freed, b4:0 (saturates at 31: no writebacks at all; the fetch depth for Q4). Was "packets pending" (u8): that counter wrapped (review B1) and is gone |
| 9d, 9e-9f, a0-ff | R | the event drain (section 6) |

6a-6b, 6f, 72-75, 79, 7a-7d, 7f read 0 (dropped to fit: host empties assigned, the last writeback, records
and OUT packets counted, writebacks seen). The host's decoder (`pin_itrec_status_decode`) reads the block 60-81 as
the spec first had it; those fields read 0.

## 6. Events, replies and notices over I2C (the drain port)

dv_core's stream-0 records (type 1 reply, 2 / 3 event, 4 notice; host-1394-transport.md §5) go into a record
FIFO (2^EV_AW bytes: **1 KB = 2 M4K since the review fixes** (S5: with event hold on, 55 = 03, a full 512-byte
FIFO makes the target Retry AR writes, which may stall IT); 512 bytes before) that the host reads over I2C
instead of from a USB stream:

| Reg | R | Meaning |
|---|---|---|
| 9d | R | committed bytes waiting, saturated at 255 |
| 9e-9f | R | bytes popped so far, u16 LE (the host checks it continues; a gap = loss -> `p1394_tunnel_stream_loss`). Pad bytes (empty FIFO) pop nothing |
| a0-ff | R | **pop**: each byte read is the next record byte; 0x00 (a pad byte) when nothing is committed. Writes to a0-ff stay the queue port |

One I2C read from 9d of 3 + n bytes (n <= 57: the host's fx2fw binding takes 60 bytes per access) gets the fill level, the pop
count before this read and n bytes of the record stream. Records are committed whole, so an empty FIFO is at a
record boundary and the pad bytes never split a record. Register 04 b0 (streams) enables the FIFO (off =
flushed; events while off are discarded and counted in 90 or held with 55 b0, as dv). The I2C slave loads a
byte only after the master acknowledged the previous one, so a read pops exactly what it returns; a USB-side
failure after the FX2's I2C read loses those bytes, which the pop count shows.

## 7. PCI safety (the dv image's rules stay; what is new)

Unchanged from dv (dv-image.md §7, reviewed and hardware-tested): the master, the arbiter with GNT# parking,
the soft switch-off, readback faults, the keep-alive, the interlock, single-quadlet disconnect. New in dvout,
all in the **target** (`fpga/dvout/dvout_pci_target.v`, dvout's copy of `pci_target.v` with `IT_SRC = 1`; the
shared file is unchanged, section 12):

- Region 3 is claimed and **read**: the data comes from the ring M4K (or the template), registered like the
  RAM region (read address at A+1, AD driven at A+2 with TRDY#, PAR one clock later): the same timing as the
  region-1 RAM reads that are hardware-proven. No burst: one quadlet per transaction (disconnect with data).
- Region-0 writes at offsets >= 0x1000 (the IT status writebacks) are taken at once (TRDY#, never Retry: the
  IT engine always has room) and are not events (reg 60 b4 forwards them as events for debugging; then the
  event slot rules apply). Region-3 writes are not expected: they become events (visible to the host).
- **Reads are never Retried** (a Retry of an IT descriptor or data read could make the FW3226 miss its cycle).
- FD is never driven (input port, not in the lint allow-list); SLWR and PKTEND are constant 0. SLOE / SLRD /
  FIFOADR as aplay's reader (proven on hardware at 30 and 48 MHz), only while the IT engine is on and streams
  are allowed (PA3 interlock): **PA3 high stops the reader** (alt 0 / SET_CONFIGURATION: no SLRD into the
  loader FIFO).
- The PCI pads, their output enables, pull-ups and IOE registers are dv.qsf's, unchanged.

**Fable review before the first load (checklist):** (1) `dvout_pci_target` with `IT_SRC = 1`: region-3 reads drive
AD only between A+1 and the clock after the last data phase, TRDY#/STOP# together, PAR one clock behind, the
soft-off / kill paths unchanged; no new Retry on reads; the region-0 writeback path cannot stall a write
(TRDY# at once) and cannot lose an event in the slot. (2) `dvout_pci_target.v` / `dvout_pci_core.v` / `dvout_core.v`
against their originals (`diff`): only the IT_SRC / EV_I2C / identity additions; the shared files are untouched. (3) FD input
only, SLWR / PKTEND constant 0, SLOE only with FIFOADR settled (fx2_out_rd), reader held while PA3 is high.
(4) The lint allow-list = dv's minus FD. (5) The I2C drain pops only on acknowledged reads and never pops an
empty FIFO. (6) No path drives a PCI pad from the IT engine (it only feeds data to the target's AD mux).
(7) The descriptor values (section 4) against OHCI 1.1 §9 and the FW322 data sheet: a wrong descriptor makes the
FW3226 read the wrong place in our window, never outside it (every address it gets is `TGT_BASE` + region).

## 8. LE / M4K budget (EP1C3: 2,910 LEs, 13 M4K)

| Block | LEs (est.) | M4K |
|---|---|---|
| pci_core (master, arbiter, target + IT_SRC) | ~1,060 | 1 (target RAM) |
| regs_common (LEAN) | ~350 | - |
| dv_core own (queue, feeder, reply snoop, notices, registers) | ~430 | 1 (queue) |
| stream-0 record FIFO + I2C drain (instead of pkt_in: -760) | ~80 | 2 (1 KB) |
| fx2_out_rd + rec_out | ~150 | - |
| dvout_it: writer, ring control, head fetch, assignment, block table, descriptor mux, template, debt, writebacks, counters, registers | ~550 | 1 (table) + 8 (ring 4 KB) |
| **Total** | **~2,600 (89 %)** | **13 / 13** |

Measured after the build: section 13.

## 9. Host side

- **`src/engine/pin_itrec.{c,h}`** (new): the OUT record writer (tag 1 packets with their next-DBC flag, tag 2
  template, pads, chunk alternation EP 0x02 / 0x06, as `pin_aplay`), the CIP helpers (next DBC of a packet, the
  empty-packet template), the dvout register map and status decoding, and a C model of the FPGA's IT engine
  (ring, block assignment, underrun / template / debt) that the tests run the writer through.
- **Packetizer:** `src/playout/pout_cip` (already hardware-proven on the vendor path: DV PAL 300 data + 20 empty
  per 320 cycles, NTSC 250 per 266.93 cycles with an exact 4004/15 accumulator, SYT in the first packet of a
  frame at cycle + 3, HDV 0-3 source packets per cycle with SPH time stamps). Not duplicated.
- **Tunnel additions** (`p1394_transport_tunnel.*`): the image identity is configurable (`cfg.ident`, 'DV' or
  'DO'); an event drain io (`p1394_tunnel_io_i2c` with `drain = 1`: `poll` reads 9d..), the pop-count check;
  `p1394_tunnel_it_start(l, ctx, chan, cycle_match)` / `_it_stop` / `_it_status` (IT ContextControl 0x200 + 16 n,
  CommandPtr 0x20c + 16 n, IsoXmitIntMaskClear; the dvout reset sequence of section 10).
- **Virtual deck over the tunnel:** the existing target logic (`pout_csr`: oMPR / oPCR, compare-swap locks, FCP;
  `pout_avc` + `pout_deck`: PLAY / STOP / FF / REW / wind / transport state / timecode) behind
  `p1394_set_request_handler`; responses with `p1394_submit` (write / read / lock responses on the AT response
  context, FCP responses as block write requests on the AT request context; both already in the tunnel).
- **MarvinFpgaTool `fw-dv-out FILE...`**: load dvout, alt 2, PA3 low, link up over the tunnel with the AV/C ROM,
  the virtual deck, and the stream (section 10). Options: `--secs N`, `--play` (play at once, script mode),
  `--channel N` (local broadcast connection; default: wait for a controller to connect oPCR[0]),
  `--stall-ms N` (forced underruns), `--zero-len`, `--no-debt`, `--no-cycle-match`.
- AV/C timing: the deck must answer within 100 ms. Over the I2C tunnel an AT packet costs ~10-20 entries
  (~30 ms, round 5: "write response in 36 ms"), so an FCP command costs the write response + the FCP response
  ~70 ms plus the drain latency (estimate ~85-90 ms idle). **Owner: measure first.** Prepared (review S2):
  - per FCP command a log line (`pout_tun_link_cfg_t.log_each`, PIN_LOG_INFO, always on in fw-dv-out):
    `playout: FCP #n AV/C .. from NODE: write response X ms, FCP response 0x.. Y ms`, from the arrival in the
    request handler to the write response acked and to the FCP response acked;
  - the cheapest host-only mitigation, **off by default**: `fw-dv-out --fcp-batch` sets
    `p1394_tunnel_i2c_io_t.batch_max = 5`; the AT packet's RAM writes (descriptors + payload, op 5, which cannot
    fail on the PCI bus) then go through the queue port a0 **5 per I2C write** (our FX2 firmware takes 61 bytes
    per I2C write = 5 x 12, dv-image.md §9; the image's port takes 8). Checked per write: 30 = 31 before, both
    + n after, the last reply (33-3a) with the last tag and ok; the per-entry reply records on the drain (type 1)
    are checked by the tunnel (a bad one: `replies_bad` + a warning). The OHCI register writes (context clear,
    CommandPtr, run) stay one entry each. Counters `batch_writes` / `batch_entries`. An I2C write count
    estimate: ~4 transfers per entry unbatched, ~4 per 5 entries batched (guess: ~2-3x faster AT sends);
  - the A/B in round 13 (`round13-dvout.sh 2ab`: AVC_N commands each, batching off then on).
  Next if it fails: the FPGA fast path of handoff §8.8 (write responses to FCP), or alt 1 (question 1).
- **Threads (review S1):** fw-dv-out runs the session (tape read, pout_cip, pin_itrec, IT start / stop, the
  once-a-second register polls) on a producer thread (`src/playout/pout_runner.{c,h}`, reusable by the app),
  and pumps the link every ~1 ms on the main thread (`pout_tun_link_pump`), so an FCP command no longer waits
  a frame period or an OUT back-pressure wait. Every tunnel / I2C use is under one fair link lock; the deck and
  the tape are under the session's deck lock (`pout_session_cfg_t.deck_lock`); lock order link, then deck;
  back-pressure waits hold no lock. Single-threaded use (dry run, tests) is unchanged. Test:
  `tests/playout/test_pout_runner.c` (the pump keeps running at its rate while the producer is blocked).
- **Status (review S5 / S6):** the per-second line shows `ev` (9d, drain fill) and `target retries` (3d, the
  status word's target Retry count: event FIFO full with hold on), the blocks assigned / freed (65) and in
  flight (81), bad writebacks (71) and odd ones (7e). The case "the FW3226 writes no IT status" (no first
  writeback, free pointer 0, data blocks assigned, underruns rising, ring full, after 0.5 s running) is fatal
  with "the FW3226 writes no IT status: see phase3 doc open question 3"; writebacks with event != 0x11 are
  reported from 71.

## 10. Start / stop sequence (host)

1. Load dvout (30 MHz, PRST# released), alt 2, LINE PA3 low; reg 04 = 01 (drain on), 55 = 03 (hold events,
   fault notices); link up (`p1394_link_init` over the tunnel with the drain io; AV/C ROM).
2. IT reset: 60 = 00 (clears the ring, parser, block state, counters), re-select alt 2 (FIFORESET: stale OUT
   packets gone), 60 = 03 (on, debt repay), 61 = chunk - 1, 62 = tag 1 << 6 | channel, 63 = speed.
3. Template (tag 2) and the first packets; the ring and the FX2 fill; the writer thread keeps transfers queued.
4. CycleTimer read; `ContextControlClear` all; `CommandPtr = TGT_BASE + 0x1000 | 3`; IsoXmitIntMaskClear;
   `ContextControlSet = run | cycleMatchEnable | S << 16`; check active, S not passed.
5. Running: poll 64-81 and the drain; the virtual deck answers AV/C between polls.
6. Stop: `ContextControlClear run`, wait !active; 60 = 00; the writer stops.

## 11. What was built

| Part | Files |
|---|---|
| Plan | this file |
| HDL | `fpga/dvout/dvout.v` (top: pads, PA3 sync, dv_core with EV_I2C / IT_SRC / identity, the IT engine), `fpga/dvout/dvout_it.v` (OUT reader + rec_out, the writer, the ring, the head, block assignment / table / template, debt, writebacks, descriptor and register muxes; `dvout_ram`: an explicit M4K with byte enables), `dvout.qsf` / `dvout.sdc` / `pads.sh` / `build.sh` |
| dvout's copies of shared HDL | `fpga/dvout/dvout_pci_target.v` = `pci_target.v` + `IT_SRC` (region-3 reads from syn_data, region-0 writes >= 0x1000 to the writeback port without Retry) and the port `syn_rgn`; `dvout_pci_core.v` = `pci_core.v` + the ports `syn_rgn`, `wb_fwd`, `wb_we`, `tgt_active`, `tgt_ad_oe`; `dvout_core.v` = `fpga/dv/dv_core.v` + `DESIGN_ID`, `IDENT`, `X_LO` / `X_HI` (the extension window), `IT_SRC`, `EV_I2C` (the I2C drain instead of pkt_in). Every new parameter defaults to dv's behaviour, so the copies can be folded back into the shared files when dv is rebuilt anyway (see below) |
| Simulation | `fpga/sim/tb_dvout.v`, `check_dvout.py`, `dvout_gen.c` (the host stream from the real `pout_cip` + `pin_itrec`), `run_dvout.sh`; `fpga/sim/pci_model.v`: an IT DMA engine for context 0 (inert unless its run bit is set) |
| Host (package subagent) | `src/engine/pin_itrec.{c,h}` + `tests/engine/test_pin_itrec.c`; `src/core/p1394_transport_tunnel.{c,h}` additions (identity, drain io, IT start / stop / status, cycle timer, dvout IT set-up) + `tests/test_p1394_tunnel_it.c`; `src/playout/pout_tun_link.{c,h}` + `tests/playout/test_pout_tun_link.c` (the virtual deck over the tunnel); `tests/playout/test_pout_cip_std.c` (pout_cip vs IEC 61883-1/-2 and the HDV layout); `src/cli/marvin_fpga_dvout.{c,h}` + `fw-dv-out` in `marvin_fpga.c` |
| Hardware script | `scripts/hw/round13-dvout.sh` |

## 12. Simulation (`fpga/sim/run_dvout.sh`, ~10 min; `quick` = pal only)

The whole image against the FW3226 model's IT DMA, the FX2 OUT model and the PCI contention checker; the host
stream is dvout_gen's (the real packetizer and record writer). All five runs PASS: 0 pci_check, parity, FX2
model errors; SLWR / PKTEND never driven, no SLRD while PA3 is high; no IT writeback Retried; IT context never
dead; the drain's pop count continuous, its records parse and hold the bench's DMA writes (6 + 1 quadlets);
first data writeback timeStamp = the cycleMatch start S in every run.

| Run | Stream | Result |
|---|---|---|
| pal | DV PAL 1 frame, chunk 4, fetch depth 2 | 320 / 320 host packets byte-exact, host packet i in cycle S + i, 0 underruns before the end (the 44 after it are the ring running dry) |
| pal_stall | PAL 2 frames, the host stalls 2.5 ms at packet 200 | 600 / 600 data packets exact and in order, 24 underruns (CIP-only, DBC = the next data packet's), 24 host empties dropped, debt back to 0 before the end, the last data packets on their planned cycles |
| pal_stall_zl | PAL 1 frame, 1.5 ms stall, zero-length underruns, no repay | 300 / 300 data exact, the underruns zero-length, later packets stay late (no repay, as configured) |
| ntsc_reset | NTSC 1 frame, chunk 2, fetch depth 4, slow DEVSEL# + 3 wait states, a 6-cycle bus reset after 100 cycles | 250 / 250 exact; after the reset every packet 6 cycles later, nothing lost or repeated |
| hdv | HDV ~25 Mb/s (166 TS per 40 ms), chunk 8, fetch depth 3, fast DEVSEL# | 166 / 166 data packets exact, 196 empties with the right DBC |
| pal_blank (B1) | 2 blank PAL periods (640 empties; the ring holds 341) pre-filled before the start, then 1 frame | 1002 / 1002 host packets in cycle S + i, 300 / 300 data exact, 0 underruns before the end. **The same run on the pre-fix HDL fails** (0 of 300 data sent, 617 underruns: the 8-bit counter read 85 with 341 pending) |
| pal_badwb (S3) | PAL 1 frame; the model writes every 7th IT status with event 0x1b | 51 bad writebacks counted in 71 (not freed), 300 / 300 data exact, the ring empty at the end (the next good writeback frees past them) |

After the review fixes (2026-12-19): all 7 runs PASS with EV_AW = 10 (1 KB event FIFO); the checker also
requires 71 = the model's bad writebacks, 7e = 0, and 76-78 = S for the first host packet (the HDL's "first data
block" is the first block that took a host packet, data or empty). `run_dv.sh` (pci_model.v gained an inert
`it_bad_every` knob): see section 16.

**Why copies, not parameters in the shared files (measured):** the first version put the dvout changes into
`pci_target.v`, `pci_core.v` and `dv_core.v` as parameters with today's defaults. The dv benches all passed
(`run_dv.sh` 8 variants, `run.sh` all), but a dv rebuild from those files (seed 1, as promoted) gave a
different netlist (2,866 LEs placed instead of 2,876) that **failed to route**: at 99 % any edit of a file in
the dv netlist moves the fit. So the shared files are back to their state at this package's start (byte
identical) and dvout carries its own copies; `fpga/sim/pci_model.v` (sim only: the IT DMA engine, inert unless
its run bit is set) is the only shared file changed, and `run_dv.sh` / `run.sh` pass with it. Folding the copies
back into the shared files is a choice for the next time dv is rebuilt anyway (e.g. the drive / slew table),
with a seed search for dv then.

## 13. Build (Quartus 11.0, VM `re`, `fpga/dvout/build.sh`, IFCLK 30 MHz)

| Image | LEs | M4K | Setup / hold slack (30 MHz) | Fmax | Lint |
|---|---|---|---|---|---|
| **`out/dvout.rbf` after the review fixes (2026-12-19, seed 7)** | **2,863 / 2,910 (98 %, 47 free)** | **13 / 13** (target RAM 1, queue 1, event FIFO 2 (1 KB), block table + template 1, ring 8) | +6.90 / +0.82 ns | 37.8 MHz | PASS with the per-image drive table (`--drive dvout`), both gates + tristate, **crc 84fde66c** (= out/dvout.rbf.lint) |
| before the fixes (seed 3, superseded) | 2,866 | 12 / 13 | 6.90 / 0.82 ns | 37.8 MHz | crc a01bd83d (old lint), 0c8b952f (the drive-table lint, rebuilt by the FPGA-fix agent) |

sha256 d60b5491ec4902ed6f152d9da92d862e00aab4508972622438a2ec68c56d817c, 78,422 bytes (the manifest
needs regenerating: lead). **Seed:** with the fixes and EV_AW = 10, seed 3 routes (2,863 LEs) but fails the
lint's bitstream gate on pad 50 (1 bit off, the known seed sensitivity), seed 5 does not fit (fitter: can't
fit), **seed 7 is lint-clean**: built with `SEED=7 fpga/dvout/build.sh`; **dvout.qsf still says SEED 3 and
must get SEED 7** (the qsf is the FPGA-fix agent's / lead's file). EV_AW = 9 (512 bytes) also fits: 2,852 LEs,
12 M4K, lint PASS at seed 3 (crc 8065137f), if the 1 KB FIFO has to go again. The removed 8-bit packet
counter paid for most of the wider FIFO and the new checks.

Older notes (the first build): No unconstrained paths, no critical warnings. Seed 1 also routes
(2,866 LEs) but fails the lint's bitstream gate on pad 50 (unused, 1 bit off: the known seed sensitivity of the
dv images); seed 5 is lint-clean too (crc 3472ec03, slack 5.38 ns); dvout.qsf has SEED 3. The build after
moving dvout's module copies into fpga/dvout (section 12) gave the same bitstream, byte for byte. Placement and routing take ~20 min in the loaded VM (98 %). **Manifest
entry to add (lead):** `("dvout", 0x5, "fpga/dvout/out/dvout.rbf", 30, 1)`; `fpga/dvout/out/` needs a
`.gitignore` line like the other images.

Fitting took trims (map 4,102 -> 3,6xx LEs): the ring and the block table as explicit M4Ks with byte enables
(no read-during-write pass-through logic, no write shift register), the template in the block table's M4K
(words 16-17), ring positions of 11 bits (the data address is the ring offset, a wrap marker at the ring's
end), the fetch k + 2 fallback, some counters and read-backs dropped (section 5a), the event FIFO 512 bytes,
`CYCLONE_OPTIMIZATION_TECHNIQUE AREA`.

Lint: the dv allow-list minus FD (`pads.sh`), `--tristate` on every PCI pad, 24 mA everywhere (this
worktree's lint). **Per-image drive / slew table entry for dvout** (the lint being reworked in the main
checkout): PCI pads 24 mA fast; SLRD 127, SLWR 128, PKTEND 130, FIFOADR 131/132, SLOE 133 24 mA slow (a 30 MHz
image; set in dvout.qsf); SDA 143 4 mA slow per the table (left at 24 mA here, the lint in this worktree only
allows minimum current on 57/61); FD not driven.

## 14. Hardware test plan

`scripts/hw/round13-dvout.sh [--dry-run] [--conf FILE] [--out DIR] STEP` on `round13-lib.sh` (review S4):
roles `DV_TX` (the dvout box, default 500) and `DV_RX` (the dv capture box, default deluxe) as model[@SELECTOR];
only the hash-pinned images load (no `--dev-image`); `set -euo pipefail`, a failed load or run stops the script.
Steps: 1 load + identity; 2 link + ROM + AV/C over the drain (every FCP < 100 ms); **2ab the FCP latency A/B:
batching off, then `--fcp-batch`, AVC_N (40) commands each, per-command lines summarised (max / mean)**;
3 IT alone (cycleMatch: first writeback = S, fetch depth from 81, 71 / 7e = 0; "no IT status" = stop);
4 / 5 / 9 DV PAL / NTSC / HDV captured byte-identical; 6 the virtual deck driven by the capture box (oPCR
connect, PLAY / STOP); 7 forced underruns 5 / 20 ms, then zero-length + no repay; 8 bus reset mid-stream,
**issued by the capturing process itself** (`fw-dv-capture --bus-reset-at 10`: a second process opening the
capture box would raise PA3 and reset its image); 10 the vendor deck as the reference; 11 a camcorder (owner).
Pass criteria are in the script, per step; a summary line per run in OUT/summary.txt.

**Before the first load (Fable review):** the checklist of section 7, plus: `fw-dv-out`'s
sequence (alt 2, PA3, PRST# released at 30 MHz only, the IT stop before the IT reset, layer off at the end).

## 15. Open questions

1. **Alt 2 + I2C drain vs alt 1 (EP4/EP8 IN for events):** alt 2 needs no firmware change and keeps FD
   undriven; alt 1 would give events on USB (lower AV/C latency) but needs our firmware's alt 1 (refused by owner
   decision 8.9) and the FD-bus arbiter. Owner: keep alt 2 unless AV/C latency fails on hardware.
2. Does the FW3226 honour cycleMatch exactly (data sheet: yes)? First data writeback timeStamp = S tells.
3. Does it write the IT status (s = 1) as OHCI says (one writeback per block at 0x2c, event 0x11 on success)?
   If not: the free-on-fetch fallback (reg 60 b3) needs a rebuild (owner: wait for the hardware). fw-dv-out
   stops with "the FW3226 writes no IT status: see phase3 doc open question 3" (ring full, data assigned, every
   later block an underrun, no first writeback, free pointer 0, 81 = 31) and reports writebacks with another
   event code from 71 (then nothing frees either).
4. How far ahead does it fetch IT descriptors (K = 16 assumes < 15 blocks in flight; reg 7e counts reads of
   blocks that are neither next nor in flight; the in-flight depth is visible as asg - done, reg 65)?
5. IT payload byte order: AD[7:0] = the first byte on the wire, as measured for IR (phase2 Q2) **(guess for IT)**.
6. Zero-length packets (reg 60 b2) vs CIP-only empty packets for underruns: which do receivers prefer? Default
   CIP-only (what a camcorder sends).
7. Speed: S100 by default (as the vendor playout and the vendor's captures); S400 only if the receiver path does.
8. SYT: pout_cip puts the frame's SYT at transmit cycle + 3 with offset 0; the vendor playout sends SYT ffff and
   was captured fine by our dv image. A camcorder recording from our stream is the real test.

## 16. Pre-hardware review (Fable, 2026-12-19): findings and fixes

| # | Finding | Fix |
|---|---|---|
| B1 | `pend` (8 bits) wrapped: 341 empty packets fit the ring, so after a STOP-before-PLAY pre-fill the head fetch stopped and every block underran | `pend` removed: pending = head position != committed position (11-bit positions); reg 81 = blocks in flight. The C model (`pin_itrec_model`) now mirrors the HDL's widths (11-bit positions, the 1024-quadlet ring with wrap markers, infl 5 bits saturating, u8 / u16 counters, registers that read 0). New: sim `pal_blank` (640 empties then data; fails on the old HDL, passes now), model tests with 450 / 1000 empties first |
| S1 | AV/C served once per frame while transmitting | producer thread + continuous pump (`src/playout/pout_runner`), link lock, deck lock (section 9) |
| S2 | FCP latency ~85-90 ms (estimate) | owner: measure first. Per-command latency lines, `--fcp-batch` (off by default), the A/B step 2ab (section 9) |
| S3 | a writeback with event != 0x11 freed the ring | free and advance only on 0x11 at offset 0x2c; others counted (71); sim `pal_badwb` |
| S4 | round13-dvout.sh | on round13-lib.sh, roles, no `--dev-image`, set -e, bus reset from the capturing process (`--bus-reset-at`) |
| S5 | full 512 B event FIFO with hold on Retries AR writes | EV_AW = 10 (1 KB, 13 / 13 M4K); 9d and the target Retry count (3d) in the per-second status |
| S6 | no IT status at all | reported clearly and fatal in fw-dv-out (section 15 Q3); `infl` saturates |
| nit | status write offset | only offset 0x2c of a block is a status write |
| nit | swallowed writes 0x1400-0xffff | counted in 7e (with odd fetches / writebacks) |
| nit | 60 b4 only with the context stopped | host-enforced: fw-dv-out refuses a reg-60 write while the context runs; `p1394_tunnel_it_stop` now checks active after the halt and leaves 60 alone when the context does not stop (it used to write 60 = 00 anyway) |
| nit | `tmpl_ok` | an underrun before the template arrived is zero-length (never a CIP of zeros) |
| nit | NTSC SYT offset 0 | `pout_cip` dv_syt: the frame's exact start (4004/15 cycles per frame) as the cycle offset, delay 2 cycles for NTSC (T_M - send = 2..2.93 cycles, inside 61883-2's 450 us for every frame; 3 + frac would reach 491 us), PAL unchanged (3 cycles, offset 0). Basis: IEC 61883-1 / -2 from memory and libiec61883's offset accumulator (the standards folder is empty); tests check SYTs exactly one frame period apart and the 450 us window |
| nit | stale GUESS at the drain reader | comment now says what the HDL does |
| nit | lint crc in section 13 | reconciled with out/dvout.rbf.lint (84fde66c) |

Results: dvout sims 7 / 7 PASS (section 12); `run_dv.sh` SIM PASS (with the inert pci_model knob; the dv sources then held other agents' uncommitted edits); ctest 137 / 138 (only
images_manifest_current: the manifest is regenerated by the lead); build section 13. Tool tests: tunnel batching
(`test_p1394_tunnel_it`: 5 + 5 + 2 per write, a dropped entry is an error, a stop that fails leaves 60 alone),
`test_pout_runner`, `test_pin_itrec` (B1, S3, S6 cases).

## 17. The app path and round 13's open points (fixes agent, 2026-12-19 / 20)

- **One engine:** `src/engine/pin_dvout.{c,h}` (lib `pinnacle_dvout`) is fw-dv-out's former body; MarvinFpgaTool
  `fw-dv-out` (`src/cli/marvin_fpga_dvout.c`: options and gates) and the app (`pin_dvplay_*` in pin_api.h,
  `src/engine/pin_dvplay.c`; the program **MarvinPlayoutDV**, owner 2026-12-20: a separate executable, not a
  MarvinCaptureCLI verb) run it. dvout is no longer a reserved mode. Root hold-off stays set in the engine.
- **FCP batching on by default** (`--no-fcp-batch` for the A/B).
- **STOP underruns (handoff-2026-12-19 problem 4b), root cause:** the producer took the link lock every period
  (bus-reset count, tx) and the per-second IT status; an FCP exchange on the pump (the STOP answer, ~60 ms)
  blocked it longer than the ~49 ms of DV queued ahead, so ~90 cycles went empty while frames were queued (FAIL).
  Now the pump publishes the link state after each pump and reads the IT status itself; the producer takes the
  link lock only for IT reset / start / stop and a bus reset's re-scan.
- **Bus reset = keep running (owner):** the IT context stops, the virtual deck keeps running; on reconnection the
  frames it played meanwhile are not sent and counted ("N frame(s) not sent ... intended, not a loss"). The
  receiver (fw-dv-capture, `pin_dvrec_bus_reset`) counts the gap after a reset apart from loss. The skipped frames
  were never packetized, so the receiver's DBC gap only shows the packets in flight at the reset.
- **OUT writer:** stops on a libusb event-handling error; an unplugged unit = PIN_ERR_UNPLUGGED.

Hardware, Linux host, 700 (...60200246, dvout) -> 500 (...61702907, dv capture), 2026-12-20, file: 60 s PAL
(ffmpeg testsrc2, 1500 distinct frames), `round13-dvout.sh` with this build:

| Step | Result |
|---|---|
| 2ab FCP latency, 40 AV/C commands each | unbatched (A): mean 76.2 ms, max 85 ms; **batched (B, default): mean 52.5 ms, max 58 ms**, 0 over 100 ms (round 13: 91-93 / 63-65 ms) |
| 4 PAL, channel 63, script mode | sender RESULT OK (underruns 54, 0 while data was queued); receiver 746 frames, 0 loss: 745 byte-identical in sequence + the cut last frame (edge) |
| 6 virtual deck: PLAY / STOP from the capture box | **RESULT OK: underruns 56, 0 while data was queued** (round 13: 88 while queued, FAIL); AV/C max 49 ms; 422 frames identical + the cut edge |
| 8 bus reset at 10 s from the capturer | sender: "the deck ran on from frame 175 to 185, 10 frame(s) not sent", RESULT OK; receiver: RESULT OK, "bus resets (not loss): 1 gap, 387 packets / ~1 frame not received, 1 frame cut"; 535 frames identical, in order on each side of the gap |
| MarvinPlayoutDV -d usb:1-8 --for 20 pal60.dv, fw-dv-capture --play on the 500 | exit 0, "Ended: 380 frames sent; AV/C answers max 47 ms"; 373 frames captured, 372 byte-identical in sequence + the cut edge |

The remaining underruns (54-58 per run) all come after the last data (the deck stopped or the file ended).
