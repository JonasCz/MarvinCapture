# decode

The software decoder for raw captures of the SAA7113's ADC samples, built here alongside the
capture side so the two can change together. The captures now come from our `araw` FPGA image
(`MarvinCaptureCLI --decoder software --write-raw-samples BASE`: `BASE.pal.y.u8` + `BASE.pal.c.u8` or
`BASE.pal.cvbs.u8` (`ntsc` for NTSC), [analog-engine.md](../docs/reference/analog-engine.md#raw-samples); `MarvinFpgaTool
fw-acap-capture` writes the older interleaved `BASE.u8`). The earlier capture program, MarvinRawCapture,
was removed ([fpga-acap.md](../docs/reference/fpga-acap.md#raw-saa7113-samples)); the captures in `captures/` that it made keep
their format. The capture format
(`BASE.u8`, `BASE.wav`, `BASE.txt`, `BASE.stamps.csv`, `BASE.clock.csv`), the Y/C pair order,
free-run vs line-locked, and the decoder's needs feed back into the FPGA design and the CLI.

- `ycdecode/`: the decoder (Rust, a run-time loaded library + the `ycdec` tool); see its README.
- `captures/`: test captures, one folder per session, each with a `README.txt` that says what
  every file is. Only the README files are in git (`.gitignore`); the data (`.u8`, `.wav`, `.tbc`,
  `.mp4`, CSVs, logs) stays on the machine that made it.
