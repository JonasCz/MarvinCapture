# Device start-up, step by step

What the core does between opening a unit and receiving the first stream byte. Since
2026-12-19 the app uses only our own FX2 firmware and our own FPGA images: no vendor firmware
or bitstream is loaded or shipped. The open path is in
[`src/core/pinnacle_bringup.h`](../../src/core/pinnacle_bringup.h) (firmware and image),
[`src/core/pinnacle_mode.h`](../../src/core/pinnacle_mode.h) (which image a mode takes) and
[`src/engine/pin_dvlink.h`](../../src/engine/pin_dvlink.h) (the DV link). The vendor bring-up this
page used to describe is kept at the end as reference.

## The open path

1. **Our FX2 firmware already runs?** The core sends PROBE on EP1. If our full firmware answers
   (an earlier session since the plug-in), nothing is loaded. A minimal build (left by
   MarvinFpgaTool) or a protocol version this core does not speak is loaded over.
2. **Takeover.** The firmware is built into the core (`fx2fw/`, `src/core/fx2fw_images`) and is
   loaded into the FX2's RAM. The boot EEPROM is never written, so a replug brings the vendor
   firmware back.
   - 500-USB, 510-USB, 700-USB, 710-USB: loaded without re-enumeration; the USB handle stays
     valid. The GUID is read with the vendor firmware first and kept in our image.
   - MovieBox Deluxe: it boots blank. RAM load, then it re-enumerates (~1.5 s) and the core
     follows it on its USB port path. This cannot work from a borrowed file descriptor
     (Android, `-d fd:N`): the open fails with a message that says so.
3. **Ours answers.** PROBE again (up to 10 tries). Every open raises PA3: the FPGA's I2C block
   is held and our images' outputs are cleared.
4. **GUID.** Read from the firmware's INFO block (the Deluxe: from its ID EEPROM over I2C).
   Without it the FireWire side uses a fallback GUID (a warning in the log).
5. **The image for the mode** (`pinnacle_mode.h`): `dv` for DV/HDV capture; `acap` / `araw`
   for analog capture and `aplay` for analog playout (models with analog out only), not wired
   into the session yet; `dvout` for DV/HDV playout (`pin_dvplay_*`, `MarvinPlayoutDV`). The file is looked for in the image
   folders ([usage.md](../usage.md#fpga-images-and-firmware)) and checked against the hash manifest
   (`src/core/pin_images_manifest.c`: size and SHA-256). Any other file is refused. Within a
   session, an image that already runs for the mode is not loaded again.
6. **POWER cycle.** Before the first image load of an open that loaded our firmware, the FPGA's
   power is cycled: the FPGA starts clean and the FW3226 forgets a GUID a vendor driver wrote
   into it. Boards without the POWER op (the Deluxe) skip this step.
7. **Image load** with the image's own clock and reset policy, taken from its manifest entry:
   power on, PCI reset (PRST#) held, IFCLK switched while nCONFIG is low (30 MHz for `dv`,
   48 MHz for `acap`, `araw`, `aplay`; the `...30` variants 30 MHz), the bitstream sent over EP1.
   PRST# is released after the load only for `dv` (at 30 MHz). Then the image's identity
   registers 00-03 are read back (magic `4D`, design id); a mismatch fails the open.
8. **DV link up** (`pin_dvlink_up`): alt setting 3, PA3 low (the image's I2C block running), the
   `dv` image's identity, event set-up, a USB reader thread on EP 0x82 + EP 0x86, the streams
   on, the PCI tunnel attached. The host then runs the whole OHCI 1.1 bring-up of the FW3226
   through the tunnel (`p1394_link_init`: soft reset, LPS, self-ID buffer, config ROM, AR and AT
   contexts, the GUID into the FW3226, link enable, bus reset). Details:
   [handoff/host-1394-transport.md](../handoff/host-1394-transport.md),
   [handoff/phase2-dv-capture.md](../handoff/phase2-dv-capture.md).
9. **The source** (`pin_dvlink_find_source`): the first other node with an oMPR, its name from
   its config ROM, our point-to-point connection on its oPCR[0], the channel from the oPCR (see
   "The camera" below).
10. **Isochronous receive** on that channel. The image's records (stream 1) go to the session's
    frame assembler (`pin_dvunits.h`). A watchdog restarts a receive context that lost sync,
    died or went silent. A bus reset restores the connection within 1 s (IEC 61883-1).

**Closing.** Receive off, the connection released, the link off, the image's PCI layer off, the
streams off, PA3 high. The image stays loaded. Leaving a mode raises PA3 too. A unit that went
away (unplugged) is taken over anew on the next open, since a replug brings the vendor firmware
back.

**Timing** with our firmware has not been measured yet. With the vendor bitstream the DV
bring-up took about 5.4 s from a cold start.

## The camera

The host 1394 stack (`src/core/pinnacle_1394.c`) finds and connects to the camera the same way
over our `dv` image as it did over the vendor bitstream.

| step | how |
|---|---|
| **Find it** | Read the output master plug register (`oMPR`, CSR `0xFFFFF0000900`) of every other node. The first node that answers is the camera. The Canon HDV gives `0x3fff0001`: broadcast channel base 63, 1 output plug. |
| **Connect** (IEC 61883-1) | Read `oPCR[0]` (`…0904`), then lock/compare-swap it with the point-to-point count + 1. Retry with the returned value if something changed in between. The Canon gives `0x003f0092` → `0x013f0092`: channel 63, S100, 146 quadlets per packet. When playing, the online bit is also set (`0x813f…`). |
| **Listen** | The channel is taken from the oPCR, not hardcoded. |

The vendor trace did the same lock, but with its expected old value
hardcoded (`0xC03F3C7A`). A compare-swap with a stale "expected" value
silently does nothing. That was one reason to generate this step instead of
replaying it.

## Our config ROM

This is what the camera sees when it reads our node. The host writes it into the FW3226
(step 8 above). The layout is MarvinBus64's; only the GUID is unit-specific, and it is read
from the unit (step 4 above).

```
0404xxxx  bus info block: info 4, crc_length 4, CRC
31333934  "1394"
f000a002  irmc cmc isc bmc, max_rec 10 (2048 B), link speed S400
<GUID hi> <GUID lo>                           e.g. fb82ad03 128d3000
0004xxxx  root directory, 4 entries
0c0083c0  node capabilities
03vvvvvv  module vendor ID (= GUID bits 63:40)
81000007  -> text leaf "Pinnacle Systems"
d1000001  -> unit directory
0004xxxx  unit directory: 12vvvvvv specifier ID, 13000000 version,
          17000000 model, 8100000d -> text leaf "Marvin Series  "
two text leaves (UTF-16LE, language 0x409)
```

The CRCs are computed the way the vendor computes them. That is CRC-CCITT
(0x1021) over each quadlet's bytes in **little-endian** order, where IEEE
1212 specifies big-endian. For the development unit this reproduces the
vendor ROM byte for byte (checked against the config ROM dump the since removed `PINNACLE_DEBUG_1394=2` printed; `--debug` still logs the ROM words).

The camera does not appear to need our ROM: leaving it out changed nothing.
It is kept for three reasons:

- IEEE 1394 nodes are expected to publish one.
- Other cameras, or the Windows-style bus managers some cameras implement,
  may read it.
- It must carry the unit's own GUID. Other units, revisions and the other
  Marvin models (510-USB, 700-USB, 710) do not share the development
  unit's GUID, so the GUID is read from the device and never hardcoded (on the
  510-USB the read works the same way).

## Reference: the vendor bring-up (no longer used)

Everything below describes the vendor FX2 firmware and the vendor "OHCI" bitstream: the
EP 0x02 message protocol and the sequence the driver used until 2026-12-19. None of it runs any
more. It is kept as reverse-engineering reference. The vendor config-channel bring-up (80
replayed exchanges on EP 0x01 / 0x81, the `05 00` / `06 00` ready checks, the bitstream upload on
EP 0x02) and the warm start (recognising which vendor design the FPGA held) are in git history
(this file before 2026-12-19).

**Sources.** The meanings come from these places:

- `MarvinBus64.sys`, the vendor's virtual 1394 bus driver. It was decompiled
  with Ghidra; addresses below are Ghidra `FUN_` labels.
- `MarvinAVS64.sys`, the vendor's USB function driver.
- A usbmon trace of the vendor driver cold-booting the device (not kept in the repo).
- The OHCI 1.1 and IEEE 1394a / 1212 / IEC 61883-1 specifications.

**Confidence labels:**

- **code**: read directly from the vendor driver.
- **spec**: a standard register or field, used as specified.
- **trace**: the value was observed, but its meaning is not known.
- **tested**: we removed the step and watched what happened.

### Phase 2 — the 1394 link (`p1394_link_init`)

#### EP 0x02 message types

Each message starts with a little-endian u32. Bits 31:28 give the type;
bit 27 means a reply is wanted, with a tag in bits 26:20.

| type | meaning | emitter in MarvinBus64 |
|---|---|---|
| 2 / 3 | OHCI register write / read. Address `0x10000 + offset`. | `FUN_0002c5c0`, batched by `FUN_0002b9f0` |
| 4 | FPGA **USB-side register** write, index in bits 19:0. The driver keeps a shadow copy and always sends the whole word. | `FUN_0002bbb0(idx, clear, set)` |
| 5 | Read of that register bank; the reply comes back as type 5. | `FUN_0002c1e0` |
| 6 | FPGA **extension bank** write. It uses OHCI-style offsets (`0x10000 + off`) but is a separate register file. | `FUN_0002bd80` |
| 8 | Block write into device RAM (`len` in bits 26:16, address in bits 15:0) | |
| 9 / 10 | Device → host: DMA data into RAM / `IntEvent` | |

#### The steps

"Needed?" is the result of leaving that one step out and running
`state play wait:4 stop` (deck commands, run with the since removed `pindeck` tool) on the Canon HDV camera. The next run
always recovered without a replug.

| # | what | value | meaning | source | needed? |
|---|---|---|---|---|---|
| 1 | type 5 [0] | → `0x81` | Status read. The vendor proceeds only if the low byte is below `0x7a`, in a resume path. We only log it. It is a candidate for telling hardware revisions apart. | code, trace | no |
| 2 | type 4 [1] | `0x0000fe01` | Derived from the registry value `LengthOfIsochBuffer` (default `0x5000`): high byte = `0x5000/0x1d4a*2+0xfa`, low byte = `0x5000/0x4096`. The fields' meaning is unknown. | code | no; kept for parity |
| 3 | type 6 [0x40], [0x10], [0x04], [0x0c] | 0, `0x10000`, 6, `0x2008` | Literal constants in `FUN_0002cd00`; meaning unknown | code | **yes**: without them link init fails |
| 4 | HCControlSet | `softReset` | | spec | (not tested) |
| 5 | type 6 [0x40] | 0 | as step 3 | code | **yes** (tested together with step 3) |
| 6 | HCControlSet | `LPS` | link power on | spec | (not tested) |
| 7 | 13-register table | see below | the literal init table of `FUN_0002cd00` | code | partly tested |
| 8 | ATRetries | `0x40000fff` | 15 retries each; cycleLimit `0x200` | spec | no; kept |
| 9 | PHY reg 4 \|= `0x40` | `0x80` → `0xc0` | Contender. Link-active was already set. | spec | no; kept |
| 10 | PHY reg 7 = 1, reg 8 = 1; reg 7 = 2, reg 8 = 1 | | Port-status page: **disables PHY ports 1 and 2** (`FUN_0002cc80`). Only port 0 is wired on the 500-USB. | code, spec | no; kept |
| 11 | type 4 [0] | `0x00b40000` | see "USB-side register 0" below | code | no; set again at IR start |
| 12 | AR request context | 2 × INPUT_MORE on an 8 KiB buffer at RAM `0x3000`; descriptors at `0x1100/0x1110`, branching to each other; run | | spec | yes (nothing is received without it) |
| 13 | AsynchronousRequestFilterHiSet | `0x80000000` | accept requests from any node (FCP responses arrive this way) | spec | yes, for deck control |
| 14 | AR response context | same, buffer `0x5000`, descriptors `0x1140/0x1150` | | spec | yes |
| 15 | type 6 [0x74], [0x70] | GUID lo / hi, byte-swapped | `FUN_0002c770` mirrors the GUID into the extension bank | code | no |
| 16 | RAM `0x1000` ← config ROM; ConfigROMhdr, BusID, BusOptions, GUIDHi/Lo, VendorID, ConfigROMmap | see "Our config ROM" below | our node's identity | code, spec | no; kept (see below) |
| 17 | HCControlSet | `linkEnable \| LPS` (`0xa0000`) | link on | spec | yes |
| — | *(20 × type 5 [0], dropped)* | | `FUN_0002b5a0`: a fixed loop that ignores the answers, i.e. a ~40 ms settle delay | code | **no, removed** |
| 18 | PHY reg 1 \|= `0x7f` | | IBR + gap count 63: **bus reset** | spec | yes |
| 19 | ATreq/ATrsp ContextControlClear | run | the bus reset stops them anyway | spec | |
| 20 | read NodeID, SelfIDCount | e.g. `0x8000ffc0`, `0x00010014` | NodeID gives our node number (valid bit 31). SelfIDCount's size field of 5 quadlets means 2 nodes. | spec | used |
| 21 | IntEventClear | busReset | | spec | |

**Step 7, the 13-register table:**

- LinkControlClear all
- AsyncReqFilterHi/LoClear all
- LinkControlSet cycleTimerEnable, then cycleMaster
- IntMaskClear all
- IntEventClear all
- SelfIDBuffer = `0x2000`
- LinkControlSet rcvSelfID | rcvPhyPkt
- HCControlClear noByteSwapData, so payload bytes stay in wire order
- `0x800 = 0x7000`, `0x808 = 0x107000`, `0x840 = 0x10000020`. These three
  are FPGA registers beyond the OHCI map, and their meaning is unknown.
  `0x7000` is where the isochronous buffer starts.
  - **Tested as necessary:** without them the stream starts, and then the
    command channel stalls within a second.

#### USB-side register 0 (type 4, index 0)

| bits | meaning | source |
|---|---|---|
| 25:16 | `ChangeModeTimeout` (registry, default 180, range 20..1000). The other hardware back-end writes the same value to its register named **"Async rx idle time"**, so this is most likely how long the FPGA waits before flushing a partly filled EP 0x84 packet. | code (`FUN_00048700` → op-table slot 0x16 → `FUN_00029fd0`; string table of the other back-end) |
| 9 | adaptive buffer "levels" on (registry `DisableLevels`; 0 by default) | code |
| 8 | isochronous data to USB **off**. Cleared when a listen starts (`FUN_0003cdc0` → op-table slot 4 → `FUN_0002eb20(1)`), set when it stops. | code |

In the trace, register 0 is written as `0x00b40000` at start-up and when a
listen starts, and as `0x00b40100` at stop. It is **not** a mode or crossbar
switch.

### Phase 4 — isochronous receive (`p1394_ir_start`)

| what | value | meaning |
|---|---|---|
| type 4 [0] | `0x00b40000` | isochronous-to-USB on (bit 8 clear) |
| IR0.ContextMatch | `0x20000000`, then `0x20000000 \| channel` | tag1 (CIP), channel |
| IR0.ContextControlSet | `0xc0000000` | bufferFill \| isochHeader |
| IR0.ContextControlClear | `0x38000000` | cycleMatch, multiChan, dualBuffer off |
| RAM `0x1180`, `0x1190` | `280c9000 00807000 00801191 00009000` and `…00801181…` | Two INPUT_MORE descriptors filling the same 36 KiB buffer (`0x807000`–`0x80ffff`), branching to each other: "listen forever". Bit 23 is set on every address of this path, apparently selecting the memory that is forwarded to EP 0x88. |
| IR0.CommandPtr, ContextControlSet | `0x00801181`, run\|wake | go |

**Stop** (`pinnacle_stream_stop`), with EP 0x88 kept drained throughout:

1. Type 4 [0] = `0x00b40100` (isochronous-to-USB off).
2. IR0.ContextControlClear run.
3. Wait until IR0 is no longer active.
4. **Release the connection:** compare-swap `oPCR[0]` with the
   point-to-point count − 1. The vendor's stop trace ends with the matching
   oPCR read.

### What was dropped, and why

The replayed start sequence also contained the following. None of it is
needed for capture or deck control:

- **Windows' enumeration of the camera** (start-sequence packets 64–128,
  plus parts of 129–221): quadlet reads of its config ROM (`…0400`–`…047c`),
  its plug registers (`…0900`, `…0904`, `…0980`, `…0984`) and some unit
  directory entries.
- **About 45 AV/C inquiries** (packets 129–219). MarvinBus64 contains no
  AV/C code at all, so these came from Windows' `avc.sys`/`msdv.sys`:
  - UNIT INFO and SUBUNIT INFO.
  - OUTPUT/INPUT PLUG SIGNAL FORMAT for eleven formats each (`80 00`,
    `80 80`, … `a0`).
  - Two vendor-dependent commands, with Panasonic (`00 80 45`) and Canon
    (`00 00 85`) company IDs.
  - VCR opcodes `0x71`, `0xda`, `0x78`, `0x79`, `0xd0`.
  - Timecode / RTC / ATN reads (`0x51`, `0x52`, `0x57`).
- **Write responses to the camera's replies, with the tlabels of the camera
  the trace was recorded against.** This camera's real replies therefore
  went unanswered. It kept re-sending them, and pending replies got mixed up
  with our first commands.
  - This is what earlier looked like a **"one command behind" Canon quirk**
    in [deck-control.md](deck-control.md). It does not happen with the
    generated start-up: every command is answered on a single send within a
    few milliseconds.
- **The hardcoded oPCR lock** (see Phase 3).
- **The initial register-0 writes** (`0x00b40000`, then `0`, 191 ms apart)
  and the **20 status reads**: tested unnecessary.

Bring-up is 5.4 s instead of ~16 s, and most of what remains is the
bitstream upload and the 1.5 s FPGA settle time.

### Still unknown

- Extension bank offsets `0x04`, `0x0c`, `0x10` and `0x40`, and registers
  `0x800`/`0x808`/`0x840`. All of them are required, but their meaning is
  unknown.
- The fields of USB-side register 1 (`0xfe01`).
- The status register (type 5 [0], `0x81`), and the `80 00` ID. The status
  register may identify the hardware revision; that is worth checking on a
  second unit.
- The config-channel opcodes other than `80` (read) and `05`/`06`
  (ready). See [analog.md](analog.md#background-the-vendor-driver-other-marvin-models-the-three-bitstreams).

### Verification (2026-09-25, Canon HDV, after a replug)

| test | result |
|---|---|
| Full deck test: state, play, timecode, pause, ff, rew, stop | every command answered on a single send; EP 0x88 rate matches the transport state |
| 15 s and 60 s captures (the since removed `pincli`) while playing | `tscheck` RESULT: clean; 0 continuity-counter errors; 0 CIP/DBC discontinuities |
| Back-to-back 10 s captures | clean |
| oPCR after exit | back to `0x003f0092` (connection released) |
