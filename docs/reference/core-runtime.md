# Core runtime: our firmware and images in the app

How the core (`src/core`, `src/engine`) runs a unit with our own FX2 firmware and our own FPGA images.
There is no vendor fallback: the vendor firmware only boots from the EEPROM at power-up and is replaced at
the first open. The images themselves: [fpga-images.md](fpga-images.md); the firmware:
[fx2-firmware.md](fx2-firmware.md); the USB records: [stream-format.md](stream-format.md). Open items:
[../handoff/open-items.md](../handoff/open-items.md).

## Open path

`marvin_hw_bringup_open` (`src/core/marvin_hw_bringup.{c,h}`) makes our FX2 firmware answer on EP1:

| Unit state at the open | What happens |
|---|---|
| Our firmware runs, and its INFO block carries this build's image id | nothing loaded |
| Our firmware runs, another build (or the minimal build) | ours loaded over it (`reload`, GUID from its INFO block); a build for the other board is refused |
| 500 / 510 / 700 / 710, vendor firmware from the boot EEPROM | GUID read with the vendor firmware (`80 03 08`), our **full** firmware RAM-loaded (`marvin_hw_fx2fw_takeover`, descriptors compared, PID / power patched), **no re-enumeration**: the handle stays valid |
| MovieBox Deluxe (boots blank) | our Deluxe firmware RAM-loaded, the unit re-enumerates and is followed on its USB port path (`marvin_hw_fx2ram_wait_back_dev`); from a file descriptor (`fd:N`, Android) refused with `MARVIN_HW_ERR_FD_REENUMERATE` |

Then every open raises PA3 (`marvin_hw_fx2fw_open`: the FPGA's I2C block held, our images' outputs
cleared), sets the model's I2C speed and reads it back, then reads the GUID (INFO block, or the Deluxe's
ID EEPROM). **No GUID: the open is refused** (`ERR_NOT_READY`, the message names the EEPROM and says
replug). Without it the FireWire side would publish one fallback GUID shared by every such unit. The
Deluxe has no fallback either (not the constant FX2 RAM 0x78 GUID, not a GUID left in an INFO block;
`marvin_hw_deluxe_guid_from_ee`). A blank Deluxe (no firmware yet) therefore lists without a serial
until our firmware runs. The boot EEPROM is never written: no write path exists.

**Listing is passive.** A device listing or serial lookup (`--list-devices`, the GUIs' device table) opens a
unit only to identify it: no SET_CONFIGURATION to a configured unit (Linux usbfs and WinUSB send it on the
wire even for the same value), only PROBE + INFO, GUIDs from a shared cache (`marvin_hw_device.c`). Why: our
firmware answers every SET_CONFIGURATION by raising PA3, the running image's interlock, so a listing from
another process stopped a 700 that was playing bars (round 13 on Linux: the capture box saw "no signal").
Re-checked: 700 playing, 3 listings and a serial lookup, the 500 still locked, 249 / 249 slots good.

**Image id.** The takeover stamps the first 8 bytes of SHA-256 over the image's used bytes (INFO block
excluded) into INFO bytes 24-31 (`marvin_hw_fx2fw_image_id`; MarvinFpgaTool `fw-load` too). The firmware
never reads INFO bytes 18-31 and returns all 32 as loaded, so the stamp needs no firmware support.

Verified on hardware: takeover without re-enumeration on the 500, 510 and 700 (macOS and Linux) and the
510 (Windows, WinUSB binding kept); "already runs" on later opens. Not yet run through the app: Android
(USB permission kept across the takeover), the Deluxe's RAM load + re-enumeration, the 710.

## I2C bus speed

400 kHz on every model, the Deluxe too (`marvin_hw_bringup_i2c_khz`). The Deluxe's ID EEPROM is an ST
M24C01-W (400 kHz at 2.5-5.5 V); measured on the Deluxe: VCC 3.3 V, 2.7 kOhm pull-ups (tR 300 ns only at
~131 pF; the bus is ~50-70 pF, a guess). The speed is set with I2C_SPEED and read back before any I2C
transfer of the open; a mismatch refuses the open. **Fallback** if a Deluxe misbehaves at 400 kHz:
settings `[USB] deluxe_i2c_khz=100` (100 or 400; read by `marvin_session_bringup_init` for capture and
analog playout; other models ignore it; log `bringup: I2C 100 kHz (..., settings override)`). No GUI
control. Measured: 400 kHz on the Deluxe, 0 errors in 1500 loops, ID EEPROM unchanged
(dumped before and after every run).

Settings `[Analog] loop_through=0` turns off the loop-through of an analog capture to the video outputs
(on by default on units with an encoder; `marvin_settings_loop_through`, read when the analog source opens;
[fpga-acap.md](fpga-acap.md#host-capture-sequence)). No GUI control.

## Image per mode

`marvin_hw_bringup_load` loads the mode's image (table below):

- **Where:** by file name in `marvin_set_firmware_dir()`, settings `Paths/firmware_dir`, `firmware/` next to
  the core library, `firmware/` next to the executable, then (development builds, CMake option
  `MARVIN_IMAGES_FROM_SOURCE`, default ON; packages build with it OFF: `build.sh --no-source-images` /
  `build.ps1 -NoSourceImages`, Android always OFF) the source tree at the manifest path.
- **Which bytes:** exactly the manifest's bytes for that name (`marvin_image_verify`, else refused with the
  reason). The FPGA cannot report the bitstream's hash, so the file is checked before every load.
- **How:** alt 0 is selected first (the firmware refuses FPGA_BEGIN outside alt 0: "loading the FPGA image
  araw failed: STATE" was a switch with the capture alt still selected). No power cycle. Then
  `marvin_hw_fx2fw_load_image` with the manifest's policy (power on, PRST# held, IFCLK switched while
  nCONFIG is low, PRST# released only for the FireWire images at 30 MHz), registers 00-03 read back (magic
  `4D`, design id). After dv / dvout: the [GUID check](#guid-check-after-a-firewire-image).
- **Keep or reload:** `marvin_hw_bringup_ensure` (engine: `session_load_mode`, `marvin_session_load_image`)
  reads registers 00-03 at every mode start and keeps the image only when this bringup loaded it and they
  still read as after that load (magic, design id, format, HDL revision). Anything else is reloaded, with
  an INFO line naming what was found and what is loaded. A switch acap <-> araw takes ~0.9 s.
- **Identity errors** name both images: "the FPGA image aplay was loaded, but its identity check failed:
  the running image is dvout (design 5); this needs aplay (design 3)". The stream starts (`marvin_dvlink`,
  `marvin_asrc_anacap`, `marvin_aplayout`, `marvin_dvout`) check 00-01 again with the same text
  (`marvin_image_running_check`).

## Mode and image table

`src/core/marvin_hw_mode.c` (`marvin_hw_mode_row_t`): one image per mode, the same on every model (one FPGA
pinout on all boards; a model column comes the day a model needs another image).

| Mode | Image (design id) | IFCLK | Models | Phones | GUID check | Streaming alt | Used by |
|---|---|---|---|---|---|---|---|
| DV (DV/HDV capture) | `dv` (1) | 30 MHz, PRST# released | all | yes | yes | 3 | capture session (`marvin_dvlink`) |
| DVOUT (DV playout, virtual deck) | `dvout` (5) | 30 MHz, PRST# released | all | yes | yes | 2 | `marvin_dvplay_*`, MarvinPlayoutDV ([playout.md](playout.md)); no GUI panel |
| ACAP (analog capture) | `acap` (2) | 48 MHz | all | yes | no | 3 | capture session (default on every platform) |
| ARAW (raw samples + coder) | `araw` (4) | 48 MHz | all | **no** | no | 3 | capture session, "Software" decoder choice (desktop) |
| APLAY (analog playout) | `aplay` (3) | 48 MHz | 700, 710, Deluxe (`analog_out`) | yes | no | 2 | `marvin_playout_*`, `MarvinPlayoutAnalog`; no GUI panel |

- **aplay needs the ADV717x encoder** (I2C 0x54): the 500 / 510 are refused ("no analog outputs"). The
  Deluxe has it and ran aplay on hardware.
- **Phones: acap only.** araw is not offered on `MARVIN_HW_PLATFORM_PHONE` (`marvin_hw_platform_build()`:
  `__ANDROID__`, or `MARVIN_FORCE_PHONE` for the test): `marvin_hw_mode_image` refuses it with "not offered on
  phones (analog capture uses acap there)". Why: Android has no UI to switch decoders, and the decoder's
  speed on a phone is not measured. `marvin_hw_mode_image_on(model, mode, platform, ...)` answers for any
  platform; API `marvin_capture_image_available`.
- Direct-LLC acap / araw ship; the `_pll` builds are development images (VCR comparison open).
- The shipped images are listed once in `scripts/app-images.sh`: `APP_IMAGES="dv dvout acap araw aplay"`,
  `APP_IMAGES_PHONE="dv dvout acap aplay"`. ctest `app_images_shipped` fails when they differ from this
  table or its phone column. Packaging: [fpga-images.md](fpga-images.md).

## GUID check after a FireWire image

After dv or dvout (mode column `fw1394`) answers, `guid_verify` writes our GUID into the FireWire chip's
PCI config 70/74 and reads it back (write-once per power-up on the FW3226 / FW323):

1. Select the mode's streaming alt (3 for dv, 2 for dvout; on the Deluxe the firmware sets the mode lines
   PD5 / PD6 per alt, and alt 0's pattern was never used with the FireWire chip active), PA3 low (the
   image's PCI layer runs only then).
2. `p1394_tunnel_guid_check`: layer on; **readiness wait**: read PCI config 00 until it answers
   `581111c1` (Agere FW322/323; the Deluxe's FW323-06 assumed the same) for at most 1000 ms
   (`cfg.pci_ready_ms`; PCI 2.2 allows up to 2^25 clocks after RST#). Master abort, 0 or ffffffff = not
   ready yet; another id = error at once; no answer in time = error ("did not answer within"). Then
   write and read back 70/74 (`guid_write_verify`, also used by the link init's `program_guid`), layer off.
3. PA3 high and alt 0 again (a POWER cycle or a load needs alt 0).

Decision (`marvin_hw_bringup_guid_verify`, pure): held = ours -> go on. Another value -> on a board with the
POWER op (500/510/700/710) one POWER cycle, the image loaded again, checked again; still another value ->
refused "unplug ... plug it in again" (`ERR_NOT_READY`). No POWER op (Deluxe) -> refused at once with
"replug" and the held value. Log `bringup: GUID check ...`; result in `b->guid_result`, `guid_held_*`,
`guid_power_cycles`. Option `b->guid_check` (default 1). The link init itself still uses a held GUID with
a warning (for the tools).

**GUID order: the vendor driver's** (owner decision). The vendor driver writes 70 = bswap(stored hi),
74 = bswap(stored lo), the IEEE halves swapped (measured on the 700: `03969536 00308d12`).
`p1394_tunnel_guid` publishes exactly that in PCI config 70/74, OHCI GUIDHi/Lo and the bus info block of
our config ROM. Why: a 500/510/700/710 that ran the vendor driver on the same power-up already holds our
value, so the check says "ours" with no power cycle. The company-id slot of the bus info block then holds
chip-id bytes (`039695` on the 700): non-standard, but unique per box. A Deluxe that ran the vendor driver
holds the vendor firmware's constant `ffff0101 0909a4a4` and needs a replug. Label-style serials come
from the EEPROM GUID, not these registers; peers' GUIDs are used as read. Measured (510, Windows): GUID
check "ours", 0 power cycles.

## What was removed

The vendor stack is gone from the app (2026-12-19): the vendor bitstreams and `fx2-marvin.bin`, the vendor
DV stream and EP 0x88 reassembler, the EP 0x02 / 0x84 transport and the tunnel over the vendor firmware's
config ops, the vendor FX2 download, the vendor bring-up sequences, the render / rawcap paths, the
session's vendor analog and software-decoder paths, and the programs MarvinPlayoutAnalog and
MarvinRawCapture. `p1394_init` starts with a "none" transport until the tunnel is set. MarvinPlayoutDV came
back on dvout ([playout.md](playout.md)); `src/playout` keeps its hardware-free modules.

**Kept on purpose:** `marvin_hw_cfg.*` and the vendor config-channel ops in the core, because
`marvin_hw_read_guid` reads the GUID with the vendor firmware before the takeover, and the f8 probe tells
"vendor" from "ours". The safety guard `marvin_hw_cfg_request_forbidden` is unchanged (at most one address
byte for op 02 to 0xA0-0xAF). Dev-only loaders live in `src/devtools` (not linked into marvin-core).

## DV and HDV capture in the app

`src/engine/marvin_dvlink.{c,h}`, `marvin_dvunits.{c,h}`, `marvin_session.c` `do_run_dv`: alt 3, PA3 low, dv
identity (revision >= 3), events 55 = 03, a USB reader, streams on, tunnel attached, `p1394_link_init`;
the source (`p1394_find_camera`, its name, our connection to its oPCR[0], its channel, else 63); IR; the
watchdog (`marvin_dvcap_wd`). Above it `dv_tick` (deck, rewind / PLAY / stop rules, retry, timecode, bus watch,
frame-error stats) and `marvin_deck` (async AV/C served every 10 ms loop turn) are the same as before.

- **Records:** the reader puts the IR records into a 32 MB ring (~9 s of DV) the session's worker drains. Replies and DMA
  events come over I2C, read by the same worker ([host-1394.md](host-1394.md#event-records-and-stream-loss)).
- **Units:** `marvin_dvunits` turns IR records into the session's units: DV frames from `marvin_dvrec` (the first
  partial frame after a start and a partial frame at the end are dropped); HDV pictures cut at the video
  PES starts (PAT / PMT first as a non-picture unit; the picture in progress dropped at the end or on
  HDV -> DV; a move to another video PID after two GOP starts); DBC breaks as `on_loss` (DV: whole frames);
  USB losses.
- **Bus reset:** the source's GUID (bus info block) is read when it is connected; after a reset it is
  found by GUID (old node ID first) and the connection re-established with an increment when the reset
  cleared the plug's count (count 0); a count that survived is left alone. A source that is gone or a failed
  restore clears `connected`, so the release never touches another node's plug, and `p1394_disconnect`
  never decrements a count of 0. Basis: IEC 61883-1 (connections restored by their owner within 1 s of a
  reset) and Linux `cmp_connection_update()`. One core function, `p1394_restore_connection` (with
  `p1394_node_guid`), also used by MarvinFpgaTool `fw-dv-capture`.
- **Pieces of 1 MB and more to the drive:** the muxers write through `marvin_sink_avio_open()` (1 MB), AVI, raw and raw-sample files through
  a 4 MB buffer, the retry's temporary file in up to 4 MB. A crash loses at most that much of the file's end.
- **No drive on the session's worker:** it serves the bus, and the image switches its FireWire side off after 2 s
  without I2C. Files are created, written and finished on the writer and closer threads, the retry's temporary file on
  its own (`marvin_spool`), free space comes from `marvin_freeprobe`. What the worker has to wait for (the folder and FAT32
  checks before a file, the files finishing at a capture's end, the rescue file) runs on a helper thread
  (`off_thread()` in `marvin_session.c`), and the worker serves the bus meanwhile (`serve_link()`). The log file
  (`marvin_diag`) is still written by the thread that logs, so it is complete after a crash.
- **The device's FireWire side off** (2026-12-30: a capture went on for 5 minutes as "no signal"): the first refused PCI cycle ends the capture
  with an error that names the reason ([host-1394.md](host-1394.md#keep-alive)).
- **FCP write responses first:** `dv_loop` serves the bus (`marvin_dvlink_service(0)`: queued event records,
  owed write responses) before IR records and before the watchdog's I2C reads; a camera's split timeout is
  ~100 ms (the IEEE 1394 SPLIT_TIMEOUT default). The log says how late
  (`p1394: AV/C in the last 60 s ...: responses 0c 20 c3 75 x59 31/47/94 ms, ...; our write responses (limit ~100 ms)
  x118 0/15/63 ms`, a line a minute; one that failed or was too late gets its own). A late one with event 0x11
  (ack_complete) was still acknowledged by the camera's link. An HDR-HC1E took 497 late ones (109-360 ms) in 77 min
  without sending an FCP response again, losing a command or resetting the bus (2026-12-28).
- **Two boxes:** record buffers are per link (tested on two threads, clean under TSan).
- **Abandoned reader:** a reader thread that does not stop within 5 s marks the link abandoned: never
  brought up again, leaked (logged, `marvin_dvlink_abandoned()`), not freed under the thread.
- **Replay:** the replay device takes `.dv`, `.ts/.m2t` and dv image USB dumps (`MCDVUSB1`,
  `src/engine/marvin_dvsynth.h`); old EP 0x88 dumps are refused.

## API and GUI surface

Everything goes through `src/api/marvin_api.h`; the GUIs only call it.

| API | What |
|---|---|
| `marvin_set_firmware_dir` | the image directory (macOS bundle `Contents/Resources/firmware`, Android files dir) |
| `marvin_input_available(input, why, cap)` | whether S-Video / Composite can be used, with the reason |
| `marvin_capture_image_available(MARVIN_CAPTURE_IMAGE_ACAP / _ARAW, why, cap)` | whether the hardware / software decoder choice exists here (araw: desktop only) |
| `marvin_get/set_analog_conceal`, `marvin_analog_conceal_defaults` | concealment policy ([below](#concealment-and-counters)) |
| `marvin_get_analog_stats` | analog counters |
| `marvin_playout_*` | analog playout ([below](#analog-playout-in-the-app)) |
| `marvin_dvplay_*`, `marvin_dvplay_parse_args`, `marvin_dvplay_help` | DV playout ([playout.md](playout.md)) |
| `marvin_device_pick_initial` | the GUIs' start-up unit: the asked-for (`--device`) or remembered unit; when it is absent or in use the info bar says so and names the unit opened instead; an unknown `last_device` value is forgotten silently |
| status `MARVIN_ERR_UNSUPPORTED`, `MARVIN_ERR_UNPLUGGED` | appended (ABI-compatible; the Windows `MarvinStatus` mirror too). UNPLUGGED: the unit went away during a session or a playout |

GUIs: S-Video / Composite are enabled from `marvin_input_available` (data-driven). Windows and macOS show the
decoder choice only when `marvin_capture_image_available(ARAW)`; `marvin_decoder_option_list` drops
`MARVIN_CTL_DECODER` where araw is not offered; Android has no decoder options. Concealment and counters have
no GUI and no CLI options (settings file only), by design for now.

## Analog in the app

### Analog capture source hook

`src/engine/marvin_asrc.h`: `open(ctx, marvin_asrc_open_t *o, why)` (the session loads the image first and hands
over `bu` with the mode ACAP / ARAW, or a replay path, the USB queue, the concealment policy, and for araw
the decoder library and its `mcd_config_t`), `set_input`, `set_standard`, `set_picture`,
`set_fixed_field_rate`, `set_audio_gain`, `set_swdec` (decoder options live, `mcd_set_config`),
`get_status`, `geometry`, `run`, `set_policy`, `counters`, `close`. The one implementation is
`marvin_asrc_anacap` (`src/engine/marvin_asrc_anacap.{c,h}`), registered by `marvin_api.c` at library init. The
capture assembly itself (`marvin_anacap`, slots, rings, counters): [analog-engine.md](analog-engine.md).

**Open** (the sequence of `fw-acap-capture`): alt 3, PA3 low, registers 00-03 (magic, design 2 / 4, packet
format version 2: an image of another build is refused), 3e, 33 (the record FIFO's size); streams off (araw:
its coder, 2a, too; acap's lines are always coded); the audio route (through the FX2 to EP 0x81, or direct to
EP 0x86 when the firmware has no AUDIO op, as on the Deluxe, or with the developer switch `MARVIN_AUDIO_DIRECT=1`); SAA7113 CE pulsed (5 + 60 ms) and `marvin_hw_analog_decoder_regs`; araw:
0x11 | 0a (ADC bypass), 0x13 = 0, a fixed front-end gain (-3 dB to start; the software decoder's
`gain_step_db10` steers it with "Automatic video gain" on, else `MARVIN_CTL_VIDEO_GAIN`);
`marvin_acapout_image_regs`; the codec (`marvin_acapout_codec_next`: no reset when BIT_CLK runs and it answers,
else RESET# pulsed with the AC-link gate closed); `marvin_acapout_ac97_init`; line-in gain (AC'97 0x10,
+12 .. -34.5 dB in 1.5 dB steps = `MARVIN_CTL_AUDIO_GAIN`'s range).

**Run:** AUDIO ON (CPU route), register 05 (b4 = the direct route), a USB reader thread
(`marvin_hw_fpkt_read_loop`, the queue from `session_usbq`, [EP 0x81](#ep-0x81-commands-and-audio)) into a byte
ring, then the streams on; the session's worker drains the ring into `marvin_anacap_feed`; each slot goes out as
YUYV (`marvin_acapout_swap_pairs`) + its PCM; every 20 ms `marvin_anacap_poll`, the araw coder register, the
decoder's gain request, counters, the session's tick. No **video record** for 2 s = the stream stopped
(`stream_failed`; audio may go on alone, so bytes do not count). Records whose sample index stands still for
2 s (and at least 1,000 of them): the codec's BIT_CLK is not running, so no frame can be timed; one warning
("video arrives, but the audio codec's clock stands still ... Unplug the unit and plug it in again"). Stop:
**AUDIO OFF first** (the FX2's ring peak is logged), 04 = 0, the reader joined, what arrived drained,
`marvin_anacap_finish`, the summary logged.

**Slot -> frame:** REPEATED = a dropped frame; BLACK (before the first frame) = black, not a drop; DAMAGED
(patched or passed) = a frame with errors (`frames_error`); `A_FILLED` audio = padded
(`err_audio_blocks`); unlocked slots follow the "While the sync is lost" setting
([analog-engine.md](analog-engine.md)).

### Which image runs

`marvin_asrc_use_raw` (pure, tested): araw only when the user chose the software decoder (`MARVIN_CTL_DECODER` =
1, `--decoder software`), the platform offers araw, the decoder library loads, and decode/ycdecode handles
the input and standard; otherwise acap, with the reason logged (`session: software decoder chosen, but
...`). An Auto standard or input that the decoder does not do brings the input up again on acap.

**A capture never runs with the other decoder:**
- the CLI script runner applies the settings given before the first step (`--std`, the controls,
  `--decoder`, `--sync-mode`) before the first `marvin_set_input`, and the GUIs set the saved standard and
  controls before `marvin_set_input`, so the one bring-up opens with them;
- `marvin_set_control(DECODER)` while READY shows PREPARING ("Switching the decoder") at once when the other
  image is due (`analog_image_current_locked`), so `marvin_capture_start` waits for the new READY;
- the worker checks the decoder choice before the posted commands and defers a capture start whose
  choice or standard the source does not run yet; the runner does not time out a capture start while the
  session prepares; the choice cannot change while a capture is starting.

Measured (510 `82338660`, VHS PAL composite, 2 min FFV1 each): `--decoder software` loaded araw at the
first bring-up, 3011 slots (good 3005, damaged 1, repeated 5, unlocked 1), packets lost 0, audio fill 0;
acap 3005 slots (good 3001, unlocked 4), lost 0, fill 0.

### Concealment and counters

`marvin_get/set_analog_conceal` (`heavy_percent`, `light`, `heavy`, `missing`, `novideo` = PATCH / REPEAT /
BLACK / PASS; defaults = the owner's rule; settings `[Analog] conceal_heavy_percent`, `conceal_light`, ...
read at session open; a set while READY restarts the stream, during a capture it applies at the next
start). `marvin_get_analog_stats`: slots good / damaged / patched / repeated / black / no video / unlocked,
rows, lines LONG / SHORT / missing / VDROP, sync losses, CLK, araw records / slips / decoder frames, audio
fill / gaps, coded and undecodable lines, USB packets lost and cut, speed (copied by the worker each tick). The source logs
`marvin_anacap_summary` at every stop.

### Analog replay

A `MarvinFpgaTool fw-acap-capture --raw` dump opened as the device (`marvin_open(path)`,
`MarvinCaptureCLI -d DUMP -i composite`) runs through the same source: registers modelled, real-time
pacing by the audio count, looped at the end. DV on such a dump is refused with the reason, and so is a dump
of another packet format version (recorded by another build: record it again). araw dumps need
the decoder library. Check: a synthetic 6 s acap dump -> CLI -> AVI = 78 frames + 149,760 samples
(78 x 1920).

### Analog playout in the app

`src/engine/marvin_aplayout.{c,h}`, a playout object like `marvin_player`:
`marvin_playout_available(device_id, why)` (`marvin_devsel_choose(MARVIN_HW_OUT_ANALOG)`: Deluxe / 700 / 710),
`marvin_playout_start(device_id, opts, &p)`, `marvin_playout_get_status` (PREPARING / PLAYING / ENDED / FAILED,
frames, stand-ins, the image's counters, the host's lead), `marvin_playout_stop`. Program:
`MarvinPlayoutAnalog` (`src/cli/marvin_playout_analog.c`, a thin shell like `MarvinPlayoutDV`); its command
line, help text and exit codes are in the core (`marvin_playout_parse_args`, `marvin_playout_help`,
`marvin_playout_exit_code`: `src/engine/marvin_aplayout_cli.c`), the status text too (`marvin_format_playout_status`).

- **Sources:** `MARVIN_PLAYOUT_FILE`: a file or stdin (`-`, read through a custom AVIOContext: a stream, no
  seeking; NUT is best), 720 x 576 @ 25 or 720 x 480 @ 29.97; uncompressed yuyv422 / uyvy422 / yuv422p /
  yuv420p / yuv411p (our FFmpeg has no rawvideo decoder: the packets are the pictures, the pixel format
  from the stream or its fourcc), or DV / MPEG-2 / FFV1; audio resampled to 48 kHz. Other sizes are refused
  with the reason (no scaling). `loop` (a file) starts it again at its end; `hold` keeps its last frame
  up afterwards with silence. `MARVIN_PLAYOUT_BARS`: the image's own 75 % colour bars (register 21 = 0x31),
  no host stream. The A/V sync test clip (`PIN_PLAYOUT_TEST_CLIP`, `--playout avsync`) was removed on
  2026-12-21 with `--playout`; the image's own flash-and-beep source (21 = 0x23) does that job on a bench.
- **Encoder and codec settings** (`marvin_playout_opts_t`, 0 = default): the standard (PAL, PAL-N; NTSC,
  NTSC-J, PAL-60, NTSC 4.43; AUTO from the picture's height; PAL-M and SECAM refused), outputs, pedestal,
  luma / chroma filter, luma delay, colour / burst kill, 702/710-pixel line, black for code 0, active
  video filter, low power, subcarrier phase, WSS (625) / CGMS-A (525), the AC'97 master volume / mute:
  `marvin_aplayout_adv_regs_for` ([adv717x.md](adv717x.md)).
- **The unit:** the playout takes it itself (lock, our firmware, aplay via `marvin_session_load_image`); a
  session on the unit must be closed first.
- **Set-up order** (proven on the 700): alt 2, PA3 low; streams and 20 off; SAA7113 out of reset and set
  up, VPO off (0x11 = 04, read back; every SAA / 20 write through the `marvin_aplay_guard_*` interlocks);
  ADV7179 reset, MR0-4 / TR0 / FSC for both outputs; codec out of reset with the AC-link off; FX2OUT 0,
  chunk 31, parser reset, source host; 20 = RUN | PIXOE | AC-link (| NTSC); AC'97 2a / 18 / 02; TR0
  toggle; 04 = 1. Then `marvin_anaplay` sends 16 KiB chunks on EP 0x02 / 0x06. Image details:
  [fpga-aplay.md](fpga-aplay.md).
- **OUT queue:** the mode table's aplay row (`marvin_session_usbq`: 250 ms over both endpoints = 165 x 16 KiB
  each; settings `[USB] aplay_queued_ms`). The first 8 x 16 KiB per endpoint (~12 ms lead) underran on a
  loaded host. The host's lead is also bounded in time (250 ms of timeline), not only in bytes: coded aplay
  lines held 2.4 s in the byte-sized pool, more than libusb's 2 s OUT timeout.
- **Timeline:** it starts after the source's first pass has filled `marvin_anaplay` (a slow first read / GOP
  showed as 701 underruns at the start). File audio is pushed up to `marvin_anaplay_frame_sample(frames)` from
  the file's start (a video-first file otherwise left frame 0 silent and the audio one frame early), and a
  cut (`--duration`) reads on to the next picture so the last frame's audio is not lost.
- **Threads:** a decode thread (`decoder_main`, normal priority) reads and decodes the file up to 4 s ahead (Android
  1 s; 21 MB per second of PAL) into a queue of pictures with their audio, and does `loop` and `hold`. The log says at the
  end how low the queue ran (`decoded ahead: ...`). The playout loop (line build, USB, status) is raised, but stays below the USB
  thread ([deadlines](#deadlines-and-priorities)); the OUT event thread `od_events` is boosted. Every pass over 100 ms is logged with where the
  time went (source / lines + USB / status poll / sleep).

## USB stream queue policy

`marvin_hw_mode_usbq(mode, platform, transfer_bytes, queued_ms, &q)` (`src/core/marvin_hw_mode.c`): per mode
a transfer size and the host stall the queue must cover. The images put whole 512-byte packets on EP2 and
EP6 (whichever has room), so per endpoint = rate x time / 2. acap / araw also keep 640 reads of 512 B on EP
0x81 for the audio packets (`q.audio_transfers`: every 64-byte packet ends one, 3,200 a second, so 200 ms).

| Mode | Transfer size | Covers | Rate sized for | Per endpoint (desktop) |
|---|---|---|---|---|
| dv | 4 KiB (512 B without ZEROLENIN firmware) | 500 ms | 3.7 MB/s | 226 x 4 KiB (or 1807 x 512 B) |
| dvout (OUT) | 16 KiB | 500 ms | 3.7 MB/s | 57 x 16 KiB, + 2 waiting per endpoint; also at most 500 ms of bus cycles ([playout.md](playout.md)) |
| acap | 8 KiB | 500 ms | 9 MB/s coded (pure noise 20-24: ~40 % of the time) | 275 x 8 KiB (4.5 MB in all), + 640 x 512 B on EP 0x81 |
| araw | 8 KiB | 400 ms | 11 MB/s coded (uncoded 28: ~160 ms) | 269 x 8 KiB, + 640 x 512 B on EP 0x81 |
| aplay (OUT) | 16 KiB | 250 ms | 21.6 MB/s | 165 x 16 KiB |

- **Direct audio route** (acap / araw): the video is on EP 0x82 alone, so both endpoints' reads go there (acap
  550 x 8 KiB, the same time), and EP 0x86 gets 128 reads of 512 B (400 USB packets of audio a second: 0.3 s).
- **DV reads end early by a zero-length packet.** Packets are fixed 512 bytes with a CRC, so the image cannot
  end one short. dv revision 5 pads a waiting stream after 0.55-1.1 ms and, after another 0.55-1.1 ms
  without a packet, sends a zero-length packet (PKTEND) on each endpoint that got data: a lone event record
  (an AV/C answer, a camera's FCP request whose write response is due in ~100 ms) reaches the host within
  ~2.2 ms. During capture packets come every ~0.14 ms and no ZLP is sent. `marvin_hw_fpkt_read_loop` takes
  zero-length completions as normal (counted `zero_length`, `short_transfers`). This needs ZEROLENIN on
  EP2/EP6 in alt 3 (EPxFIFOCFG 0x4C); the firmware advertises `FX2FW_FEAT_ZEROLENIN` (0x80) in PROBE
  (`marvin_hw_fx2fw_has_zerolenin`), and without it `marvin_dvlink_new` clamps DV reads to 512 B with more
  transfers, same bytes queued (`marvin_hw_mode_usbq_fw`; log `dvlink: FX2 firmware ZEROLENIN: yes|no`).
  Without ZEROLENIN a read over 512 B loses data at idle, not only time. Measured (510, Windows): dv rev 5,
  `ZEROLENIN: yes`, 226 x 4 KiB.
- **Limits:** phones at most 8 MB for both endpoints (Android usbfs `usbfs_memory_mb`, default 16 MB for all
  usbfs users); desktop Linux 14 MB (same budget); elsewhere 64 MB; at most 8192 transfers per endpoint
  (guess: libusb's darwin backend sends a Mach message per submit, WinUSB an overlapped request). Linux
  usbfs turns reads over 16 KiB into scatter-gather ([analog.md](analog.md)); every size here is at most
  16 KiB. `q.capped` says when a limit cut the depth.
- **Overrides:** settings `[USB] <mode>_transfer_bytes`, `<mode>_queued_ms` (e.g. `dv_transfer_bytes=512`),
  read by `session_usbq` / `marvin_session_usbq` (log `session: USB queue for dv: ...`, the value asked for,
  before the ZEROLENIN clamp).
- **Summary** at every DV link stop: `dvlink: USB reads N x B per endpoint (~T ms of DV over both); longest
  with none queued: ...`.
- **Why 8 KiB reads:** [analog.md](analog.md) "USB transfer size matters": on an Intel xHCI host 64 KiB+
  reads lost data, 8 / 4 KiB none (the root cause there was CPU idle states). On Windows 8 KiB measured
  best ([below](#windows-on-hardware)).

### Queue table in the tools

`marvin_hw_mode_usbq_pick(mode, platform, transfers, transfer_bytes, &q)`: the row with a tool's flags as
overrides. `fw-acap-capture` uses it (prints `USB queue: ...`; `--transfers` 1..8192, `--transfer-kb`).

## USB threads

Owner rule: **the USB thread is only for USB**: no file I/O, encoding, logging floods or anything that
can block there. Why: on the 510 (Mac, acap composite 300 s) a capture without files had 0 losses, with
`--out` + `--raw` written on the USB thread 189 FPGA drops, 141 VDROP and 20,618 samples filled; no packet
was ever lost on USB.

### EP 0x81: commands and audio

While acap / araw stream on the CPU audio route, EP 0x81 has two users: the replies of EP1 commands and the
audio packets (first byte 0x71, [audio path](fx2-firmware.md#audio-path)). The read loop owns the endpoint
then (`src/core/marvin_hw_ep1.{c,h}`): it keeps 640 reads of 512 B queued, delivers audio like any stream data
and hands every other packet to the waiting command (`marvin_hw_ep1_put`; the command waits in
`marvin_hw_ep1_in`; up to 32 unclaimed replies are kept, the oldest dropped).

- **Hand-over:** `marvin_hw_ep1_begin` waits until no command's synchronous read is under way; after the loop
  ends (`marvin_hw_ep1_end`, at the latest 100 ms after the cancel) queued replies are read first and a waiting
  command goes on with a synchronous read, so a loop that dies never strands a command. A command sent from
  the loop's own thread pumps the events itself.
- **Lock order:** the read loop's mutex, then the EP1 queue's; the EP1 mutex is never held across a libusb
  call or while taking another lock.
- **Stop order:** AUDIO OFF, then register 04 b0 = 0, then cancel the reads (they are there for the replies).
- **Stray audio:** a program that crashed with AUDIO on leaves packets behind: `marvin_hw_fx2fw_open` sends
  AUDIO OFF, and the EP1 client reads past 0x71 packets (up to 2,000 per request) without counting them as
  stale replies.

### What runs on which thread

| Path | USB thread does | Off it |
|---|---|---|
| `marvin_hw_fpkt_read_loop` (core) | reap, count, copy into a `marvin_usbring` (cfg `ring_bytes`) or call `cb`, resubmit | `cb` and `tick` on the loop's **worker** (`marvin_thread_create_normal`), fed in arrival order |
| `marvin_dvlink` (app DV) | the copy | marvin_fpkt parsing on the worker (8 MB ring), then the 32 MB record ring |
| `marvin_asrc_anacap` (app analog) | `marvin_usbring_put` only | the run thread takes from the ring |
| MarvinFpgaTool stream commands | the copy | marvin_fpkt, records, file writes on the worker; `--ring-mb N` (default 64) |
| `marvin_aplayout` `od_events`, `marvin_dvout` `fdo_writer_main` (OUT) | events / chunk copies only; boosted | - |

### Deadlines and priorities

Raised = everything that loses data or misses a protocol limit when it is some 100 ms late (owner, 2026-12-28).
Measured on Windows with all 32 CPUs busy, a wake-up every 1 ms for 25 s, on the busiest CPUs: normal up to 42 ms
late, MMCSS "Capture" 4 ms, HIGHEST 2 ms.

| Thread | Late means | Slack | Priority (Windows) |
|---|---|---|---|
| USB read loop, OUT event threads | lost video / underrun | 250-500 ms queue | MMCSS "Capture" (20, at times 4) |
| Session worker with the DV link up (`marvin_dvlink_up`) | late FCP write responses, late deck commands | 100 ms | HIGHEST |
| DV playout pump (`pout_runner_run`) | late AV/C answers as the virtual deck | 100 ms | HIGHEST |
| DV and analog playout producers (analog: line build only) | black or missing output on the tape | ~250 ms | HIGHEST |
| Analog playout's decode thread | black or missing output on the tape | 4 s of pictures | normal |
| Windows audio monitor | a click while listening | 40 ms | MMCSS "Pro Audio" |
| Read loop's worker, analog session worker | lost video | ~2 s / 3 s ring | normal |
| Writers, encoders, closer | dropped frames | 64 MB (DV, ~17 s), 512 MB (analog, ~25 s) | normal: heavy CPU work; raised it would delay the rest |
| Preview, watcher, diag | nothing in the file | - | normal |

HIGHEST is `marvin_thread_serve_begin`; elsewhere it means (always below the USB thread): Linux
SCHED_FIFO 5, else nice -8 (both need the limits: RLIMIT_RTPRIO / RLIMIT_NICE; the .deb
gives them to the `audio` group, `/etc/security/limits.d/60-marvincapture.conf`), else nice -8 through RealtimeKit, else
the thread stays normal; the USB threads the same with FIFO 10 / nice -10. RealtimeKit (`rtkit_nice`) is asked over D-Bus,
libdbus loaded at run time; its policy normally allows only the user at the machine, not ssh. Its real-time call is not
used: it needs RLIMIT_RTTIME on the process, and the kernel kills a process that exceeds that. Not run yet. Android
nice -8, macOS user-interactive QoS at relative priority -5. SCHED_RESET_ON_FORK keeps writers, encoders and FFmpeg's
threads normal on Linux and Android; on macOS `marvin_thread_create_normal` does (FFmpeg's own threads may inherit).
Measured 2026-12-28: analog playout on the 700 (Windows, CPUs full, threads placed on busy ones, 2 x 24 s each): the
host's lead never below 3572 lines with the raise, 3397 without; captured on a 510 (Linux, 12 busy loops on 6 cores)
with no frame missing either way. DV playout on that 510 (Linux, no recorder, same load, 14 s): SCHED_FIFO 5 taken,
FFmpeg's and other threads normal, no fault with or without the raise. macOS and Android: not run.

### The USB ring

`marvin_usbring` (`src/core/marvin_usbring.c`): one producer, one consumer, records `[u32 len][u8 ep][u64 arrival
ms][data]`. The producer never waits: no room = the transfer is thrown away and counted (`overflows`,
`overflow_bytes`, loop stats `ring_dropped_*`; MarvinFpgaTool prints `ring drop` per second and fails with
exit 4). Only a replay ring (`block`) waits; `close` releases it. A put after `close` is still stored when
it fits (reads cancelled at the stop arrive after the source closed it). The worker's `tick`
(`marvin_fpkt_poll`) runs only when the ring is empty (or 1 s overdue), so a missing packet is never given up
while its data sits in the ring.

**Copies run outside the lock.** The lock guards head / used / counters only; a reset bumps a generation so
a copy that raced it is voided; the lock is priority-inheriting where the platform has it (Linux, Apple,
Android API 28+). Why: the SCHED_FIFO USB thread waited in `marvin_usbring_put` while the normal-priority
consumer, preempted, held the lock during its 8 KiB copy (a priority inversion inside a completion).
Measured on the 500, 10 min acap composite under the same host load: old ring longest in a completion
2,938 us (2,931 us waiting for the lock), new ring 164 us (73 us lock wait). The same inversion is the
likely cause of the one 27 ms completion seen on the Mac in round 13 (510, acap composite 300 s with files,
2026-12-19) and the 3.7 ms on the Linux 500. The summary shows
`longest put` / `of it waiting for the ring's lock`.

### Stop artefact

- `on_xfer` delivers the data of a read cancelled at the stop (`LIBUSB_TRANSFER_CANCELLED` with
  `actual_length > 0`, counted in `cancelled_bytes`); libusb fills `actual_length` there on Linux (usbfs)
  and, by the darwin backend's code, on macOS.
- `marvin_fpkt_flush` ends the stream at the first missing packet above the lowest endpoint's last one; it and
  everything behind it is `cut_at_stop` (in `lost`, but apart), nothing of it delivered. A gap every endpoint
  got past is an ordinary loss. Why: delivering the other endpoint's packets past the cut made record holes
  and audio gaps filled with silence, which reach the file when a stream ends while a capture is open
  (input switch, close, standard restart). `marvin_anacap` puts them in `packets_cut`; MarvinFpgaTool prints
  `N lost ... (M more cut at the stop)` and fails only on the real losses. Tests: test_marvin_fpkt
  `test_cut_at_stop`, test_marvin_anacap `run_stop_cut`.

### A held USB thread is visible

`marvin_hw_fpkt_loop_stats_t` per endpoint: `max_gap_ms` (longest between two **full** completions in a row,
so an idle stream does not count), `max_cb_us` (longest inside one completion), `max_events_gap_ms`
(longest between two returns of `libusb_handle_events`), each with its wall-clock time; window copies for a
per-second line (`marvin_hw_fpkt_loop_window`). `marvin_hw_fpkt_loop_summary` gives one line (tool summary,
`analog:` and `dvlink:` INFO logs, WARN when the ring dropped); `marvin_dvlink_stats_t` has `usb_max_gap_ms`,
`usb_max_cb_us`, `usb_max_events_gap_ms`, `usb_ring_dropped_bytes`. Reading it: a big gap on **both**
endpoints with a small `ev` = completions held outside the loop thread (OS completion path); a big `ev` =
the loop thread itself was held; a big `cb` = our own work in the completion (should be microseconds).

## Vendor-era lessons

Kept from the removed vendor-path code (owner rule: keep every improvement made in that era).

| Lesson | Where now |
|---|---|
| Boost the thread that runs `libusb_handle_events` (MMCSS "Capture" / user-interactive QoS / SCHED_FIFO 10 or nice -10) | `marvin_hw_fpkt.c` (all read loops; cfg `no_boost`), `marvin_aplayout.c` `od_events`, `marvin_dvout.c` `fdo_writer_main`, MarvinFpgaTool `ao_events` |
| Linux: hold `/dev/cpu_dma_latency` = 0, or keep a core busy (C-state exits were the real loss cause, [analog.md](analog.md)) | `marvin_thread_boost`; `marvin_host_perf` / `marvin_set_cpu_keep_busy`; log `fpkt: USB thread priority ...; CPU idle-state limit ...` |
| macOS: the thread that completes transfers gets USER_INTERACTIVE QoS once | `marvin_hw_fpkt.c` `on_xfer` |
| WinUSB RAW_IO on the IN pipes while idle before the first submit, off at the end | `marvin_hw_fpkt.c` (`stats.raw_io`, `RAW_IO` in the summary); seen working on the 510 (Windows) |
| WinUSB PIPE_TRANSFER_TIMEOUT 3000 ms on OUT pipes after the last alt change (a killed process otherwise leaves the unit "in use") | `marvin_aplayout.c` `od_setup`, `marvin_dvout.c` `fdo_pipe_timeout`; seen working on the 510 (`driver-side transfer timeout 3000 ms on 2 endpoint(s)`) |
| Stay inside usbfs_memory_mb | 14 MB cap on desktop Linux, 8 MB on phones |
| A failed initial submit: run with what was queued, fail only with none | `marvin_hw_fpkt.c` (`queued_at_start`) |
| `libusb_handle_events`: INTERRUPTED / TIMEOUT go on, anything else stops (NO_DEVICE = gone) | `marvin_hw_usb_events_failed()`, used by the read loop, `od_events`, `fdo_writer_main`, `ao_events` |
| Name the failed status; NO_DEVICE = unplugged, not a stream error | `marvin_hw_fpkt_status_name`, `stats.no_device`; session / playout end with `MARVIN_ERR_UNPLUGGED` |
| Nothing but reap / resubmit on the USB thread; frames through a ring, files through `marvin_writer` | [USB threads](#usb-threads) |
| Threads made from a boosted thread start at normal priority | `marvin_thread_create_normal` |
| Bounded cancel at the stop; leak, never free, transfers that never come back | `marvin_hw_fpkt.c` (2 x `MARVIN_HW_FPKT_CANCEL_MS`) |
| Reads timeout 0, OUT finite; zero-length / short completions counted and resubmitted | `marvin_hw_fpkt.c`, `marvin_aplayout.c`, `marvin_dvout.c` |
| No `libusb_reset_device` at open; kernel driver auto-detach; BUSY = in use; Android fd options | `marvin_hw_device.c` |
| Per-platform read size (vendor: Linux 4 KiB, macOS 64 KiB, Windows 8 KiB) | 8 KiB on every desktop; Windows measured (8 KiB kept); macOS / Linux CPU not measured yet |
| `timeBeginPeriod(1)`, EcoQoS opt-out | not used: measured no benefit for USB |

## Windows specifics

- **Timers:** winpthreads ends every timed wait on the 15.6 ms system tick, also under `timeBeginPeriod(1)`
  (measured: 100 x 1 ms waits = 1.56 s). `pout_runner` therefore pumps with `Sleep()` under
  `timeBeginPeriod(1)` while it runs (max gap 2.1 ms instead of 16 ms). The core's other timed waits are
  signalled or >= 20 ms; any new sub-20 ms timed wait on Windows has the same trap.
- **The thread that serves the 1394 bus runs at THREAD_PRIORITY_HIGHEST while the link is up**
  (`marvin_thread_serve_begin`, in `marvin_dvlink_up` / `_down`). A write response is a chain of EP1 round trips, each a
  wake-up of that thread. Measured 2026-12-28 on a 32-thread PC at 100 % CPU (Resolve render, tape-decode, x265), deck
  stopped, 500 and 510 alike: write responses 20 ms mean where the scheduler had put the threads on free-enough CPUs,
  38-43 ms (max 93) with their ideal processor set to busy CPUs, 26-28 ms there with only this thread raised. So one
  process can be slow for its whole life while another beside it is not. The log's times are multiples of 15.6 ms: the
  clock is `GetTickCount64`, and `Sleep(1)` lasts up to a tick.
- **Settings file:** an agent's Bash tool on Windows sees (and writes) a sandbox copy of
  `%APPDATA%\PinnacleOSS\settings.ini`; edit user settings with PowerShell.
- **Decoder DLL:** `marvindecode-<level>.dll`, built with `nightly-x86_64-pc-windows-gnu` when the msvc
  nightly lacks the GNU target.
- The driver: [../windows-driver.md](../windows-driver.md#developers).

## Measured app-level hardware facts

### Linux rig results

2026-12-19 / 20, Linux host, 500 capturing, 700 playing out (`--playout`), MarvinCaptureCLI session path:

| Run | Result |
|---|---|
| acap composite 20 s, bars | 500 frames, 0 errors / dropped; 504 slots good; audio = 504 x 1920 |
| acap S-Video 10 min to AVI | 15,000 frames, 0 errors / dropped; LONG / SHORT / sync / CLK / slips 0; audio fill 0; packets lost 0; ring overflow 0; completion gap 3 ms |
| acap composite 10 min to AVI | 15,002 frames, 0 errors / dropped; packets lost 0; completion gap 4 ms |
| QR clip, S-Video, FFV1, 61 min | 91,536 frames; slots good 91,533, damaged 6, repeated 2 (all where the playout stopped); fill 0; lost 0; A/V offset +0.520 ms every minute, 0.000 ms/h drift; longest in a completion 430 us |
| araw S-Video 20.5 min, QR clip | 30,753 frames, 0 errors / dropped; fill 0; lost 0; longest in a completion 74 us |
| analog playout of the A/V clip (`--playout avsync --playout-time 15`, since removed; 700) | 375 frames, 0 underruns |
| playout under heavy host load (load average 4-14), 61 min | one 2-3 s hold of the playout thread at 15:00 (41,859 late lines), none after; a 250 ms queue cannot cover that. With the pass logging, 5 min at load average 11: 0 underruns, longest pass 41 ms |

A/V offset and drift in detail: [analog-engine.md](analog-engine.md).

### Windows on hardware

2026-12-19, Windows 10 22H2, AMD host (two xHCI controllers), libusb 1.0.30 (MSYS2 UCRT64) on WinUSB, 510s.

| Check | Result |
|---|---|
| Open path | takeover without re-enumeration, our firmware, `I2C 400 kHz`, acap loaded, RAW_IO on; later opens "already runs" |
| dv (no FireWire peer) | GUID check ours, 0 power cycles; ZEROLENIN yes, 226 x 4 KiB; "no source on the bus". A config ROM read of our own node fails (xferStatus 03, no loopback) |
| dvout (`fw-dv-out`, alone on the bus) | 3 of 4 runs OK (link_init ~280 ms); one failed link_init in 1879 ms ("p1394 tunnel: no reply to entry 105 (op 1)"), not reproduced |
| acap test generator 300 s with `--out` + `--raw` (12.8 GB) | 0 lost, 0 FPGA drops, 0 VDROP, 0 fill; endpoints equal; ring drop 0 (most held 1.2 of 64 MB); CPU 12.8 % of one core incl. writes |
| Held-thread stats (that run) | longest between full completions 28 ms (loop thread held, during file writes); `cb` up to ~2.1 ms in 43 of 300 s (also without files; an 8 KiB copy, so most likely preemption of the boosted thread) |
| GUI | lists both units, DV / S-Video / Composite enabled, "Locked · Composite · PAL" on the VCR |

Read size, 60 s acap generator runs without files (queue ~250 ms; all lossless):

| Size | Queue | Share of one core |
|---|---|---|
| 4 KiB | 660 x 4 KiB | 8-12 % |
| 8 KiB (table) | 330 x 8 KiB | ~6.5 % |
| 64 KiB | 42 x 64 KiB | 3-5 % |

Decision: **keep 8 KiB** on Windows (lossless; 64 KiB saves ~2 % of a core, but 64 KiB+ reads lost data on
Intel xHCI in [analog.md](analog.md)'s history).

## Tests and replay coverage

Unit tests: `test_marvin_mode` (table per model and platform, manifest policy, file search, queue rows and the
Linux cap), `test_marvin_mode_phone`, `test_marvin_bringup_guid`, `test_p1394_tunnel` `test_guid_check`,
`test_marvin_dvunits`, `test_marvin_dvlink`, `test_marvin_dvsynth`, `test_marvin_devpick`, `test_marvin_fpkt`,
`test_marvin_ui_api`. Replay tests run on dv image USB dumps built from the same sources as before
(`make_dvusb`, `dvusb-*.bin`: pal, ntsc, pal-ntsc, dv-hdv-dv, dv-stray, hdv-pid, pal-48k-32k, hdv-dv,
pal-black-pal, black) through the same marvin_fpkt -> marvin_dvunits path as the live link, so the DV/HDV
analysis (error stats, retry, scene split, mixed formats) is covered on the live path; lossy dumps come
from `marvin_dvsynth` (DBC breaks). Not covered: sequence-level hole placement (`marvin_dvrec` places by block
ID). Analog: `test_replay_analog*`, `test_marvin_asrc`, `test_marvin_playout`, `test_replay_unplug`.
