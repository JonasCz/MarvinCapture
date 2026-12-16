# ycdecode (marvindecode)

The software decoder for MarvinCapture's raw analog capture (rawcap FPGA design, SAA7113 in ADC
bypass, horizontal PLL closed: line-locked). Rust (nightly, `rust-toolchain.toml`), built as a
shared library (`marvindecode`) that MarvinCapture loads at run time, one build per CPU level
(x86-64-v2 / v3; aarch64), plus the `ycdec` command-line tool.

What it does (src/decoder.rs has the details):

- **Line TBC on top of the line-locked clock.** The SAA7113's PLL keeps lines close to 864 samples;
  every line's 0H is measured to a fraction of a sample near the flywheel's prediction and the line
  is resampled (8-tap windowed sinc) onto the 864 grid. A VHS head switch (the time base jumps by
  ~150 samples, then the PLL settles with lines ~877 long for a dozen lines) is followed: a wide
  search after a miss, a jump starts the next line at its edge.
- **Field and frame timing.** Broad pulses give the vertical sync and the field; without them the
  fields coast at 312 / 313 lines and frames keep coming, on a fixed grid of the pair counter
  (625 x 864 pairs a frame): repeats fill gaps, early frames are dropped. Audio needs nothing: its
  clock is derived from the same LLC (1920 audio frames a frame).
- **PAL S-Video chroma.** Demodulated in raw sample time, not in the TBC'd grid: a VCR's colour
  carrier is crystal-stable and the line-locked clock follows the tape only slowly, so the burst is
  steady there, while in the grid every line's timing error (0.1 sample = 12 degrees) becomes hue
  noise. Phase from every burst (tapes wander tens of degrees over a few lines), ramped across the
  line from the next line's burst, frequency tracked slowly; only the baseband U/V gets the TBC.
  V switch from the burst swing, U/V low-pass, PAL delay line, ACC, colour killer.
- **Levels and gain feedback.** Luma scaled from the sync amplitude; the decoder asks for front-end
  gain steps (`gain_step_db10`) when sync tips or white peaks clip.

- **Threads.** The serial part (sync, flywheel, fields, the burst PLL, levels: `src/decoder.rs`)
  runs on the caller's thread and turns each picture line into a job (`src/render.rs`: line start
  and step, oscillator phase and frequency, burst phase and ramp, V switch, scale factors, a copy of
  its raw samples). Chunks of 24 lines go to worker threads (`src/pipeline.rs`), which demodulate,
  resample, filter and pack them; the rows are put back in order into the frame. The delay line's
  previous line comes along with a chunk's first line. Threads: the cores but one, at most 8
  (`Config::threads`, `MARVINDECODE_THREADS`, `ycdec --threads N`; 1 = everything on the caller's
  thread). Frames come out up to about a frame later than the input that completes them;
  `flush()` (C: `mcd_push` with length 0) waits for the rest at the end of a stream. Any thread
  count gives the same bytes.
- **SIMD.** The kernels use eight f32 lanes (`src/lanes.rs`: NEON, SSE2 or AVX via `core::arch`,
  no fused multiply-add, so a lane computes exactly what scalar code does): the 8-tap sinc runs
  eight outputs at once where their windows are consecutive (nearly always, the TBC step is close
  to 1), the chroma LPF on even / odd split samples, the oscillators and the U/V rotation by
  recurrence (no per-sample `sin_cos`). Luma is bit-identical to the scalar decoder of 5327c04 /
  ece0c30; U / V differ by one code in about one sample in a million (the recurrences). No nightly
  feature is used; x86-64-v2 / v3 builds give the same bytes as aarch64.

Not done yet: composite (Y/C separation), NTSC, 3D comb.

```
rustup run nightly cargo build --release
target/release/ycdec CAPTURE.u8 --skip 20 -t 8 --stats -o out.y4m     # y4m 4:2:2, top field first
target/release/ycdec --synth -t 3 -o synth.y4m                          # generated colour bars, jittered
target/release/ycdec --bench 10 [--threads N]                          # speed, multiples of real time
YCDEC_DEBUG=1 target/release/ycdec ...                                  # missed / jumped lines
```

Measured (M1 Pro 8P+2E, `--bench`): one thread 9.8x real time (3.4x before the SIMD work), 2 threads
22x, 4 threads 40x, 8 threads 50x (the serial part, ~1 µs a line, is the limit from there on).
Real captures through `ycdec` (file reading and y4m writing included): ~10.5x on one thread, ~39x
on 8; a stretch with lost sync (`--skip 10` of the bars capture, half the lines searched for)
~10x / ~35x.

Building: CMake (`PIN_BUILD_DECODER`) runs nightly's own cargo and rustc (`rustup which ...
--toolchain nightly`): `rustup run nightly cargo` can find another cargo (Homebrew's) on PATH,
which then builds with its stable rustc. The crate builds on stable too.
