# Documentation

## Using it

- [usage.md](usage.md): what this version does (DV/HDV capture with deck control, analog capture;
  playout not in the app yet), where the FPGA images are, running captures, telling device faults
  from a quiet camera, proving nothing was dropped, diagnostics and the log.
- [cli.md](cli.md): MarvinCaptureCLI, every option (generated from its `--help`).
- [retry.md](retry.md): retry of bad sections (DV / HDV).
- [windows-driver.md](windows-driver.md): Windows, the USB driver the setup installs.
- The GUIs: [Windows](../gui/windows/README.md) (and its command line), [macOS](../gui/macos/README.md),
  [Android](../gui/android/README.md).

## Developers

**Building, testing, releasing**

- [building.md](building.md): building, output layout, the shipped FPGA images
  ([building.md#fpga-images](building.md#fpga-images)), tests, installers, repo layout.
- [ci.md](ci.md): the GitHub Actions build (installers for all platforms, releases).
- [windows-size.md](windows-size.md): why the Windows installer is big, the trimming setup and how to test it.
- [testing-required.md](testing-required.md): what still needs testing, grouped by the input that
  tests it (cameras and decks, tapes, a FireWire PC, analog sources, drives, hosts, code).
- [../src/engine/README.md](../src/engine/README.md): the hardware-free engine modules.
- [../third_party/README.md](../third_party/README.md): the vendored FFmpeg.

**How the device works** ([reference/](reference/))

The app runs on our own FX2 firmware and FPGA images. The reference pages were mostly written for
the earlier version on Pinnacle's FPGA designs; each says at the top what still holds.

- [reference/hardware.md](reference/hardware.md): models, board facts, USB descriptors, endpoints, what the FPGA is.
- [reference/startup.md](reference/startup.md): the open path (our firmware, the image per mode, the DV link) and the camera connection.
- [reference/deck-control.md](reference/deck-control.md): play/stop/FF/REW over AV/C.
- [reference/hdv.md](reference/hdv.md): HDV over FireWire, MPEG-2 transport stream output.
- [reference/analog.md](reference/analog.md): the SAA7113 / AC'97 registers, clocks and A/V sync; the other Marvin models.
- [reference/fpga-tool.md](reference/fpga-tool.md): MarvinFpgaTool, the developer tool for our FPGA images (not shipped).
- [reference/windows-driver.md](reference/windows-driver.md): the vendor driver packages, WinUSB by hand (Zadig).
- Earlier version only (kept for the findings in them): [reference/protocol.md](reference/protocol.md)
  (the vendor bitstream's command word and EP 0x88 framing), [reference/playout.md](reference/playout.md)
  and [reference/playout-analog.md](reference/playout-analog.md) (the removed playout programs; the
  plans for dvout / aplay), [reference/rawcap.md](reference/rawcap.md) (raw SAA7113 samples; the
  hardware measurements still hold), [reference/code-review.md](reference/code-review.md).

**Our firmware and FPGA images** ([handoff/](handoff/))

- Where things stand: [handoff/handoff-2026-12-19.md](handoff/handoff-2026-12-19.md) (previous:
  [12-18](handoff/handoff-2026-12-18.md), [12-17](handoff/handoff-2026-12-17.md));
  [handoff/cleanup-2026-12-19.md](handoff/cleanup-2026-12-19.md) (vendor-era leftovers, packaging).
- FX2: [handoff/fx2-own-firmware.md](handoff/fx2-own-firmware.md); the vendor's, for the takeover:
  [handoff/fx2-vendor-firmware.md](handoff/fx2-vendor-firmware.md), [handoff/fx2-deluxe-firmware.md](handoff/fx2-deluxe-firmware.md).
- FPGA: [handoff/own-bitstreams-plan.md](handoff/own-bitstreams-plan.md),
  [handoff/fpga-own-design.md](handoff/fpga-own-design.md), [handoff/stream-format.md](handoff/stream-format.md);
  the images: [handoff/dv-image.md](handoff/dv-image.md), [handoff/phase3-dv-playout.md](handoff/phase3-dv-playout.md)
  (dvout), [handoff/acap-image.md](handoff/acap-image.md) (acap, araw), [handoff/aplay-image.md](handoff/aplay-image.md).
- Host side: [handoff/app-integration.md](handoff/app-integration.md), [handoff/host-1394-transport.md](handoff/host-1394-transport.md),
  [handoff/analog-engine.md](handoff/analog-engine.md).
- Board facts: [handoff/fpga-pinout-re.md](handoff/fpga-pinout-re.md), [handoff/board-nets-700usb.md](handoff/board-nets-700usb.md),
  [handoff/board-nets-pci-700usb.md](handoff/board-nets-pci-700usb.md), [handoff/board-unknowns.md](handoff/board-unknowns.md),
  [handoff/crosstalk-audit.md](handoff/crosstalk-audit.md), [handoff/adv717x-reference.md](handoff/adv717x-reference.md).
