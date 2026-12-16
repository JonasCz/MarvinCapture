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
- **Composite:** only one ADC is used, but the bus still runs at LLC. Use `--decimate first|second`
  to keep one byte per sample period (13.5 MB/s). Which byte of the pair holds the new value has
  not been checked yet, because no composite source was connected.

Because the sample clock is line-locked, the samples follow the source's line rate. A source with
an unstable time base (a VCR) moves the clock, not the samples within a line. If the decoder loses
lock (`dec` shows `NOLOCK`), the clock runs free at its nominal rate.

## Usage

```
MarvinRawCapture -i svideo -o capture                       # full rate, 8 bits, Y/C + audio
MarvinRawCapture -i svideo --bits 6 --round -o capture      # 20.6 MB/s instead of 27.6
MarvinRawCapture -i composite --decimate first -o capture   # 13.5 MS/s, one ADC
MarvinRawCapture --test-pattern -t 5                        # checks the USB path, no files
```

`MarvinRawCapture --help` lists every option. Output files:

- `BASE.u8`: video samples, one byte each, in capture order. Reduced samples are shifted back
  up, so a 6-bit value v is stored as v << 2. Samples the FPGA had to drop are filled with
  repeats of the last pair, so the time base stays right (the count is in the summary).
- `BASE.wav`: 48 kHz stereo s16, the same length as the video. It is sampled by the codec's own
  crystal, not by the line-locked clock.
- `BASE.txt`: input, standard, sample rate, layout, Y phase and counters.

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

- **Leaving out the horizontal blanking.** The design would have to find the syncs in the raw
  samples itself, because VIPB mode gives no timing codes. With a poor input (lost sync) whole
  lines would then come out wrong, which a software decoder cannot repair. The full rate fits, so
  this is left out on purpose.
- The 9th ADC bit is on the SAA7113's RTS0/RTS1 pins, which are not wired to the FPGA.
- A split Y/C output and a composite mix (Y + C - 128) for decoders that want a single CVBS signal.
