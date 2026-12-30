---
name: build-and-test
description: Build the Pinnacle 500-USB driver (core library, MarvinCaptureCLI, GUI: MarvinCaptureGUI.exe on Windows, MarvinCapture.app on macOS) with scripts/build.ps1 on Windows or scripts/build.sh on macOS/Linux, and run the automated ctest suite. Use when asked to build or rebuild. For testing against the real device see test-with-hardware-device.
---

# Build and test

Full reference: `docs/building.md`. Windows is the practical, tested path; macOS and Linux are below.
Build output is per platform, `build/<os>-<arch>/{core,dist,gui}` (os = windows,
macos, linux; arch = x86_64, arm64), so builds from different platforms can share one tree.
`scripts\build.ps1 -Arch arm64` builds Windows on Arm (MSYS2 CLANGARM64). All six platforms'
installers and the Android APK can also be built by the manual GitHub Actions workflow (`docs/ci.md`).

## Build

Always use the script; it builds FFmpeg (first time), the core DLL, the CLI,
runs ctest, builds the GUI and assembles `build\windows-x86_64\dist`:

```powershell
scripts\build.ps1               # everything
scripts\build.ps1 -SkipGui      # core + CLI + tests only (fast, no .NET needed)
scripts\build.ps1 -SkipTests    # skip ctest
```

It needs MSYS2 UCRT64 (`C:\msys64`) and, for the GUI, the .NET 10 SDK. It puts
`C:\msys64\ucrt64\bin` on PATH itself.

Quick native-only iteration (no script): in PowerShell with
`$env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;$env:PATH"`, then
`cmake --build build/windows-x86_64/core` and `ctest --test-dir build/windows-x86_64/core`. This does **not**
update `build\windows-x86_64\dist`; either rerun the script or copy `marvin-core.dll` and
`MarvinCaptureCLI.exe` from `build\windows-x86_64\core` into `build\windows-x86_64\dist`.

Output: `build\windows-x86_64\dist` holds `MarvinCaptureGUI.exe`, `MarvinCaptureCLI.exe`,
`marvin-core.dll`, `libusb-1.0.dll`, `libwinpthread-1.dll`, the runtime files of
the GUI and `firmware\`. (The old `cli` folder with pincli, pinanalog,
pindeck, pinlist is gone; the script deletes a leftover one. Trees from before the
per-platform layout, `build\core`, `build\dist`, `build\gui`, are no longer used;
`-Clean` does not touch them, delete them by hand.) `MarvinCaptureCLI`
is the only command-line program; run it from `build\windows-x86_64\dist`.

## macOS and Linux

```sh
bash scripts/build.sh                  # core, CLI, ctest, and on macOS the GUI
bash scripts/build.sh --config Debug   # Release (default) or Debug
bash scripts/build.sh --skip-tests     # skip ctest
bash scripts/build.sh --skip-gui       # macOS: no MarvinCapture.app (Linux has no GUI)
bash scripts/build.sh --clean          # delete only this platform's build/<os>-<arch> first
```

On macOS the GUI is `gui/macos` (SwiftPM; needs only the Command Line Tools with
Swift 6.x, no Xcode): `swift build` into `build/macos-arm64/gui`, icon via
`iconutil`, then `dist/MarvinCapture.app` is assembled and ad-hoc signed.
Quick Swift-only iteration with the core already built:
`swift build --package-path gui/macos --scratch-path build/macos-arm64/gui -Xlinker -L$PWD/build/macos-arm64/core`
(a bare binary needs `DYLD_LIBRARY_PATH=build/macos-arm64/core`; this does not
update `dist/`). Details: the gui-changes skill and `gui/macos/README.md`.
Output in `build/<os>-<arch>/dist`: `MarvinCaptureCLI`, the core library
(`libmarvin-core.dylib` on macOS, `libmarvin-core.so` on Linux), on macOS the
bundled `libusb-1.0.0.dylib` (no Homebrew needed at run time), `firmware/`, and on
macOS `MarvinCapture.app`; for example `build/macos-arm64/dist/MarvinCaptureCLI`.
The CMake tree is `build/<os>-<arch>/core`. The build rewrites `docs/cli.md`
from `docs/cli.md.template` (`scripts/sync-cli-help.sh`); a diff there after a
build is normally only a changed help text from the C source.

## Pitfalls

- **Exit code -1073741511 (0xC0000139) from the CLI**: it picked up a wrong
  `libwinpthread-1.dll` from PATH (Git's mingw64, `Desktop\ffmpeg`). The script
  copies the right one next to it; if you see this on an old
  `build\windows-x86_64\dist`, rebuild with the script.
- Don't rebuild `build\windows-x86_64\dist` while the GUI is open (it locks the files).
- **Edits that silently don't apply**: when patching source with scripts, assert
  the match exists; the files are CRLF in the working tree. Prefer the Edit tool.

## Automated tests vs. hardware tests

`ctest` (and `scripts\build.ps1` without `-SkipTests`) is the **automated code
test suite**: unit tests plus replay tests that run on recordings, no device
needed. Testing against the real device, its deck or camera is a separate,
manual activity: use the **test-with-hardware-device** skill (MarvinCaptureCLI,
`--debug` logs, diagnosing "USB error"). The replay tests use the `MARVIN_REPLAY`
environment variable (the replay device).

The recordings are made at test time with the ffmpeg command-line tool (found on PATH
at configure time) and `tests/make_dvusb.c` (wraps them into dv image USB dumps, `dvusb-*.bin`), into `build/<os>-<arch>/core/tests/data/`;
nothing is committed (`tests/data/README.md`). Without ffmpeg those tests print SKIP
and pass, unless `CI` is set: then they fail. Install it with
`scripts/install-deps.sh --tests` / `scripts\install-deps.ps1 -Tests`.
