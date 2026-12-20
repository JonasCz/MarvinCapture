# Analog playout (MarvinPlayoutAnalog, removed)

> **The `MarvinPlayoutAnalog` program was removed** (2026-12-19) together with the vendor
> "Render" bitstream it ran on (`fpga-render.bin`) and the core's driver for it
> (`pinnacle_render.c`). Analog playout on the 700/710 is now `MarvinCaptureCLI --playout FILE` on our
> own `aplay` FPGA image (`fpga/aplay`, [handoff/aplay-image.md](../handoff/aplay-image.md); usage in
> [cli.md](../cli.md#analog-playout)). This page describes the removed program, for reference.

`MarvinPlayoutAnalog` plays uncompressed video and PCM audio out of the analog **composite** and
**S-Video** outputs and the **line audio** output of a Pinnacle Studio 700-USB, 710-USB or MovieBox
Deluxe class device, the ones with the ADV7179 video encoder. It is a separate command-line program
installed next to `MarvinCaptureCLI` (and `MarvinPlayoutDV`, which plays DV/HDV out over FireWire:
see [playout.md](playout.md)).

The **500-USB and 510-USB have no video encoder** and cannot play out; the program says so and exits.

The firmware it needed was `firmware/fpga-render.bin` (the vendor's "Render" bitstream, no longer in
the repository).

## Usage

```
MarvinPlayoutAnalog [options] INPUT
MarvinPlayoutAnalog [options] --bars
```

`INPUT` is a file, or `-` for stdin. `--bars` outputs the encoder's colour bars and needs no input.
Run `MarvinPlayoutAnalog --help` for all options (the help text is the reference).

### Input

- Container: whatever FFmpeg's NUT, Matroska, AVI or MOV demuxer reads. NUT is ideal for pipes.
- Video must be **rawvideo**: `yuyv422`, `uyvy422`, `yvyu422`, `gray`, `yuv422p`, `yuv420p`,
  `yuv411p`, `yuv444p`. Full-range input is converted.
- Sizes: 720x576, 704x576, 352x288 and the other widths in the help for PAL; 720x480 and the like for
  NTSC. 576 / 288 lines select PAL, 480 / 240 lines NTSC unless `--std` says otherwise.
- Audio must be **PCM**: s16, s24, s32, f32 or u8; mono or stereo; 32, 44.1 or 48 kHz.

### Examples

Play any file (ffmpeg decodes and converts, the program only plays):

```
ffmpeg -i in.mkv -c:v rawvideo -pix_fmt yuyv422 -c:a pcm_s16le -ar 48000 -ac 2 -f nut - | MarvinPlayoutAnalog -
```

Scale to PAL, interlaced, top field first:

```
ffmpeg -i in.mkv -vf scale=720:576,setfield=tff -c:v rawvideo -pix_fmt yuyv422 -c:a pcm_s16le -ar 48000 -ac 2 -f nut - | MarvinPlayoutAnalog --field-order tff -
```

An uncompressed AVI capture made by `MarvinCaptureCLI`, a test picture, and a loop:

```
MarvinPlayoutAnalog capture.avi
MarvinPlayoutAnalog --bars --duration 30
MarvinPlayoutAnalog --loop --hold -1 clip.nut
```

(A file the program reads directly has to be rawvideo as above; FFV1 captures go through ffmpeg first.)

## Options

**Video**

| | |
|---|---|
| `--std S` | `pal`, `ntsc`, `ntsc-j`, `pal-n`, `pal-60`, `ntsc-443` (default: from the picture height). `pal-m` is accepted by the parser but the ADV7179 cannot do it, see Limitations |
| `--field-order tff\|bff` | which field of a frame is earlier (default: the input's, else tff for PAL, bff for NTSC) |
| `--progressive` | non-interlaced output, 288p / 240p, one field per frame |
| `--output O` | `both` (composite and S-Video, default), `composite`, `svideo`, `rgb`, `ypbpr` |
| `--pedestal on\|off` | 7.5 IRE setup (default: on for NTSC and PAL-N) |
| `--luma-filter F` | `lp-ntsc`, `lp-pal`, `notch-ntsc`, `notch-pal`, `ssaf`, `cif`, `qcif` (default: the standard's low-pass) |
| `--chroma-filter F` | `1.3` (default), `0.65`, `1.0`, `2.0`, `cif`, `qcif` (MHz) |
| `--luma-delay NS` | `0`, `74`, `148` or `222`: delay of Y against C |
| `--bars` | the encoder's colour bars instead of a picture |
| `--mono` | no colour (colour kill) |
| `--no-burst` | no colour burst |
| `--half-width` | USB bandwidth saving: every second pixel is dropped before sending, which halves the USB data rate (720x576 at 25 fps is 20.7 MB/s). The device scales the line back to full width, so the horizontal resolution is halved. The picture must be 720 or 704 wide. See Limitations |
| `--narrow-line` | 710 (NTSC) / 702 (PAL) active pixels per line instead of 720 |
| `--black-zero` | pixel code 0 shows black |
| `--active-video-filter` | keep sync edges in spec whatever the luma filter |
| `--low-power` | DAC current -45% |
| `--sch-phase N` | subcarrier phase, 0..255 (1.41 degrees each) |
| `--wss A` | PAL wide-screen signalling on line 23: `4:3`, `14:9`, `16:9`, `14:9-top`, `16:9-top`, `16:9-letterbox`, `wide-letterbox`, or a 14-bit number |
| `--cgms C` | NTSC CGMS-A: `copy-free`, `copy-once`, `copy-never`, or a 14-bit number |

**Audio**

| | |
|---|---|
| `--volume DB` | line out level, 0 (default) down to -46.5 dB in 1.5 dB steps |
| `--mute-audio` | line out muted |

**Playing**

| | |
|---|---|
| `-d ID`, `--device ID` | device: an id (`usb:2-1`) or a serial as on the box label (its last 8 digits, e.g. `61702907`; the 16-hex GUID works too), as `--list-devices` shows them (as in MarvinCaptureCLI). Default: the first free device with analog outputs; the device used is printed (`Device: ... (usb:2-1), serial ...`). A device that cannot do analog out (500-USB, 510-USB) or is in use by another process is refused with a message that says so (exit 2) |
| `--list-devices` | list the Marvin devices and exit (no INPUT needed). The table is MarvinCaptureCLI's plus an `analog out` column, `yes` for the units that have the ADV7179 encoder and take the Render design (700-USB, 710-USB, MovieBox Deluxe) and `no` for the others; the state column shows `in use (pid N)` for a device another process holds |
| `--loop` | play the file over and over (not stdin) |
| `--hold SEC` | after the end keep the last frame up SEC seconds (default 0; -1 = until Ctrl-C) |
| `--duration SEC` | stop after SEC seconds of output |
| `--prebuffer N` | frames read ahead before the output starts (default 25) |
| `--queue N` | frames queued at the device, 1..8 (default 8 for a file or `--bars`, 4 for stdin; the vendor uses 2) |
| `--quiet` | no status line |
| `--debug` | debug log |
| `-h`, `--help`, `--version` | |

## Behaviour

- **The device paces the frames**: one per 40 ms (PAL) or 33.37 ms (NTSC). The program reads ahead
  (`--prebuffer`) and keeps `--queue` frames at the device; it never plays faster than the device
  accepts them.
- When the input is **late** (a slow pipe, a decoder that cannot keep up) the device shows the last
  frame again, with silence on the audio, and the status line counts it as *repeated*. A file that is
  read fast enough never repeats.
- When the **host** is late instead (the program itself held up on a loaded PC, longer than the
  `--queue` frames last) the device runs dry and outputs a **black frame** with a short glitch on
  the audio. The status line does not see this (it is not *repeated*), and the picture falls a
  frame behind the sound until the audio sync catches up (at most a sample per frame, so a jump
  of several frames takes minutes). On a heavily loaded PC this came in clusters: 20 black frames
  in 45 min with 2 frames queued, 1 in an hour with 4 and 7 in an hour with 8. A transfer
  completes only when the device takes it, and its completions were at most 94 ms apart, so the
  stalls are in the USB transfer itself, which a deeper queue (the defaults: 8 for a file, 4 for
  stdin) does not fully bridge.
- **Audio stays on the video clock.** The 700-USB plays the picture at the video encoder's crystal and
  the sound at the AC'97 codec's clock, and the two are not locked: on the unit tested the codec runs
  **2 to 15 ppm fast** against the encoder, changing from run to run (one 15-minute measurement
  against the PC clock: video -10.2 ppm, audio -1.7 ppm, so audio +8.5 ppm; the device time of config
  command `09` runs with the video, -10.7 ppm). Sent as is, each frame's audio with its frame, the
  sound came out ever earlier against the picture: a QR/LTC test captured on a 500-USB (whose audio
  clock is locked to the incoming video, so the capture side adds nothing) went from 0 to -0.74
  frames (30 ms early) in an hour. The program now measures the difference while it plays, from how
  much audio and video still wait to be taken by the device (both pipes take data only as fast as
  they play it), and adds or drops **one sample** in a frame's audio whenever the sound has gained or
  lost a sample against the picture: about one sample every 2.5 seconds at 8 ppm, inaudible (the
  added sample is the mean of its neighbours; a dropped pair becomes its mean). The first 40 seconds
  set the reference, so the A/V offset stays what it was at the start: in the same test over 30
  minutes it stayed at -0.010 frames (±0.002) instead of drifting to -0.18 by minute 20. A jump of
  the offset is repaired the same way: a USB stall that cost the device 20 ms of audio (audio 0.43
  frames early at once) was back at -0.010 within 80 seconds. After about two minutes the status line
  shows the samples added so far as a rate and a count (`audio clock +8.5 ppm (+250 samples)`; a
  repaired jump counts in both), and the end summary gives the total. The logic is
  `pinnacle_render_sync_*` in `src/core/pinnacle_render.c`, simulated over an hour in
  `tests/test_render_sync.c`.
- A **status line** shows the position, frames played and repeated while it runs (`--quiet` turns it
  off); an **end summary** gives the totals.
- **Stopping.** Ctrl-C (or Ctrl-Break) stops cleanly: the device is stopped, then closed; a second
  Ctrl-C quits at once. Closing the console window (or logging off) does the same stop before Windows
  ends the program. A program that is killed instead (Task Manager, `taskkill /F`, `Stop-Process`)
  leaves the device usable too: on Windows the WinUSB driver itself ends the transfers the device was
  still being sent after 3 s, so the unit is free again about 3 s after the kill (it shows
  `in use (pid 0)` meanwhile). Before, such a kill could leave it in use until it was unplugged.

Exit codes (as in the help text): 0 ok, 1 usage error, 2 device or input error (no device, no
encoder, no firmware, unreadable or unsupported input), 130 interrupted by Ctrl-C.

## Limitations

- **No Macrovision.** The chip is an ADV7179, which has no copy protection generator, and the vendor
  driver never used one. The output carries no copy protection signal (CGMS-A and WSS data can be sent
  with `--cgms` and `--wss`).
- **No PAL-M** (the ADV7179 does not do it) and **no SECAM** output.
- **USB bandwidth.** 720x576 needs about **20.7 MB/s** of sustained USB 2.0 bulk bandwidth (720x480:
  17.3 MB/s). USB 2.0 ports on one xHCI host controller can share one 480 Mbit/s high-speed bus
  even without a hub between them. Measured on an AMD controller, with a 500-USB capturing the
  output on another root port of the same controller: 720x576 playout plus 720x576 capture
  (41 MB/s together) loses the lower part of every frame; with the capture at 352x576 (31 MB/s
  together) or the playout at 352x288, nothing is lost. Put two busy devices on separate
  controllers (a different port group, or a PCIe USB card), or use a smaller size.
  `--half-width` is the cheap way: it drops every second pixel before sending (720x576 at 25 fps:
  10.4 MB/s), the FPGA stretches the 360-wide line back to the full line, and only the horizontal
  resolution suffers. The frame is sent with block register 0 width code `0x02` (360; `0x82` for 352
  from a 704 picture) and is `360 * lines * 2 + 8` bytes. It needs a 720 or 704 wide input.
- Input is uncompressed only; decoding, scaling and conversion are ffmpeg's job (see the examples).

## Hardware notes

Short version; the details are in [handoff/analog-playout-re.md](../handoff/analog-playout-re.md) (the
vendor driver's playout path) and [handoff/adv717x-reference.md](../handoff/adv717x-reference.md) (the
encoder's registers).

- The device is switched to the Render FPGA design and USB alternate setting 2.
- **Video** goes out on bulk EP 0x02, one transfer per frame: header `ff 00` plus a 16-bit frame
  counter, the two fields one after the other as YUYV, trailer `aa 55 aa 55`.
- **Audio** goes out on bulk EP 0x06 as raw s16le stereo.
- The video encoder (ADV7179) is at I2C address 0x54; the program sets the standard, filters and the
  other options above through it.
- **MovieBox Deluxe (2026-12-18, `build/hw-tests-2026-12-18-r8/` 05):** a 30 s PAL clip (bars, left 1 kHz,
  right 2 kHz, s16 48 kHz) played with `--loop` and captured on a 500-USB (vendor firmware, composite, 12 s):
  750 frames, 0 repeated, 0 audio silence; **both channels arrive**, each a clean single tone (the other tone
  -65 dB), levels within 0.2 dB of each other, no dropout in any 10 ms block. On the bench cabling the Deluxe's
  left tone arrives on the 500's right channel and vice versa (the cables were swapped in round 4). The silent
  right channel seen with the 700-USB was that unit's fault.
