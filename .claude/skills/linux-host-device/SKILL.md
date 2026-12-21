---
name: linux-host-device
description: The Linux SSH host jonas@192.168.0.103: the FPGA build host (Quartus II 11.0 native, used by scripts/fpga-remote.sh) and the place to build and run the core and MarvinCaptureCLI on Linux; no device attached at present; sync the tree, build, no-sudo udev access, where the Ghidra decompilation of the vendor driver lives.
---

# Linux host (FPGA build host)

Host: `jonas@192.168.0.103` (Ubuntu 25.04, x86-64, 6 cores). Plain `ssh` key login works from the Mac
and from Windows Git Bash (BatchMode); no password is ever used. If key login fails, stop and ask the user.

**A Studio 700-USB (usb:1-8) and a 500-USB (usb:1-10) are attached** (since 2026-12-19; cabling, rig lock
and the owner's rules: skill test-with-hardware-device, "The rigs"). The box is the FPGA build host: native-speed Quartus,
much faster than the emulated OrbStack VM, which is no longer used and stays off.

## Quartus (FPGA builds)

Quartus II 11.0 Web Edition (32-bit, with Cyclone) is installed in `~/altera/11.0/quartus`
(`~/altera/11.0/quartus/bin/quartus_map --version`: 11.0 Build 157). i386 multiarch libraries and
python3-numpy are installed; the unpacked installer is in `~/quartus-installer/`. Do not run Quartus
there by hand: `fpga/<image>/build.sh` on the Mac / Windows sends jobs through
`scripts/fpga-remote.sh` (job dirs `~/fpga-jobs/<image>-<time>-<random>`, slots `~/fpga-jobs/.slots`;
`scripts/fpga-remote.sh list|log|clean|check`). Install steps and details: docs/building.md "FPGA builds".

## One-command driver: scripts/linux-remote.sh (from the Mac)

`scripts/linux-remote.sh sync|build|run|fetch|usb|all` (usage at the top of the script). Tree on the host:
`~/marvin-main` (override `LINUX_HOST`, `LINUX_DIR`). `sync` rsyncs `git ls-files -co --exclude-standard`
(so no build/, third_party products, decode/captures; uncommitted edits included), removes files deleted
locally under src/tests/scripts/fx2fw (stale `src/*.c` break the CMake glob), and adds the git-ignored
run-time files: `fpga/*/out/*.rbf` + `.rbf.lint`, `docs/datasheets/fx2-eeprom/*.bin` (that folder only),
`tests/data/*`, and any `--data FILE`. `build` runs `scripts/build.sh --skip-gui --skip-tests` (incremental,
no Rust decoder on the host; ~14 s after a sync, <1 s when nothing changed). `run CMD ARGS` runs in the repo
root there, streams, returns the exit code, and prints a USB access check if the command failed and no
Pinnacle node is accessible. `fetch REMOTE [LOCAL]` -> `build/linux-remote/`. `all [--data F] CMD ARGS` = all three.
Example: `scripts/linux-remote.sh run build/linux-x86_64/dist/MarvinFpgaTool -d usb:1-8 fw-probe`
(`-d` takes the id from `MarvinCaptureCLI --list-devices`, e.g. `usb:1-8`, not "700").

## Sync the tree (from the repo root in Git Bash)

```
git ls-files -z CMakeLists.txt src tests firmware scripts docs third_party LICENSE | tar --null -T - -czf -   | ssh jonas@192.168.0.103 'rm -rf ~/marvin-main && mkdir -p ~/marvin-main && cd ~/marvin-main && tar xzf -'
```
Only tracked files are sent (commit or `git add` new files first). The gui/ folder is Windows-only.

## Build on the host

FFmpeg is built once per tree with the repo script (needs the current config: the nut muxer etc.;
an old prebuilt slice makes test_stdout_sinks fail with "no NUT muxer"). Source tarballs can be
reused by copying `third_party/ffmpeg-src` from a previous tree first:
```
cd ~/marvin-main && bash scripts/build-ffmpeg.sh        # ~30 s with the tarball present, minutes otherwise
bash scripts/build.sh --skip-gui                         # core, CLI, ctest
```
Outputs: `build/linux-x86_64/dist/MarvinCaptureCLI`, `build/linux-x86_64/dist/libmarvin-core.so`
(CMake tree in `build/linux-x86_64/core`), 27 ctests (all pass on Linux as of the rename).
`scripts/build.sh` needs `ninja` (installed on the host); it works with the per-platform layout.
Passwordless sudo is enabled for jonas. When a device is attached it may be the 500-USB (2304:0213)
or the 510-USB (2304:0223); the CLI's device table says which. `/dev/cpu_dma_latency` is `root 0600`; for
capture tests that should be clean on a quiet machine, `sudo chmod 666 /dev/cpu_dma_latency`
(and back to 600 after), see docs/reference/analog.md "Power saving and capture reliability". Do not
`pkill -f` a pattern that appears in your own ssh command line (it kills the session).
`MarvinCaptureCLI --help` ends with "No devices found." when no device is attached.

## Running against a device (when one is attached)

`/etc/udev/rules.d/99-pinnacle.rules` (`SUBSYSTEM=="usb", ATTR{idVendor}=="2304", MODE="0666"`)
makes the node world-accessible: run everything as `jonas`, **no sudo** (the auto-mode
classifier refuses `sudo -S` anyway). Check with `ls -l /dev/bus/usb/001/*`. Without access
the CLI says `device already open in another process` (that is EACCES).

No camera is attached, so only bring-up can be tested. Quick checks from `~/marvin-main`:

- `./build/linux-x86_64/dist/MarvinCaptureCLI` (no arguments): help and the device table -- model name, GUID serial.
- DV bring-up to "ready": `timeout 60 ./build/linux-x86_64/dist/MarvinCaptureCLI --debug --wait wallclock=00:00:05 2> d.log`
  (the first action is a wait, so the session comes up as DV) expects `NodeID 0xc000ffc0 ... node 0 of 1`
  and "no camera answered on the 1394 bus" in the log.
- Analog bring-up: `timeout 40 ./build/linux-x86_64/dist/MarvinCaptureCLI --debug -i composite --wait wallclock=00:00:05 2> a.log`
  (decoder answers, "no signal", exit 0). **Always** wrap the CLI in `timeout`: a capture without a
  terminating `--wait` runs until Ctrl-C and hangs the ssh call (then `pkill MarvinCaptureCLI`).
- Crash hunting: `gdb -batch -ex run -ex bt --args ./build/linux-x86_64/dist/MarvinCaptureCLI ...` (gdb is installed).

The app and MarvinFpgaTool now load our own FX2 firmware into the FX2's RAM on
every model (`pinnacle_bringup_open`; the boot EEPROM is never written), the
510-USB included, where it is untested. Before the round-13 first-contact step
on the 510 has passed (`scripts/hw/round13-analog.sh first510`, which writes
`first510.ok`), run nothing on it that loads our firmware or an image: no
capture with the app or the CLI, no `fw-load`.

## Vendor driver decompilation on the host

`~/tools/decompiled_avs.c` (MarvinAVS64.sys, Ghidra, `FUN_0002c280` bitstream select at
line ~19899, PID branches by grepping `0x223`), `~/tools/decompiled_all.c` (MarvinBus64),
`~/pinnacle-driver/marvin/*.sys` (the binaries), Ghidra in `~/tools/ghidra_12.1.4_PUBLIC`.
What the PID branches say is summarised in docs/reference/hardware.md (Models).

Useful starting points in `decompiled_avs.c` (see docs/reference/hardware.md, Models): `FUN_00019588`
(capability word per PID, `0xc4` = PID field), `FUN_0002c280` (bitstream per PID), `FUN_0002bf8c`
(FX2 `.bix` download), `FUN_0002cb5c`/`FUN_0002cc90` (identity reads: `80 idx 08` for the CR
family, vendor request 0xA0 for classic). `grep -n '0x206\|0x212\|0x224'` finds every PID branch.
Edit scripts: when patching C with python, do not put `\n` inside a non-raw triple-quoted string
that is also a C string literal; use the Edit tool, and grep the build log for `error` (a stale
binary makes a failed build look like a pass).
