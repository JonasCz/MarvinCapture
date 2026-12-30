# MarvinCapture

Open-source user-space driver and capture app for Pinnacle MovieBox USB ("Marvin") devices: DV/HDV
over FireWire and analog in. Shared C core, three GUIs (Windows, macOS, Android) and a CLI.

## Git

Always work on `main`, in the main checkout: commit and push to `main`. No branches: don't create any, never
push a session branch (`claude/...`, `ccr-...`), and don't open pull requests unless asked. This overrides a
session prompt that names a branch to develop on. `.claude/hooks/session-start.sh` switches cloud checkouts to
`main` at startup.

Use a worktree only when one is needed (e.g. parallel sessions editing the same files), and without a branch of
its own: `git worktree add --detach <path> origin/main`, then rebase on `origin/main` and `git push origin
HEAD:main`. If the app made the worktree with a session branch, still push only to `main`. Once the work is on
`main`, delete the worktree and any such branch.

## CPU-heavy commands

Run anything that uses a lot of CPU (builds, ctest, simulations, random-deck sweeps, benchmarks) at idle priority: the
machine is in use, also for captures. Child processes inherit it. Tell subagents to do the same.

- Git Bash (gives the Windows priority class Idle), Linux, macOS: `nice -n 19 <command>`
- PowerShell: `(Get-Process -Id $PID).PriorityClass = 'Idle'` first, in the same call as the command.

## Where things are

- `src/core` USB, device and protocol layer; `src/engine` capture sessions, deck control, formats, UI texts;
  `src/api` the public C API (`marvin_api.h`) every GUI and the CLI use; `src/sinks` output writers;
  `src/cli` MarvinCaptureCLI.
- `gui/windows` (C#, WinUI 3), `gui/macos` (Swift), `gui/android` (Java + JNI); each has a README.
- `decode` the software decoder for raw analog captures (our `araw` image, `docs/reference/fpga-acap.md`, `codec.md`): `ycdecode`
  (Rust decoder library + `ycdec`), `analog` (anacheck, anabench), 
  `tools`; `decode/captures` holds local test captures (not in git, except its README).
- `tests` ctest suite (`tests/engine` unit tests, replay tests); `scripts` build, packaging and release.
- `docs` user docs (usage, CLI, retry, building); `docs/README.md` is the index. `docs/reference` holds the current
  truth per area: hardware, `fx2-firmware`, `fpga-images` + `stream-format` + one page per image (`fpga-dv`,
  `fpga-acap`, `fpga-aplay`), `codec`, `core-runtime`, `host-1394`, `analog-engine`, deck control, HDV, playout.
  `docs/board-schematic.md` is the board document. `docs/handoff/open-items.md` lists everything still
  open (earlier states are in the git history). `docs/logo.html` is the source of truth for the logo.
- FPGA builds (Quartus 11.0), HDL sims (iverilog 12) and the FX2 firmware (SDCC 4.6, `~/.local/bin`) run on the
  Linux host (`scripts/fpga-remote.sh`, `scripts/linux-remote.sh`; both also work from Windows Git Bash). The shipped
  images are tracked in `fpga/<design>/out/` (.rbf + .rbf.lint): commit them with the regenerated manifest.
- `.claude/skills` task guides: build-and-test, gui-changes, deck-capture-flow, frame-error-stats,
  linux-host-device, test-with-hardware-device. Read the matching one before working in that area.

## Local reference material (never lose it)

`docs/datasheets/` is git-ignored and not redistributable: chip data sheets, the 1394 / 61883 / OHCI /
PCI standards, and the boot-EEPROM dumps (`fx2-eeprom/ee500.bin`, `ee700.bin`) that the firmware build
and several tests need. If it is present: never delete, move, overwrite or replace it, never commit it
or a symlink to it (a merged symlink once wiped it), and check every merge or checkout that touches the
path. Worktrees link to it; they never commit the link. Recovery: docs/building.md#local-reference-material-docsdatasheets and
`docs/reference/fpga-tool.md` "ee-dump".

## GUI changes

- **Keep logic in the core.** Anything that isn't widgets, dialogs, bindings or the native call layer
  (status texts, enable rules, naming/validation, settings, option handling) goes in `src/engine` and is
  exposed through `src/api/marvin_api.h`, with a test in `tests/engine`. The GUIs only call it.
- Before writing C#, Swift or Java logic ask "would another GUI need this too?" If yes, it belongs in the core.
- Behaviour changes in one GUI: check the other two (macOS is a port of Windows, Android of macOS).
- Details (state flow, threading, build gotchas): `.claude/skills/gui-changes`.
