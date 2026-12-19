# Own bitstreams for every mode: plan

Date: 2026-12-17. Status: plan only, nothing built beyond `fpga/rawcap`. Facts about the board:
[fpga-own-design.md](fpga-own-design.md). Facts about the vendor design: [../protocol.md](../reference/protocol.md),
[playout-feasibility.md](playout-feasibility.md), [analog-playout-re.md](analog-playout-re.md). Architecture
review by a Fable advisor is folded in. Guesses are marked **(guess)**.

**Principle:** the vendor design gives us facts (pins, chip set-up, what works), not a model. The FPGA, the
FX2 firmware and the USB format are designed for what our host app needs. There is no compatibility
with the vendor protocol in either direction.

## 1. Decisions taken

| Topic | Decision |
|---|---|
| FX2 firmware | **The vendor EEPROM firmware stays** (decided 2026-12-17, replaces "our own, RAM-loaded"): it cannot run host code ([fx2-vendor-firmware.md](fx2-vendor-firmware.md) section 11) and the EEPROM is never written. Streams use alt 3, **EP2 and EP6 together** (alternating where both have room; 2 x 2 KB quad AUTOIN = all 4 KB of FX2 buffer, twice the slack for polling gaps, no change to how often the host must read), playout alt 2 (EP2/EP6 OUT quad). IFCLK stays 30 MHz (IFCONFIG is the firmware's), status travels as a stream type in the same packets. Spec: [stream-format.md](stream-format.md) |
| RAM | Cyclone I has no LUT-RAM. All buffering is the 13 M4K (6.5 KB as bytes; the 9th bits are used as tag bits). Rule: **no M4K for anything but stream buffers**: descriptors are synthesized from logic, commands are read straight from the FX2 FIFO. LEs are not minimised for their own sake: they only have to fit and meet timing |
| Images | **Four** (three decided 2026-12-17; raw split off 2026-12-18 to make room for the line coder's MED): **"dv"** (design 1; 1394: DV/HDV capture + playout + async/AV/C, shared PCI layer), **"acap"** (design 2; analog capture: SAA7113 BT.656 + per-line audio + test generator), **"araw"** (design 4; raw ADC capture (rawcap) + per-line audio + the lossless line coder; same source as acap, `fpga/acap/build.sh raw`) and **"aplay"** (design 3; analog playout). Shared HDL where it makes sense (`fpga/common`: packetizer, CRC, I2C slave, FX2 FIFO, AC'97) |
| Image identity = hash manifest, no revisions | Owner, 2026-12-18: app, our FX2 firmware and our bitstreams always ship and run together, so **no revisions are tracked and there is no backward compatibility** between them. The core holds the SHA-256 and size of every image we ship (`src/core/pin_images.h`, the generated `src/core/pin_images_manifest.c`; `python3 -I scripts/images-manifest.py` writes it from `fpga/*/out/*.rbf` and the embedded FX2 images, the ctest `images_manifest_current` fails when a built image is not what it lists) and refuses to load a bitstream not listed for its design, with a clear message ("not the dv bitstream this build of MarvinCapture ships ... Rebuild or reinstall."). Only MarvinFpgaTool `--dev-image` loads an unlisted image, and only with a passing `.lint`. HDL revision registers are informational: the host checks the design id (register 01, image tags such as `DV` / `PC`) and nothing else; revision gates (dv HDL_REV 2, pciprobe 1..3, FX2 protocol 1.0 fallback, the fpkt format-version warning) were removed. The `.lint` gate is a hardware-safety check and stays |
| Design identity | Every image can be identified both ways: a design-id/version register at 0xf0, and the design id + version in **every** IN packet header (section 2), so the host knows from the stream alone what is loaded |
| Compression | Lossless compression in the FPGA where it pays: araw (raw S-Video at 27 MB/s: 2.8x on VHS with MED + LS4; BT.656 at 21 MB/s fits USB uncoded). It also stretches the FX2/FPGA buffers in time during host stalls. Not for DV/HDV (already compressed); there the goal is minimum framing overhead instead (section 4, phase 2) |
| Packet check | u32 sequence counter + **CRC-32** per packet |
| Sync loss | **Audio-clock timeline**: the FPGA sends every line the decoder emits, tagged; the host counts frame slots from the audio sample count and repeats the last good frame for any slot without a complete good frame |
| Analog capture content | Active video only (720 x 576/480, 4:2:2, 8 bit). The line window is a register, so VBI lines can be added later without new logic |
| rawcap | Merged into the analog capture source as the `araw` image (was a mode of acap until 2026-12-18) |
| Encoder pins | Found with the pin-monitor design (section 4, phase 0) |
| Specs | OHCI 1.1, IEEE 1394a, IEC 61883 are in `/Volumes/MediaArchive/shared_dev_temp/dv-standards`; PCI 2.2 in `../pci-standards`; chip datasheets in `docs/datasheets` |
| USB transfer type | **Bulk only** (decided 2026-12-17). Isochronous is not pursued; section 3 keeps the reasoning |

## 2. Common stream format

**IN (device to host), every stream:** fixed 512-byte packets, aligned to USB packets (AUTOIN, no PKTEND).

| Bytes | Field |
|---|---|
| 0 | b7:4 stream type (1394 iso, 1394 event/async, video, audio, raw, status), b3:0 flags (overflow since the last packet, ...) |
| 1 | b7:4 design id (dv / acap / aplay / test images), b3:0 format version |
| 2-5 | u32 sequence, per stream (22 h to wrap at the raw rate) |
| 6-7 | b9:0 offset of the first record start in this packet (0x3ff = none), b15:10 saturating count of records dropped |
| 8-507 | continuous record stream; records carry their own length. A pad record fills a packet flushed by a ~1 ms timer |
| 508-511 | CRC-32 over bytes 0-507 |

No end marker: fixed length + CRC make it redundant. The pointer field means a lost packet costs the
records in it, not the rest of the frame. The CRC covers what USB's CRC doesn't: the FD bus to the FX2,
clock-domain FIFOs and the PCI path.

**OUT (playout):** bulk OUT can't lose data and the FPGA only reads when it has room, so: a plain record
stream `[magic][flags + seq8][u16 length/tag][payload]`. A wrong magic or seq sets a sticky framing error
and the FPGA discards until the host resets the stream. Status (underruns, fill level, errors) comes back
on an IN endpoint, which our own FX2 firmware provides in every mode.

**Registers:** I2C slave at 0xf0 as today, plus a design-id/version register in every image (the host
refuses an image it doesn't expect).

## 3. USB: bulk or isochronous

| | Bulk | Isochronous (high-speed, high-bandwidth) |
|---|---|---|
| Max rate | FX2 ceiling: 30 MB/s at IFCLK 30 MHz, about 40 MB/s at 48 MHz | 3 x 1024 bytes per microframe = 24.576 MB/s, and that bandwidth is reserved on the bus |
| Errors on the wire | retried by the host controller | lost (no retry). The wire is rarely the cause: with a good cable that is about 1e-12 BER |
| Host late | data backs up into FX2 + FPGA buffers, then drains with the 30-50 % headroom above the stream rate; overflow is counted by the FPGA | no catch-up: a missed service interval is lost. But the controller runs a queued schedule by itself, so it is the same "keep enough transfers queued" duty as bulk |
| Other devices on the bus | can starve us (a webcam's iso reservation comes first) | guaranteed bandwidth; the device may be refused if the bus is too full |
| OS support | trivial everywhere | libusb/macOS fine; WinUSB only Windows 8.1+; Android's Java USB API has none (needs usbfs through libusb with the fd) |

What others do: most consumer USB 2.0 capture sticks (em28xx, stk1160, usbtv, UVC webcams) use
isochronous; em28xx also has a bulk mode and some products ship with it. Devices that send compressed
streams (HD PVR and similar) use bulk. **(Guess, from memory, not checked.)** Loss on iso in practice is
mostly host-side: some xHCI controllers and some SoC controllers (Raspberry Pi's dwc_otg is known for it)
miss microframes under load; on a good PC it is rare.

Why the vendor probably chose bulk: more throughput, the Windows driver is simpler, and bulk errors get
retried. Our measurement: rawcap at 27.6 MB/s through a hub for 60 s with no drops, on bulk.

**Rawcap and the iso ceiling (about 24.0 MB/s of payload after our 12 bytes per 512):**

| Rawcap stream | Rate | Fits iso? |
|---|---|---|
| S-Video (Y and C), 8 bit | 27.0 MB/s | no |
| S-Video, 7 bit | 23.6 MB/s | just (2 % margin: too tight) |
| S-Video, 6 bit | 20.3 MB/s | yes |
| Composite (one byte per pair), 8 bit | 13.5 MB/s | yes |
| S-Video, blanking at lower resolution | about 24 MB/s at 8 bit **(guess)** | marginal. Burst and the sync edge must keep full resolution (the software decoder uses both), so only the sync tip and the back porch can be thinned. That needs a line-sync detector in the FPGA |
| S-Video, lossless prediction + Rice code | 3.0-3.5x smaller on VHS (measured, [compression-study.md](compression-study.md)) | usually, but noise (a blank VHS) is the worst case and needs a fallback. A few hundred LEs |

**Decision: bulk only.** No iso alt setting, no study. Instead, lossless compression in acap (section 4,
phase 4) cuts the rate and makes the buffers last longer in a host stall. Separately, an **IFCLK of 48 MHz** in the analog
image raises the bulk ceiling from 30 to about 40 MB/s, which gives rawcap 8-bit S-Video real headroom.
Check first that the FW3226 tolerates a 48 MHz PCLK while held in reset (PCLK = IFCLK on this board).

## 4. Phases (one subagent each, in order)

Each phase ends with a hardware test on the two boxes (700: analog out, FireWire to the 500; 500: analog
in), a doc update and a commit. Every image goes through the `solve_coded.py classify` lint before it is
loaded.

### Phase 0: platform (before PCI)

- ~~**FX2 firmware** (RAM-loaded)~~: dropped, the vendor firmware stays (see the decision below).
- **Common HDL blocks** with simulation (iverilog/Verilator in the VM): IN packetizer + CRC-32, OUT record
  parser, I2C slave and register file, FX2 slave-FIFO model, later a PCI bus model with a contention checker.
- **Pin monitor / logic analyser image**: all pads inputs, per-pad level + edge counter, a triggered trace
  of ~40 pads into the M4Ks. Uses: confirm FD/IFCLK on the **500** (first own image there), find the
  ADV7179 clock/sync/data pins (render set-up over I2C from the host, encoder register writes, bars), see
  whether the PCI lines float or are pulled up with PRST# released.
- Host: load an arbitrary .rbf per mode (CLI/dev option), and a test tool for the new packet format.

**Finding (2026-12-17), corrected 2026-12-18: the FX2 core's 0xA0 loader *is* reachable on the 500/700.**
Observed: with the vendor EEPROM firmware running, 0xA0 reads of CPUCS (0xE600) return 0xf4 / 0xdf and
reads of 0x0000 return bytes that change between calls. That was first read as "the firmware answers
0xA0"; the TRM says the core answers vendor 0xA0 whatever RENUM is, and RAM access is only defined while
the 8051 is held in reset — which the host does itself by writing CPUCS = 1 with 0xA0 ([T] Table 2-2,
§3.8, §7.4). Those reads were taken with the 8051 running. So the Deluxe-style RAM download does apply
(EEPROM untouched; a power cycle restores the vendor image) — details and the first read-only hardware
check: [fx2-vendor-firmware.md](fx2-vendor-firmware.md) §11. What is known so far:

- The vendor config opcode `02 a nr nw sub..` is a plain I2C read (up to 60 bytes per reply). With
  `02 a2 nr 02 hi lo` (a random read: two address bytes, no data byte, so no EEPROM write cycle) both
  24LC64 EEPROMs were read in full. Copies, outside git (vendor copyright):
  `/Volumes/MediaArchive/shared_dev_temp/fx2-eeprom/ee700.bin` and `ee500.bin`.
- Layout: C2 boot header `c2 04 23 <pid> 02 00 00 41` (VID 0x2304, PID 0x0212 / 0x0213, config 0x41),
  then the code in records of 0x3ff bytes at 0x0000 .. 0x13fb (5,581 bytes in all) and a last record
  writing CPUCS. The two images differ in the PID and the serial. The 1394 GUID is at EEPROM 0x1FE8,
  outside the code, so our own firmware (or the host) can read it with the same random read.

**Decided (owner, 2026-12-17): no own FX2 firmware.** The vendor firmware stays; one stream gets the
FX2's whole 4 KB by alternating EP2/EP6 (above). The 48 MHz IFCLK is dropped with it (IFCONFIG is the
firmware's): the bulk ceiling stays 30 MB/s. **Premise changed 2026-12-18:** the decision rested on
"cannot be replaced without writing the EEPROM", which the TRM refutes (RAM load over 0xA0, see the
finding above). **Owner, 2026-12-18: try our own RAM-loaded FX2 firmware first; if it works, use it** (steps,
design: vendor descriptors kept, no re-enumeration; handoff-2026-12-17.md §8.7). No fallback and no backward compatibility:
our firmware, images and app only talk to each other; the vendor bitstreams go too (owner, 2026-12-18).

#### Phase 0 work plan (2026-12-17)

Interface contract: [stream-format.md](stream-format.md) (packet, records, EP alternation, common
registers 0x00-0x1f). Steps:

1. **Lint gate** `scripts/re/lint_rbf.py IMAGE.rbf ALLOW` runs `solve_coded.py classify` in the VM and
   fails if any pad outside the image's allow-list is not an input/unused (modes U, I, R, P with an exact
   match). Every `fpga/<image>/build.sh` runs it and writes `out/<image>.rbf.lint` (the file's CRC-32);
   the host test tool refuses an image without a matching `.lint` file unless forced.
2. **Common HDL** in `fpga/common` (Verilog-2001, Quartus 11.0 + iverilog): `crc32_8.v`, `rec_fifo.v`
   (M4K record FIFO with commit/drop), `pkt_in.v` (multi-stream IN packetizer: header, offset, pad/flush,
   CRC, EP2/EP6 alternation, FX2 write side), `i2c_slave.v` + `regs_common.v` (registers 0x00-0x1f),
   `testsrc.v` (test records), `rec_out.v` (OUT record parser for phases 3/5), `fx2_model.v` (simulation:
   quad buffers per EP, flags, a host that drains with stalls). Testbenches in `fpga/sim`, run by
   `fpga/sim/run.sh` with iverilog on the Mac; they check every packet (CRC, sequence, offsets, records)
   against the spec, including forced host stalls and overflow.
3. **Pin monitor image** `fpga/pinmon` (design id 0xD). Drives only FD 144/1-7, 127, 128, 130, 131, 132 and
   143 (open drain): the allow-list of rawcap and of the vendor capture image, which every model loads.
   Per monitored pad (all other user pads): synchronised level + 8-bit edge counter; frequency meters for
   CLK1 (LLC), CLK2 (BIT_CLK), CLK3 (PCI clock) and one register-selected pad; a triggered trace of 36 pads
   (four hard-wired groups) into 8 M4K (1024 samples, IFCLK / n, pre-trigger). Snapshots go out every
   1 ms as monitor records and are also readable over I2C, so alt 1 (PRST# released) can be checked too.
   Includes the test source for rate tests.
4. **Host:** `src/engine/pin_fpkt.{c,h}` (pure C: CRC-32, packet check, per-stream reassembly into records,
   loss counting, EP2/EP6 merge, image load with the lint check) with tests in `tests/engine`; dev tool
   `MarvinFpgaTool` (`src/cli/marvin_fpga.c`): `load`, `regs`/`rd`/`wr`, `stream` (stats + record dump),
   `rate` (test source, forced stalls), `pinmon` (levels, edge rates, frequencies), `trace` (VCD file).
5. **Review** (Fable) of the HDL and the image's pad usage before it goes on hardware.
6. **Hardware tests**, the 500 first: the pin monitor loads, packets arrive with good CRC on both
   endpoints (confirms FD and IFCLK on the 500); 142/143 toggle with I2C traffic; 134 follows opcode
   03/04 0xf0; LLC/BIT_CLK frequencies; PCI pads with PRST# low and high (alt 1); rate test (expect
   ~27-28 MB/s) and forced stalls give counted whole-packet loss only. On the 700: the ADV7179 pins
   (54, 56, 58, 60, 62) while the host writes encoder registers.

#### Phase 0 results (2026-12-17, macOS, 500-USB direct, 700-USB behind a hub)

Built: `fpga/common` (packetizer, CRC-32, record FIFO, I2C slave + common registers, test source,
OUT parser, FX2 model), `fpga/sim` (all benches pass), `fpga/pinmon` (2,857 / 2,910 LEs, 13 / 13 M4K,
IFCLK slack 7.7 ns), the two-gate lint, `src/engine/pin_fpkt` (tests in `test_pin_fpkt`),
`src/core/pinnacle_fpkt`, `MarvinFpgaTool` ([../fpga-tool.md](../reference/fpga-tool.md)). Reviewed by Fable before
hardware; its findings are fixed (no strobe polarity bits, FIFOADR hold, power-up reset, I2C timeout,
**PA3 interlock**: streams run only while FX2 PA3 is low, i.e. in alt 3).

Measured:

| Test | Result |
|---|---|
| Load + registers, 500 and 700 | ok: magic 0x4D, design 0xd, uptime at 30 MHz, FLAGB/C = EP2 not full / empty |
| Clocks on the 500 | LLC 26.997 MHz, BIT_CLK 12.286 MHz, PCI clock 30.000 MHz: same clock wiring as the 700 |
| PA3 -> 134 on the 500 | follows the alt setting (alt 0: 1, alt 3: 0) |
| FD on the 500 | **confirmed**: 2,496 packets, 0 CRC errors, 0 lost |
| Output drive | **4 mA ("minimum current") does not work on this board**: FD read as all 0x00 (and FIFOADR misbehaved). FD and the FX2 strobes stay at 24 mA, as in rawcap. **Since 2026-12-19** a per-image drive + slew table sets the other buses (AC-link 57 / 61, SDA, aplay VPO: 4 mA slow, because at 24 mA SDATA_OUT couples onto LLC on the 500, acap-image.md section 12); `scripts/re/drive-table.txt`, enforced by `lint_rbf.py --drive IMAGE` (crosstalk-audit.md section 8) |
| Rate, EP2 only, 700 via hub | **29.5 MB/s** (98 % of the 30 MB/s IFCLK ceiling) with 100-248-byte test records, 0 errors. 496-byte records: 21 MB/s, limited by the test source's 1 KB FIFO, not by USB |
| Forced host stalls (20 ms every 500 ms) at 24.8 MB/s offered | 218,471 records dropped, every one whole and counted by the FPGA; 0 packets lost, 0 records broken |
| **EP2 + EP6** | **works** after the pin-map correction (owner's re-measurement 2026-12-17: 130 = PKTEND, 131 = FIFOADR0, 133 = SLOE; 132 = FIFOADR1 shown by `fifo-probe`: EP2 and EP6 each fill after 4 packets, EP4/EP8 swallow). Before, 130 (PKTEND) was taken for FIFOADR0 and SLOE floated. 500: 288,256 packets on each endpoint at 29.48 MB/s, 0 CRC errors, 0 lost, every test record correct |
| Dual-EP vs EP2-only, 1 ms host stall every 20 ms at 24.8 MB/s offered | 5,043 vs 5,614 records dropped (10 % fewer), all whole and counted, 0 packets lost. Same 29.5 MB/s ceiling either way: the gain is slack, as expected, not rate |
| Pad 129 | inferred PA1/INT1# (FX2 output): stays an input. Reads a steady 1 |
| Alt 1 (PRST# released, PCI pads), 500, FireWire unplugged | done: every PCI pad (AD, C/BE#, FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT#, 126) reads a steady 1 with no edges in alt 3 (PRST# low) and in alt 1 (PRST# released), 3 s each; the FW3226 stays off the bus, PCI clock 30.000 MHz; back to alt 3 cleanly. **Not decisive about pull-ups:** pads that go nowhere (10-42) read 1 too, so an undriven input on this FPGA settles high and the pull-up variant could not tell more. Decision for phase 1: the dv image turns on the FPGA's weak pull-ups on the PCI control lines (harmless if the board has its own) |

### Phase 1: shared PCI layer

- FPGA = PCI host, arbiter (GNT# parked on the FW3226) and target. All PCI pins in IOE registers,
  single-quadlet reads with disconnect, burst writes accepted, PAR not driven (parity checks stay off).
- **Master = a transaction tunnel:** a host command is {PCI command, address, data}; the FPGA runs one cycle
  and replies. The host does configuration and all OHCI register access; the FPGA has no init sequencer.
- **AD bit order:** a config read of register 0 with a one-hot address works whatever the permutation;
  try each AD pad as IDSEL, the one that answers with DEVSEL# is it; unscramble with the known IDs, class
  0x0C0010, the six measured anchors and walking ones through writable registers.
- **Target ("host memory")**, three regions, 2-3 address bits of decode: synthesized descriptors (constants
  + a few registers), one M4K of real RAM (AT descriptors and packet, config ROM), and write-through
  (every chip DMA write goes to USB: iso data to the stream, everything else as event records).
- No interrupts: IntMask = 0, INTA# (shared with FX2 PA7) never asserts. The host learns of bus resets from
  the forwarded self-ID buffer and polls IntEvent.
- Port the host's 1394 stack (`pinnacle_1394.c` and friends) onto the tunnel. Tests: link up, self-ID,
  each box reads the other's config ROM, an AT/AR round trip, a bus reset during traffic.

### Phase 2: DV/HDV capture

- IR into the FPGA: start with buffer-fill + isochHeader (known to work on this chip), committing whole
  packets only; then try packet-per-buffer (less logic). Back-pressure by PCI Retry, so the FW3226's own
  4 KB IR FIFO becomes extra buffer.
- Strip the OHCI header/trailer and the empty CIP-only packets. **Minimise the overhead** (owner's
  priority): the CIP header's information (FMT for DV/HDV switches, DBC for 1394-side loss) must reach the
  host, but not 8 bytes per packet. Idea to evaluate: the FPGA checks DBC continuity and FMT/DBS itself and
  sends a short record tag (1-2 bytes: length class + "as expected") per packet, and the full CIP header
  only when something changes or breaks (DBC jump, FMT switch, first packet). SYT and the cycle time are
  not needed for capture (send them only on change or every Nth packet if the host wants timing). Target:
  well under 1 % framing overhead inside the 512-byte packets, plus the 12-byte packet header/CRC (2.3 %).
  Vendor: about 15 % plus empty packets.
- Async (AV/C, deck control) runs on its own FIFO and endpoint, so the vendor's "command channel blocks
  while EP 0x88 has a backlog" goes away.
- Tests: a camcorder or deck against a vendor-image capture of the same tape, byte-compared; forced host
  stalls of 1/5/20 ms give counted whole-packet loss, never misalignment; a DV/HDV switch; an hours-long soak.

### Phase 3: DV/HDV playout (+ the virtual deck)

- The host sends `[len][CIP + payload]` records, empty packets included; DBC/SYT are its job.
- The IT buffer is a ring in M4K (shared with the IR buffer, re-allocated by mode); synthesized OUTPUT_MORE_
  IMMEDIATE + OUTPUT_LAST descriptors point into it. A packet is freed on its status writeback.
- Flow control: the FPGA stops reading the OUT endpoint, the FX2 NAKs. Pacing is the 1394 cycle clock.
  Start with cycleMatch for a known first cycle (**guess** that the FW3226 honours it).
- Underrun: send a zero-length packet for that cycle, count it, report it; never let the context run dry.
- The AT response context (virtual deck answering AV/C) is in this image from the start.
- Tests: 700 transmits, 500 captures (vendor image first, then ours); a camcorder in VTR mode; forced underruns.

### Phase 4: analog capture images "acap" (SAA7113 BT.656) and "araw" (raw mode + compression)

**Status 2026-12-18:** [acap-image.md](acap-image.md). One source, two images: `acap` (BT.656 + audio
+ generator, 2,296 LEs) and `araw` (raw + audio + line coder with MED + LS4, 2,690 LEs, 13 M4K). The
plan below is the original one.

- Line records: parse EAV/SAV, send per active line `[F, V, line in field, flags] + 1440 bytes`. Long lines
  truncated, short ones padded with 0x00 (illegal in video) and flagged. No gating on "field complete".
- Field-start records carry a 32-bit IFCLK time stamp (crystal, always running).
- Overflow drops whole lines, counted.
- Audio: its own endpoint, FIFO and sequence, priority on the FD bus, packets by sample count (e.g. 120
  stereo samples), time-stamped. So it flows with no video, with video overflow and through sync loss.
- Host: frame slots from the audio sample count (exactly 1920 PAL / 1601.6 NTSC per frame); a slot without
  a complete good frame repeats the last good one. Never a dropped slot.
- Raw mode (rawcap) as a mode of the same image, now in the common packet format.
- **Lossless compression** for both modes, chosen by register: per-component DPCM (left neighbour, or
  a median/MED predictor) + Golomb-Rice codes with an adaptive k per short block, and an escape to raw
  for blocks that don't compress (bounded worst case, e.g. noise on a blank tape). Expected 1.5-2x
  **(guess; measure on real captures first: prototype the coder on the host against existing rawcap and
  BT.656 recordings before writing HDL)**. Host decoding must be cheap enough for Android.
  **Owner (2026-12-17):** first measure how much logic is left in acap (LEs, M4K) once the capture
  paths are in, then design the best coder that fits, creatively, not only DPCM + Rice; build it in
  layers (predictor, context modelling, entropy coder) so it can be cut back to a simpler variant
  when another feature needs the space. Line/record
  boundaries reset the predictor so a lost USB packet costs only its records.
  **Measured 2026-12-17** ([compression-study.md](compression-study.md)): lossless 3.0-3.5x on raw
  S-Video from VHS (composite 2.0-2.2x, YUY2 2.6-3.0x) with an activity-classified predictor + adaptive
  Rice, about 3.1 b/sample being the noise ceiling; near-lossless NEAR=1 as an optional mode.
- Audio: measured locked to LLC with rawcap on a nominal source; still re-check with an off-speed VCR.
- The 48 MHz IFCLK.
- Tests: rawcap's test pattern, line numbering and field order on a still, VCR stop/start/unplug (audio 100 %
  continuous, zero uncounted frames), forced stalls, an off-speed source.

### Phase 5: analog playout image "aplay" (700, 710 and the MovieBox Deluxe; the 500/510 have no encoder)

- The FPGA generates the full BT.656 raster on LLC (free-running from the SAA7113 crystal, VPO tri-stated
  over I2C). The ADV7179 takes timing from EAV/SAV (vendor TR0 set-up), so only its clock and reset matter.
  If LLC isn't the encoder's clock, the PLL makes 27 MHz from IFCLK.
- Host lines are tagged with timeline position; late lines are dropped, early ones wait, so the picture
  never shifts. Underrun: replay the last line (still in the ring) and count it.
- Audio: records with a first-sample index; play, pad with silence or discard against a running sample
  counter, so A/V sync survives an underrun without the host.
- Tests: 700 out into 500 in, bars and a frame-counter pattern, forced underruns, a flash-and-beep clip.

## 5. Risks

- **PCI bus contention** during bring-up: simulation with a contention checker, the lint, drive only
  after an observed idle, a small trace buffer in early PCI images.
- **FW3226 behaviour** under Retry, disconnect-every-read, cycleMatch and packet-per-buffer: untested on this
  chip. Buffer-fill is the known-good fallback.
- **IFCLK reaches the FPGA twice** (16 and 92): use one global, constrain against it; C8 timing needs IOE
  registers.
- **Our FX2 firmware** replaces unknowns (flags per alt, PA1, PA7, the "2 writes then NAK" behaviour) with
  our own choices, but it is new code: a bad build means a power cycle, never a brick (RAM only).
- **The 500** is assumed wired like the 700; the pin monitor confirms it before anything drives.
- **Audio locked to LLC**: measured with rawcap on a nominal source; the off-speed check is in phase 4.
- **6.5 KB is ~0.3 ms of analog video**: reliability still rests on the host keeping transfers queued.
