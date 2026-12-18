# Board-mapping runbook (E1, E2, E4, E5 on the 700-USB)

One script runs the experiments step by step: `scripts/hw/board_map_700.py` (python3, no dependencies).
The command sequences are those of [board-unknowns.md](board-unknowns.md) section 3.1; the questions and
"done when" are in the handoff section 4. Prepared offline on 2026-12-18; **first run on hardware 2026-12-18** (E1, E2, E4, E5; results in
[board-unknowns.md](board-unknowns.md) section 7).

## Before you start

- Build is current: `build/macos-arm64/dist/MarvinFpgaTool` and `MarvinCaptureCLI` exist (`--bin-dir` for
  another platform), `fpga/pinmon/out/pinmon.rbf` and its `.lint` exist (the script checks the CRC).
- Nothing else holds the 700 (GUI, MarvinCaptureCLI, MarvinPlayout*). Get the ids from
  `MarvinCaptureCLI --list-devices` (`usb:2-1` or the serial, e.g. `61702907`).
- For E5: the 700's composite OUT (ST4) cabled into the 500's composite IN, the 500 attached too.
- Look first: `python3 -I scripts/hw/board_map_700.py DEV700 DEV500 --dry-run` prints every command, no USB access.

## Run

```
python3 -I scripts/hw/board_map_700.py DEV700 [DEV500] [--only E1,E2,E4,E5] [--cap-secs 8]
```

Before each experiment the script says what it does and waits: **Enter** = go, `s` = skip it, `q` = quit
(restores first). Output goes to `build/board-map-<timestamp>/` (outside git): every command's raw output as
`NN-label.txt` (command line, exit code, text), `summary.md`, `results.json`. Without DEV500 E5 is skipped.

| Exp | What happens | You do | Result |
|---|---|---|---|
| E1 | load pinmon (alt 3); `pinmon --secs 3`; `pinmon --i2c --alt 1 --secs 3`; twice | part 1: no video input; part 2: composite source with a picture | table per unknown pad (10-12, 25-28, 31-42, 54, 56, 58, 60, 62, 126) x run: `0` steady 0, `1` floating, rate or `toggling`; verdict column. Steady 0 in all runs = FX2 PA1 candidate (probe FX2 34 against that pad); none = PA1 not on the FPGA |
| E2 | `i2c-rd 4a 11 2`; `12=22`; `11` = 0c, 2c, 8c, 08, 0c with `pinmon --secs 2` after each; optional `12=b7`; restore 12=02, 11=0c | optional step needs a picture source (y/N) | pad that is high only with 11=2c = RTS0, only with 8c = RTS1, edges with 0c but none with 08 = RTCO; none moved = the line goes elsewhere (RTCO: ADV SCRESET). With b7: pads near 15.6 kHz / 50 Hz are listed as HREF / VS hints |
| E4 | `i2c-wr 54 01 10`; read; `reset 54`; `release 54`; 50 ms; read | nothing | `YES` (reads 58) = ADV7179 RESET on PD1; `NO` (still 10) = not on PD1 |
| E5 | reload pinmon; reset/release 54; the ADV7179 sequence of 3.1 (PAL, bars, TR07 toggle); `MarvinCaptureCLI -d DEV500 -i composite --capture e5-bars-pinmon.avi --wait wallclock=00:00:08`; `reset 4a` (LLC off); capture again; `release 4a` | optional reference by hand first (`MarvinPlayoutAnalog -d DEV700 --bars`, capture on the 500, stop it); answer y/N whether bars appeared in each capture (look at the .avi) | bars with pinmon, gone with LLC off = CLOCK is LLC (skip probe group 1); no signal with pinmon = CLOCK from an FPGA pad (PLL1_OUT 26/27?): probe group 1 |

The 8 s capture length (the handoff says 5) allows the ~5.5 s bring-up on the 500; change it with `--cap-secs`.

## Safety and restore

- Whitelist (`Tool.check`): only `MarvinFpgaTool` with `load` of the pin monitor image (`--design d`), `regs`,
  `pinmon`, `reset`/`release` of 4a and 54, `i2c-rd` of 4a / 54, `i2c-wr` to 54 and to **4a registers 11 and
  12 only**. No EEPROM address, no op 81, no other image, no `wr`, `stream`, `pci*`. Anything else raises
  before it is sent (also in `--dry-run`). The 500 only gets `MarvinCaptureCLI`.
- The pin monitor drives no unknown pad; its own lint gate and the tool's gates apply to the load.
- On a normal end, an error, `q`, Ctrl-C or SIGTERM the script runs the restore: release 4a if held,
  SAA7113 0x12 = 02 and 0x11 = 0c, ADV7179 reset/release 54 (back to its reset state, bars off), then `regs`
  (any command: streams off, alt 3). A second Ctrl-C is ignored during the restore.
- After E2/E5 the SAA7113 registers were rewritten (CE release resets them): run MarvinCaptureCLI (or load
  the capture image) before using video again. If the device then looks wedged, ask before replugging
  (test-with-hardware-device rule).

## Not scripted

- **E7 loop-through** is not a pure command sequence: it needs the vendor capture image running on the 700
  (MarvinCaptureCLI owns the device then, so MarvinFpgaTool cannot write the encoder at the same time).
  The register part, once a way to run both exists: encoder as E5, then `i2c-wr 54 02 06`,
  `i2c-wr 54 09 00 00 00 00`. The luma-ramp variant waits for the aplay bring-up.
- E3, E6, E8, E9: other sequences in board-unknowns 3.1; not in this script.

## Offline checks (no device)

`python3 -I scripts/hw/board_map_700.py --selftest` runs: parsing of the documented pinmon table
(`scripts/hw/board_map_fixtures/sample_*.txt`, formats from `src/cli/marvin_fpga.c`), the whitelist, and the
whole flow against fake tools (`board_map_fixtures/fake_bin`, a small model of the board: RTS0/RTS1/RTCO
pads, ADV7179 reset) including a simulated Ctrl-C with restore. `--parse FILE` classifies one saved pinmon
output. `--interrupt-after N` simulates Ctrl-C after N commands (use with `--bin-dir` pointing at the fakes).

## After the run

Copy the verdicts into board-unknowns.md sections 5/6, update `fpga-own-design.md` and
`fpga/common/marvin700_pins.qsf`. Unconfirmed assumptions in the parser: the real `pinmon` table follows
the `printf` formats in `pm_print_table` (checked against the source only); the `--list-devices` check is a
substring match of the id in its output.

## First hardware run (2026-12-18, 700 = usb:1-1.3 behind a hub, 500 = usb:0-1)

- The parser and the whitelist worked unchanged on the real output (86 pads per table, 25 unknown pads
  classified; `--parse` agrees); no fixture change was needed.
- Answers can be piped (`printf '\ns\n\nn\n\n' | python3 -I scripts/hw/board_map_700.py ... --only E1,E2,E4`);
  E5 needs a look at the captures between its two y/N questions (run it with stdin from a FIFO).
  Homebrew ffmpeg was broken on this Mac (libjxl), so the frames were checked by decoding one YUY2 frame
  of the uncompressed AVI by hand (720 x 576).
- E2 printed `regs 11/12 read 00 00`: normal after a replug before any capture image has run.
- `--bin-dir` pointed at a copy of a HEAD build; the script must be run from the repo root (it does `cwd=ROOT`).
