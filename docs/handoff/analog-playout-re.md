# Analog playout on the 700-USB: how the vendor driver does it

Written 2026-12-13. This is static reverse engineering of the vendor driver only. No device was attached,
so **nothing here was tried on hardware**. Items marked **GUESS** are inferred; the experiment that would
settle each one is given next to it. Datasheet register details are in `adv717x-reference.md` (same folder).

## Sources and where the decompilation lives

- Installer `Pinnacle_Video_Driver_64bit.exe` (product 12.1.0.029). Extraction chain: 7z, then the
  InstallShield stream (decoded), then the MSI, then `Data1.cab`, then `marvinavs64.cab`. The result is
  `MarvinAVS64.sys` (484,736 bytes), the AVStream minidriver that does all the analog work. Also extracted:
  `marvinbus64.sys` and `marvinavrenderer.ax`. The `.ax` is a 32-bit DirectShow renderer, "Pinnacle Systems
  MovieBox Deluxe Renderer"; it only sets properties: standard list, "Testpicture", "Mute output",
  "Loopthrough", "Top/Bottom First").
- Ghidra 12.2 headless decompilation, kept on WSL:
  - `~/marvin-re/decompiled_avs.c` (MarvinAVS64.sys, 577 functions; the one to read)
  - `~/marvin-re/decompiled_bus.c` (MarvinBus64.sys)
  - `~/marvin-re/decompiled_renderer.c` (marvinavrenderer.ax)
  - `~/marvin-re/out/avs.asm` (`objdump -M intel` of MarvinAVS64.sys) and `~/marvin-re/out/*_strings.txt`
  - Binaries: `~/marvin-re/in/`. To re-run Ghidra, use container `marvin-re` (eclipse-temurin:25-jdk, `/work` =
    `~/marvin-re`) with `~/marvin-re/run.sh <file> <name>`.
- Addresses below are Ghidra addresses: image base 0x10000 + RVA. File offset = address - 0x10000.
- The decompiler often drops the 3rd and 4th arguments of vtable calls. Every register value quoted below
  was checked in the asm.

## 1. Which models can play out

Capability word at device +0xc0, set in FUN_00019588. Nibble 0 is the decoder, nibble 1 the encoder,
nibble 2 the AC'97.

| PID | model | caps | encoder | render pins |
|---|---|---|---|---|
| 0x0212 | Studio 700-USB | 0x111 | ADV7174/7179 @ 0x54 | yes |
| 0x0224 | 710-USB | 0x111 | same | yes |
| 0x0206, 0x020a | MovieBox Deluxe family | 0x111 | same | yes |
| 0x0213 / 0x0223 | 500-USB / 510-USB | 0x101 | **none** | **no** |
| 0x0211 | (other) | 0x225 | other encoder type 2 (FUN_0002dc68) | yes, different code paths (MR0 0x70, 4:2:2 audio formats) |
| 0x020b | (other) | 0x331 | type 3 | yes, 4:1:1 packing, pipes 6-9 |

Pin creation, FUN_0001c738: the video render pin (category 0x101ba) and the audio render pin (0x101bb) are
created only when the PID is not 0x213 or 0x223. **The 500-USB and 510-USB cannot play out analog.** For
0212 and 0224 the code path is identical; everything below applies to both.

## 2. Bring-up

Stream indices: 0 video capture, 1 audio capture, 2 video render, 3 audio render, 4 DV/OHCI.

Stream acquire, FUN_0001a948 (block object vtable 0x42360 +0x30):

1. Streams 2 and 3 select **FPGA mode 2 (Render bitstream)** and **alt setting 2**. Capture (mode 3, alt 3)
   and render are mutually exclusive. Both render streams share one acquisition (the bits in +0x2c).
2. Loader, transport vtable +0x58 = FUN_0002c280(mode = 2, force):
   - SET_INTERFACE alt 0;
   - config op `05 00`, which must reply `05 01` (loader ready);
   - upload the Render blob at 0x5dcd0, **0x13256 bytes (78,422)**, through FUN_000207ec on EP 0x02 (the same
     loader path as the Capture and OHCI designs);
   - sleep 10 ms;
   - `06 00` must reply `06 01` (design running).
   - The blob can be cut from the file at offset 0x4dcd0, length 0x13256.
3. FUN_0002021c(usb, alt = 2): SET_INTERFACE alt 2. Pipe list in alt 2: 0x01, 0x81, **0x02 OUT, 0x06 OUT**.
4. (Corrected, see section 9: the AC'97 init is NOT part of the render path. Its only caller is the
   device start, which runs in alt 0, where the init returns without doing anything.)
5. The encoder was already initialised at device start (section 5). Render SetStandard reprograms it.
6. Chip resets go over the config channel: `03 54` asserts the encoder reset and `04 54` releases it
   (transport +0x40/+0x48, FUN_0002c7f4 builds `03 a`).

## 3. Endpoints and buffer format

Render pins carry pipe index 2 (video) and 3 (audio). In alt 2 those are **EP 0x02 OUT (video)** and
**EP 0x06 OUT (audio)**. That mapping is strong inference from the pipe indices; confirm it with
`lsusb -v` on alt 2. Both are **bulk** writes via FUN_0002039c → FUN_000383b4: URB function 9
(BULK_OR_INTERRUPT_TRANSFER), flags = 2 (OUT, short OK), one URB per frame or audio buffer. There are no
isochronous packets.

### Video, one bulk transfer per frame (FUN_00037ac4, render video vtable 0x449d0 +0x140)

```
offset 0      u16 LE 0x00FF        bytes ff 00
offset 2      u16 LE frame counter  (stream +0x3a80, incremented per completed frame)
offset 4      image, YUY2 (Y0 U Y1 V), 2 bytes/px, FIELD-SEQUENTIAL:
                field A = all lines of one parity, then field B = the other parity
                Field1First (AMINTERLACE bit 2) set   -> even lines (0,2,4..) first
                Field1First clear                      -> odd lines (1,3,5..) first
                (block reg0 bit 5 tells the FPGA which order: see section 4)
                height <= 288: the single field is sent twice (A = B)
offset 4+img  u32 LE 0x55AA55AA     bytes aa 55 aa 55
```

- Length = biSizeImage + 8. 720x576 PAL: 829,448 bytes. 720x480 NTSC: 691,208 bytes.
- Accepted formats (FUN_0001d0e8): VIDEOINFOHEADER2, YUY2 (FourCC 0x32595559), 16 bpp; width ∈ {352, 360,
  480, 704, 720}, height ∈ {240, 288, 480, 576}; AvgTimePerFrame within ±0.01% of 400000 (PAL) or 333667
  (NTSC), 100 ns units. Whether the frame rate must match the current standard is gated by the `UseNativeMode`
  registry value.
- Lines are not padded; stride = width × 2.
- Optional overscan blanking (FUN_00036ac4, registry `OverrideBlankingAreaRenderVideo`): paints 8 lines at top
  and bottom and 16 px at left and right (8 px when width ≤ 360) with 0x80108010 (black YUY2). It is off by
  default.
- 4:1:1 packing (12 bytes per 8 px) is for PID 0x20b only. Ignore it on 0212.
- Repeat frame (FUN_00037970, +0x148): same header and trailer, one field copied into both halves. Used for
  underruns (section 4).

### Audio (FUN_000350b8 submit, FUN_00035688 copy, FUN_000353a4 completion)

- **Raw PCM, no header, no trailer.** The submit sends the stream-header data buffer as is
  (data pointer +0x28, DataUsed +0x24) on pipe 3. FUN_00035688 copies the user's buffer (memcpy) into an
  internal buffer, and that buffer is what goes out.
- Format check FUN_0001dbd8 for 0212/0224: WAVE_FORMAT_PCM (or EXTENSIBLE), **2 channels, 16 bit**,
  rate ∈ {32000, 44100, 48000}. Default 48000 (registry `MARVIN_AC97_AUDIO`). Byte order is the usual
  little-endian L,R interleave (GUESS: confirm by ear; swapped bytes would sound like loud noise).
- Buffer duration = DataUsed × 10^7 / byte rate (stream +0x3f88; GUESS: nAvgBytesPerSec). Buffers are
  whatever size the app hands down. `AllocatedBuffersForRenderAudio` defaults to 16 and the pool is 960,000
  bytes; there is no fixed packet size.
- Gap fill: if a buffer's timestamp is more than 100 ticks (10 µs) after the previous one's end, FUN_00035688
  returns 0x4000000f and FUN_000357b4 inserts a zero-filled (silence) buffer of the gap length, rounded up to
  4 bytes and capped at the buffer size. So **audio sync is kept by inserting silence on the host**. The
  device never sees timestamps.
- Audio set format (FUN_00034b3c): block +0x88(stream 3, NULL, wfx, packet length = **0**); stack arg checked
  in asm at 0x34bae. Then +0x118 = FUN_0001dd24(3, wfx), which puts the AC'97 in mode 2 and sets the rate
  (section 6). For capture, block regs 6/7 hold the packet length; for render, 0 is passed.

## 4. FPGA block (I2C 0xF0) in the Render design

The block object has a shadow at +0x2d8 + reg×4. Methods: write(reg, val) is +0xa0, read is +0xa8, and
RMW(reg, mask, val) = (shadow & ~mask) | val is +0xb0. All accesses are I2C writes and reads to 0xf0 over
the config channel (`01 f0 ...` / `02 f0 ...`).

### reg 0: format (FUN_0001aec4, render branch, when the flags have 0xc0000)

| bits | meaning (render) |
|---|---|
| width code | 720 → 0x00, 360 → 0x02, 480 → 0x04, 704 → 0x80, 352 → 0x82 |
| 0x20 | set when Field1First is clear (odd lines first in the buffer) |
| 0x08 | set when height ≤ 288 (single field repeated) |
| 0x40 | 525-line standard (NTSC / PAL-M / PAL-60) |

Height ≤ 288 therefore gives 0x28 (Field1First clear) or 0x08 (set). Height > 288 gives 0x20 or 0x00.
Examples: 720x576 PAL with Field1First clear = **0x20**; 720x480 NTSC with Field1First clear = **0x60**.
(Capture uses 0x10/0x08/0x18 in the same register; do not mix them up.)

Before writing reg 0, FUN_0001c188 (+0x98) pulses **reg1 bit 4**. It writes reg1 | 0x10 and then clears the
bit in the shadow, so the next reg1 write drops it. GUESS: a format or FIFO reset.

### reg 1: control

| bit | name (inferred) | set by | cleared by |
|---|---|---|---|
| 0 (0x01) | RUN | FUN_0001bf7c, once every prepared render stream has started | FUN_0001bfbc, when both are stopped |
| 1 (0x02) | video render enable | prepare (FUN_0001b854) and start (FUN_0001b910) | stop (FUN_0001bcc4) |
| 2 (0x04) | audio render enable | same, for audio | same |
| 3 (0x08) | timestamp/counter reset pulse (GUESS) | FUN_0001c0e0 at render run | auto (shadow cleared) |
| 4 (0x10) | format-change pulse | FUN_0001c188 | auto |
| 5 (0x20) | AC'97 link enable (GUESS: releases the AC'97 reset) | AC'97 init | - |
| 7 (0x80) | busy (read) | - | polled after RUN is cleared: up to 100 × 1 ms until 0 |

Run-time sequence (FUN_0001c0e0): pulse reg1 bit 3. Then loop: sleep 15 ms and read the device time
(block +0xe0 → transport +0x38, config command `09`). Stop when the time is below 400,001 ticks. Re-pulse
after 4 tries; give up after 10. The device clock therefore counts from 0 after the pulse. GUESS: the
units are 100 ns, given the 400,000 = one PAL frame threshold. Experiment: log `09` replies across the pulse.

### reg 2-5: AC'97 bridge (section 6). reg 5 bit 7 is set after the audio format is set (audio enable, GUESS).

### reg 6/7: packet length; capture only, 0 for render.

### Order of operations at render start (both pins)

1. acquire (bitstream, alt 2, AC'97 init);
2. set format: reg1 pulse 0x10, reg0, audio format (AC'97 mode 2, rate), reg5 |= 0x80;
3. SetStandard for stream 2 (section 5);
4. prepare: reg1 |= 2 / |= 4. Prepare also calls decoder +0x58(0) and encoder +0x58(0);
5. queue frames. Device start (+0x60) is deferred until at least 1 transfer is in flight and at least 2 are
   queued (FUN_00036d00). Then reg1 bit 1/2 and, once both streams have started, RUN (bit 0);
6. reg1 bit 3 pulse and wait for the time to restart (FUN_0001c0e0).

Stop: clear bit 1/2. When both are clear, clear RUN and poll bit 7. Then SetStandard for stream 0 restores
the capture/loop-through state of the encoder (FUN_00036080 → +0x110 with stream 0).

## 5. Flow control, pacing, underrun

- **There is no device-side flow control visible to the host beyond bulk NAKs.** Pacing is by the bulk pipe:
  the FPGA accepts one frame per frame period, so a write blocks (NAKs) until it has room. GUESS:
  confirm by timing URB completions; they should land at 40 ms / 33.37 ms intervals once full.
- Video render ctor FUN_000358ec reads these registry values (defaults in brackets):
  `MaxPendingRenderVideo` [2], `AllocatedBuffersForRenderVideo` [8], `UseSmartStart` [1],
  `OverrideBlankingAreaRenderVideo` [0], `TimerMethodRender` [4, max 4]. It also allocates 2 internal fill
  buffers (queue +0x75b).
- URBs in flight (submit loop FUN_00036e90): **1** during smart start and for the first 0x15 (21) frames,
  then **2** (MaxPendingRenderVideo).
- Prebuffering: start is held until at least 1 URB is in flight and at least 2 frames are queued. The
  `MinBuffers*TillStart` names belong to capture only.
- Underrun (completion FUN_000373d8): when running, fewer than 2 URBs are in flight and no user frame is
  queued, the driver builds a **repeat of the last frame** (one field doubled, FUN_00037970) into a fill
  buffer and sends it. The FPGA is never starved and the output keeps showing the last picture. An open
  driver should do the same.
- Timing (TimerMethodRender 4): compares KeQueryInterruptTime with the frame period (400000 / 333667 × 100 ns)
  to drop late frames or count skipped ones. Audio completion (FUN_000353a4) does the same bookkeeping on
  the buffer duration. A/V sync is host-side only: both pipes start under the same RUN bit and the clock is
  reset by the reg1 bit 3 pulse.

## 6. Encoder: ADV7174/ADV7179 at I2C 0x54

Object: outer vtable 0x434f0, inner at +0xa0 with vtable 0x43560. write(reg, val) is FUN_00028294 and RMW
is FUN_0002833c (shadow at +0x110). Register numbers follow `adv717x-reference.md`.

### Init at device start (FUN_000277a8)
1. Reset: `03 54`, `04 54`, then 50 ms.
2. SetStandard(saved standard from registry `MARVIN_VIDEOENCODER`, genlock flag 0).
3. Output mode 3 (outer +0x20(3), FUN_00027f84).

### Output mode (FUN_00027f84); the 700-USB uses mode 3
| reg | mask → value (modes 3/4) | effect |
|---|---|---|
| MR0 0x00 | 0xfc → 0x00 | default luma filter, standard bits kept |
| MR1 0x01 | 0x01 → 0 | |
| MR2 0x02 | 0x20 → 0 | |
| MR3 0x03 | 0x18 → 0x08 | DAC A = Y, B = CVBS, C = C: **S-video and composite at the same time** |
| MR4 0x04 | 0x07 → 0 | not RGB / YPbPr |

There is no composite/S-video switch: both outputs are driven at once. (Modes 0/1 give MR4 low bits = 3
(YPbPr) with MR0 0x70. Mode 2 gives 5 (RGB + sync). Not used on the 700-USB.)

### SetStandard (FUN_00027964, inner +0x90 (std, genlock flag))
| reg | NTSC-M | NTSC-J | PAL B/D/G/H/I | PAL-M | PAL-N |
|---|---|---|---|---|---|
| MR0 bits 1:0 | 0 | 0 | 1 | 2 | 1 |
| MR1 | 0x68 (DACs off) | 0x68 | 0x68 | 0x68 | 0x68 |
| MR2 | 0x06 | 0x06 | 0x06 | 0x06 | 0x06 |
| MR3 | 0x08 | 0x08 | 0x08 | 0x08 | 0x08 |
| MR4 bit 4 (pedestal) | 1 | 0 | 0 | 0 | 1 |
| TR0 | 0x08 | 0x08 | 0x08 | 0x08 | 0x08 |
| TR1 | 0x00 | 0x00 | 0x00 | 0x00 | 0x00 |

- TR0 = 0x08: subordinate mode 0 (timing comes from the FPGA's 656 stream), BLANK input disabled. The
  render start clears bit 3 and prepare sets it again, so **TR0 ends at 0x08** (section 9).
- Unknown standards map to PAL-G. Afterwards it calls genlock(flag == 0 ? 1 : 0).
- MR1 = 0x68 sets MR14 to 0, against the datasheet's "must be 1". It is harmless while the DACs are off, and
  the DAC-on write below restores 0x10.

### Genlock (FUN_00027c8c) and subcarrier (FUN_00027d2c)
- With genlock on, MR2 mask 6 = 6 (RTC genlock) and FSC is written 0. With genlock off, MR2 bits 2:1 = 0 and
  FSC is written per standard.
- FSC write order (checked in asm): reg 0x09 = constant bits 31:24, 0x0a = 23:16, 0x0b = 15:8, 0x0c = 7:0.
  The constants are stored byte-swapped, so the datasheet value (FSC0 = LSB at 0x09) comes out right:

| standard | bytes to 0x09, 0x0a, 0x0b, 0x0c | effective FSC |
|---|---|---|
| NTSC-M, NTSC-J | 16 7c f0 21 | 0x21F07C16 (datasheet recommends 0x1E for the low byte) |
| NTSC-4.43 | c6 8a 09 2a | 0x2A098AC6 |
| PAL B/D/G/H/I, PAL-60, SECAM ids | cb 8a 09 2a | 0x2A098ACB |
| PAL-M | a3 ef e6 21 | 0x21E6EFA3 |
| PAL-N | 46 94 f6 21 | 0x21F69446 |

### Render-time SetStandard (device FUN_0001d2a8 with stream 2, asm 0x1d416-0x1d5b7)
1. Decoder (SAA711x) SetStandard(std, 1).
2. Encoder SetStandard(std, 1): genlock off, so FSC is free-running from the table.
3. block+0x140 object: +0x20(2), +0x18(2, 1). **For 0212 this pointer is always NULL and the calls are
   skipped** (section 9). Original note:
   FPGA's video path selector. Experiment: none needed if it turns out to be a host object; check whether it
   issues I2C writes by tracing the config channel.
4. Encoder colour bars off (inner +0x48(0): MR1 bit 7 = 0).
5. Encoder inner +0x58(x): TR0 bit 3 = 1 if x == 0, else 0. x is the 6th argument of SetStandard: 1 at render
   start (BLANK input enabled), 0 at stop.
6. Encoder DACs on (inner +0x40(1): MR1 = 0x10, all DACs on, MR14 = 1).
7. Encoder genlock off (inner +0x50(0)).
8. Encoder WSS (outer +0x30, FUN_00028120): reg 0x16 bit 7 (WSS enable), PAL only. Data comes from the
   SetStandard argument.
9. Decoder +0x88(0): SAA RMW(0x08, 0x04, 0x04) (HPLL open, so the decoder free-runs), and RMW(0x3a, 0x08,
   0x08) except on 0x211.
10. Decoder +0x40(0x28): input table at 0x47b18 = {2, 0xc8}, then RMW(0x09, 0x80, 0). GUESS: selects a
    "no input" mode so the decoder does not fight for the bus.

A minimal open-driver sequence for 0212 PAL composite + S-video:

```
reset 03 54 / 04 54, wait 50 ms
00 = 0x01  01 = 0x68  02 = 0x00  03 = 0x08  04 = 0x00  07 = 0x00 (BLANK enabled) 08 = 0x00
09..0c = cb 8a 09 2a
01 = 0x10 (DACs on)
NTSC: 00 = 0x00, 04 = 0x10, 09..0c = 16 7c f0 21 (or 1e 7c f0 21)
```

- Test pattern: MR1 bit 7 (colour bars), inner +0x48. The renderer's "Testpicture" property drives it.
- Sleep / mute: DACs off with MR1 = 0x68 (inner +0x40(0)). The renderer's "Mute output" property.
- Macrovision: no writes to 0x1a-0x2f were found in the 0x54 encoder object. FUN_000283a0 (vtable
  0x43760) holds a large 0x00-0x45 register table, but it belongs to a different chip object, not the
  ADV717x. **Treat Macrovision as unused.**
- CGMS / closed captions: no writes to 0x17-0x18 or the CC registers were found. Only the WSS enable bit.

### Loop-through (capture, not render)
Device SetStandard with stream 0 and an encoder present uses mode +0x16c (property 0x65, "Loopthrough"):
- 1/2: colour bars;
- 3: DACs off;
- default: genlock to the decoder (MR2 = 6, FSC 0) with the DACs on.
So the analog input appears on the outputs during capture. This is cheap: no USB data is involved, the
Capture FPGA design feeds the encoder directly (GUESS: confirm with a monitor on the output during analog
capture).

## 7. AC'97 output (object vtable 0x43df0 / 0x43e70)

- **Codec register write** FUN_0002f0a4: block reg 2 = register index ≤ 0x7f, reg 3 = data bits 7:0,
  reg 4 = data bits 15:8 (checked in asm at 0x2f0e0). Then reg 5 |= 0x03 (RMW mask 0, value 3) starts the
  access, and the code polls reg 5 bit 1 until it clears.
- **Init** FUN_0002e5dc (only in alt 2/3):
  1. reg1 |= 0x20, sleep 10 ms, then poll reg5 up to 5 times. **The codec is ready when bit 2 is CLEAR**
     (asm 0x2e7a5-0x2e7dd: the init aborts if bit 2 is still set). reg5 = 0x81 means ready;
  2. AC'97 reg 0x00 must read **0x6a90**;
  3. writes: 0x04 = 0x8000, 0x06 = 0x8000, 0x0a = 0x8000, 0x1a = 0x0505, 0x1c = 0, **0x18 = 0x8000 (PCM out
     muted)**, 0x2a = 1 (VRA on);
  4. line-in 0x10 from `CaptureAudioLevelL/R`; master 0x02 from `OutputAudioLevelL/R`;
  5. mode 1;
  6. rate: 0x2c and 0x32 = rate (default 48000).
- **Mode** FUN_0002e964:
  - 1 (capture): line-in unmuted, reg 0x20 = 0;
  - **2 (playback)**: line-in muted (0x10 bit 15), reg 0x20 = 0x8000;
  - 3: line-in unmuted, 0x20 = 0x8000.
- **Open question:** no write that unmutes PCM-out 0x18 was found in the AC'97 path. Maybe it happens through
  a volume property (`OutputAudioLevel*` writes 0x02 master only), or the codec's PCM path is not needed
  because the FPGA feeds the codec another way. Experiment: if playback is silent, write 0x18 = 0x0808
  (0 dB, unmuted) and check 0x02 is not muted.
- 44.1 kHz uses "SampleCorrection" (FUN_0002ed64) on the host. 48 kHz needs nothing.

## 8. Experiments that would settle the GUESSes

1. `lsusb -v` on alt 2 after loading the Render blob: confirm EP 0x02 and EP 0x06 are bulk OUT, and their
   max packet size.
2. Load Render, program the encoder as above, set reg0 = 0x20, reg1 = 0x03 (RUN + video). Send a frame in
   the section 3 format: the picture should appear on composite and S-video. Then send nothing: the last
   frame should stay up only if the host repeats it. Watch what the FPGA does on starvation.
3. Time URB completions to confirm bulk-NAK pacing; read `09` across the reg1 bit 3 pulse.
4. Audio: reg1 |= 0x04 plus reg5 |= 0x80, 48 kHz stereo PCM on EP 0x06. Try AC'97 0x18 = 0x0808 if silent.
5. Field order: send a frame with distinct even and odd lines and toggle reg0 bit 5.

## 9. Render bring-up, complete transfer list

Added after the first hardware test. That test loaded the Render design (`06` → 01), and alt 2 showed
EP 0x01/0x81/0x02/0x06 as bulk 512. The encoder, decoder and block all answered. Yet EP 0x02 accepted 0 bytes
of an 829,448-byte frame. Everything below was traced in `~/marvin-re/out/avs.c` and checked in `avs.asm`.

### 9.1 Objects (0212)

| device field | object | vtable (outer / inner) | notes |
|---|---|---|---|
| +0xd0 | USB object (pipes, URBs) | - | FUN_0002021c selects alts, FUN_000383b4 builds bulk URBs |
| +0xd8 | config channel ("transport") | 0x421a0 / 0x42240 | +0x30 = op on EP 0x01 → reply on EP 0x81 (FUN_0002c5e0, 3 read retries) |
| +0xe0 | FPGA block (I2C 0xf0) | 0x42360 / 0x42f20 | block+0xd0 = transport, block+0xd8 = USB, block+0xe0 = I2C helper (dev+0x100) |
| +0xe8 | SAA711x decoder (0x4a) | 0x44ca0 / 0x44d50 | RMW = FUN_0003a81c |
| +0xf0 | ADV7174/7179 (0x54) | 0x434f0 / 0x43560 | |
| +0xf8 | AC'97 | 0x43df0 / 0x43e70 | |
| +0x100 | I2C helper | 0x42c70 | +0x18 write = `01 a n sub data`, +0x20 read = `02 a n …` |

**block+0x140 is NULL on 0212.** The block constructor FUN_0001c2ac zeroes it, and no code in the driver
stores to +0x140 of the 0x42360 class. The other stores to an offset 0x140 are in the AC'97 object
(block pointer), FUN_0001e008 (capability type 3) and FUN_00023394 (type 2). SetStandard tests it
(`test rcx,rcx; je` at 0x1d49e) and skips both calls. The same NULL test guards FUN_0001dd24. **It is not
the missing step.**

### 9.2 Config-channel ops used anywhere near render

| op | function | meaning | in render? |
|---|---|---|---|
| `03 a` / `04 a` | transport +0x40 / +0x48 | chip reset assert / release | `03 f0 / 04 f0` in block +0x90; `03 54 / 04 54` at encoder init |
| `05 00` → `05 01` | loader | loader ready | yes (load) |
| `06 00` → `06 xx` | loader | design running | yes (load), no further command after it |
| `07 00` | transport start | at device start | no |
| `08 00` | transport +0x60 (FUN_0002c92c) | stream (re)arm | **never on the render path** (see below) |
| `09 00` | transport +0x38 (FUN_0002c98c) | device time | yes, at run |
| `0c x` | transport +0x28 | power (0212/0213/0223/0224); waits 1 s if reply[1] ≠ 0 | device start (`0c 01`) and device stop (`0c 00`) only |
| `0f x` | transport +0x50 | PID 0x211 only | no |
| `80 …` / `81 …` | transport +0x68..+0x90 | EEPROM/OHCI | no |

`08 00` callers: capture start (block +0x50, FUN_0001b218, sent right before RUN); FUN_0001bfbc, only when
called with flag 1, and every render stop passes 0 (asm 0x1bd73 etc.); FUN_0003d0a8, the abort handler of
the capture video and capture audio classes (vtables 0x44550/0x44240 +0x138). The render video class has a
stub there (0x449d0 +0x138 = 0x344f4). **The vendor never sends `08 00` while rendering.**

### 9.3 `09` reply

The request is `09 00`, with a 13-byte reply buffer. Reply layout:

| bytes | content |
|---|---|
| 0 | `09` (echo) |
| 1..8 | u64 little-endian time in µs. The driver multiplies it by 10 and works in 100 ns units. |
| 9..12 | optional u32 LE (frame count, GUESS); stays 0 when the reply is 9 bytes, as observed |

At run (FUN_0001c0e0) the driver pulses reg1 bit 3 and then loops: sleep 15 ms, read `09`. It returns once
time×10 < 400,001, that is raw µs < 40,000.1. It re-pulses from the 5th try and gives up after 10. Either
way it carries on.

Note for `pinnacle_render.c` `dbg_state()`: it parses the time from `rep[2..9]` and requires `rn >= 10`, so
a 9-byte reply always prints 0. The time is in `rep[1..8]`.

### 9.4 USB transfers in order, render video pin (audio pin interleaves the same block calls)

KS pin create and open (FUN_00035d50):

1. Host only: decoder +0x60/+0x68 (current standard and input).
2. Block +0x30 acquire (FUN_0001a948 → FUN_0002c280 → FUN_0002021c):
   1. `SELECT_CONFIGURATION` with alt 0. FUN_0002021c always uses USBD_CreateConfigurationRequestEx, so
      Windows sends **SET_CONFIGURATION(1)** (plus SET_INTERFACE when alt ≠ 0). It is skipped when that
      alt is already current.
   2. `05 00` (reply `05 01`).
   3. Bulk OUT of the 78,422-byte Render image on alt 0 pipe index 2, as a single URB (FUN_000207ec,
      flags SHORT_TRANSFER_OK).
   4. Sleep 10 ms.
   5. `06 00` (reply ≠ 0 means up). Nothing else follows: no second command, no "fast" path, no different
      alt during the upload.
   6. SELECT_CONFIGURATION with alt 2: on the wire **SET_CONFIGURATION(1), then SET_INTERFACE(0, 2)**.
3. Block +0x110 SetStandard(stream 2, std, wss, …, flag = 1) (asm 0x1d416-0x1d5b7):
   1. Decoder SetStandard(std, 1): SAA standard registers.
   2. Encoder SetStandard(std, 1): MR0 bits 1:0, MR1 = 0x68, MR2 = 0x06, MR3 = 0x08, MR4 bit 4, TR0 = 0x08,
      TR1 = 0x00, then genlock(0): MR2 bits 2:1 = 0 and FSC 0x09..0x0c.
   3. Block+0x140 is NULL, so this step is skipped.
   4. Encoder MR1 bit 7 = 0 (bars off).
   5. Encoder TR0 bit 3 = 0 (flag 1), giving TR0 = 0x00.
   6. Encoder MR1 = 0x10 (DACs on).
   7. Genlock off again (FSC rewritten).
   8. WSS: reg 0x16 bit 7 (PAL).
   9. Decoder RMW(0x08, 0x04, 0x04) (HPLL open), then RMW(0x3a, 0x08, 0x08).
   10. Decoder reg 0x02 = 0xc8, then RMW(0x09, 0x80, 0).
4. Block +0x90 (FUN_0001c060): **`03 f0`, `04 f0`**, then the shadow is zeroed and the driver waits 50 ms.
   This comes AFTER SetStandard.

Set format (FUN_00036400 → block +0x88):

5. reg1 = shadow | 0x10 (= **0x10**); the shadow bit is then dropped. Then reg0 = format (PAL 720x576
   Field1First clear = 0x20).

KSSTATE pause, prepare (FUN_0003e7cc → block +0x70 = FUN_0001b854, video):

6. **Decoder RMW(0x11, 0x08, 0)**: SAA reg 0x11 bit 3 (OEYC) = 0. The decoder's pixel bus is
   tri-stated. It is skipped if the decoder's cached state (inner +0x48) is already 0.
7. reg1 |= 0x02, giving **0x02**.
8. **Encoder TR0 bit 3 = 1, giving TR0 = 0x08** (BLANK input disabled). It is skipped if it is cached as
   already 0.

For audio, prepare is reg1 |= 0x04 only.

KSSTATE run (FUN_00036d00):

9. reg1 = shadow | 0x08 (= **0x0a**, while RUN is still 0); the shadow bit is dropped. Then the driver loops
   on `09` as in 9.3.
10. If at least 1 URB is in flight and at least 2 frames are queued, it calls block +0x60 now. Otherwise it
    sets a flag, and the submit loop (FUN_00036e90 / FUN_000350b8) calls block +0x60 right after
    submitting. **So the first video URB is already pending when RUN is set.**
11. Block +0x60 (FUN_0001b910): reg1 |= 0x02 for each prepared stream (and |= 0x04 for audio), then
    reg1 |= 0x01 once every prepared stream has started: **0x03**, or **0x07** with audio. When both
    pins are prepared, RUN waits for the second start.

Video URBs:

12. One bulk OUT per frame on alt 2 pipe index 2 (EP 0x02). URB function 9, TransferFlags =
    **USBD_SHORT_TRANSFER_OK (2)**; direction comes from the endpoint address. There is no ZLP flag and no
    splitting: **one URB of biSizeImage + 8 bytes** (829,448 = 1620 × 512 + 8, so the last packet is 8
    bytes; NTSC 691,208 = 1350 × 512 + 8). One URB is in flight for the first 21 frames, then 2.

Things that do NOT happen on the render path:

- No EP0 vendor or class request. The only EP0 traffic is the standard SET_CONFIGURATION / SET_INTERFACE
  from SELECT_CONFIGURATION, and RESET_PIPE (URB 0x1e) / ABORT_PIPE (URB 2) on stop or flush. RESET_PIPE
  goes out only when the `FlushResetPipe` registry value is set.
- No `08 00`, `0c`, `0f` or `07`.
- **No reg1 bit 5 (0x20).** The only writer of 0x20 to reg1 in the whole driver is the AC'97 init
  (asm 0x2e744). That init's only caller is the device start (FUN_0001a068 → AC'97 inner start → +0x50),
  which runs in alt 0, where the init returns at once. So in practice the vendor never sets reg1 bit 5
  and never runs the codec init while rendering. The AC'97 register writes are also no-ops while the object's
  +0x14 "started" flag is 0 (asm 0x2f0bc). What does reach the codec in render is the mode-2 writes and
  the rate (FUN_0001dd24), if the object is started. GUESS: the codec simply runs on its power-up defaults.

### 9.5 Differences between the hardware test and the vendor

In likely order of importance for "EP 0x02 takes nothing":

1. **`08 00` was sent after the block reset.** The vendor never sends it in render; in capture it arms
   streaming. It may switch the FX2/FPGA into capture streaming. Drop it.
2. **reg1 bit 5 was set (0x20, later reading back 0x27).** The vendor never writes it in the Render design.
   Its meaning there is unknown. Keep reg1 at the vendor values 0x10 pulse → 0x02 → 0x0a pulse → 0x02 →
   0x03 (0x07 with audio).
3. **Order.** The vendor sequence is: block reset after the encoder and decoder are programmed, then format,
   prepare (reg1 = 0x02), the time pulse (0x0a) **before** RUN, then the first URB submitted, then RUN.
   The test pulsed bit 3 after RUN.
4. **SAA reg 0x11 bit 3 (OEYC) left on.** `pinnacle_analog_decoder_freerun()` ends with 0x11 = 0x0c via
   the picture settings; the vendor clears bit 3 in prepare. GUESS: the decoder's pixel bus is shared with
   the encoder input (loop-through works with no USB data). With the decoder driving it, the encoder shows
   the decoder, not the FPGA. Write 0x11 = 0x04 (or 0x05 with forced colour).
5. **TR0.** The vendor ends at 0x08 (BLANK input disabled); `pinnacle_adv717x_regs()` writes 0x00 and also
   toggles TR07. The vendor never toggles TR07.
6. **SET_CONFIGURATION.** Windows sends SET_CONFIGURATION(1) before every SET_INTERFACE. The open driver
   sends only SET_INTERFACE. Some FX2 firmwares arm OUT endpoints (OUTPKTEND skip) only in the
   set-configuration handler. The embedded MovieBox Deluxe image at VA 0x49720 does arm EP2/EP6 with
   OUTPKTEND 0x82/0x86 in its endpoint set-up blocks (image offsets 0x09bd, 0x0bbb), but the 700-USB runs
   its own EEPROM firmware, which could not be checked. Lower confidence: EP 0x02 OUT already works in the
   OHCI design after a plain SET_INTERFACE(1).
7. Not a cause, but wrong in the first version of this doc: AC'97 "ready" is reg5 bit 2 **clear** (0x81 is
   fine), and the `09` time is in reply bytes 1..8.

Experiments, in this order:

1. Repeat with 1, 2 and 4 removed, 3 reordered and TR0 = 0x08.
2. Submit a single 512-byte bulk OUT on EP 0x02 before and after RUN.
   - If even that NAKs, the FX2 endpoint is not armed. Then try SET_CONFIGURATION(1) + SET_INTERFACE(2):
     on Linux this needs `libusb_set_configuration` with the interface released; on Windows try a raw
     control transfer 00 09 0001.
   - If small writes go through but large ones stall, the FPGA does not drain. Check `09` advancing and the
     decoder LLC.
3. Read `09` (bytes 1..8) before and after the reg1 0x0a pulse. It should drop below 40,000 µs and then
   advance by about 40,000 per frame once RUN is set.
