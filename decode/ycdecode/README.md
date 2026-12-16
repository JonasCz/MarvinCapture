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

Not done yet: composite (Y/C separation), NTSC, 3D comb, multi-threading.

```
rustup run nightly cargo build --release
target/release/ycdec CAPTURE.u8 --skip 20 -t 8 --stats -o out.y4m     # y4m 4:2:2, top field first
target/release/ycdec --synth -t 3 -o synth.y4m                          # generated colour bars, jittered
target/release/ycdec --bench 10                                         # speed, multiples of real time
YCDEC_DEBUG=1 target/release/ycdec ...                                  # missed / jumped lines
```

Measured (M1 Pro, one thread): about 3.4x real time.
