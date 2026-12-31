# Documentation

## Using it

- [usage.md](usage.md): what this version does (DV/HDV capture with deck control, analog capture;
  playout not in the app yet), where the FPGA images are, running captures, telling device faults
  from a quiet camera, proving nothing was dropped, diagnostics and the log.
- [cli.md](cli.md): MarvinCaptureCLI, every option (generated from its `--help`); MarvinPlayoutAnalog (analog playout) and MarvinPlayoutDV (DV / HDV playout over FireWire), the separate playout programs.
- [retry.md](retry.md): retry of bad sections (DV / HDV).
- [tested-players.md](tested-players.md): the camcorders and decks tested so far, their speeds and quirks.
- [slow-play.md](slow-play.md): playing a DV tape in slow motion, writing it at normal speed.
- [windows-driver.md](windows-driver.md): Windows, the USB driver the setup installs.
- The GUIs: [Windows](../gui/windows/README.md) (and its command line), [macOS](../gui/macos/README.md),
  [Android](../gui/android/README.md).

## Developers

**Building, testing, releasing**

- [building.md](building.md): building, output layout, the shipped FPGA images
  ([building.md#fpga-images](building.md#fpga-images)), tests, installers, repo layout.
- [ci.md](ci.md): the GitHub Actions build (installers for all platforms, releases).
- [windows-size.md](windows-size.md): why the Windows installer is big, the trimming setup and how to test it.
- [../src/engine/README.md](../src/engine/README.md): the hardware-free engine modules.
- [../third_party/README.md](../third_party/README.md): the vendored FFmpeg.

**How the device works** ([reference/](reference/))

The app runs on our own FX2 firmware and FPGA images. Each reference page states the current truth;
earlier states are in the git history.

- Hardware: [reference/hardware.md](reference/hardware.md) (models, USB descriptors, endpoints);
  **[board-schematic.md](board-schematic.md)** (every chip, connection and FPGA pad, with diagrams);
  [reference/adv717x.md](reference/adv717x.md) (the ADV7174/7179 encoder, data-sheet summary).
- FX2 firmware: [reference/fx2-firmware.md](reference/fx2-firmware.md) (build, boards, EP1 protocol, takeover
  and load, power, the Deluxe, the vendor-firmware facts we rely on).
- FPGA images: [reference/fpga-images.md](reference/fpga-images.md) (the images, loading, manifest, build,
  lint, drive strength), [reference/stream-format.md](reference/stream-format.md) (USB packets, records,
  common registers); per image: [reference/fpga-dv.md](reference/fpga-dv.md) (dv and dvout: PCI tunnel,
  isochronous receive and transmit, interrupts), [reference/fpga-acap.md](reference/fpga-acap.md) (acap and
  araw), [reference/fpga-aplay.md](reference/fpga-aplay.md) (analog playout);
  [reference/codec.md](reference/codec.md) (the araw lossless line coder),
  [reference/device-buffers.md](reference/device-buffers.md) (how full the unit's FIFOs get; what is
  readable, the proposed HDL / firmware additions).
- Host side: [reference/core-runtime.md](reference/core-runtime.md) (modes and images in the app, USB
  queues and threads), [reference/startup.md](reference/startup.md) (the open path and the camera
  connection), [reference/host-1394.md](reference/host-1394.md) (the 1394 stack over the PCI tunnel),
  [reference/deck-control.md](reference/deck-control.md) (AV/C deck control),
  [reference/retry-deck-model.md](reference/retry-deck-model.md) (measured camcorder times and quirks, for the retry),
  [reference/hdv.md](reference/hdv.md) (HDV, MPEG-2 transport stream output),
  [reference/analog.md](reference/analog.md) (SAA7113 / AC'97, clocks and A/V sync, the other Marvin
  models), [reference/analog-engine.md](reference/analog-engine.md) (analog capture assembly and playout
  feed), [reference/playout.md](reference/playout.md) (MarvinPlayoutDV and the virtual deck).
- Tools: [usbtest.md](usbtest.md) (MarvinUSBtest, the USB stress test, not shipped; its image:
  [reference/fpga-usbtest.md](reference/fpga-usbtest.md)); [reference/fpga-tool.md](reference/fpga-tool.md) (MarvinFpgaTool, the developer tool, not
  shipped); [windows-driver.md](windows-driver.md#developers) (WinUSB by hand with Zadig, driver checks).

**Open items** ([handoff/](handoff/))

- [handoff/open-items.md](handoff/open-items.md): everything still open, in one list.
