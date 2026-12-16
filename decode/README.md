# decode

The software decoder for raw captures from MarvinRawCapture ([docs/rawcap.md](../docs/rawcap.md)),
built here alongside the capture side so the two can change together: the capture format
(`BASE.u8`, `BASE.wav`, `BASE.txt`, `BASE.stamps.csv`, `BASE.clock.csv`), the Y/C pair order,
free-run vs line-locked, and the decoder's needs feed back into the FPGA design and the CLI.

Nothing of the decoder itself exists yet; this folder starts with the test captures and the
tools used on them so far (moved in from a separate `y-c-decode-rs` folder, 2026-12-16).

- `tools/cvbs_fixed.py`: runs cvbs-decode (from vhs-decode) with fixed black / sync-tip levels
  instead of its per-field auto sync. Run it with the vhs-decode venv's python:
  `python cvbs_fixed.py BLANK_CODE TIP_CODE <cvbs-decode args>`.
- `captures/`: test captures, one folder per session, each with a `README.txt` that says what
  every file is. Only the README files are in git (`.gitignore`); the data (`.u8`, `.wav`, `.tbc`,
  `.mp4`, CSVs, logs) stays on the machine that made it.
