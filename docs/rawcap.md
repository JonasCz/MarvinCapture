# MarvinRawCapture: raw video samples for software decoding

`MarvinRawCapture` captures the **raw ADC samples** of the SAA7113 video decoder on a Pinnacle
Studio 700-USB, plus line-in audio. Nothing is decoded on the device. The output is for software
decoders such as cvbs-decode / vhs-decode (`https://github.com/oyvindln/vhs-decode`). The program
uses our own FPGA design, `firmware/fpga-rawcap.bin`. Its source, stream format and registers are
in [fpga/rawcap/README.md](../fpga/rawcap/README.md).

The 700-USB is the only model where it is tested. The 710-USB and MovieBox Deluxe are likely
wired the same, but that is not checked. The 500/510 are not supported.

## How it works

The SAA7113 runs in bypass mode (register 0x11 bit VIPB = 1). Its two 9-bit ADCs sample at LLC/2
= 13.5 MHz, line-locked to the input: 864 samples per line at 625/50 and 858 at 525/60. The VPO bus
carries the 8 high bits (`--adc-lsb`: the 8 low bits). The analog front end still applies: the
clamp, the anti-alias filter and the AGC (or the fixed `--gain`).

- **S-Video:** the bus alternates between the Y and C ADCs, so the stream is Y C Y C ... at 27 MB/s.
  The summary and `BASE.txt` say which byte is Y.
- **Composite:** only one ADC is used, but the bus still runs at LLC. Both bytes of each pair are
  the same sample (checked 2026-12-16: identical in every pair of 1 M), so `--decimate first` and
  `--decimate second` give the same 13.5 MB/s stream.

Because the sample clock is line-locked, the samples follow the source's line rate. A source with
an unstable time base (a VCR) moves the clock, not the samples within a line. If the decoder loses
lock (`dec` shows `NOLOCK`), the clock runs free at its nominal rate.

`--free-run` sets the SAA7113's HPLL bit (register 0x08 bit 2): the horizontal PLL is open, so LLC
runs at its nominal rate from the decoder's 24.576 MHz crystal and no longer follows the input
(software then has to find the lines). The decoder reports no lock (`dec` `c0`/`d0`/`48`) in this
mode. Measured against the host clock over 60 s (USB arrival times, so only good to some 10 ppm):
free-running LLC +47 ppm, line-locked to the composite source -7 ppm.

In free-run the decoder's clamp is mistimed too: its pulse (HCL, meant for the back porch) comes
from the same open PLL and lands anywhere in the line, so the DC level wanders from line to line.
On an NTSC tape with the AGC off at the minimum gain (-3 dB), 5.75 % of the Y samples sat at 0
(sync tips clipped), against none line-locked at the same gain (sync tips at 14-17, peaks ~208).
No fixed gain avoids it. `HLNRS` (0x03 bit 6, "reference select if unlocked") is no help: with it
the luma ADC shows a flat level (~136) instead of the video. `--saa-reg RR=VV` writes any decoder
register after the setup, for such experiments.

## Audio clock

The audio codec (EMP202) has no crystal of its own, and its sample clock is derived from LLC: the
FPGA time-stamps every 125th audio frame with the video pair counter, and the ratio is exactly
281.25 pairs per frame (13.5 MHz / 48 kHz, +-0.0000 ppm over 60 s, steps within 0.8 pairs, i.e.
the stamp's own sampling) both line-locked and free-running, on composite and S-Video
(2026-12-16, 700-USB). The EMP202 accepts a 27 MHz clock on XTL-IN (datasheet 4.5, XTL-OUT to
ground), which fits. So audio and video cannot drift against each other in a raw capture, and in
line-locked mode the audio clock follows the source's line rate (tape wow included) just as the
video does.

## Usage

```
MarvinRawCapture -i svideo -o capture                       # full rate, 8 bits, Y/C + audio
MarvinRawCapture -i svideo --bits 6 --round -o capture      # 20.6 MB/s instead of 27.6
MarvinRawCapture -i composite --decimate first -o capture   # 13.5 MS/s, one ADC
MarvinRawCapture -i svideo --free-run -o capture            # fixed sample clock (HPLL open)
MarvinRawCapture --test-pattern -t 5                        # checks the USB path, no files
```

`MarvinRawCapture --help` lists every option. Output files:

- `BASE.u8`: video samples, one byte each, in capture order. Reduced samples are shifted back
  up, so a 6-bit value v is stored as v << 2. Samples the FPGA had to drop are filled with
  repeats of the last pair, so the time base stays right (the count is in the summary).
- `BASE.wav`: 48 kHz stereo s16, the same length as the video. Its clock is derived from LLC
  (see "Audio clock").
- `BASE.txt`: input, standard, sample rate, layout, Y phase, counters, free-run and the measured
  pairs per audio frame.
- `BASE.stamps.csv`: one line per audio packet: `wav_frame` (index of its first frame in the WAV)
  and `video_pair` (the LLC/2 pair counter at that frame, from 0 at stream start, unwrapped;
  video sample = pair x 2, or x 1 decimated). Maps audio onto video exactly.
- `BASE.clock.csv`: once a second, the host time, USB bytes, audio frames and the last stamp seen
  on the USB (with its host arrival time), and the decoder status: both clocks against the host's.

The status line shows the USB rate, the packet counts, the FPGA drops (`drops`), the sequence
gaps, the FPGA FIFO fill and the decoder status (`dec`: SAA7113 register 0x1f).

## Data rates (measured, 700-USB behind a USB hub, macOS)

| Mode | USB rate |
|---|---|
| 8 bits, both bytes (S-Video Y/C) | 27.6 MB/s, no drops in 60 s |
| 7 bits | 24.1 MB/s |
| 6 bits | 20.6 MB/s |
| 8 / 7 / 6 bits, decimated | 13.6 / 11.9 / 10.2 MB/s |

The FX2's 8-bit FIFO tops out at 30 MB/s (IFCLK), so the full rate uses about 92 % of it. If the
host cannot keep up, the FPGA drops whole sample pairs. Each drop is counted, reported, and filled
in the output.

## Not done (yet)

- **Y/C order changes from stream to stream.** In S-Video mode the pair phase is set when the stream
  starts (the SAA7113 in ADC bypass gives no phase marker on VPO: no timing codes, and its phase
  signals go only to RTS0/RTS1, which are not wired to the FPGA), so Y is the odd byte in one capture
  and the even byte in the next. **Solved on the host for the `araw` image** (owner, 2026-12-18; no
  FPGA logic: it would not change compression): `pin_acap` finds the phase from the content (Y has
  the sync tips, ADC codes below 0x30, ~60 per line; chroma never goes there: 0 samples below 0x30
  in every rawcap capture, bars included) over 4 lines and puts Y first in every record it delivers
  (`PIN_ACAP_RAW_SWAPPED`); no tips (no signal, composite) = phase unknown, bytes as they came. Checked
  on the captures at both phases (VHS, bars, NTSC tape, bad tape, DVD, free-run: phase found after
  4 lines, Y first in every record after; no-signal and composite: unknown):
  `test_pin_acap --u8 FILE OFFSET`. The line coder needs the phase too (register 2a b3): the host
  starts with the coder off and switches it on once the phase is known ([handoff/acap-image.md](handoff/acap-image.md)
  section 6). rawcap itself (the old image) still writes the order it got.
- **A usable clamp in free-run (to solve).** The SAA7113 has no clamp input: the clamp pulse (HCL)
  comes from its own horizontal PLL, so with HPLL open it lands anywhere in the line and the
  level wanders (see above). The FPGA cannot time it. Ideas, none tried:
  - Line-locked capture (HPLL closed, clamp right) and the timebase left to software (a TBC). The
    audio follows LLC too, so the stamps still map it exactly. Simplest, but the sample clock
    then carries the tape's jitter, which is what free-run was meant to avoid.
  - A host decoder that finds the syncs and feeds their timing and drift back, so something
    clamps only at the back porch: on this board that would have to be the host closing and
    opening HPLL over I2C at the right moments (the PLL then pulls the clock while it is closed)
    or the decoder's line frequency set to follow the measured drift; the SAA7113 offers no way
    to place the clamp pulse directly.
  - A slower, gentler PLL instead of an open one (HTC, 0x08 bits 4:3: TV / VTR / fast time
    constants), trading some jitter for a correctly timed clamp.
  - Hardware: a separate clamp before the SAA7113 input, or a different ADC.
- **Leaving out the horizontal blanking.** The design would have to find the syncs in the raw
  samples itself, because VIPB mode gives no timing codes. With a poor input (lost sync) whole
  lines would then come out wrong, which a software decoder cannot repair. The full rate fits, so
  this is left out on purpose.
- The 9th ADC bit is on the SAA7113's RTS0/RTS1 pins, which are not wired to the FPGA.
- A split Y/C output and a composite mix (Y + C - 128) for decoders that want a single CVBS signal.
