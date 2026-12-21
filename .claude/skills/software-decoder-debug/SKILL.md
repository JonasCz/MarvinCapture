---
name: software-decoder-debug
description: Capture the raw analog samples the software decoder gets (MarvinCaptureCLI --write-raw-samples), plus matching hardware- and software-decoder captures, and compare them (flicker, brightness, field offset) with ffmpeg + numpy; decode the raw capture offline with ycdec to try decoder changes. Use when debugging or tuning decode/ycdecode (the software decoder) against the SAA7113 hardware decoder.
---

# Debugging the software decoder against raw captures

The software decoder (`decode/ycdecode`, Rust; `marvindecode-*.dll` in the app) turns the raw ADC
samples of the `araw` FPGA image into pictures. To debug it: capture the raw samples once (MarvinCaptureCLI `--write-raw-samples`), decode
them offline as often as needed with `ycdec`, and hold the result against (a) the raw levels
themselves and (b) a hardware-decoder capture of the same source. Background:
`docs/reference/fpga-acap.md#raw-saa7113-samples`, `docs/reference/analog-engine.md#raw-samples`, `decode/ycdecode/README.md`. Read the
`test-with-hardware-device` skill first (device ownership, replug rule).

## 1. Captures (one folder per session in `decode/captures/<name>/`)

Only the folder's `README.txt` goes into git (commands, results, what the capture shows); the media
stay local. Use a static, known source: the QR test DVD (white margin, frame number) is good for
brightness work, colour bars for colour.

Pick the unit: `MarvinCaptureCLI` (no arguments) lists ids and serials; `-d` takes either.

```bash
R=/c/Users/Jonas/Desktop/MarvinCapture; B=$R/build/windows-x86_64/dist; T=$R/build/windows-x86_64/core
cd $R/decode/captures/<name>
# hardware decoder (SAA7113, acap image), 30 s
$B/MarvinCaptureCLI.exe -d <serial> -i composite --decoder hardware --capture hw.avi --wait wallclock=00:00:30 2> hw-capture.log
# software decoder (araw), and the raw samples it decoded: sw.avi + cap.pal.cvbs.u8 (S-Video:
# cap.pal.y.u8 + cap.pal.c.u8), the same pictures
$B/MarvinCaptureCLI.exe -d <serial> -i composite --decoder software --write-raw-samples cap --brightness 110 \
  --capture sw.avi --wait wallclock=00:00:30 2> sw-capture.log
```

- `--write-raw-samples BASE` (docs/reference/analog-engine.md#raw-samples): one byte per sample at
  13.5 MHz, line-locked (864 samples a line PAL, 858 NTSC); the names say the input and standard. It
  writes from the moment the input comes up (27 MB/s S-Video, 13.5 MB/s composite), so the files start
  a little before `sw.avi`. Needs `--decoder software`; existing files are never written over.
- **Brightness**: the software decoder's picture is darker at the same setting; `--brightness 110`
  (instead of 128) about matches the hardware's level (background Y 229.5 against 232.3). Compare at
  matched brightness, or the eye reads the darker picture as worse.
- The capture must end without lost records or a host-buffer warning (sw-capture.log), and the log's
  `raw samples:` summary should say `1 run(s)` (more = the input restarted: breaks in the time base,
  each logged with the sample it starts at).
- Hardware and software captures one after another show different stretches of the source. For an
  A/B on identical content, decode `cap` offline (step 2) and compare that with `sw.avi` (same
  pictures) or with the hardware AVI statistically (same source type, static area), or replay the
  source from the same point for each capture.
- Before blaming the decoder for an empty or rolling capture, check the source: a hardware run
  `MarvinCaptureCLI -d <serial> -i composite --wait wallclock=5s` that says `no signal` means the
  source stopped (a DVD at its end).
- Older captures in `decode/captures/` are one interleaved `cap.u8` from `MarvinFpgaTool
  fw-acap-capture` (docs/reference/fpga-tool.md); ycdec still reads them (`--composite`).

## 2. Offline decode with ycdec

`ycdec` is built with the decoder (`scripts/build.ps1`, CMake target `marvindecode`) into
`build/<platform>/core` (not dist). While changing the decoder, build it from its folder:

```bash
$T/ycdec.exe cap -o out.y4m --stats            # cap or any cap.*.u8: input / standard from the names
cd $R/decode/ycdecode && cargo build --release && ./target/release/ycdec.exe ../captures/<name>/cap -o out.y4m --stats
```

`--stats` prints per second: tip, blank, burst, line jitter, coasted lines, gain requests. Other
switches: `--sep 1d|2d|3d`, `--no-delay-line`, `-t SEC`, `--skip SEC`, `--flags` (one line per
frame), env `YCDEC_VDEBUG=1` (vertical sync) and `YCDEC_DEBUG=1`. ycdec has no brightness option
(it is only an offset in `scales()`); the analysis scripts look at differences, so that is fine.
Keep the old decode before a change (`out-old.y4m`) to compare on identical content. `cargo test
--release` must pass; `scripts/build.ps1` rebuilds the DLLs into `dist` for the live path.

## 3. Comparison (ffmpeg + numpy: `decode/tools/flicker/`)

```bash
python decode/tools/flicker/flicker.py hw.avi sw.avi out-old.y4m out-new.y4m
python decode/tools/flicker/rawlevels.py cap.pal.cvbs.u8 --secs 20   # S-Video: cap.pal.y.u8
```

`flicker.py` measures a static background (default: the QR DVD's white margin; `--regions` for
another source) per field: the average level, frame-level std and frame-to-frame change
(flicker over several frames), the power in 0.5-12.5 Hz relative to the first file, the
field 1 - field 2 offset (25 Hz flicker) and its profile down the picture, and line noise.
Reading the profile: flat = a level difference the source has (check with rawlevels); a slope or
bump in the top half = a clamp that lags the DC tilt after the vertical interval.

`rawlevels.py` is the ground truth: per field type (312 / 313 lines) and field line it gives 0H,
sync tip, blanking (after the burst), a white area, white - blank and the sync amplitude a 0.02
IIR holds; and the average line around 0H (where the burst ends and the picture starts: a clamp
window has to sit between them; a DVD player starts its picture at ~124 samples after 0H, earlier
than the standard 142).

Notes: read the AVI's Y plane with `-vf extractplanes=y` (`-pix_fmt gray` alone rescales
limited to full range). Black on the QR DVD clips at Y 1, so a black-level comparison there is
meaningless; use the white.

## Findings so far (2026-12-20, composite PAL, QR DVD, 510-USB ...8660)

Folder `decode/captures/composite-pal-510-8660-flicker/` (its README has the numbers).
- The source's blanking DC falls by ~3-4 codes over the first ~100 lines of each field (coupling
  tilt after the vertical interval), differently in the two fields, and moves with the picture.
- The sync tip and the white differ between the two fields by ~0.4 / ~1 code in the raw signal.
- The decoder took its gain from a fast (0.02 a line) sync amplitude and its black clamp from the
  same slow blanking average: gain noise frame to frame and per field, and a clamp lagging the
  tilt. Fixed in `decoder.rs`: the gain from `sync_avg` (1/n, settling to 4000 lines), the clamp
  `black` per line from the burst-free porch (107..119, alpha 0.1, step limited to 5 % of the sync).
  Result on the same raw: frame-level std 0.55 -> 0.36 (hardware 0.51), frame-to-frame p99
  2.2 -> 1.1, 0.5-12.5 Hz power 0.37x, field offset 4.0 -> 2.4 (the rest is in the raw signal).
- Not yet checked against a tape (dropouts, head switching) with the new clamp.
