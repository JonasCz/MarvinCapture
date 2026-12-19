# Documentation

**Using it**

- [usage.md](usage.md): what this version does (DV/HDV capture with deck control; analog and
  playout not yet), where the FPGA images go, running captures, telling device faults from a
  quiet camera, proving nothing was dropped, limits of long captures, diagnostics.
- [windows-driver.md](windows-driver.md): binding the device to WinUSB (Zadig).
- [../gui/windows/README.md](../gui/windows/README.md): the GUI and its command line.
- [building.md](building.md): building, output layout, tests, repo layout.
- [ci.md](ci.md): the GitHub Actions build (installers for all platforms, releases).
- [windows-size.md](windows-size.md): why the Windows installer is big, the trimming/pruning setup and how to test it.

**How the device works**

The app runs on our own FX2 firmware and FPGA images; the vendor firmware and bitstreams are no
longer used. Pages marked "reference" describe the vendor design as reverse-engineered.

- [hardware.md](hardware.md): models, board facts, USB descriptors, endpoints, what
  the FPGA is (vendor parts: reference).
- [protocol.md](protocol.md) (reference): the vendor bitstream's command word, OHCI register
  access, the two layers of EP 0x88 framing.
- [startup.md](startup.md): the open path (our firmware, the image per mode, the DV link) and
  the camera connection; the vendor bring-up as reference.
- [deck-control.md](deck-control.md): play/stop/FF/REW over AV/C.
- [hdv.md](hdv.md): HDV over FireWire, MPEG-2 transport stream output.
- [analog.md](analog.md) (reference; analog capture is not in this version): the SAA7113 /
  AC'97 / capture-block registers, clocks and A/V sync; also the vendor driver, the other
  Marvin models and the three vendor bitstreams.

**Testing**

- [testing-required.md](testing-required.md): what still needs testing, grouped by the
  input that tests it: HDV 1080i, 720p and 24p sources, DV variants, mixed tapes, other
  cameras and decks, a FireWire PC or second Marvin as the source, analog, drives, hosts,
  and what is left to test in code.

**Handoff notes**

- [handoff/linux-testing.md](handoff/linux-testing.md): what to test on the Linux host, and how.
- [handoff/macos-cpu-usage.md](handoff/macos-cpu-usage.md): macOS GUI CPU results and what remains.
- [handoff/dv-timecode-warning.md](handoff/dv-timecode-warning.md): the DV "invalid timecode" warning.
- [handoff/android-plan.md](handoff/android-plan.md): feasibility and plan for an Android GUI (not started).
- [playout.md](playout.md): DV/HDV playout and a virtual deck over files. The program (MarvinPlayoutDV, vendor bitstream) was removed; the page is the plan for playout on our dvout image (phase 3).
- [playout-analog.md](playout-analog.md): analog playout. The program (MarvinPlayoutAnalog, vendor bitstream) was removed; our aplay image replaces it.
- [rawcap.md](rawcap.md): raw SAA7113 ADC samples (bypass mode) and line audio, for software decoders. The program (MarvinRawCapture) was removed; our araw image (`MarvinFpgaTool fw-acap-capture`) replaces it. The hardware measurements still hold.
- [fpga-tool.md](fpga-tool.md): MarvinFpgaTool, the developer tool for our own FPGA images (load with the lint gate, registers, the EP 0x82 + 0x86 packet stream, rate and stall tests, pin monitor); the stream format is [handoff/stream-format.md](handoff/stream-format.md).
- [handoff/analog-playout-re.md](handoff/analog-playout-re.md), [handoff/adv717x-reference.md](handoff/adv717x-reference.md): the reverse engineering and the ADV7179 encoder reference behind it.
- [handoff/playout-feasibility.md](handoff/playout-feasibility.md): the vendor-driver analysis behind it (isochronous
  transmit on EP 0x06, AV/C target), analog playout; the device side has not run on hardware.
- [handoff/handoff-2026-12-17.md](handoff/handoff-2026-12-17.md), [handoff/handoff-2026-12-18.md](handoff/handoff-2026-12-18.md): where the own-FPGA work stands and how to resume.
- [handoff/fx2-vendor-firmware.md](handoff/fx2-vendor-firmware.md): the 500/700-USB FX2 EEPROM
  firmware disassembly: EP0/EP1 protocol, FPGA loader, port pins, and why our own FX2 code
  cannot be loaded through it.

**Elsewhere**

- [building.md#fpga-images](building.md#fpga-images): which of our FPGA images the app ships, and how they get into `firmware/`.
- [../third_party/README.md](../third_party/README.md): the vendored FFmpeg.
- [../src/engine/README.md](../src/engine/README.md): the hardware-free engine modules.
