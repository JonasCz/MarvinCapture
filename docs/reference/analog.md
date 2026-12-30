# Analog capture (composite / S-video)

> **Reference.** Analog capture runs on our own FPGA images: `acap` (the SAA7113's BT.656 picture,
> the default) and `araw` (raw samples for the software decoder); analog out comes with `aplay`.
> How they work: [fpga-acap.md](fpga-acap.md),
> [analog-engine.md](analog-engine.md) and
> [fpga-aplay.md](fpga-aplay.md). This page is the chip and signal reference
> from the earlier version of the app, which ran on Pinnacle's FPGA designs: the SAA7113 / AC'97
> registers, clocks, A/V sync findings and measurements, most of which still hold. Where it
> describes the vendor's capture block (its registers, EP 0x82 framing, half width), that block is
> gone; our images' stream format is [stream-format.md](stream-format.md).

Status as of **2026-09-28**: PAL (composite and S-video) and NTSC
(composite) capture work, from a cold device or switched over from DV
without a replug. Output is an AVI with uncompressed YUY2 video and 48 kHz
stereo PCM, or FFV1 + FLAC in MKV from the GUI. NTSC S-video and the other colour
standards are implemented from the vendor driver's tables but have not been
tested against a real source yet.

Verified again on 2026-10-03 (510-USB, composite PAL source): AVI (uncompressed
YUY2), FFV1 in MKV, the NUT stream on stdout and a live pipe into `ffmpeg -c:v
libx264 -c:a aac`, 8 s each: 720x576, 25 fps, 48 kHz PCM, durations 8.04-8.12 s.

How the vendor driver, the other Marvin models and the three FPGA
bitstreams fit together is in the last section.

**Sources**, as before:

- `MarvinAVS64.sys` from the vendor driver install, decompiled with Ghidra
  (not in this repo). `FUN_xxxxx` names below are Ghidra's, at the addresses
  of that file.
- A usbmon trace of the vendor driver doing a VirtualDub preview (not kept
  in the repo): plug-in, OHCI
  bitstream, switch to the Capture bitstream, 40 s of PAL preview. usbmon
  lost most of the EP 0x82 video payload (the host's IOMMU merges the
  scatter-gather buffers of big URBs, and usbmon cannot read those), but
  the headers, the audio and every control exchange are complete.

## Quick start


```powershell
MarvinCaptureCLI -i composite --capture out.avi --wait wallclock=00:01:00   # 60 s
MarvinCaptureCLI -i composite --wait wallclock=00:00:05                      # bring-up and signal check only
```

Options (settings, [cli.md](../cli.md)): `-i composite|svideo`,
`--std auto|pal|ntsc|pal-m|pal-n|pal-60|ntsc-443|ntsc-j|secam` (`auto`, the
default, finds PAL, NTSC, NTSC 4.43 or PAL-60 from the signal, see "Auto standard" below), `--brightness`,
`--contrast`, `--saturation`, `--hue`, `--sharpness`, `--audio-gain`,
`--sync-mode vtr|tv` (the decoder's line-sync timing: `vtr`, the default, for tapes; `tv`,
fast locking, for stable sources; script option in the engine (`marvin_session_set_sync_mode()`), see "Worn tapes" below). The GUIs
have no control for the sync mode; one started with a command line that has steps applies it
(the script runner sets it). `--debug` shows the bring-up steps and the detected standard.

The decoder's further options ("Decoder options" below; `--video-gain`, `--white-peak`,
`--colour-gain`, `--force-colour`, `--colour-bandwidth`, `--colour-lock`, `--comb-filter`,
`--chroma-delay`, `--prefilter`, `--peaking-centre`) are in the Windows and macOS GUIs under
"Additional options", the gear below the sliders, together with the video standard.

The status line counts dropped (repeated) frames; a clean capture shows zero. Analog
frames are never "with error": a lost frame is replaced by a whole one and counted as dropped only.

## How analog differs from DV

Analog is a different FPGA design, not a mode of the DV one. The vendor
driver switches designs by reloading the FPGA:

```
alt 0  ->  "05 00" -> "05 01"  ->  Capture bitstream on EP 0x02 (78,422 B)
       ->  ~1 s   ->  "06 00" -> "06 01"  ->  alt 3
```

That is all a switch from DV to analog takes. No replug, no power cycle.
Tested both ways: analog after DV, and DV after analog (the DV bring-up
reloads OHCI and the 1394 link comes up); `MarvinCaptureCLI` does this when
the input changes between invocations.
The trace shows the vendor doing exactly this when VirtualDub opens the
device, which had come up in OHCI (DV) mode at plug-in. `marvin_hw_fpga_load()`
implements it. `marvin_hw_analog_open()` first asks "06 00" whether any
design is running. If none is (a cold device), it runs the power-up the
vendor sends at plug-in before its first bitstream.

After the Capture bitstream there is no EP 0x02 traffic at all. Everything
is I2C over the config channel:

| I2C address | what |
|---|---|
| `0x4a` | Philips SAA7113H video decoder |
| `0xf0` | the FPGA's capture block. It exists only with the Capture bitstream: with alt 1..3 selected an I2C read of it is acknowledged under Capture and not under OHCI (that is how the former warm start recognised the design; removed with the vendor bitstreams). The reply byte of "03 f0" (`cb`, `c3`, `cf`) only follows the alt setting and says nothing about the design. |

Streams, alt setting 3:

| EP | what |
|---|---|
| 0x82 IN | video |
| 0x86 IN | audio |

## The config channel, decoded

Every request gets one reply that starts with the opcode. The builders are
in the transport object (vtable `0x421a0`) and the I2C bus object (vtable
`0x42c70`).

| request | reply | meaning | where |
|---|---|---|---|
| `01 a n sub data..` | `01 01 08` | I2C write to address `a`, `n` bytes | `FUN_0001fb28` |
| `02 a nr nw sub` | `02 01 data..` | I2C read (`01` = acknowledged) | `FUN_0001fbdc` |
| `03 a`, `04 a` | `03 xx`, `04 xx` | reset the chip at `a` (assert, release). The vendor waits 50 ms after resetting `f0` | `FUN_0002c7f4/85c`, `FUN_0001c060` |
| `05 00` | `05 01` | FPGA loader ready | `FUN_0002c280` |
| `06 00` | `06 01` | FPGA design running | same |
| `07 00` | `07 01` | capability probe at start-up | driver init |
| `08 00` | `08` | sent before the streams are (re)started | `FUN_0002c92c` |
| `09 00` | 13 bytes | a u64 time (x10) plus a u32; not used by us | `FUN_0002c98c` |
| `0c 01` | `0c 01` | power-up. For PIDs 0212/0213/0223/0224 the driver waits 1 s if the reply is 1 | `FUN_0002cabc` |
| `0f x` | | not seen in our traces | `FUN_0002c8c4` |
| `80 idx 08` | 20 bytes | read 8 bytes of configuration memory | [startup.md](startup.md) |

## Capture block registers (I2C `0xf0`)

From the capture object (vtable `0x42360` for PID 0213; its constructor
`FUN_0001c2ac` stores the address `0xf0`). The driver writes these through
a shadow copy: `vtable+0xa0` writes, `+0xa8` reads, and `+0xb0` does
read-modify-write as `(shadow & ~mask) | value`.

| reg | meaning | source |
|---|---|---|
| 0 | Video format. bit6 = 525-line frame (NTSC). bits 7/2/1 = horizontal scaling (720: none, 704: `80`, 480: `04`, 360: `02`, 352: `82`). bits 4:3 = field selection for half-height capture (from `dwInterlaceFlags` of the requested VIDEOINFOHEADER2). PAL 720x576 is `00`. | `FUN_0001aec4` |
| 1 | Control. bit0 RUN, bit1 video, bit2 audio. bit7 (read) = busy, polled after clearing RUN. bit5 is set once while the codec is first programmed (inferred from the trace; its writer was not found). | `FUN_0001b218`, `FUN_0001bf7c`, `FUN_0001bfbc` |
| 2, 3, 4 | AC'97 register index, data low, data high | `FUN_0002f0a4` |
| 5 | AC'97 command: bit0 write, bit1 busy (poll until clear, at most 5 reads). bit7 turns the audio packets on and is set together with the format. | same, `FUN_0001aec4` |
| 6, 7 | Audio packet length in bytes, 12-byte header included (u16 LE). PAL: `0x1e0c` = 7692 = 12 + 1920 x 4. | `FUN_0001aec4`, `FUN_000335c4` |

Start order (vendor trace, `marvin_hw_analog_start`): reset the block, `08`,
format, control 0, packet length, reg5 |= 0x80, then control |= audio,
|= video, `08`, |= RUN. Stop: clear video and audio, clear RUN, then poll
reg 1 until bit 7 clears.

## SAA7113 (I2C `0x4a`)

The decoder object has vtable `0x431d0` (constructor `FUN_00039aac`).

- **Init table** (`FUN_00025bc4`): byte-identical to the trace.
  `marvin_hw_analog.c` has it as `saa7113_init[]`.
- **Input** (`FUN_00039fd0`), reg 0x02 with FUSE = 11:

  | vendor input id | reg 0x02 | reg 0x09 bit7 (BYPS) | on the 500-USB |
  |---|---|---|---|
  | 1 | `c0` (AI11 CVBS) | 0 | composite (confirmed by the trace) |
  | 10 | `c9` (Y on AI12, C on AI22) | 1, chroma trap bypassed | S-video |
  | 30 | `c4` (AI23) | 0 | other models |
  | 40 | `c8` | 0 | other models |

- **Standard** (`FUN_00025fe8`), keyed by `KS_AnalogVideoStandard`:

  | | 0x0e | 0x0f | 0x10 | 0x08 FSEL | 0x40 | 0x5a |
  |---|---|---|---|---|---|---|
  | 50 Hz base (PAL B/D/G/H/I) | `81` | `2a` | `00` | 0 | `02` | `07` |
  | 60 Hz base (NTSC-M) | `89` | `2a` | `40` (we write `48`) | 1 | `82` | `0a` |
  | PAL-N | `ad` | | | | | |
  | NTSC-4.43 | `ad` | | | | | |
  | PAL-M | `bd` | | | | | |
  | PAL-60 | `95` | | | | | |
  | NTSC-J | `cd` (we write `8d`) | | | | | |
  | SECAM | `50` | `80` | | | | |

- **Picture**: brightness = reg 0x0a (`FUN_0003a230`), contrast = 0x0b
  (`FUN_0003a2bc`), saturation = 0x0c (`FUN_0003a34c`), hue = 0x0d, NTSC
  only (`FUN_0003a3e8`), sharpness = reg 0x09 bits 1:0 (`FUN_0003a4a0`).
  The vendor maps its signed user values onto these; the CLI/GUI take the
  register values directly.
- **VCR mode** (`FUN_0003a1c8`): reg 0x08 bits 4:3, `01` = VTR timing (the
  vendor's default, suited to tape; our default, `--sync-mode vtr`) or `11` = fast locking
  (the vendor's VCR mode off; `--sync-mode tv`). The setter changes only those bits of the init value `b8`,
  so the vendor runs with bit 5 (FOET, forced odd/even toggle) on: `a8`. We do
  too; without it a worn tape loses frames (see "Worn tapes" below).
- **Output enable** (`FUN_0003a178`): reg 0x11 bit3 (OEYC), set to `0c`.
- **60 Hz, 0x10**: we add VRLN (b3), the long VREF. The vendor's short one leaves out line 262, a row of our
  picture ([fpga-acap.md](fpga-acap.md#record-format), "Line numbering").
- **NTSC-J**: the vendor's `cd` sets CSTD = 100, which the datasheet reserves ("do not
  use"). The datasheet's NTSC-Japan is CSTD = 000 (NTSC-M) with brightness `95` and contrast
  `48` instead of `80` / `44` (no 7.5 IRE setup). We write `8d` and add those offsets
  (+0x15, +4) to the brightness and contrast the user chose.

### Decoder options

All live (written by the worker like the picture controls, also during a capture), as
`marvin_control_t` values from `MARVIN_CTL_VIDEO_AGC` on. The defaults are the vendor's writes, so
nothing changes unless an option is set. `marvin_hw_saa7113_reg()` composes the registers
(tested by `tests/test_saa7113_regs.c`); `src/engine/marvin_controls.c` has the labels, ranges,
help texts and command-line names.

| option | register | notes |
|---|---|---|
| Automatic video gain / video gain | 0x03 GAFIX, 0x04 / 0x05 GAI1 / GAI2, 0x03 bits 1:0 the 9th bits | fixed gain -3 to +6 dB (dB * 10 in the API), linear in amplitude, 0 dB = 117; both channels get the same value |
| White peak limiter | 0x03 bit 4 WPOFF (inverted) | vendor: off; acts with the AGC only |
| Automatic colour gain / colour gain | 0x0f bit 7 ACGC, bits 6:0 CGAIN | 0 = 0.5, 36 = 1.125, 127 = 7.5; with the AGC we write the vendor's `2a`; SECAM keeps `80` |
| Force colour | 0x11 bit 0 COLO | colour killer off |
| Colour bandwidth | 0x0e bits 1:0 CHBW | 620 / 800 (vendor) / 920 / 1000 kHz; not SECAM |
| Colour lock | 0x0e bit 2 FCTC | Auto = the standard's (vendor: fast for PAL-M, PAL-N, PAL-60, NTSC-4.43, NTSC-J); not SECAM |
| NTSC comb filter | 0x0e bit 3 DCCF (inverted) | NTSC, NTSC-4.43, NTSC-J only; vendor: off |
| Chroma delay | 0x10 bits 2:0 YDEL | the chip delays the luma, so YDEL = minus the chroma delay; whole pixels, chroma -3 to +4 (positive = right). The software decoder has the same option in tenths, S-Video only |
| Luma prefilter | 0x09 bit 6 PREF | vendor: off |
| Sharpening centre | 0x09 bits 5:4 BPSS | 4.1 (vendor) / 3.8 / 2.9 / 2.6 MHz; composite only (the datasheet allows only 4.1 MHz with the chroma trap bypassed, i.e. S-video) |

Not exposed: VNOI (0x08 bits 1:0, vertical noise reduction: tried, not useful), HDEL and
HSB / HSS (they move the HS pin pulse and the raw-data window, not the 720-sample YUV window
the FPGA takes between SAV and EAV), the VBI slicer (0x40-0x5e).
- **Status and detection** (`FUN_000263d4`, `FUN_0003a53c`): reg 0x1f.
  bit6 HLVLN = no horizontal lock, bit5 FIDT = 60 Hz, bit7 = interlaced.
  The vendor picks NTSC-M or PAL-B from FIDT; `--std auto` starts the same way.
  bit0 RDCAP = all internal loops hold, the chroma loop with the colour system set in 0x0e included.
- **Auto standard** (`src/engine/marvin_colstd.[ch]`, test `test_marvin_colstd`): the chip does not find the
  colour system of a 60 Hz source itself. With the line loop locked and RDCAP 0 for 0.7 s the next of
  NTSC, PAL-60, NTSC 4.43 is set live (0x0a, 0x0b, 0x0e, 0x0f; the stream goes on, also in a capture);
  one that had locked gets 1.5 s first. With none (black and white) it goes back to the last one that
  locked after two rounds and tries again every 20 s, not during a capture. At open the search runs
  before the stream starts. Measured 2026-12-23: a VCR's NTSC 4.43 (510, composite) gives RDCAP 1 with
  NTSC 4.43 and 0 with NTSC and with PAL-60, steady over 50 s; the 700's NTSC and NTSC 4.43 bars found,
  and followed when the source changed during a capture. PAL-60: no real source to test with (the
  700's encoder cannot make one, adv717x.md).
- The vendor also writes register `0x3a = 00`, which is not an SAA7113
  register. We skip it.

## AC'97 codec (through the capture block)

The capture block bridges an AC'97 codec. The vendor sets it up as
follows (`marvin_hw_analog.c`, `ac97_init`):

| reg | value | |
|---|---|---|
| 04, 06, 0a, 18 | `8000` | aux/headphone, mono, beep, PCM out: muted |
| 1a | `0505` | record source: stereo mix |
| 1c | `0000` | record gain 0 dB |
| 2a | `0001` | variable-rate audio on |
| 10 | `0808` | line in 0 dB, unmuted (the camera's audio) |
| 02 | `0000` | master 0 dB |
| 2c, 32 | `bb80` | DAC and ADC at 48,000 Hz |

## Stream format

Both endpoints use the same 12-byte header:

```
ff 00 <counter u16 LE> <device time u64 LE>
```

The time is a 64-bit count of ~10 MHz ticks, zeroed when the capture block is
reset. Its upper four bytes are 00 for the first 2^32 ticks, which is **429.5 s**
(10,737 frames); after that byte 8 becomes 01 and counting continues. A parser
that insists on 00 there loses every video header at that point (audio, which
only checks `ff 00`, carries on), and the capture silently ends up with
audio and no video. Found with a raw dump of a 520 s capture: the device
never stops, and the headers just change from `... 00 00 00 00` to
`... 01 00 00 00`.

- **Video, EP 0x82**: one header, then one frame as **YUYV 4:2:2**,
  720 x 576 x 2 = 829,440 bytes, sent **field by field**: all 288 lines of
  the first field, then all 288 of the second. The first field is the top
  one and the first in time, so it goes on the even lines (0, 2, ...).
  A weave of a still picture that way has 40% less line-to-line comb
  energy than the other way round, and the result looks right. The
  vendor's capture pin weaves too: it sets `fields = (height > 288) + 1`
  and a destination stride of two lines, and its render pin does the
  reverse conversion. `marvin_hw_analog.c` weaves as the bytes arrive. The
  frame ends with a short USB packet (829,452 is not a multiple of 512).
  A frame the device cuts short could end on a whole packet; the assembler
  then ends it at a transfer that comes back short (a zero-length packet)
  or at the next header found at a packet boundary inside a transfer.
  Black is `10 80`. Pixel data never contains `ff` (BT.656 reserves it), so
  a header cannot be confused with pixels.
- **Audio, EP 0x86**: one packet per transfer, stereo 16-bit LE samples
  after the header, as many as registers 6/7 ask for (1920 for PAL, 1600
  for NTSC).
- **NTSC video** is the same at 720 x 480 (691,200 bytes, 240 lines per
  field), and the first field sent is again the top one: on a camera
  picture the other weave has 64% more line-to-line difference. Line 0 of
  the first field is black (the half line).
- Both counters start at 1 on RUN. The audio header's counter is not a
  packet counter: it is the number of the video frame in which the
  packet's first sample was taken, and the timestamp is that sample's.
  With PAL that is one packet per frame, packet N at 680 ticks (68 us)
  into frame N, every time. With NTSC a frame has 1601.6 samples
  (48000 x 1001 / 30000) and a packet 1600, so the packets move 333 ticks
  earlier in the frame each time, and about once every 1000 frames (and
  at the very start) two packets carry the same counter. Lost audio is
  therefore found by the timestamps: the next packet is due 1600 samples'
  worth of ticks after the last, give or take a few hundred.

## Clocks, frame drops and A/V sync

Measured over 10-40 s runs and over the 41 s of
the vendor trace, where the numbers were identical:

- Device ticks per video frame: **400,043.55**, with a residual under 1
  tick over the whole run.
- Device ticks per audio packet: **400,043.55**, the same.
- So there are exactly **1920.0000 audio samples per video frame**.
- Against the host clock: 24.9999 fps and 47,999.8 Hz. The device's own
  "10 MHz" counter runs at about 10.0010 MHz.

What that means:

1. **The frame rate is the source's.** The SAA7113 derives its clock from
   the incoming line sync, and the device passes every frame through. It
   does not retime to a crystal, so it does not drop or repeat frames to
   match one. A camera that runs 100 ppm fast yields frames 100 ppm fast.
2. **Audio is locked to video.** The number of samples per frame is fixed
   (the FPGA clocks the codec's sample timing from the video, or resamples
   into it; either way it is exact). Audio cannot drift against video, and
   no resampling is needed on our side.
3. **The only way to lose sync is to lose packets**, and both counters
   show it. `marvin_hw_analog_capture_loop` keeps the output timeline whole:
   - A missing frame becomes a repeat of the previous one. A missing
     audio packet (a gap in the audio timestamps) becomes a packet of
     silence.
   - A short frame is replaced by the previous complete frame, whole.
     Patching only the lines that did not arrive mixed two pictures in one
     frame, and since the fields are sent one after the other, a frame cut
     short in its second field came out combed.
   Frames missing for more than a second (25 or 30) are filled black
   (YUYV 16/128) instead, and a gap of 250 frames or more is filled too when the
   audio ran on through it (the capture device lost the frames); a lost audio gap of 250
   packets or more is filled with silence when the video ran on. A gap in both
   streams is a restart and is left out. Both streams measure their gaps by the device
   time (the ticks per frame measured from the video, so the 100 ppm fast clock does not
   miscount a long gap); the frame counter is only a check, logged where it disagrees, so a
   clock that jumps while the counter runs on is filled (or, from 250 frames, left out) the
   same in both streams. A long video gap whose audio the read loop has not polled yet
   (it drains the video transfers first) holds up to 16 frames until the audio shows
   whether it ran on. An audio packet that arrives short is padded with silence to a full
   packet and counted. At stop, audio more than a second past the
   last frame gets black frames up to it. A lost audio packet is counted as an audio block (`err_audio_blocks`), not as a frame.
   The stand-ins go to the file's queue as repeats of the frame before them, which take no
   room in it, so pushing a long gap at once does not overflow it. The sink still writes
   every one, and the frames behind them wait: a gap of N seconds needs about
   N x 21 MB/s / (disk or encoder rate) to drain, and if that is more than the queue's
   ~25 s the capture still ends as DISK_SLOW.
   Video gaps are counted on a frame grid, not frame to frame: how far a frame's
   time lies off its grid point carries over to the next. An unstable signal (a
   tape) loses time in steps under half a frame (fields lost, a field-parity
   flip): a frame 1.4 frames after the one before, then another 1.4 after that.
   Rounded one at a time, neither was a lost frame, and the first tape
   capture (QR test tape, 1 h, 2026-11-20) came out 18 frames short of its audio
   with 0 drops counted (90,499 frames, 90,517 audio packets; the QR analyzer
   saw 19 missing video frames, no duplicates and continuous audio; the first
   loss sits next to a frame woven from fields of source frames 5661 and 5663).
   That this is how the time was lost is inferred, not yet seen in a debug log.
   On the grid the second step makes 2.8 frames, and the lost frame is filled.
   A frame that arrives whole but bit for bit the same as the one before (a
   repeat the decoder or FPGA made for a frame it lost; video from a real
   analog source never comes out bit-exact twice) is flagged `duplicate` and
   counted as dropped too. Digitised analog video never repeats bit for bit, not
   even a still or generated picture (a test card, a deck's blue screen): the
   decoder's sampling adds noise. This is analog only; DV and HDV frames are
   digital and legitimately repeat exactly, so they are never compared.
   Every repair is counted, and the GUI adds both kinds to its "dropped"
   count.
   With `--debug` the assembler logs each event that bears on this, naming the output frame
   (its position in the file, `@N`, to line it up with an analysis of the file): a frame step
   that is not one frame or one count (with the grid phase and what was filled), a short frame,
   a bit-exact repeat, an audio gap or short packet, a clock that went back. At most 20 such
   lines per 10 s of device time; the rest are counted in a summary line of all the counters
   every 1500 frames and at the end. The session logs the decoder's lock and field bits
   (SAA7113 reg 0x1f) when they change, at most 10 lines per 10 s. The file therefore always has exactly one
   frame and 1920 samples per source frame, and a player at 25 fps plays
   it back in sync. NTSC is the same at 1601.6 samples per frame (measured:
   1601.599); only the last packet can run up to 33 ms past the last
   frame, however long the capture.

What the tool does not do is retime to a wall clock. That is deliberate:
inserting or dropping frames to match the host's clock would create the
very duplicates and drops we want to avoid. If the source's rate is
slightly off, the file is slightly longer or shorter than the wall-clock
time; the same is true of DV.

**No signal: the decoder free-runs.** The FPGA only completes a frame when the decoder's
field ID toggles, and the audio packets are paced by the video frames. With FOET on (reg 0x08
bit 5, the vendor's setting, see "Worn tapes" below) the SAA7113 keeps toggling it while it
free-runs, so the device sends frames, and the audio with them, with no signal at all. Measured
with nothing on the input (2026-12-12, 510-USB): 25.36 frames/s (394,430 ticks a frame, 1.4 %
fast), 1920 samples each, the picture black (luma ~26, chroma 128: the colour killer). On a
tape, what the decoder makes of the bad stretch comes through instead (noise, a torn picture),
and the line-in audio keeps being recorded. Each such frame is one frame of the file with its
1920 samples, so the file stays in sync; only its timing runs 1.4 % fast for that stretch. With
FOET off (`88`, what this driver used before) the device sent nothing at all without a
signal, and a blank stretch of tape did not appear in the file.

The session therefore takes "signal" from the decoder's lock bit (reg 0x1f HLVLN, polled every
250 ms), not from frames arriving: the no-signal stop (`nosignal`, the idle timeout) and the
GUIs' "no signal" run on it while free-running frames are still written. The frame grid
(`video_gap()`) counts a step 0.5-5 % short of a frame as exactly one frame without banking
the time it gained, and the ticks per frame are measured only from steps within 0.5 % of
nominal: otherwise a few seconds of free-running would bank several frames of credit, or teach
the grid the free-run rate, and the next real loss after the signal came back would go
unfilled (`test_freewheel_then_loss`).

**Field rate (reg 0x08 AUFD).** With automatic field detection on (the vendor's setting, always),
a decoder with no signal free-runs at 50 Hz whatever the standard: an NTSC capture then got a fill
every fifth frame, about 6 "drops" a second (measured 2026-12-12, also on a cold unit that never
saw a signal). The vendor's NTSC setting only sets FSEL, which AUFD overrides. So the field rate is
fixed (AUFD off, FSEL from the standard, `marvin_hw_analog_set_fixed_field_rate()`) whenever a
standard was chosen, and in Auto while a capture runs (Auto finds the source's rate outside a
capture, with AUFD on). Fixed, the free-run rate is exact: 59.94 Hz (333,693 ticks) and 25.00 Hz
(400,031); the 1.4 % fast above was with AUFD on. At 60 Hz the decoder then sends flat black
(Y 0x10, Cb/Cr 0x80), the same every frame: such bit-exact repeats are not counted as dropped
while the decoder is unlocked (`analog_video_cb()`). At 50 Hz it sends noise as before. An Auto
capture whose source changes standard partway through goes on at the first standard (TODO in
`analog_tick()`: a new file, as DV does).

Still to test on hardware (field rate, 2026-12-12):
- An NTSC source (tape or player), Auto and forced NTSC: lock time and lost frames against the
  AUFD-on build, on a good and a worn tape.
- Auto NTSC capture, then the signal goes (stop the player): frames keep coming at 59.94 Hz, no
  fills, no drops counted; and back to the signal.
- The switch at capture start in Auto (AUFD off a moment after the capture begins): no lost or
  torn frame at the start of the file, PAL and NTSC.
- Wrong standard: PAL source with NTSC forced (and the reverse): what the picture and the lock bit
  do now (it no longer locks vertically at 50 Hz), and whether FIDT (reg 0x1f bit 5) still reports
  the source's rate with AUFD off (decides whether a standard change could split the file).
- Auto capture started with no signal (so at 50 Hz), then an NTSC source starts: today it stays
  50 Hz; what lands in the file.
- PAL-M, PAL-60, NTSC-4.43 / NTSC-J forced: 60 Hz free-run as NTSC.
- The GUIs (Windows, macOS, Android): standard menu changes while ready and during a capture, and
  the "dropped" count during no-signal stretches.
- The player transitions (lock to no signal and back) in PAL: still the 2-4 fills of the original
  report (expected: they are real gaps, unchanged by this).

**Signal changes.** Where the source's sync changes (a player stopping or starting, the
signal lost or regained) the decoder makes no frame for a moment: the frame after the gap comes
1.5-3.5 frames late, sometimes seconds late (the decoder sees sync but never finishes a field),
while the device's frame counter runs on (`analog video gap: the counter says 0 frames, the clock
N`). FOET does not help there: no field ends, so there is no field ID to toggle. The assembler
repeats the frame before for each slot, so the file stays in step with the audio (which runs on:
0 audio packets filled in the 2026-12-12 test captures). Each such repeat is a dropped frame like
any other (in `frames_dropped`, the GUIs' count); only its cause in the log differs
(`marvin_signal_gap.h`): "repeated where the signal changed" when the decoder was unlocked or not
interlaced at the last status poll, the lock / interlace bits changed up to 1 s before it, or they
change up to 0.6 s after it (the poll runs every 250 ms and often sees the change after the gap).
Elsewhere it is "repeated because the signal had no frame", with a hint at the source's sync.
Neither blames USB; a frame that arrived short (cut off on USB) keeps the USB hint.

## Worn tapes (field ID, FOET)

A third-generation VHS copy over composite (QR test tape, 2026-12-12) lost about one source frame
in every 100-750 with reg 0x08 = `88`: the frame counter went up by one while the device time
went up by two frames (the FPGA skipped a frame without counting it), and the assembler filled
it with a repeat. Two 510-USBs on the same source (one S-video, one composite) lost the same
source frames, so the cause is the signal, not the unit or the input. Several losses sat where
the decoder dropped INTL (reg 0x1f bit 7, "not interlaced") for a moment: with FOET off its field
ID then stops toggling, and the FPGA apparently waits for the field it expects.

The vendor's init table writes `b8` and its VCR-mode setter changes only bits 4:3, so it runs
with FOET on (`a8`). A/B runs swapped the setting between the two units each round (each setting
on both units). First set, 4 rounds of 30-60 s: 2 frames lost with FOET, 5 without, and every frame
lost with FOET was lost by the other unit too (a real loss of lock, HLVLN set). Second set, 8
rounds of 60 s against `a8` on the other unit:

| reg 0x08 | meaning | frames lost (vs `a8` on the other unit) | reg 0x1f lock bit |
|---|---|---|---|
| `88` | FOET off (the old driver value) | 9 (vs 1, also lost by the `88` unit) | normal |
| `b8` | FOET, HTC fast locking | 0 (vs 0) | normal |
| `aa` | FOET, VNOI free running | 0 (vs 1) | "not locked" the whole run |
| `ab` | FOET, VNOI bypass | 1 (vs 0) | "not locked" the whole run |

The driver uses `a8`. Fast locking (`b8`, the datasheet's recommended HTC; the 510-USB has no
deflection circuit, the VTR mode's stated use) lost no fewer frames, but its horizontal PLL
follows the tape's timing more closely: line-to-line jitter of a vertical edge (the QR's left
edge, std per frame) was 0.99 and 1.03 px with `b8` against 0.85-0.86 px with `a8`, on both units,
in swapped rounds. Side by side (same tape moment, frame-aligned by QR number) the top lines
wobble less with VTR, where the VCR's head switch lands (a timing step at the top of each
field: a fast loop jumps after it, VTR glides). Measured on a colour-bar section (the same
moment on both units, bar edges' frame-to-frame wander): top 20 lines 4.6-5.0 px with VTR,
5.1-5.9 px with fast locking; mid-picture about equal (4.1-4.6 against 4.2-5.5; one setting
per input in that round, so composite and S-video differ too). A short colour-bar section (two 30 s swapped
rounds) lost no frames with either once the tape played; the composite unit in VTR mode repeated
5 frames while the tape started and the decoder first locked on, the S-video unit in fast
locking none (one start each, so no conclusion on lock-on speed). So the vendor's choice
(VTR, its `VcrMode` default) stays the default; fast locking is `--sync-mode tv`, for sources
whose timing is stable (camera, broadcast, DVD), where the slower loop has nothing to smooth.
VNOI free running and bypass
gave a clean, steady picture (QR position steady to a pixel, nothing undecodable), but the
same losses, and they make reg 0x1f report no lock even with a good picture: the session would
show "no signal" all the time, and a no-signal stop would end the capture. They are not used
and not offered (nor is FOET: always on). Nor is the open horizontal PLL (bit 2) used,
which gives nominal timing when free-running but cannot lock to a source.

Still lost with FOET: a frame where the decoder loses horizontal lock outright, and field slips
(a frame 1.5 frames after the one before, twice within a few frames; the grid fills one frame
for the pair).

## Half width (USB bandwidth saving; vendor design only, removed)

The vendor capture block could scale lines to half width. Our images do not, and the
`--half-width` option and `pin_set_analog_half_width()` were removed (2026-12-19). As it was:
A 720x576 frame at 25 fps is 20.7 MB/s on the USB, which is most of what a USB 2.0 host
controller's shared high-speed bus carries: two devices on one controller lose data. With
`--half-width` (CLI only; API `marvin_set_analog_half_width()`) the capture block's register 0 gets
the width bits `0x02` (360 wide) and the FPGA scales the picture horizontally, so the data rate
halves (360x576 PAL / 360x480 NTSC, the same field-sequential frame layout, lines of 720
bytes). The assembler widens each line back to 720 by doubling every pixel (Y0 U Y1 V becomes
Y0 U Y0 V Y1 U Y1 V, `marvin_hw_analog_expand_line()`), so frames, files and the status are
720 wide as always and only the horizontal resolution is halved. A frame is complete at half
the bytes; `frames_damaged` and the `received` count of a short frame are scaled to the
720-wide size. Changing the mode restarts the video; it cannot change during a capture.

## USB transfer size matters (a lot)

The device buffers very little at 20.7 MB/s. When the host is late, the
FPGA drops the rest of the frame: data stops for 15-35 ms, the frame still
ends on time with its short packet, and the counters stay continuous. The
kernel had 255 of 256 transfers queued the whole time, so queue depth was
not the issue. The size of each transfer was:

| transfer size | result (Intel xHCI, IOMMU on) |
|---|---|
| 64 KiB and up | ~20% of the data lost, a third of all frames short |
| 32 KiB | a few percent short |
| 20 KiB (the vendor's URB size) | 3-9 short frames per 1000 |
| 16 KiB | 3-8 per 1000 |
| **8 KiB**, 4 KiB | **none** |

That table is from one Intel host; a later one (HP ProDesk Mini, i5-9500T, Cannon Lake xHCI,
500-USB) found that the real cause there was CPU idle states, not the size (next section).
Default on Windows: 512 transfers of 8 KiB (200 ms queued); on Linux 1024 x 4 KiB (see below).
A 3-minute capture with
that setting had 4,500 frames with 0 missing, 0 truncated and 0 audio
gaps, and the 3.7 GB AVI (4 RIFF segments) decodes without an error. usbfs turns anything over
16 KiB into a scatter-gather list, and large buffers need several TRBs; the
per-transfer cost of those seems to be what opens the gaps.

### macOS and Windows: size vs CPU and losses

The Linux table above is xHCI/usbfs specific. macOS (libusb darwin backend:
a `ReadPipeAsync` and a `GetPipePropertiesV3` Mach message per submit, a
completion on libusb's event thread, a wake-pipe write and a thread hop to
the read loop) and Windows (WinUSB RAW_IO) behave differently. 2-minute PAL
captures to FFV1/MKV with the QR disc, Apple Silicon (composite) and a
510-USB on Windows 10 (S-video), about 4 MiB queued unless noted:

| size | macOS: USB threads (read loop + event thread) | macOS: whole process | Windows: whole process | losses |
|---|---|---|---|---|
| 8 KiB | ~15% of a core | ~75% | 27.6% | none on either |
| 16 KiB | ~7% | ~64% | 24.5% | none |
| 32 KiB | ~4.5% | ~63% | 23.5% | none |
| 64 KiB | ~3% | ~64% | 23.5% | none |
| 128 KiB | ~2% | ~58% | not tested | none |

(The whole-process figure is mostly the FFV1 encoder threads; the Mac FFmpeg is a native
arm64 build, `-O3` with NEON. The per-submit `GetPipeProperties` call is in libusb's darwin
backend up to 1.0.30 and current master, so it cannot be avoided by updating.) With ten
`yes` hogs on the Mac, or one busy loop per core on Windows, 8 KiB and 64 KiB
at 200 ms queued were both loss-free (QR analyzer: 0 missing, duplicate,
undecodable, 0 audio gaps). Shortening the queue to find the margin, same
hogs, 60 s runs:

| queued | macOS 8 KiB | macOS 64 KiB | Windows 8 KiB | Windows 64 KiB |
|---|---|---|---|---|
| ~51 ms | 0 missing | 0 | 0 missing | 10 missing |
| ~25 ms | 8 missing | 9 missing, 6 undecodable | 201 missing | 687 missing |
| ~13 ms | 272 missing | 673 missing, 494 undecodable | | |

So bigger transfers do not lose data by themselves, but at equal queued time
they have less margin. macOS therefore uses 96 x 64 KiB (6 MiB, ~300 ms),
which keeps the 200 ms margin and more, for a fifth of the USB CPU. Windows
stays at 8 KiB: the saving there is only ~4 points of one core. (The sizes were
found with env overrides, since removed; they are the `VIDEO_XFER` / `VIDEO_QUEUE`
defines in `marvin_hw_analog.c`.) On macOS the read loop and
libusb's event thread run at the user-interactive QoS class (the MMCSS
equivalent); under the hog it made no measurable difference.

## Power saving and capture reliability (Linux)

On the i5-9500T host (Ubuntu, kernel 6.14, `intel_pstate` powersave, an otherwise idle
machine) 2-minute composite captures showed repeated frames (the `drops` counter) in bursts:
the USB event loop saw no completions for 15-35 ms, the queue never drained (at most 3 of
1024 transfers pending, the thread was not late), the FPGA's FIFO overflowed and frames came
in short. The process was running at SCHED_FIFO, and priority made no difference. What did:

| condition (8 KiB x 512, 90-120 s runs) | drops |
|---|---|
| idle machine, default | 0-150 per run, typically 5-40 |
| process pinned to the xHCI IRQ's CPU (0) | 150 |
| process kept off that CPU | 0-23 |
| one `yes` busy loop on any single core (even CPU 0) | 0 (4 runs) |
| a 50% duty-cycle spin thread (500 us on / 500 us off) | 0 and 1 |
| a 10% duty-cycle spin thread (50 / 450 us) | 2 and 3 |
| C3 and deeper idle states disabled (`cpuidle/state[3-8]/disable`) | 0 (3 runs) |
| `/dev/cpu_dma_latency` held at 0 | **0 in all 10 runs, 8 KiB to 64 KiB** |

So the cause is wake-up latency out of deep CPU idle states (package C-states): when
nothing else keeps the CPU busy, the xHCI's event interrupt and the transfer completions wait
long enough for the device to overrun. With the latency limit held, even 64 KiB transfers,
which lost 20% of the data before, were clean. Without it the transfer size matters
somewhat: over four interleaved 90 s runs per size, drops summed to 47 (8 KiB), 7 (4 KiB),
8 (2 KiB) and 14 (1 KiB). The USB thread then costs ~13% of a core at 8 KiB and ~23% at 4 KiB
or 2 KiB. So Linux uses 1024 x 4 KiB (still 200 ms queued).

The core asks for the limit itself: while a capture runs, the USB read loop
(`marvin_thread_boost`, `marvin_thread_boost.c`) opens `/dev/cpu_dma_latency` and writes 0 (the kernel
keeps the request while the descriptor is open). The node is `root:root 0600` by default, so
for a normal user the request is refused. Then it starts a keep-busy thread instead: an
idle-class (SCHED_IDLE) spin loop that holds one core out of the idle states and takes only
time nothing else wants. As a normal user, with that fallback, four 2-minute captures had 0
drops (it costs one core's worth of heat and power). The analog log says `CPU idle-state limit
(cpu_dma_latency) set` or `not available, keeping a core busy instead`. The CLI (device list
and at the start of a run) prints these as "Performance recommendations" (together with the
USB hub warning) with the fix below, which is also what makes the CPU run quieter and cooler:

```
echo 'KERNEL=="cpu_dma_latency", MODE="0666"' | sudo tee /etc/udev/rules.d/99-cpu-dma-latency.rules
sudo udevadm control --reload && sudo udevadm trigger /dev/cpu_dma_latency
```

(Any local user can then hold the machine out of deep idle while the app runs; use a group
instead of 0666 if that matters.) Without it, the same effect system-wide for the user to pick:

- keep a core busy during the capture (anything that loads one core, even `yes > /dev/null`)
- kernel parameters `intel_idle.max_cstate=1` (or `processor.max_cstate=1`), or at run time
  `sudo cpupower idle-set -D 2` (disables states with latency above 2 us)
- firmware: limit C-states / disable package C-states, disable PCIe ASPM or "Deep Sleep" options
- the `performance` CPU governor / "high performance" power profile (not separately tested here)
- laptops: plug in AC; USB autosuspend off for the device is the default on this host
  (`power/control` = `on`) and was not the issue

5-minute QR captures (composite, PAL, FFV1/MKV, 1024 x 4 KiB) analyzed with the QR script:

| idle-state limit | drops (counter) | undecodable | missing | duplicate | missing audio |
|---|---|---|---|---|---|
| held (`cpu_dma_latency` writable) | 0 | 0 | 0 | 0 | 0 of 7,451 frames |
| not available (default user) | 8 | 10 | 13 | 3 | 0 |

The second run's losses were all in the first ~3 s of the capture.

Windows with the **Power saver** plan (510-USB, S-Video, 5-minute QR captures, 8 KiB x 512,
MMCSS Capture class, RAW_IO on) lost frames now and then: 1 missing/duplicate frame in the
first run, 12 (one burst of four short runs, ~0.5 s) in the second, 0 in a third that was
stopped at 288 s; audio was never affected. All earlier Windows runs in this document
(0 lost in 65 minutes) used "High performance". A later A/B on the same plan, 4-minute runs
alternating `timeBeginPeriod(1)` + EcoQoS opt-out (`PROCESS_POWER_THROTTLING_EXECUTION_SPEED`)
with neither: 0, 1, 0 drops with them and 0, 0, 0 without (and the three runs before had 1, 12, 0
without), so they showed no benefit and were not kept. There is no Windows counterpart to
`cpu_dma_latency` (a plan switch is system-wide and does not revert if the process dies, so
the app does not do it). The CLI and the GUI (a dismissible bar with an "Open power options"
link) recommend the "High performance" plan when the active one is Power saver or Balanced
(Balanced is unmeasured; custom plans are not flagged).

## Keeping the USB thread on time

The transfer size fixes most of it on Linux. Windows needed three more
things, all in `marvin_hw_analog.c`:

- **WinUSB RAW_IO.** By default WinUSB hands a pipe's reads to the host
  controller one at a time, however many are queued: each completion goes
  back up through WinUSB before the next read is armed, so one late DPC
  leaves the endpoint with nothing to receive into, and the FPGA cuts the
  frame short. With the RAW_IO policy the reads go straight down and the
  whole queue is armed at the controller. It needs whole-packet transfers
  (ours are) and an idle pipe, so it is set before the first submit, on
  both endpoints. libusb has it since 1.0.30
  (`libusb_endpoint_set_raw_io`); it is always on, and the read loop logs
  `RAW_IO video on audio on` at start.
- **A high-priority USB thread.** The thread running the libusb event loop
  (analog and DV) is raised by `marvin_thread_boost` in `marvin_thread_boost.c`: on Windows it
  joins MMCSS's "Capture" class (`AvSetMmThreadCharacteristicsW`; failing
  that, `THREAD_PRIORITY_HIGHEST`), on macOS it takes the user-interactive QoS class, on
  Linux SCHED_FIFO 10 (or nice -10, if the rlimits allow either; else nice -10 through
  RealtimeKit), so the encoder
  threads and the GUI cannot starve it. The analog log says `thread priority raised`.
  Priority alone did not help on Linux (see above).
- **Nothing else on that thread.** It only reaps, reassembles and resubmits.
  Finished frames and audio blocks are copied into a ring (30 frames, 64
  audio blocks, about 1 s) and a delivery thread calls the sink from
  there: preview, the file writer, decoder status polls over I2C and file
  close on stop all used to run on the USB thread. If the ring fills, the
  USB thread waits rather than dropping, so a sink that is slow for more
  than a second shows up as short frames, and is counted. The file itself
  is written by yet another thread (`marvin_writer`, 64 MB), and the FFV1
  encoder applies backpressure instead of dropping.

Result, 65 minutes of a QR-numbered PAL test disc over S-video (Windows 10,
FFV1 to MKV, method below):

| | undecodable | missing | duplicate |
|---|---|---|---|
| before | 8 | 12 | 4 |
| after | **0** | **0** | **0** of 90,000 |

Later 5-minute captures (S-Video on Windows, composite on macOS), with the analyzer
now handling partial and wrapping captures (run-in and logo gaps are not counted):
0 missing, duplicate or undecodable frames and no missing audio in all of them,
also right after a DV -> analog switch, after an input switch and after the previous
process was killed (SIGKILL).

Audio: no gaps either time, and the A/V offset stayed at -14.8 ms for the
whole hour (before: average -15.5 ms, peaks of -55 ms). The three changes
and the whole-frame repeat above went in together, so this does not say
how much each one contributes.

## Checking a capture frame by frame

The counters show what the driver repaired, not what reached the file. To
check the file itself, play a test source whose every frame carries its
number as a QR code, capture it, then decode every frame of the output and
check that each number is there exactly once and in order. The QR numbers
do not line up with file frame indices (the disc has a lead-in), only
their sequence matters.

Hooks used for the investigation and since removed, in case a problem
comes back:

- **Per-frame log** from the video callback (`analog_video_cb` in
  `marvin_session.c`): one CSV row per frame with `index, seq, device_time,
  repeated, received` and a 64-bit FNV-1a hash of the whole YUYV frame.
  Match rows to output frames by hash (preview frames before recording
  are logged too, so indices are offset), then a bad frame in the file
  can be traced to what the USB side saw: `seq` must step by 1,
  `device_time` by ~400,044 ticks (PAL) or ~333,667 (NTSC), and two
  consecutive equal hashes mean the source itself repeated a frame.
- **USB loop health** in `marvin_hw_analog_read_loop`: once a second, the
  fewest video transfers still in flight and the longest gap between two
  passes of the loop. A queue that never drains while frames still arrive
  short means per-transfer cost, not depth.

## Output file

OpenDML AVI (`src/core/avi_writer.c`): `YUY2` video and PCM audio,
interleaved one frame and its audio block at a time. RIFF segments stay
under 1 GiB, and the first also has a legacy `idx1`. A `vprp` header gives
the 4:3 frame aspect (ffprobe shows SAR 16:15). AVI cannot record field
order: the video is interlaced, **top field first**, so tell the encoder,
e.g. `ffmpeg -i in.avi -vf setfield=tff,bwdif ...` or
`-field_order tt` for an interlaced encode.

FFV1 + FLAC in Matroska (`src/sinks/sink_ffv1.c`): FFV1 level 3 (16
slices, slice CRCs, every frame a keyframe, field order TFF recorded) and
FLAC at compression level 8, both lossless. Each codec runs on its own
thread, fed through a bounded queue from the writer thread, so the FLAC
encoder never holds up the video. Level 8 is the highest that stays within
the FLAC "subset" (levels above it use LPC orders up to 32, which some
hardware players reject). The final STREAMINFO (total samples, MD5 of
the audio) is written into the file when the capture ends.

FFV1 compression: the core always writes **smallest** (`marvin_capture_opts_t.ffv1_compression` is
ignored, and the GUIs' setting and `--ffv1-compression` are gone). The levels the sink still has:
**fast** is FFmpeg's default, Golomb-Rice coding with the small context model, the least
CPU; **smaller** is the range coder with a custom state table; **smallest** adds the large
context model. All are lossless. On synthetic SD test pictures the range coder saved 2-11 %;
the large context model, whose many contexts start afresh in each of the 16 slices of every
frame, came out 2-8 % larger than the range coder alone (it helped only with 4 slices), so
on real tapes "smallest" is worth measuring before relying on it.

H.264 / HEVC with the system's encoder (lossy, much smaller): see
[usage.md](../usage.md#h264--hevc-the-systems-video-encoder).

## Not done yet

- NTSC S-video, PAL-M/N, PAL-60, NTSC-J and SECAM are untested. The
  vendor's NTSC audio packet size is unknown (it computes it in
  `FUN_000335c4` from fields we did not trace); ours is 1600 samples. Any
  size works, since audio is kept as a sample stream.
- Hardware downscaling (reg 0 bits 7/2/1) and single-field capture (bits
  4:3) are decoded but not exposed.
- Audio input level (the codec's line-in gain, reg 0x10) is fixed at 0 dB.
- Loop-through to the analog outputs: ours, during an acap capture ([fpga-acap.md](fpga-acap.md#host-capture-sequence),
  settings `[Analog] loop_through`); analog output is our aplay image, not the vendor Render bitstream.

---

## Background: the vendor driver, other Marvin models, the three bitstreams

What turned up in the vendor driver (`MarvinBus64.sys`, `MarvinAVS64.sys`,
unpacked from the vendor MSI and read in Ghidra; none of that is in this
repo) while this driver was being written.

**Confidence labels:** **code** = read directly from the vendor driver;
**inferred** = derived from nearby code plus general knowledge; **guess** =
plausible, no direct evidence.

### Driver stack

| file | what it is |
|---|---|
| `marvinavs64.cab` → **`MarvinAVS64.sys`** | The USB function driver for all Marvin models. It is an AVStream capture filter plus a crossbar filter, it talks to the USB stack itself, and it owns the FPGA bitstream load and (presumably) the config channel. **This is where analog lives.** |
| `MarvinUsb.ax` | the DirectShow proxy / property pages for it |
| `marvinbus64.sys` | A virtual 1394 bus (`root\MarvinBus`) layered on top, for the DV/HDV path. It contains no analog, AV/C or I2C code (**code**, grepped exhaustively). |
| `bender64.sys` / `pclebend64.inf` | Pinnacle 1394 support, not analysed. `\Device\Pcle1394` is referenced by `MarvinAVS64.sys`. |
| `dvc64.cab` → `em*64.sys` | **Not ours.** An Empia EM2821 driver for the Dazzle DVC100 (`USB\VID_2304&PID_021A`), shipped in the same MSI. |

### Models (from `marvinavs64.inf`)

| PID | internal name | product |
|---|---|---|
| 0206 | Marvin-classic | MovieBox Deluxe |
| 0212 | Marvin-CR | **700-USB** (more inputs and outputs) |
| 0213 | Marvin-Lite | **500-USB** (this project) |
| 0223 | Marvin-510 | 510-USB (supported, see [hardware.md](hardware.md#models)) |
| 0224 | Marvin-710 | 710-USB |

Differences visible in code:

- **Decoder I2C address.** The video decoder is at I2C `0x4a` on 0213 and
  every other model in the INF, including 0206. `0x48` is used only for PID
  `0x20b`, which the INF does not list (**code**: the crossbar/decoder object
  constructor in `MarvinAVS64.sys` compares the PID with `0x20b`; an earlier
  version of this note said 0206).
- **Chip objects are data-driven.** A per-device capability word selects
  which chip objects get instantiated. It has three nibbles: decoder type,
  and two other categories. **code**, structure only; the values were not
  decoded.
- **FX2 firmware file per model.** Each model family has its own:
  `Marvin_000.bix`, `MarvinCR_000.bix`, `MarvinPro_000.bix`, overridable via
  the registry values `FileMarvinFX2`, `FileMarvinFX2CR` and
  `FileMarvinFX2Pro` (**code**, `FUN_0002bf8c`).
  - Our device never has FX2 firmware uploaded, so the 500-USB presumably
    boots its FX2 from EEPROM. Worth rechecking on other models.
- **Unit-specific identity** comes from the device's configuration memory,
  via config-channel reads `80 <index> 08`. Index 3 is the 1394 GUID and
  index 0 is another 8-byte ID ([startup.md](startup.md)). Anything that
  identifies a unit, and possibly its revision, should come from there
  rather than from constants.
- **PHY ports.** On the 500-USB, `MarvinBus64` disables PHY ports 1 and 2
  (only port 0 is wired). A 700-USB may wire more; do not assume.

**For future multi-model support:** keep PID-dependent choices in one table
(decoder I2C address, FX2 firmware, which inputs exist, PHY ports), keyed by
PID and possibly by the status and ID reads above.

### Three FPGA bitstreams: the key to analog

`MarvinAVS64.sys` (`FUN_0002c280`) loads one of **three different
78,422-byte bitstreams**, depending on what the device is to do (**code**).
Each one is embedded in the driver and can be overridden by a file in
`system32\drivers` named by a registry value.

| mode | embedded at (VA) | MD5 | registry override |
|---|---|---|---|
| OHCI (1394, DV/HDV) | `0x4aa70` | `3888c23c…` = **identical to the DV/HDV bitstream (`fpga-ohci.bin`)** | `FileFloydOHCI` |
| Render (output to TV / analog out) | `0x5dcd0` | `cacaa36d…` | `FileFloydRender` |
| Capture (analog in) | `0x70f30` | `280bacc6…` | `FileFloydCapture` |

("Floyd" appears to be the FPGA's name.)

- The Render and Capture blobs differ from the OHCI one in about 41 KB and
  45 KB respectively, so they are genuinely different designs, not
  variants.
- Before any bitstream is loaded, the driver requires the config-channel
  `05 00` → `05 01` ready reply (**code**).
- `scripts/extract-bitstreams.py` (removed 2026-12-19, in git history) wrote all three from a
  copy of the vendor driver, checking each MD5. None of them is shipped or used any more.

**Consequence:** analog capture is **not** a mode switch inside the running
DV design. The device is re-initialised with the Capture bitstream. The
FPGA then presumably exposes a completely different register map and
stream, and **none of the OHCI/1394 machinery applies**. The "other hardware
back-end" in MarvinBus64 (register names such as `Isoch rx fw Config` and
`USB ep flush`) belongs to a different generation of Marvin FPGA, not to
the analog mode.

### Mode and analog settings in `MarvinAVS64.sys` (registry-backed properties)

| name | what we know |
|---|---|
| `CaptureVideoSource`, `CaptureVideoStandard`, `CaptureAudioSource`, `ColorModeCapture` | Named, persisted properties. Not yet traced to bytes on the wire. The INF exposes only one crossbar pin ("Analog Audio In"), so **video input selection (composite / S-video) is most likely a SAA7113 register setting**: register 0x02, input mode AI11..AI24 (**inferred**). |
| `LoopThrough` / `UseNativeMode` | An analog pass-through switch. It cross-connects the video decoder object to the video encoder object (monitoring on a TV) and matches the encoder's video standard to what the decoder detected (**code**, at vtable-call level). |
| `VcrMode` | Restored together with the decoder's picture settings. Probably the SAA7113 VCR/"VTR" timing mode for tape sources (**guess**). |
| `DenyLoading1394BusDriver` | An on/off flag. Probably suppresses the virtual 1394 bus, i.e. forces analog-only use (**guess**). |
| `MARVIN_VIDEODECODER`, `MARVIN_VIDEOENCODER`, `MARVIN_AC97_AUDIO`, `MARVIN_ASIC_AUDIO`, `MARVIN_PRO_AUDIO` | Keys under which chip-object settings are stored. So there is an AC'97 codec, and/or audio handled in the FPGA ("ASIC"), plus a video encoder for the outputs. |
| `CaptureAudio*`, `OutputAudioLevel*`, `PlaybackAudioLevel`, `SampleCorrectionNtsc44K`, `MaxPendingCapture*/Render*`, `MinBuffers*TillStart`, `OverrideBlankingArea*` | Audio and streaming tunables. |
