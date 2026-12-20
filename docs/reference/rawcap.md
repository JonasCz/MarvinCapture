# Raw video samples for software decoding (MarvinRawCapture, removed)

> **The `MarvinRawCapture` program was removed** (2026-12-19), with its FPGA design
> `fpga-rawcap.bin` and the core code behind it (`pinnacle_rawcap.c`, `rawcap_stream.c`,
> `pin_rawsrc.c`). Our `araw` image replaces it: `MarvinFpgaTool fw-acap-capture` captures raw
> samples with it now ([fpga-tool.md](fpga-tool.md), [handoff/acap-image.md](../handoff/acap-image.md)),
> and the app will later. The software decoder in `decode/` stays and is meant for `araw` captures.
> This page describes the removed program; the measurements (sample clock, audio clock, Y/C order)
> are properties of the hardware and still hold.

`MarvinRawCapture` captures the **raw ADC samples** of the SAA7113 video decoder on a Pinnacle
Studio 700-USB, plus line-in audio. Nothing is decoded on the device. The output is for software
decoders such as cvbs-decode / vhs-decode (`https://github.com/oyvindln/vhs-decode`). The program
uses our own FPGA design, `firmware/fpga-rawcap.bin`. Its source, stream format and registers are
in [fpga/rawcap/README.md](../../fpga/rawcap/README.md).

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
the luma ADC shows a flat level (~136) instead of the video. With the AGC (the vendor set-up) the S-Video sync tips
clipped at 0 in bypass on the 500-USB (araw image, 2026-12-18; `ycdec` asked for -5 dB) and the gain
settled only ~1.9 s after the start, so `MarvinFpgaTool fw-acap-capture` captures araw at a fixed -3 dB by
default (`--gain`; docs/handoff/acap-image.md section 13). `--saa-reg RR=VV` writes any decoder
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

## Y/C order (investigation 2026-12-18)

In S-Video bypass the byte order of a pair depends on where our pair counter started, and with
`araw` on the 500 it also changed in the middle of streams (handoff/acap-image.md section 12, round 6).
Result: **the SAA7113 never swaps; our FPGA counts an LLC edge too many (or, rarely, one too few) on
the 500, a board-level clock glitch, and the order flips with it.** The start phase cannot be set
from the SAA7113's side on this board, so it has to be found from the content; during a stream the
order is fixed once the LLC clock in the FPGA is glitch-free. Scripts: `build/yc-order/` (not in git).

**Datasheet (SAA7113H, 1999).** VIPB = 1 (0x11 b1) overrides the output formatter: "in YC-mode the
VPO-bus carries the multiplexed output signals of both ADCs, in CVBS-mode the output of only one
ADC. No timing reference codes are generated" (section 8.10; ADLSB, 0x13 b7, chooses the high or low
8 bits; MODE 6-9 in 0x02, Figs 39-42, are the Y + C modes; Figs 35-38 the CVBS modes, one ADC).
Nothing says which ADC comes on which LLC cycle. The clock generator (Fig.20) is an analog PLL that
multiplies LFCO (6.75 MHz from the digital line PLL) by 4 to LLC, then two divide-by-2 stages, LLC2
and LLC4 ("LLC2 (internal)", Table 1); the horizontal timing works in LLC2 steps (HDEL, Table 46,
"steps in 2/LLC"; HS fine position "in LLC2 steps"). So the multiplex phase is the state of an
internal divider, set at power-on / CE reset, not by any register. The pin list has LLC (17) only:
no LLC2, CREF or pair marker pin. RTS0 / RTS1 (Tables 49 / 50, 0x12 low / high nibble): 0000
reserved (RTS1: 3-state, DOT input), 0001 the ADC LSBs (VIPB = 1), 0010 GPSW0/1, 0011 HL, 0100 VL,
0101 DL, 0110 PLIN, 0111 HREF_HS, 1000 HS, 1001 HQ, 1010 ODD, 1011 VS, 1100 V123, 1101 VGATE, 1110
VREF, 1111 FID. HS / HREF edges sit on LLC2 steps, so either would mark the pair phase, but RTS0,
RTS1 and RTCO reach no FPGA pad (board-unknowns.md E2), and no other pad carries an LLC2 signal.

**Captures.** Per line, the lane with a sync tip (a run of >= 24 samples below 0x30) and the hsync
edges to 0.1 byte (`rec_flips.py`, `flip_detail.py`, `slip_locate.py`, `count_slips.py`, `u8_slips.py`):
- rawcap recordings (700-USB, 30 MHz IFCLK): 523 s of S-Video (VHS, DVD, bad tape, bars, NTSC tape,
  free-run): **0 flips**. The two "changes" a tip count reports (vhs.u8, sv-pal-badtape-locked-agc.u8)
  are chroma transients when the tape starts: the C lane dips below 0x30 for a few lines.
- `araw` on the 500, coder off, the 700 playing real content (vendor playout, `--loop`): 9 flips in
  280 s at full rate (5, 0, 2, 0, 2 per run), 1 in 60 s decimated, 0 counter gaps, no line flags.
- **Every flip is a slip of exactly one byte (one LLC cycle), not a swap.** The lines are 1728.00
  bytes (+-0.1) before and after; the hsync grid after a flip sits +1.0 byte (6 of the 7 looked at)
  or -1.0 byte (1) from the grid before. Had the SAA7113 re-phased its multiplex, the grid
  would have stayed put and only the lane changed. The slip lies anywhere in the line (14-47 us
  after the hsync; also in the vertical sync), not at the sync where the line PLL corrects, and the
  extra byte is a **repeat of the byte before it** (all clear cases): the VPO register clocked twice
  on one SAA7113 byte.
- The same in `acap` (BT.656): a line with one extra byte reaches 1440 before its EAV = LONG (b1).
  On the 500 (composite, bars or no input, SAA7113 line-locked or free-running) whole runs show 0 to
  ~400 LONG lines per second and almost never SHORT; the level is set per **codec reset** (PD3) and
  stays for the run, and both IFCLK builds have it (acap30: 162 / 191 in two of six runs). **With the
  codec held in reset: 0 in 12 segments** (paired: 1063 LONG lines in 6 s, then 0 in the next 6 s
  with only PD3 low). On the **700**: 0 in 20 segments (136 s, 19 codec resets).

So the extra LLC edges come with the AC'97 codec running (BIT_CLK = LLC x 512/1125, the codec's
clock input is on the LLC net; which coupling is not known) and only on the 500's board. The
coder-on SHORT/LOST records are a separate FPGA bug (the coder hold against the CDC FIFO).

**What to do.**
- **Keep it deterministic within a stream: clean the clock in the FPGA. Built (HDL rev 4, 2026-12-18,
  simulation only; hardware rerun pending):** acap / araw clock the LLC domain from PLL1 with LLC (pin
  17 = CLK1, a dedicated PLL1 input; the fitter confirms it) as the reference, x1, compensated to the VPO
  registers, phase 0 (VPO slack +5.2 / +8.0 ns at Tcy 35 ns). 27 MHz is inside the PLL's input range
  (15.625-387 MHz), so the fallback (filtering LLC by oversampling) is not needed; it would not work
  anyway: IFCLK (48 MHz) is far too slow to sample 27 MHz edges. aplay already runs PLL1 (on IFCLK, CLK0)
  on the 700, so VCCA_PLL1 is powered on that board family. While the PLL is unlocked (LLC stopped:
  SAA7113 reset) the LLC side is held in reset and the next record carries CLK (line flag b7); register
  35 counts lock drops and restarts per stream (handoff/acap-image.md sections 2-4). Benches:
  `raw_glitch` (an extra LLC edge every 20,000 periods and a missing one every 150,000 at the FPGA pin:
  every record byte-exact), `raw_glitch_direct` (the old direct clock: 40 records differ),
  `bt656_glitch` (no LONG line; direct: LONG lines), `raw_llcstop` / `_long` (LLC stopped 0.3 / 2 ms:
  SHORT / TIMEOUT, then CLK, records exact again). On hardware: register 35 = 00 and 0 flips / 0 LONG
  lines with the codec running on the 500 is the target.
  **Hardware (round 10, handoff/acap-image.md section 12): met only in the 500's clean codec state.**
  Clean (most codec starts): register 35 = 00, 0 LONG in 70 s of acap, 0 phase changes / 0 SLIP in 180 s
  of araw coder off, coded 180 s with 0 flags. Bad state (after acap 4 of 13 codec resets, araw 5 of
  9): the PLL itself loses lock, ~70-110 times per second at worst (register 35 = ff, CDC FIFO full),
  and every loss restarts the LLC side (a SHORT record, then CLK, a new random Y/C phase). So the
  disturbance is not one extra edge the PLL can ride over; it still has to be removed at the board
  (codec coupling into LLC) or tolerated: a longer lock filter / no restart on short drops, plus the
  per-line tracker. The slip guard found nothing to fix (SLIP 0 in all but one run).
- **Slip guard in araw (rev 4, defence in depth):** per line, the lane with the sync tip (24 bytes in a
  row below 0x30) must stay the one found first; a tip in the other lane on two lines in a row makes the
  FPGA skip one byte (pairs Y/C again; after an extra edge the time base is exact again) and flag the
  record SLIP (b3). Bench `raw_slipguard` (direct clock, glitches): 9 slips undone, every record after
  each fix exact again. The host tracker below stays useful for the start phase.
- **The start phase stays random**: our counter starts with the stream, the SAA7113's divider at
  its last CE reset. A test that could make it deterministic (image change): reset the pair counter
  on the first LLC edges after a CE release (LLC is 3-state during CE low) and see whether Y always
  comes first over ~20 CE pulses. Otherwise detect it from the content.
- **A tracker is needed until then (and for the start phase): it must detect a slip, not a swap.**
  Per line: Y = the lane with a sync-tip run (>= 24 samples below 0x30; not a count: saturated chroma
  reaches 0x1f, up to ~60 samples per line below 0x30 on the QR test disc and the bad tape, so
  `pin_acap`'s "16 below and the other lane < 4" rule mis-fires). On a change: re-pair by skipping
  one byte (this also undoes the usual +1 slip exactly; after a -1 slip the time base is then one
  pair short) and flag the record so the host knows the time base moved by a byte; the coder lane
  bit (2a b3) follows the tracked phase. Slips come in bursts (hundreds per second in a bad codec
  state), so the tracker must work per line, in the FPGA.

## Not done (yet)

- **Y/C order changes from stream to stream.** In S-Video mode the pair phase is set when the stream
  starts (the SAA7113 in ADC bypass gives no phase marker on VPO: no timing codes, and its phase
  signals go only to RTS0/RTS1, which are not wired to the FPGA), so Y is the odd byte in one capture
  and the even byte in the next. **Solved on the host for the `araw` image** (owner, 2026-12-18; no
  FPGA logic: it would not change compression): `pin_acap` finds the phase from the content (Y has
  the sync tips, ADC codes below 0x30, ~60 per line; chroma never goes there: 0 samples below 0x30
  in every rawcap capture, bars included; **not true in general**, see "Y/C order" below: saturated
  chroma does reach 0x1f) over 4 lines and puts Y first in every record it delivers
  (`PIN_ACAP_RAW_SWAPPED`); no tips (no signal, composite) = phase unknown, bytes as they came. Checked
  on the captures at both phases (VHS, bars, NTSC tape, bad tape, DVD, free-run: phase found after
  4 lines, Y first in every record after; no-signal and composite: unknown):
  `test_pin_acap --u8 FILE OFFSET`. The line coder needs the phase too (register 2a b3): the host
  starts with the coder off and switches it on once the phase is known ([handoff/acap-image.md](../handoff/acap-image.md)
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
