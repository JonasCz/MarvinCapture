# Our FPGA images

The FPGA on every Marvin board (500 / 510 / 700 / 710-USB and MovieBox Deluxe) is an Altera Cyclone
**EP1C3T144C8** (2,910 logic elements, 13 M4K RAM blocks, one PLL) with no configuration flash: the FX2 loads it
on every open. MarvinCapture loads only its own images, one per mode. This page covers what they are, how they
are built, checked, identified and loaded, and the I/O drive rules. Per image: [fpga-dv.md](fpga-dv.md) (dv,
dvout), [fpga-acap.md](fpga-acap.md) (acap, araw), [fpga-aplay.md](fpga-aplay.md) (aplay). The USB packet and
register contract they share: [stream-format.md](stream-format.md). Board wiring:
[../board-schematic.md](../board-schematic.md).

## Images

| Image | Design id | Mode | Source, build | IFCLK | PRST# after the load | Models | HDL rev |
|---|---|---|---|---|---|---|---|
| **dv** | 1 (tag `DV` at 20-21) | DV / HDV capture, AV/C deck control: PCI host for the FW3226, isochronous receive | `fpga/dv`, `build.sh` | 30 MHz | released | all | 9 |
| **dvout** | 5 (tag `DO`) | DV / HDV playout, virtual deck | `fpga/dvout`, `build.sh` | 30 MHz | released | all | 4 |
| **acap** | 2 | analog capture: SAA7113 BT.656, losslessly coded + AC'97 audio + test generator | `fpga/acap`, `build.sh` | 48 MHz | held | all | 8 |
| **araw** | 4 | raw SAA7113 ADC samples + audio + the lossless line coder ([codec.md](codec.md)) | `fpga/acap`, `build.sh raw` | 48 MHz | held | all; desktop only (phones do not offer it) | 8 |
| **aplay** | 3 | analog playout: BT.656 raster to the ADV717x encoder + AC'97 audio | `fpga/aplay`, `build.sh` | 48 MHz | held | 700, 710, Deluxe (the 500 / 510 have no encoder) | 3 |

These five ship with the app and are tracked in git with their lint (`fpga/<design>/out/<image>.rbf` +
`.rbf.lint`). The mode table that picks them is `src/core/marvin_hw_mode.c`; the same image runs on every model
because the FPGA wiring is the same on all boards.

**usbtest** (design 6, 48 MHz, PRST# held, all models) is the generator of the USB stress test
[MarvinUSBtest](../usbtest.md): in the manifest and in git, but no app image ([fpga-usbtest.md](fpga-usbtest.md)).

**Development images** (git-ignored, built on demand):

- In the manifest, loadable by name: `acap_pll`, `araw_pll`
  (LLC through PLL1 instead of straight from pad 17; kept for the VCR comparison).
- Not in the manifest, `MarvinFpgaTool --dev-image` only: `dv_dbg` (PCI trace), `dv_48` (a timing-margin check at
  48 MHz, not for loading), `acap_diag` (LONG-line diagnostics), `aplay_si` (status IN, needs a firmware layout with an IN endpoint in alt 2).
- A development image whose name or `.lint` `drive=` entry ends in `30` is loaded at 30 MHz with PRST# held;
  any other gets its design's clock.

The HDL revision (register 03) is informational only: the host checks the design id and the manifest hash.

## Clocks and IFCLK

| Clock | Pad | Source | Used by |
|---|---|---|---|
| IFCLK 30 or 48 MHz | 16 (CLK0) | FX2, driven out (IFCONFIG) | every image: FX2 FIFO, registers, PCI |
| PCI clock net | 92 (CLK3) | the same IFCLK net as a stub to the FW3226's PCLK | not used (images clock PCI from pad 16) |
| LLC 27 MHz | 17 (CLK1) | SAA7113 (also clocks the ADV717x and the EMP202) | acap, araw, aplay |
| BIT_CLK 12.288 MHz | 93 (CLK2) | EMP202 / STAC9751 | aplay (acap / araw sample it as data on IFCLK) |

**IFCLK is the FW3226's PCI clock** (measured: the FX2's IFCLK net reaches the FW3226 PCLK pin;
[../board-schematic.md](../board-schematic.md) section 3.1), and the FW3226 is rated for 33 MHz. So the PCI images
run at 30 MHz, and the 48 MHz images keep PRST# held so the FW3226 never leaves reset on a clock above its rating.
Our FX2 firmware sets IFCLK only while the FPGA is being configured (nCONFIG low) or unconfigured, and refuses a
change unless PRST# is held ([fx2-firmware.md](fx2-firmware.md)). The analog images run at 48 MHz because it raises
the FX2 bulk ceiling from 30 MB/s to about 40 MB/s (raw S-Video is 27 MB/s).

## Design decisions

| Topic | Decision and why |
|---|---|
| Own images | The vendor design gave facts (pins, chip set-up, what works), not a model. Our FPGA, FX2 firmware and USB format are designed for what our host needs; there is no compatibility with the vendor protocol in either direction. The vendor bitstreams are vendor copyright: the app ships and loads none |
| One image per mode on every model | The FPGA wiring is the same on all boards; a model that ever needs another image gets a column in the mode table |
| USB transfer type: **bulk only** | Higher ceiling (30 MB/s at 30 MHz IFCLK, ~40 MB/s at 48 MHz, against 24.6 MB/s for high-bandwidth isochronous), wire errors retried, simple on every OS (WinUSB isochronous needs Windows 8.1+, Android's Java USB API has none). A late host backs data up into the FX2 and FPGA buffers and drains with the headroom above the stream rate; overflow is counted whole by the FPGA. Raw S-Video at 27 MB/s would not fit isochronous at all |
| Packets | Fixed 512-byte packets with a per-stream sequence number and CRC-32, records with their own length, two endpoints for one stream ([stream-format.md](stream-format.md)) |
| Identity = hash manifest, no revisions | App, FX2 firmware and bitstreams always ship and run together (owner, 2026-12-18), so the core holds the SHA-256 of every image and refuses any other ([image manifest](#image-manifest)) |
| RAM | The Cyclone I has no LUT RAM: all buffering is the 13 M4K (6.5 KB as bytes; the 9th bits serve as tag bits). Rule: no M4K for anything but stream buffers; descriptors are synthesised from logic, commands read straight from the FX2 FIFO. Logic elements only have to fit and meet timing |
| Compression | Lossless coding in the FPGA where it pays: araw (raw S-Video 27 MB/s, ~3.7x on S-Video) and aplay's line coding. Not for DV / HDV (already compressed): there the goal is minimum framing overhead |
| Unused pins | "As input tri-stated" (the old Quartus default, output driving ground, would fight the FX2, decoder and codec) |
| PCI pull-ups | dv / dvout turn on the FPGA's weak pull-ups on the PCI control lines (STOP#, DEVSEL#, TRDY#, IRDY#, FRAME#, GNT#, PAR). An undriven input on this FPGA settles high anyway (measured on unconnected pads), so whether the board has its own pull-ups could not be told; the weak pull-ups are harmless either way |

## Loading an image

The core's open path (`marvin_hw_bringup`, [core-runtime.md](core-runtime.md)) runs our FX2 firmware in the FX2's
RAM, then loads the mode's image:

1. The file is checked against the [manifest](#image-manifest) before the device is touched.
2. Power on, PRST# held, IFCLK set to the image's clock while nCONFIG is low.
3. Passive serial, bit-banged by the FX2 on port D: PD4 DCLK, PD5 DATA0, PD6 nCONFIG, PD7 nSTATUS, PA0
   CONF_DONE ([../board-schematic.md](../board-schematic.md) section 3.3). The image is an uncompressed passive
   serial `.rbf` of exactly **78,422 bytes** (Quartus 11.0 writes that layout).
4. PRST# released only for dv / dvout at 30 MHz.
5. Registers 00-03 read back: magic 0x4D and the design id must match. After a FireWire image the GUID check
   follows ([host-1394.md](host-1394.md)).

**Keeping a running image** (owner, 2026-12-20): after a verified load the firmware's `FPGA_STAMP` holds the first
16 bytes of the image's manifest SHA-256 (cleared on any new load or power change). A later session whose mode
image matches the stamp, the identity registers, the IFCLK and (dv / dvout) the GUID keeps it: it soft-resets it
(register 09 = 0xA5, proven by the uptime counter starting again) instead of loading it again. Anything else
loads. Every open raises PA3 first, so an image never streams or drives from a previous session
([stream-format.md](stream-format.md#pa3-interlock)).

The FX2 masters the I2C bus with the SAA7113 (0x4a) and ADV717x (0x54) without any FPGA image (a cold-start test,
2026-12-15, read the decoder before any upload); an image only adds its slave at 0xf0 on SCL 142 (input only) /
SDA 143 (open drain).

## Image manifest

`src/core/marvin_images_manifest.c` (generated by `python3 -I scripts/images-manifest.py`, declared in
`src/core/marvin_images.h`) lists every image we ship: name, design id, path, size, SHA-256, and the image's IFCLK and
PRST# policy (it belongs to the image, not the design id). It also lists the four
embedded FX2 firmware images.

- The core and `MarvinFpgaTool fw-fpga-load` refuse a bitstream not listed for the design it is loaded as:
  `not the dv bitstream this build of MarvinCapture ships (sha256 ...). Rebuild or reinstall.`
- `MarvinFpgaTool --dev-image` loads an unlisted image only if its `.lint` passes; the app never does
  ([fpga-tool.md](fpga-tool.md)).
- ctest `images_manifest_current` fails when a present image differs from the manifest; `app_images_shipped`
  checks that the shipped images are in the tree with their `.lint`, match the manifest and match the mode table
  (`scripts/app-images.sh`, `cmake/app_images.cmake`; packaging: [../building.md](../building.md)).

## Build

- **Toolchain:** Quartus II 11.0 Web Edition (the last free version with Cyclone I; 32-bit x86), native on the
  Linux build host. `scripts/fpga-remote.sh` is the one entry point: it ships `fpga/` to a fresh job directory on
  the host, runs the build there (one Quartus process per core, the rest queue), and brings the outputs back into
  `fpga/<design>/out/`; it works from macOS and from Windows Git Bash
  (`.claude/skills/linux-host-device`).
- **Per image:** `fpga/<design>/build.sh [variant]` (variants in each script's header: `raw`,
  `LLC_PLL=1`, `diag`, `dbg`, `si`, `MHZ=48`). Common switches: `SEED=n` (override the fitter seed),
  `TAG=_x` (another output name for parallel builds), `IMG=name`, `PARAMS=...` (acap top-level parameters),
  `DRIVE=NAME` (a drive-table variant that must descend from the image built; none listed now), `DRYRUN=1` (acap).
- **Settings:** every project sources `fpga/common/marvin700_pins.qsf` (device EP1C3T144C8, passive serial, no
  bitstream compression, `.rbf` output, unused pins as tri-stated inputs, 3.3-V LVTTL, every board net's pin). The
  drive / slew assignments are generated from the [drive table](#drive-strength-and-slew) and appended as
  `out/<image>.drive.qsf`.
- **Seeds are fixed per image** (dv 4, dvout 7, aplay 1, usbtest 1; acap 5, araw 4, acap_pll 1, araw_pll 4, acap_diag
  2: in the .qsf or build.sh), so a rebuild from unchanged sources is byte-identical.
- **Outputs:** `out/<image>.rbf`, `.rbf.lint` (on a lint pass), `.build.log`, the Quartus reports (`.fit.rpt`,
  `.sta.rpt`, ...), and a final line such as `fpga-build: PASS acap crc=... setup_slack=... les=... lint=PASS`.
- **After rebuilding a shipped image:** `python3 -I scripts/images-manifest.py`, then commit the `.rbf`, its
  `.rbf.lint` and the manifest together. Keep the development images pinned in the manifest in step too.
- **Simulation:** `fpga/sim/run.sh` (iverilog 12; `quick`, or one image: `dv`) runs the common HDL benches
  (packetizer, CRC, record FIFO, I2C / registers, OUT parser, PCI model with a contention checker) and each
  image's runner (`run_<image>.sh`) with Python checkers.
- **Source-level pin check:** ctest `fpga_pin_assignments` (`scripts/re/check_pins.py`): every top-level port of
  each shipped design has a pin assignment, the pin is that net's board pad, no pad carries two ports, every
  pad is in the design's allowed set, and unused pins are reserved as tri-stated inputs.

## Lint

`scripts/re/lint_rbf.py IMAGE.rbf --allow PADS --drive NAME [--od PADS] [--pullup PADS] [--tristate PADS]` runs at
the end of every build and writes `IMAGE.rbf.lint` only on a pass. It reads what Quartus reports (owner,
2026-12-20: we trust Quartus to do what the .qsf says; the earlier bitstream-decoding gate and the seed searches
it needed were removed that day).

1. **Fit-report gate:** every output or bidir pin is in `--allow` or `--od`; every `--od` pin is open drain; no
   bus hold; weak pull-ups only on `--pullup` pads; in "All Package Pins" no other pad is an output or bidir; every
   `--tristate` pad (allowed pads that must never be driven permanently, e.g. PCI) has an output enable; every
   pin was placed by the .qsf (no auto-placed port); every driven pad has exactly the drive table's current
   strength and slew, and a driven pad the image's table does not list fails (no silent default).
2. **Build-log gate:** no "No exact pin location assignment", and the log is this image's.
3. **Hard floors** (pad lists inside the lint, so a table edit cannot relax them): AC-link 57 / 61 at most 4 mA
   when driven; FD 1-7, 144 and FIFO strobes 127, 128, 130-133 at least 16 mA; PCI pads at least 16 mA; VPO 47-53,
   55 driven only if the image's table lists them.

Allowed pads per image (in build.sh / `fpga/dv/pads.sh`): acap / araw FD, the FIFO strobes, 57, 61, SDA 143 (od);
aplay the FIFO strobes, VPO 47-53, 55, 57, 61, SDA (FD only in `aplay_si`); dv / dvout FD, the FIFO strobes, the
43 PCI pads (tristate), SDA, pull-ups on the PCI control lines.

**`.lint` file:** line 1 the image's CRC-32 (lowercase hex), then `allow=`, `od=`, `pullup=`, `drive=NAME` (the
table entry checked) and `drive_table=` (the first 16 hex digits of the table file's SHA-256). The host
(`marvin_fpkt_lint_read`) requires the file and a matching CRC, ignores unknown keys, and refuses a dv image whose
`.lint` allows more pads than the dv set. With `--table FILE` (not the real table) the gates run but no `.lint` is
written.

## Drive strength and slew

One data file, `scripts/re/drive-table.txt` (parser and CLI `scripts/re/drive_table.py`: `show`, `qsf`, `list`,
`descends`), gives every image's output drive and slew per bus. build.sh turns it into .qsf assignments and the
lint checks Quartus applied exactly that.

| Bus | Pads | Images |
|---|---|---|
| FD | 1-7, 144 | acap, araw, usbtest, dv, dvout (aplay: input) |
| FIFO strobes | 127 SLRD, 128 SLWR, 130 PKTEND, 131 / 132 FIFOADR, 133 SLOE | all |
| PCI | 67-79, 82-85, 91, 94, 96-100, 103-114, 119-123, 125 GNT#, 129 PAR | dv, dvout |
| VPO | 47-53, 55 | aplay (only while its pixel-bus enable is on) |
| AC-link | 57 SDATA_OUT, 61 SYNC | acap, araw, aplay |
| SDA | 143 (open drain) | all |

| Image (IFCLK) | FD | FIFO | PCI | VPO | AC-link | SDA |
|---|---|---|---|---|---|---|
| acap, araw, acap_pll, araw_pll, acap_diag (48 MHz) | 24 mA fast | 24 mA fast | - | input | 4 mA slow | 4 mA slow |
| usbtest (48 MHz) | 24 mA fast | 24 mA fast | - | - | - | 4 mA slow |
| aplay (48 MHz) | input | 24 mA fast | - | 4 mA slow | 4 mA slow | 4 mA slow |
| aplay_si (48 MHz) | 24 mA fast | 24 mA fast | - | 4 mA slow | 4 mA slow | 4 mA slow |
| dv, dv_dbg, dvout (30 MHz) | 24 mA slow | 24 mA slow | 24 mA fast | - | - | 4 mA slow |
| dv_48 (timing check) | 24 mA fast | 24 mA fast | 24 mA fast | - | - | 4 mA slow |

All outputs are 3.3-V LVTTL. Never driven by any image: SCL 142, FLAGD 124 (FX2 PA7: an input of acap / araw on the audio route), INTA# 126, PA3 134, the clock and
configuration pads, the unconnected pads ([../board-schematic.md](../board-schematic.md) section 4.1).

### Why these values

- **4 mA on FD / FIFOADR breaks the FIFO** (phase 0, 2026-12-17: FD read as all 0x00, FIFOADR misbehaved). FD and
  the strobes stay at 24 mA; at 48 MHz they must also stay fast (slow slew costs 2.4 ns of a ~5 ns margin).
- **Round 11 (2026-12-18):** on the 500, SDATA_OUT (pad 57) at 24 mA fast coupled onto the LLC clock and glitched
  it; the 700 never showed it with the same image. 4 mA on 57 / 61 fixed it. LLC (pad 17) has no output near it
  on the FPGA package (its neighbours are IFCLK 16 and PLL supply pads), so the coupling is on the board: at the
  EMP202, whose XTL_IN (= LLC), SDATA_OUT, BIT_CLK, SDATA_IN and SYNC all leave one corner of the chip on every
  board. That is why it is board-dependent and why lowering the drive is the robust fix.
- **The vendor-backed per-bus table** (owner, 2026-12-19): the vendor bitstreams' drive and slew settings (decoded
  2026-12-18) are proven on every model, so we use the same per-bus setting on every board. The vendor's knob
  against coupling is **slow slew**, not medium current: 12-16 mA fast is nearly as fast an edge as 24 mA (+0.2 ns
  in the timing model), slow slew changes the edge most (+2.4 ns). So: PCI 24 mA fast (vendor ohci image); FD and
  FIFO strobes 24 mA slow at 30 MHz (vendor capture image), fast at 48 MHz (timing); VPO and AC-link 4 mA slow
  (vendor render image); SDA 4 mA slow (ours: the vendor keeps 24 mA, but I2C needs only 3 mA sink and 4 mA
  guarantees VOL 0.45 V).
- **Result:** the residual LONG lines of analog capture (~80 per hour in round 12) were gone with the table: 0 in
  every round-13 run (500 and 510, 3 x 10 min each, 2026-12-19). The planned A/B variants (FD slow / 16 mA at
  48 MHz, SDA 24 mA, VPO 24 mA, PCI 16 mA) were built but never run on hardware and were removed on 2026-12-20.
- aplay's VPO at 4 mA slow kept +2.6 ns of setup margin at 25 pF against the ADV717x (output delay 3.5 ns) in the
  2026-12-19 analysis; hold has ~20 ns. It plays out on the 700 with this setting; the per-model comparison with
  24 mA fast was not run.

### Package adjacency

Same on every model (the EP1C3T144 package): two clock pairs sit next to each other, **16 / 17 (IFCLK / LLC)** and
**92 / 93 (PCI clock net / BIT_CLK)**; both members of each pair are driven by other chips, so our settings cannot
change that. FD7 (144) is next to SDA (143); the FIFO strobes 127-133 sit next to the FLAG inputs 139-141 and PA3
134. The SAA7113's pinout puts LLC between VPO7-4 and VPO3-0, which every board must route side by side: the
reason VPO is driven at 4 mA slow.

### Timing cost of a setting

Cyclone I handbook (speed grade 8, 10 pF model load), relative to 24 mA fast:

| Setting | tCO added |
|---|---|
| 16 mA fast | +0.23 ns |
| 12 mA fast | +0.18 ns |
| 8 mA fast | +0.84 ns |
| 4 mA fast | +1.29 ns |
| 24 mA slow | +2.38 ns |
| 4 mA slow | +3.67 ns |

LVTTL offers 4, 8, 12, 16, 24 mA (Quartus "minimum current" = 4 mA). Real board loads are larger than 10 pF, so the
real slowdown at low current is bigger: phase 0's FD failure at 4 mA was an edge failure on the board, not a
setup miss in the model, so the model alone cannot clear a weaker setting. Altera rates the EP1C3 for PCI at LVTTL
16 mA; the vendor uses 24 mA fast on a point-to-point bus to one chip, and so do we.

### What the vendor images use

Decoded from the vendor bitstreams (7 drive bits + 1 slew bit per pad, 2026-12-18); the vendor used only maximum
and minimum current:

| Bus | ohci (DV) | capture | render (playout) |
|---|---|---|---|
| FD | 24 mA fast | 24 mA slow | input |
| FIFO strobes | 24 mA fast | 24 mA slow | 4 mA slow |
| PCI (42 pads, PAR, GNT#) | 24 mA fast | - | - |
| VPO | input | input | 4 mA slow |
| AC-link 57 / 61 | - | 24 mA slow | 4 mA slow |
| SDA | unused | 24 mA slow | 24 mA fast |

The vendor's IFCLK is 30 MHz throughout. Its AC-link at 24 mA slow works on the 500, so round 11's culprit was the
fast edge as much as the current.

## FX2 slave-FIFO timing

CY7C68013A data sheet (rev AD), synchronous slave FIFO, IFCLK sourced by the FX2 (our case):

| Parameter | Value | Table |
|---|---|---|
| tSWR SLWR to IFCLK setup | 10.4 ns min (12.1 with external IFCLK) | 23 |
| tWRH SLWR hold, tFDH FD hold | 0 ns | 23 |
| tSFD FD to IFCLK setup | 9.2 ns min | 23 |
| tXFLG IFCLK to flags | 9.5 ns max | 23 |
| tSPE PKTEND setup, tPEH hold | 14.6 ns, 0 ns | 26 |
| tSFA FIFOADR setup, tFAH hold | 25 ns, 10 ns | 31 |
| tSRD SLRD setup, tRDH hold | 18.7 ns, 0 ns | 20 |
| tXFD IFCLK to FD out (read) | 11 ns max | 20 |
| tOEon / tOEoff SLOE to FD | 10.5 ns max | 20 |

The .sdc files constrain SLWR with `set_output_delay -max 10.4`. At 48 MHz (20.8 ns) FIFOADR cannot meet 25 ns
in one clock: the packetizer (`pkt_in`; acap / araw: `acap_pkt`) changes it after the last SLWR and waits 8 IFCLK
before the next, so it is a multicycle path in practice. SLRD at 48 MHz leaves a 2.1 ns window: aplay launches it from a PLL clock that leads
IFCLK; at 30 MHz a plain output register would meet it. acap / araw use SLRD as a plain request line to RDY0 ("an audio packet waits"), not as a FIFO strobe, so the
SLRD read timing does not apply to them. (An earlier note doubted tSWR = 10.4 ns; the data sheet has no
other value for internally sourced IFCLK.)

## Resources and timing

The shipped and manifest images as built on 2026-12-20 (acap / araw: HDL revision 7; TimeQuest slow model, worst
setup / hold slack in ns):

| Image | Logic elements | M4K | PLL | Setup slack | Hold |
|---|---|---|---|---|---|
| dv (revision 9, 2026-12-22) | 2,757 (95 %) | 13 / 13 | - | ifclk +10.28 | +0.82 |
| dvout (revision 5, 2026-12-22) | 2,850 (98 %) | 13 / 13 | - | ifclk +6.90 | +0.82 |
| acap | 2,408 (83 %) | 9 / 13 | - | ifclk +4.03, llc +7.51 | +0.84 |
| araw | 2,866 (98 %) | 13 / 13 | - | ifclk +3.32, llc +7.51 | +0.82 |
| acap_pll / araw_pll | 2,399 / 2,856 | 9 / 13 | 1 | - | - |
| aplay | 2,812 (97 %) | 13 / 13 | 1 (SLRD) | ifclk +0.19, llc +4.04 | +0.82 |

araw and aplay are full, dv has ~150 LEs and dvout 60, both no M4K left: anything new there needs a trim first. aplay's +0.19 ns is the SLRD output
launched from the PLL clock (its phase was chosen for it); the next ifclk path has +3.2 ns.

## Board pin map

The full FPGA pad map, every connection with its evidence, and the per-model differences are in
[../board-schematic.md](../board-schematic.md) (section 3 connections, section 4 pad map, section 4.1 which
pads an image may drive); Quartus assignments in `fpga/common/marvin700_pins.qsf` and the port-to-pad table in
`scripts/re/check_pins.py`. The 700 was continuity-measured; the 500 was confirmed with our images (FD, IFCLK,
clocks: LLC 26.997 MHz, BIT_CLK 12.286 MHz, PCI clock 30.000 MHz, PA3 following the firmware) and the PCI
bit-order solve; the Deluxe runs the same images.

## FW3226 data-sheet facts

The 1394 chip is an Agere FW3226 (FW3227 on the 510); its own data sheet is not available, so the facts come from
the Agere **FW322 07 T100** data sheet (Rev. 1, Oct 2006), whose pinout agrees with every measured pin. The pin
table and the wiring to the FPGA are in [../board-schematic.md](../board-schematic.md) sections 3.8-3.9.

- Single-chip IEEE 1394a-2000 OHCI 1.1 host controller: link plus a 2-port PHY, TQFP-100.
- Host bus: **32-bit, 33 MHz PCI 2.3, bus master and target.** So the FPGA must be the PCI host: clock, reset,
  arbiter (GNT# only when the bus is idle), configuration access, and a memory target for the chip's DMA.
- PCI_PCLK (pin 11) is an input, 33 MHz max (ours: IFCLK, 30 MHz). One interrupt line (INTA#, pin 6). No LOCK#,
  REQ64#, M66EN or CLKRUN#. PERR#, SERR# and PME# are optional (pull-ups only).
- The PHY has its own 24.576 MHz crystal (XI / XO, pins 93 / 94); an internal PLL makes the 50 MHz link clock.
- A serial EEPROM (ROM_CLK / ROM_AD, I2C, 100 kHz max) holds the GUID and the OHCI / PCI configuration. It is read
  **once, at the first PCI reset after power-up**; a soft reset or D3 to D0 does not reload it. There is no
  OHCI 1.0 / 1.1 or mode strap pin.
- Straps: TEST2 (1) high; TEST1 (2), TEST0 (5), PTEST (96), SM (97), SE (98) to ground; PCI_VIOS (70) at 3.3 V for
  3.3 V signalling; PC2 (71) = power class bit (sampled at reset); CPS (73) cable power sense; RESETN (95) PHY
  power-up reset, active low, hold >= 2 ms (RC network on the board).
- Electrical: VDD 3.0-3.6 V, 78-112 mA; inputs 5 V tolerant, 0.7 VDD high / 0.2 VDD low; outputs VOH >= VDD - 0.4
  V, VOL <= 0.4 V.

## Vendor bitstreams

What the vendor files taught us (they are vendor copyright, kept out of git and never loaded by the app):

- Same layout as Quartus 11.0 output: 78,422 bytes = a 76-byte header (16 x FF, a 9-byte option block three
  times, 00, 32 x FF), block A (00 + 40 bytes + CRC), 39 x 01, 4 frames with every byte sent four times, 938 main
  frames of 82 bytes (00 + 79 data bytes + CRC-16), a 36 x FF trailer. Per-frame CRC-16/MODBUS (init 0xFFFF,
  little-endian, over the 79 data bytes), LSB first, not compressed.
- Three vendor images: capture, render (playout) and ohci (FireWire). Their pad usage and drive settings
  (above) were decoded with Quartus 11.0 as an oracle on 2026-12-15 / 12-18; the decoding tools were removed on
  2026-12-20. The vendor's old Quartus reserved unused pads as inputs. The render image drives the VPO pads,
  which the SAA7113 drives during capture: as with aplay, the decoder's output must be off first.
