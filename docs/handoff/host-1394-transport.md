# Host 1394 stack: the transport interface (handoff 6.1 item 5)

Date: 2026-12-18. Status: **built and unit-tested without hardware**; nothing in the shipping app
paths changed behaviour (proved byte for byte, section 3). Guesses are marked **(guess)**.

## 1. What changed

`src/core/pinnacle_1394.c` (reads, locks, AV/C sync and async, topology, bus reset, root, plugs,
identity, config ROM build) no longer talks to EP 0x02 / EP 0x84 itself. It calls a **transport**:

| File | What |
|---|---|
| `src/core/p1394_transport.h` | the ops table, the `p1394_rx_*` calls a transport makes for what arrives, OHCI 1.1 register / bit names, the self-ID parser, AR record lengths |
| `src/core/pinnacle_1394.c` | the stack, transport-independent |
| `src/core/p1394_transport_vendor.c` | the vendor FPGA image: the old code moved unchanged (`p1394_parse_ep84`, `p1394_send`, `p1394_send_it`, link init, IR, `p1394_vendor_alive`) |
| `src/core/p1394_transport_tunnel.{c,h}` | our dv image: OHCI over the PCI tunnel, host memory = the image's target, DMA writes as event records |
| `src/core/p1394_transport_i2c_fpkt.c` | binds the tunnel's I2C access to `pinnacle_fpkt_read/_write` (vendor config ops) |
| `tests/test_p1394_vendor.c`, `tests/p1394_vendor_emu.{c,h}` | golden test: the vendor transport sends the same bytes as before the split |
| `tests/test_p1394_tunnel.c`, `tests/p1394_ohci_model.{c,h}` | the tunnel against a model of the dv image's PCI layer + FW3226 + a camera |

`p1394_init()` selects the vendor transport (so every existing caller is unchanged; a zero-filled
`pinnacle_1394_t` also falls back to it). `p1394_set_transport()` / `p1394_tunnel_attach()` select
another. The public `pinnacle_1394.h` API is the same; new fields at the end of `pinnacle_1394_t`:
`tp`, `tp_ctx`, `bus_resets`, `bus_generation`.

### The ops (p1394_transport.h)

| Op | Vendor | Tunnel |
|---|---|---|
| `reg_write(off, val)` | type-2 message | memory-write cycle at BAR0 + off |
| `reg_read_send(off)` | type-3 request; the reply comes through a later pump | memory-read cycle; the value is posted at once (`p1394_rx_reg_reply`) |
| `pump(timeout)` | blocking EP 0x84 read + `p1394_parse_ep84` | `io.poll` (event records) + AR buffer re-arming |
| `at_send(hdr, len, payload, plen)` | descriptor block via type-8 RAM write, one slot | descriptor block via entry op 4 into the target RAM; AT **request or response context by tcode** |
| `link_init` | MarvinBus64's sequence (docs/startup.md) | OHCI 1.1 bring-up done by the host (section 4) |
| `phy_read / phy_write` | NULL = generic PhyControl (the vendor's exact messages) | PhyControl with rdDone / rdAddr check and wait for wrReg to clear (OHCI 5.12) |
| `ir_start / ir_stop` | vendor IR context 0 | NULL (phase 2) |
| `self_ids` | NULL | the self-ID buffer shadow, so topology counts nodes from the packets |

What a transport reports: `p1394_rx_ar_packet(response?, record)` (OHCI AR format), `p1394_rx_reg_reply`,
`p1394_rx_at_status(evt)`, `p1394_rx_bus_reset(gen)`. A bus reset makes a quadlet read / lock that
waits for its response fail **at once** (no response comes after a reset); the vendor transport never
reports one, so its timing is unchanged.

## 2. Layers under the tunnel (all pluggable)

```
pinnacle_1394.c  (stack)
   | p1394_transport_ops_t
p1394_transport_tunnel.c  (OHCI bring-up, AT, AR reassembly, self-IDs)
   | p1394_tunnel_io_t { entry(e, r), poll(l, ms) }
   |-- tests: p1394_ohci_model (entry + events directly)
   |-- p1394_tunnel_io_i2c(): pciprobe's entry protocol over
   |      p1394_tunnel_i2c_t { write(reg, buf, n), read(reg, buf, n) } on slave 0xf0
   |         |-- today: p1394_tunnel_i2c_fpkt() = pinnacle_fpkt_write/_read (vendor config ops 01/02)
   |         |-- own FX2 firmware: EP1 ops 0x50 I2C_WRITE / 0x51 I2C_READ (fx2fw/include/fx2fw_proto.h)
   |             -> a 20-line adapter, not written yet (the firmware's host side is not in the core yet)
   `-- event records: io.poll feeds p1394_tunnel_record(), or hand p1394_tunnel_on_fpkt_record
       to pin_fpkt as its on_record callback (stream type 2; types 2 / 3; 1 = replies and 4 = notices ignored)
```

Nothing above `p1394_tunnel_i2c_t` knows vendor op codes.

## 3. Vendor transport: unchanged, and proved

`tests/test_p1394_vendor.c` runs one scenario over the whole public API (link init, quadlet read,
camera search, identity, connect / disconnect, sync AV/C quadlet + block, bus reset, take_bus_reset,
ensure_root, IR start / stop, register read / write, async AV/C, non-blocking register read) against
an emulator of the vendor image and hashes every EP 0x02 byte and every API result. The expected
values (90 writes, 2340 bytes, FNV `eb02b15d9b0ed5a1`, results `9af72b757b2770ed`) were produced by
the **pre-split file (commit 3e3183a) compiled against the same emulator** (scratch harness with a
stubbed `libusb_bulk_transfer`); the split code gives identical values. `tests/test_p1394.c` passes
unchanged. Change those constants only for an intended change of the vendor path.

## 4. Tunnel transport: what the host does

`p1394_link_init()` with the tunnel (each step names itself in `l->step`):

1. **PCI set-up** (`cfg.pci_setup`, default on): control = clear fault, then enable; config Command = 0,
   BAR0 = `cfg.bar0`, Command = memory; **IntMaskClear = all at once** (INTA# shares FX2 FLAGD,
   phase1-pci §6); Command = memory + bus master; control = enable | park GNT# | target.
2. **OHCI**: HCControl softReset, poll until it clears; IntMask / IntEvent clear; **LPS**, then poll
   HCControl.LPS and BusOptions != ffffffff (SCLK; on the 500 it came at once, phase1-pci 12.z3).
3. HCControlClear noByteSwapData + postedWriteEnable (payloads in wire order like the vendor; no
   posted writes); LinkControl = rcvSelfID | rcvPhyPkt | cycleTimer (| cycleMaster, vendor default);
   async request filter: all nodes; **physical request filters cleared** (the FW3226 must never master
   to an address outside the target); ATRetries (vendor value); SelfIDBuffer = region 2.
4. **Config ROM**: `p1394_config_rom_build` (same ROM as the vendor path, `rom_avc_unit` honoured),
   big-endian into the target RAM, ConfigROMhdr / BusOptions / GUID registers, ConfigROMmap.
5. **AR contexts**: two INPUT_MORE descriptors each (buffer-fill, branch to each other, Z = 1), run.
6. IntEvent clear; HCControlSet **linkEnable** | LPS | **BIBimageValid** (guess: OHCI 1.1 answers
   config ROM reads only with it).
7. **PHY** (through PhyControl): reg 4 |= link active + contender; ports in `phy_disable_ports`
   (vendor: 1 and 2) disabled (reg 7 = port, reg 8 = 1); reg 1 IBR + gap 63 (RHB kept).
8. Wait 12 ms, drain events, `p1394_read_topology` (NodeID / SelfIDCount; node count from the parsed
   self-IDs when they are complete), IntEventClear busReset.

**AT**: one packet at a time per context, cold-started like the vendor path (ContextControlClear run;
descriptor block + payload into the RAM with op 4; CommandPtr = block | Z; Set run|wake). Request
tcodes use the AT request context, response tcodes (write responses we owe) the **AT response
context** (the vendor sends both on the request context). Its xferStatus is the event at the block's
last descriptor + 12. **After a bus reset** busReset is cleared before the next AT packet (OHCI: the HC
flushes AT packets while it is set).

**AR**: the write-through quadlets are reassembled **in write order** (a packet may cross from one
buffer into the other); `p1394_ar_record_len` cuts records (tcode, data_length, trailer). A descriptor
writeback with resCount 0 queues a re-arm (resCount = reqCount by op 4, done in pump / at_send, never
from inside the record callback). After a lost record (`p1394_tunnel_stream_loss`) or a write at an
unexpected address, the stream waits for the next resCount writeback, whose fill level is a packet
boundary, and restarts there: a loss costs the packet in progress, nothing more.

**Self-IDs / bus reset**: writes into the self-ID buffer fill a shadow; the first packet quadlet
(offset 4) starts a new set; the header (offset 0) reports the reset with its generation (header first
or last both work, (guess) which one the FW3226 does). The synthesized bus-reset packet in AR request
(tcode E, event 09, generation in quadlet 2 bits 23:16) reports it as well; the same generation is
counted once.

## 5. Assumptions about the dv image (to reconcile with fpga/dv)

All in `p1394_tunnel_config_t`, defaulted by `p1394_tunnel_config_default()`:

| Item | Assumed | dv_core.v draft (read 2026-12-18) |
|---|---|---|
| Configuration address | register number, no IDSEL bit (`cfg_base` 0; IDSEL strapped) | - |
| BAR0 | `0x0200_0000` (guess: any 4 KB-aligned address outside the target window) | host's choice |
| Target window | `TGT_BASE` `0x0100_0000`, region n at + n << 16 | `TGT_BASE = 32'h0100_0000` (agrees) |
| Region 1 RAM | 512 bytes (128 quadlets), op 4 writes at byte offset, FW3226 reads, its writes stored **and** forwarded | `RAM_AW = 7` (agrees) |
| Region 1 layout | 000 config ROM (38 q) - 0a0 AT req block (48) - 0d0 AT rsp block (48) - 100 AR req desc (2 x 16) - 120 AR rsp desc (2 x 16) - 140 AT req payload (128) - 1c0 AT rsp payload (64) | host's choice |
| Region 2 | write-through, reads 0; 0000 self-ID buffer (2 KB), 1000 AR req buffers 2 x 8 KB, 5000 AR rsp 2 x 8 KB | agrees with phase1-pci §5 |
| Region 3 | not claimed (master abort) | agrees |
| Events | stream type 2: record 2 (9 bytes: addr, be, data LE), record 3 (4 bytes, addr + 4); one record per FW3226 write quadlet, in bus order | agrees; also record 1 (replies, ignored by the transport) and **4 (notices, 6 bytes: kind, arg, u32 uptime; kind 1 = INTA# changed, arg = new level; kind 2 = fault, arg = off reasons b7:4 + code b3:0)**, counted by the transport (`notices`, `inta_level`, `last_fault`), not part of the event sequence |
| After a stream loss | **skip type 3 until the next type 2**: the serializer may continue a lost packet with a type 3 (address = previous + 4), and the same after events were discarded with streams off | confirmed (dv-image.md 2); `p1394_tunnel_stream_loss` clears the run, call it also when streams are (re)started |
| Byte enables | whole quadlets everywhere we point the FW3226 | (guess) |
| I2C tunnel | 24-2f entry port: **12 bytes = one entry**, a 13th (go, 30) byte is ignored; 12 bytes + a separate go write is also one entry; 30 counts entries **handed to the core**, 31 replies, 33-3a the last reply | the transport writes 13 bytes in one transfer (or 12 + go with `split_go`); both give exactly one start. Queue port a0-ff (`use_port = 1`, up to 8 entries per write, no go) |
| Streams | events need streams on | **events are discarded and counted (90-91) while streams are off** (register 55 b0 = hold them with Retry instead): the host must select alt 3, enable streams and read the stream before `p1394_link_init` |

### The dv image's PCI-safety features (dv-image.md section 7), handled by the transport

| Item | Host behaviour | Test |
|---|---|---|
| Reply status 7 (grant timeout: not granted within `GNT_CLKS` ~2.2 ms, nothing driven, no fault) | retryable transient: `run()` repeats the same entry up to `gnt_retries` (default 5, 1/1/5/5/5 ms apart; each reply counted in `gnt_timeouts`), then fails with a clear "bus not granted" error and `last_status` = 7 (`PIN_PCI_ST_NOGRANT`, `pin_pci_status_text`) | `test_dv_image` |
| Register 41 b7 (BAR0 inside the target window; flag only) | after each BAR0 write the transport reads 41 through `io.reg_read`; if set it moves BAR0 to the next candidate outside the 256 KB window (0x0200_0000, 0x0400_0000, ...) and rewrites it (`bar0_relocations`), error when none | `test_dv_image` |
| Identity 20-21 | read first in `pci_setup`: must be `D`,`V` (the dv image at all); another image is refused before a PCI cycle. No revision is checked (owner, 2026-12-18): the bitstream's identity is its SHA-256, checked against the core's manifest before it is loaded (`src/core/pin_images.h`) | `test_dv_image` |
| Events cut off when streams stop | counted in 90-91 by the image; the transport has no use for the count (it already resyncs on type 2) | - |

`io.reg_read` is NULL for transports without image registers (identity and BAR0 checks are skipped);
`p1394_tunnel_io_i2c` sets it to the I2C slave read.

The earlier "conflict" (24-2f also matching the queue port, so entry + go queued twice) is resolved in
the final register map: there is no staging copy and no second path; the check "started exactly once"
in `i2c_entry` still holds.

## 6. OHCI behaviour the model assumes (check on the FW3226)

- softReset keeps LPS; link-core registers read ffffffff and ignore writes without SCLK (seen, 12.z2).
- AR buffer-fill: packets cross descriptors; resCount is written back after every packet; the HC
  reads resCount when it branches to a descriptor, so software re-arms by restoring it (OHCI 8.4.2,
  Linux does the same).
- AT packets during IntEvent.busReset are flushed (evt_flushed 0x0f).
- BIBimageValid needed for remote config ROM reads (OHCI 1.1); ConfigROMhdr / BusOptions are also
  written directly (OHCI 1.0 style) so either behaviour works.
- GUIDHi / GUIDLo may be read-only (loaded from the FW322's own GUID ROM, if any); written anyway.

## 7. Tests (no hardware)

`ctest -R "pinnacle_1394"` runs three: `pinnacle_1394` (unchanged), `pinnacle_1394_vendor` (golden),
`pinnacle_1394_tunnel`: self-ID parser (3 nodes, extended packet, inverse error, phy_ID order), AR
record lengths, **link bring-up** from cold (every register and PCI state checked; the camera reads
our 38-quadlet ROM word by word), **config ROM read** of the camera by quadlet read request / response
and its identity "Canon", plug locks (payload path), AV/C quadlet + block with the owed write response
on the AT response context, async AV/C, a missing node, **bus reset between request and response**
(read fails at once, topology again, next read works; an AT packet sent while busReset is set is
flushed), AR buffers of 64 bytes wrapping about a dozen times with re-arm, a lost event record (one packet lost,
resync at the next boundary), self-ID header written last, and the I2C entry protocol (staging + go,
queue port, the dv entry port with 13 bytes and with 12 + go, a doubly-started entry refused; a type 3 right after a loss dropped; type 4 notices). Bring-up costs 111 entries (4 config, 50 memory, 54 RAM
writes): at ~3 I2C transfers per entry over the vendor ops, about a second.

## 8. Hardware tests this enables (handoff 6.1 item 6)

Needs the dv image with its target, alt 3 with PRST# released (own firmware) and streams on, FireWire
700 <-> 500. In order: `p1394_link_init` with `pci_setup` (watch `l->step`, the PCI status word / fault code,
and the discarded-event counter 90-91); self-ID count and `self_ids` parse; each box
reads the other's config ROM (`p1394_read_identity` both ways; the other box on the vendor image
first); an AT/AR round trip (quadlet read, lock on oPCR); a bus reset during traffic (pull the cable or
`p1394_bus_reset` from the other side) and the next transaction working. Check the (guess) items of
sections 5 and 6 there.

## 9. Not done / next

- The EP1 I2C binding for our firmware (ops 0x50 / 0x51) and wiring `p1394_tunnel_on_fpkt_record` into
  the alt-3 stream reader (`pinnacle_fpkt_read_loop`); both belong with the firmware's host side.
- Batching: the queue port takes up to 8 entries per I2C write; `at_send` (up to ~20 entries) and the
  ROM upload would gain most. Needs reply records (type 1) on the stream instead of polling 31.
- `ir_start` / `ir_stop` for the tunnel (phase 2: the IR rings in the synthesized region / M4K).
- No tunnel transport in the session engine or the GUIs yet; `p1394_send_it` stays vendor-only.

## 10. Hardware results: two nodes, our dv image on both boxes (2026-12-18 round 4)

Raw output `build/hw-tests-2026-12-18-r4/` 09-29 (the scratch test command and its patch are there too:
`hw4_p1394.inc`, `hw4-tool-patch.diff`). Set-up: fw 0.4 full on both (`fx2-restore-vendor` then `fw-load
--full` again, GUIDs kept), `fw-fpga-load dv.rbf` (30 MHz, PRST# released), then per box one process:
`fw-stream --alt 3 --pa3-low --transfer-kb 0 --transfers 64 --script` whose script ran `p1394_link_init`
over the tunnel transport with `p1394_tunnel_i2c_fx2fw` and the stream's type-2 records fed to
`p1394_tunnel_record` (that is the missing EP1 binding + stream wiring of section 9, done by hand in the
tool). FW3226 latency timer 0 first. `phy_disable_ports` = 0 (the cable is on PHY port 0: page 0 reg 8 =
fe/f6 connected; ports 1 = f8, 2 = 00).

- **Link-up on both: pass.** `p1394_link_init` 107 entries, ~280 ms; HCControl 008a0000, LinkControl
  00300600. **Self-ID: 2 nodes on each box, identical buffers** (`807f8890` node 0 / `817f88d2` node 1:
  link active, gap 3f, S400, one port connected), NodeID / root consistent (the root is the node with
  bit 30, the other sees it as not root; who is root changes with each reset).
- **Config ROM reads both ways: pass.** Quadlet read requests via AT, responses via AR: 38 / 38 quadlets
  per round, ~28 ms per quadlet (I2C-bound), 20+ rounds per box with 0 failures, AR response 800 packets,
  0 errors, 0 stream loss / CRC / framing, events lost (90) 0, no fault (3c b4 = 0, 3b = 00).
  `p1394_read_identity` works (vendor id = the GUID's top 24 bits; our ROM has no model key).
- **GUID: the OHCI GUIDHi/GUIDLo registers (024/028) cannot be written on the FW3226** (before or after
  LPS, after a rail power cycle: they stay 0), so the remote bus-info block read 0 for quadlets 3-4. **They
  are set through PCI configuration registers 70 (hi) / 74 (lo)** (mirrored at 80 / 84; the vendor does the
  same, startup.md row 15): written there, 024/028 follow at once and the other box reads 38 / 38 equal to
  the expected ROM. **70/74 are write-once until the FW3226 loses power**: after the vendor had run, the
  700 kept the vendor's byte-swapped value (`03969536 00308d12`, also what a remote node reads) and ignored
  ours until `fw-power cycle`. **To do in `pci_setup`: cfg write 70 = guid_hi, 74 = guid_lo (unswapped),
  read back, warn when it differs (power-cycle needed).**
- **Bus reset during traffic: pass.** One box reading continuously while the other issued 18 bus resets
  (IBR, 1.3 s apart): each reset failed exactly the read in flight (xferStatus 03 missing ack, or 12 and the
  response never came), the generation change was seen (`bus_resets`), `p1394_read_topology` ok, the next
  reads worked; also single resets from either side. No fault, no stream loss.
- **Bug found and fixed in the test build: stale AR DMA at link_init.** A DMA write pending from the
  previous session's AR context completed as soon as GNT# was parked (before the soft reset): the AR request
  reassembly went into resync, took the old context's resCount writeback as its boundary and never matched
  the new context's writes (every later request lost, "AR request write at 010212ec, expected 01021000").
  Fix (to port to `tun_link_init`): drain the events and `ar_reset(t, k, 0)` both contexts right before
  starting the AR contexts. With it no resync was seen again.
- **Bug found: AT response timeStamp.** Write responses on the AT response context went out with descriptor
  timeStamp 0: 11 of 16 ended evt_timeout (0x0a) and never reached the requester (it depends on the cycle
  timer). With timeStamp = CycleTimer seconds + 1 s / cycle count (test fix in `tun_at_send`, one extra
  tunnel read): 14 / 14 ack_complete and all received (rcode 0). Proper fix: request trailer timeStamp +
  the split timeout (OHCI 7.1.5.3, as Linux), or the vendor's way (responses on the AT request context).
- **Idle host vs the keep-alive:** a host that only waits (10 ms polls with no I2C) let the dv layer switch
  itself off after 2.2 s (3b = 02, fault notice 26, soft). The transport must touch an image register at
  least every ~1 s while the link is up (the test reads 41).
- **Vendor reference: pass.** The 700 back on the vendor firmware (`fx2-restore-vendor`, no replug) running
  the vendor ohci bitstream via `MarvinCaptureCLI` (DV capture, no camera; it re-inits the link every ~3.3 s):
  the 500 (ours) read its config ROM 38 / 38, equal to `p1394_config_rom_build` except the bus-info GUID,
  which the vendor writes byte-swapped (`03969536 00308d12`); the vendor box sent quadlet reads of oMPR
  (fffff0000900) to us (logged, unanswered: "no camera answered").
- **AV/C between the boxes (FCP): as expected.** UNIT INFO (`01 ff 30 ff ff ff ff ff`) and SUBUNIT INFO
  from one box: the block write to FCP_COMMAND is acked pending (xferStatus 12), arrives at the other box's
  AR request context (tcode 1, offset fffff0000b00, the 8 bytes intact), the core owes and sends a write
  response (received, rcode 0, with the timeStamp fix); no FCP response (no AV/C responder in our image or
  host), so `p1394_avc` times out (400 ms). Answer latency from the passive host: ~30 ms per write
  response (one AT packet = ~20 tunnel entries over I2C).
