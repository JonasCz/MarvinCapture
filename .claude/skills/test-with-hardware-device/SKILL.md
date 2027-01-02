---
name: test-with-hardware-device
description: Test the Pinnacle 500-USB driver against the real attached device (and deck/camera) with MarvinCaptureCLI and its --debug log; diagnose "USB error" / device-not-ready. Manual hardware testing, NOT the automated ctest suite.
---

# Testing with the real hardware

This is **manual testing against the physical device**. It is separate from the
automated code tests (`ctest`, replay tests), which need no device; see the
`build-and-test` skill for those and for building. Build first
(`scripts\build.ps1`), then work from `build\windows-x86_64\dist`.

## Rules of the road

- **One owner at a time.** The GUI and the CLI cannot hold the device together.
  The device table (`MarvinCaptureCLI` without arguments) shows `in use (pid N)`;
  ask the user to close the GUI, don't kill it.
- **Don't rebuild `build\windows-x86_64\dist` while the GUI is open**, and don't run heavy jobs
  during a latency-sensitive capture.
- **Replug rule:** if the device ends up needing a physical replug / power
  cycle, stop and ask the user. A wedged command channel usually recovers on the
  next full bring-up (bitstream reload); try one normal run first.
- **Windows, in a Claude desktop app session: run the CLI from the PowerShell tool, not Git Bash.** Git Bash gets
  the Claude app's private copy of `%APPDATA%\PinnacleOSS` (under `%LOCALAPPDATA%\Packages\Claude_*\LocalCache\Roaming`):
  `-d "<label>"` does not find labels set in the app, and what a capture learns about a camera (`cameras.ini`)
  never reaches it. PowerShell 7 sees the real files. A serial or USB id works from both.
- Don't hardcode unit data (GUID etc.); other Marvin models are expected later.
- Needs the WinUSB driver bound to the device (`docs/windows-driver.md`).
- Bring-up takes ~5.5 s before data flows; a window shorter than that looks empty.
- A camera/deck in tape mode with the tape stopped sends zero bytes, which looks
  like a hardware fault. Put it in play (or camera mode) first.
- Leave the deck stopped and the tape rewound when you are done
  (`--rew --wait`).

## The owner's standing rules for hardware work (2026-12-17 to 2026-12-20)

- **Safety, never relaxed:** never write any EEPROM (the boot 24LC64 at 0x51 on the 500/510/700/710, the
  Deluxe's ID EEPROM at 0x50); FPGA pad 142 (SCL) is input-only in every image; lint every image before it
  is loaded (docs/reference/fpga-images.md "Lint"); no `--force`; prefer `fw-power cycle` to a replug where
  it suffices. Details: docs/reference/fx2-firmware.md "Hazards".
- **An independent review (Fable) before anything new runs on hardware** (a new image, firmware, an image
  that drives new pads, a tool step aimed at an EEPROM). Check a subagent's claims before relying on them.
- **Root causes, no hacks:** no "retry until it works"; a measurement is not enough, it needs a known
  reason (e.g. the A/V offset, docs/reference/analog-engine.md "A/V offset").
- **The USB thread is only for USB**; keep every lesson of the vendor era (docs/reference/core-runtime.md
  "USB threads", "Vendor-era lessons").
- **Tooling checks what runs:** the running image's design is checked; a clear error or the right image
  loaded, above all in the app.
- **Measured results go into the docs** (the matching docs/reference page); commit and push to `main`
  after each step; ask the owner when a decision is theirs.
- Serial numbers are shown as on the box label (last 8 digits in decimal, `61702907`) everywhere.
- The cables come from an old box: a "totally silent" signal with no other explanation means ask the owner.

## The rigs (2026-12-20)

- **Linux host** `jonas@192.168.0.103` (skill linux-host-device): a **500** (61702907) and a **700**
  (60200246), the 700's S-Video, composite and audio out into the 500, and
  FireWire between them. Driven from Windows or the Mac with `scripts/linux-remote.sh`.
- **Rig lock:** one agent or person drives the Linux boxes at a time: `scripts/hw/rig-lock.sh take|try|release|who
  NAME` (`take` waits on the host: run it in the background). Never steal the lock; ask the lead.
- **Windows PC** (the lead): two 510s on WinUSB, usb:2-1 (03502862, the test unit) and usb:1-8
  (82338660, the owner's VCR / VHS box, composite). The lint and other scripts call `python3 -I` and need
  numpy: from Git Bash a shim `build/tools/bin/python3` points at `C:\Python310`.
- Two analog captures can share a USB bus with real pictures (acap ~7-10 MB/s each, 23 with pure noise; limit
  ~30 MB/s per bus); noisy or uncoded-araw captures want a bus each.
- Stop at the first failure and keep the `--out` directory; raw logs of a run stay under `build/`
  (git-ignored).

## The tool: MarvinCaptureCLI (run from `build\windows-x86_64\dist`)

It is the only shipped command-line tool (the old pinlist, pincli, pinanalog,
pindeck are gone). It finds `firmware\` next to `marvin-core.dll`; the exe needs
`libwinpthread-1.dll` and `libusb-1.0.dll` next to it (the build script copies
them; exit code `-1073741511` (0xC0000139) = a wrong `libwinpthread` was found
on PATH, rebuild with the script).

```
MarvinCaptureCLI                         # help + device table (id, name, vid:pid, serial, state)
MarvinCaptureCLI --rew --wait            # deck control, left to right
MarvinCaptureCLI --rew --wait --play --capture tape.dv --wait --rew --wait
MarvinCaptureCLI -d <id|serial|file> -i svideo --capture a.avi --wait wallclock=00:00:10
MarvinCaptureCLI -i composite --wait wallclock=00:00:05     # analog bring-up + signal check only
```

Exit codes: 0 ok, 1 usage, 2 device, 3 deck, 4 capture ended abnormally, 5 a
capture received no video (nothing written), 130 Ctrl-C. Human output goes to stderr (redirect with `2> log.txt`), stdout is
reserved for `--capture -`. Syntax and semantics: `docs/cli.md`.

Switching between DV and analog is just another invocation (the next run's
bring-up reloads the other FPGA bitstream); no replug needed.

Warm start: a run finds out which design the FPGA already holds
(`marvin_hw_probe_fpga`, docs/reference/startup.md "Warm start") and skips the upload when it
is the wanted one, so back-to-back runs of the same kind start in 0.2 s (analog) /
~1 s (DV). The debug log says `FPGA: capture design already loaded, skipping the
upload` / `OHCI design already loaded ...`. There is no switch to force the cold path any
more; a true power-up state (nothing loaded) needs a replug. `-i` may be repeated in one command line (`-i composite --wait ...
-i svideo --wait ...`): S-Video <-> composite switches without a new bring-up.

## Debug logging: `--debug`

`--debug` prints every core log level (prefixed `debug:`/`info:`/`warning:`/
`error:`) and the status as one plain line per second. There are no debug
environment variables any more. What it shows:

```
debug: pinnacle: opened Pinnacle 510-USB (2304:0223, usb:2-1), interface 0 claimed
debug: pinnacle: step "Uploading FPGA firmware" (the previous step took 2836 ms)
debug: pinnacle: FPGA bitstream uploaded in 1006 ms
debug: p1394: NodeID 0x8000ffc0 SelfIDCount 0x00010014 -> node 0 of 2
info: pinnacle: camera is node 1 (oMPR 0x3fff0003); connected to oPCR[0] 0x013f007a, channel 63
debug: AV/C -> 00 20 c4 65                      (command frame sent to the camera)
debug: AV/C <- ACCEPTED 09 20 c4 65             (response: ctype name, then the frame)
```

Raw AV/C probing of arbitrary frames or OHCI registers (the old
`pindeck raw:`/`reg:`) is no longer possible from a shipped tool, but the tool
is in git history: `git worktree add ../old febfca6~1`, build the `pindeck`
target there (cmake as in docs/building.md; also pincli, pinanalog, pinlist;
pinctl is in `3614da4~1`), details in docs/usage.md (Diagnostics); the log shows
the traffic of the normal commands (the 1 Hz state/timecode poll appears as two
lines per second). For the raw USB stream and the image's registers use the
developer tool (docs/reference/fpga-tool.md: `fw-stream --raw`, `fw-1394 reg`,
`fw-i2c-rd`). Test hooks that remain: `MARVIN_REPLAY=<file>` (virtual replay device, no
hardware).

The GUI takes `--debug` too: start `build\windows-x86_64\dist\MarvinCaptureGUI.exe --debug`
from a console, or with stdout redirected to a file, to read its log.

## Smoke test (what to run after changing the core)

1. `MarvinCaptureCLI` : help and the device table (state `ready`).
2. `MarvinCaptureCLI --debug --rew --wait 2> d.log` : the log has the bring-up
   steps, `AV/C ->` / `AV/C <-` lines and one status line per second.
3. `MarvinCaptureCLI --debug -i composite --wait +00:00:05:00` : analog bring-up,
   "no signal" when nothing is attached, exit 0.
4. `MarvinCaptureCLI --rew --wait` again : the switch back to DV works.

## Diagnosing "USB error" / device not ready

The engine error text names the failing step (the open path in `src/core/marvin_hw_bringup.c`
and `src/engine/marvin_dvlink.c`, step markers in `src/core/marvin_hw_1394.c`); with
`--debug` the steps before it are in the log.

- `FireWire link init failed while waiting for the FireWire bus to come up (no
  valid node ID)`; the log shows `NodeID 0x0000ffff`: the link controller works
  but no 1394 bus reset completed. The deck/camera FireWire port or cable isn't
  answering electrically. Try another cable, power-cycle the deck with the cable
  attached. Not fixable in software.
- `... USB transfer error (LIBUSB_ERROR_...)` at a step: real USB/driver problem.
- `Cannot open the device: ...`: libusb open/claim failed (another process, driver).
- `Cannot read FPGA bitstream` / `Device initialisation failed`: firmware problem.
- Analog start failures still show the generic "USB error" (not yet detailed).

## Frame-accuracy check (analog)

User plays a QR-coded test DVD (frame number per frame) into S-Video and
captures ~65 min in the GUI; analyze with
`python analyze_qrcode_video.py "<file>.mkv" --max-duration 0` from
`C:\Users\Jonas\Desktop\scripts\analyze-qrcode`. Baseline: 0 missing / 0 dup /
0 undecodable. See `docs/reference/analog.md`.
