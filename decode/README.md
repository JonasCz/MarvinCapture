# decode

The software decoder for raw captures of the SAA7113's ADC samples, built here alongside the
capture side so the two can change together. The captures now come from our `araw` FPGA image
(`MarvinFpgaTool fw-acap-capture`, later the app). The earlier capture program, MarvinRawCapture,
was removed ([docs/reference/rawcap.md](../docs/reference/rawcap.md)); the captures in `captures/` that it made keep
their format. The capture format
(`BASE.u8`, `BASE.wav`, `BASE.txt`, `BASE.stamps.csv`, `BASE.clock.csv`), the Y/C pair order,
free-run vs line-locked, and the decoder's needs feed back into the FPGA design and the CLI.

- `ycdecode/`: the decoder (Rust, a run-time loaded library + the `ycdec` tool); see its README.
- `tools/cvbs_fixed.py`: runs cvbs-decode (from vhs-decode) with fixed black / sync-tip levels
  instead of its per-field auto sync. Run it with the vhs-decode venv's python:
  `python cvbs_fixed.py BLANK_CODE TIP_CODE <cvbs-decode args>`.
- `captures/`: test captures, one folder per session, each with a `README.txt` that says what
  every file is. Only the README files are in git (`.gitignore`); the data (`.u8`, `.wav`, `.tbc`,
  `.mp4`, CSVs, logs) stays on the machine that made it.
