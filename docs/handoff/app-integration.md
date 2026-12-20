# App integration: our firmware and images in the app, no vendor fallback

Package D of the 2026-12-19 offline session (handoff-2026-12-18 §6). Owner, 2026-12-19: "switch fully
now", before the hardware round. Everything here is built and unit-tested offline; nothing of the
app's new path has run on a device yet (§7 lists what needs hardware).

## 1. What the app does now

- **Open path** (`src/core/pinnacle_bringup.{c,h}`): the session opens the unit, then
  `pinnacle_bringup_open` makes our FX2 firmware answer on EP1:
  - our firmware already runs (an earlier session since the plug-in): nothing is loaded, but only if
    its INFO block carries this build's image id (§8 S3); any other build of ours is loaded over;
  - 500 / 510 / 700 / 710 (vendor firmware from the boot EEPROM): the GUID is read with the vendor
    firmware, our **full** firmware is loaded into RAM (`pinnacle_fx2fw_takeover`, descriptors
    compared, PID / power patched), **no re-enumeration**, the handle stays valid;
  - MovieBox Deluxe (boots blank): our Deluxe firmware is RAM-loaded, the unit re-enumerates and is
    followed on its USB port path (`pinnacle_fx2ram_wait_back_dev`); from a file descriptor
    (`fd:N`, Android) this is refused with `PINNACLE_ERR_FD_REENUMERATE` (as before);
  - another build of ours, or the minimal build: loaded over (`reload`, GUID from its INFO block);
  - every open raises PA3 (`pinnacle_fx2fw_open`), sets the model's I2C speed and reads it back (§8 I2C
    policy: 400 kHz on every model since fw 0.7; Deluxe fallback `[USB] deluxe_i2c_khz=100`), then the GUID is read (INFO block / the Deluxe's ID EEPROM). No GUID: the open is
    refused (§9 item 4). The boot EEPROM is never written (core guard and firmware unchanged).
- **Image per mode** (`pinnacle_bringup_load`): the mode's image (table below) is looked for by its
  file name in: `pin_set_firmware_dir()`, settings `Paths/firmware_dir`, `firmware/` next to the core
  library, `firmware/` next to the executable, then (development builds, CMake option
  `PIN_IMAGES_FROM_SOURCE`, default ON) the source tree at the manifest path. It must be the listed
  bytes for that name (`pin_image_verify`, else refused with the reason). No power cycle before the
  load (§9 item 2). Then `pinnacle_fx2fw_load_image` (power on, PRST# held, IFCLK switched while nCONFIG is low, PRST#
  released only for dv at 30 MHz: the policy comes from the manifest entry) and registers 00-03 read
  back (magic 4D, design id). After dv / dvout: the GUID check (§9 item 2). A mode whose image runs
  already is not loaded again: `pinnacle_bringup_ensure` (engine: `session_load_mode`,
  `pin_session_load_image`) reads registers 00-03 at every mode start and keeps the image only when this
  bringup loaded it and they still read as after that load (magic 4D, design id, format, HDL revision);
  anything else (another design, no answer, another revision: something loaded since) loads the mode's
  image with an INFO log line naming what was found and what is loaded (owner 2026-12-19). A failed
  identity check after a load is an error naming both: "the FPGA image aplay was loaded, but its identity
  check failed: the running image is dvout (design 5); this needs aplay (design 3)". The stream starts
  (`pin_dvlink`, `pin_asrc_anacap`, `pin_aplayout`) check 00-01 again with the same message
  (`pin_image_running_check`). The FPGA cannot report the bitstream's hash: the manifest hash is checked on
  the file before every load.
- **DV / HDV capture** (`src/engine/pin_dvlink.{c,h}`, `pin_dvunits.{c,h}`, `pin_session.c` `do_run_dv`):
  the proven `fw-1394` / `fw-dv-capture` sequence as an engine module: alt 3, PA3 low, dv identity
  (revision >= 3), events 55 = 03, a USB reader thread (256 x 512-byte reads per endpoint, pin_fpkt
  merge), streams on, tunnel attached, `p1394_link_init`; the source (`p1394_find_camera`, its name,
  our oPCR[0] connection, channel from its oPCR else 63); IR; the watchdog (`pin_dvcap_wd`); a bus reset
  finds the source again by its GUID and re-establishes the connection (§8 S4). The reader splits the records: stream 2 (DMA events) into a queue the tunnel
  drains (so synchronous 1394 calls see them), stream 1 (IR) into an 8 MB ring the session's worker
  drains. `pin_dvunits` turns the IR records into the session's units with the old reassembler's
  contract: DV frames from `pin_dvrec` (hardware-proven assembler; the first partial frame after a
  start and a partial frame at the end are dropped), HDV pictures cut at the video PES starts (PAT /
  PMT first as a non-picture unit, the picture in progress dropped at the end or on HDV -> DV, a move to
  another video PID after two GOP starts), DBC breaks as `on_loss` (DV: resolved packets and whole
  frames), USB losses. Everything above (`dv_tick`: deck, rewind / PLAY / stop rules, retry, timecode,
  bus watch, frame-error stats) is unchanged.
- **Deck control**: `pin_deck` unchanged, on `s->link`, which now has the tunnel transport; the async
  AV/C path (`p1394_avc_begin/poll`, `p1394_async_service`) is served every loop turn (10 ms).
- **Analog capture** (2026-12-19, §5): S-Video / composite through our acap / araw images and
  `pin_anacap` (`src/engine/pin_asrc_anacap.c`, registered at library init); the session's analog pipeline
  (preview, writers, counters, signal gaps, standard re-check) unchanged above it. **Analog playout**: a
  new API, `pin_playout_*` (§5).

## 2. Mode / image table (`src/core/pinnacle_mode.c`)

| Mode | Image (manifest name) | Models | Phones | GUID check | USB queue (§10) | State |
|---|---|---|---|---|---|---|
| DV (DV/HDV capture) | `dv` (design 1, 30 MHz, PRST# released) | all | yes | yes | 512 B (4 KiB with the ZLP firmware), 500 ms | wired (session) |
| DVOUT (playout + virtual deck) | `dvout` (design 5, 30 MHz, PRST# released) | all | yes | yes | OUT 16 KiB chunks, 4 transfers per endpoint (`pin_dvout.c`) | wired: `pin_dvplay_*` (pin_dvplay.c over pin_dvout.c, the engine fw-dv-out runs too), `MarvinPlayoutDV` (a separate program, owner 2026-12-20); no GUI panel yet |
| ACAP (analog capture) | `acap` (design 2, 48 MHz) | all | yes | no | 8 KiB, 250 ms | wired (session, §5) |
| ARAW (raw + coder) | `araw` (design 4, 48 MHz) | all | **no** (§9 item 3) | no | 8 KiB, 400 ms at 11 MB/s | wired: the "Software" decoder choice (§5) |
| APLAY (analog playout) | `aplay` (design 3, 48 MHz) | analog out: 700, 710, Deluxe (500/510 refused) | yes | no | OUT 16 KiB, 250 ms (the playout keeps 8 x 16 KiB in flight, §5) | wired: `pin_playout_*` (§5), no GUI / CLI yet |

Direct LLC (`acap`, `araw`) until the VCR comparison picks between them and the `_pll` builds. The
same image on every model (one FPGA pinout on all boards); a model column goes into the table the
day one needs another image. **aplay on the Deluxe: allowed** (owner 2026-12-19; the table follows
`analog_out`, which the Deluxe has: ADV717x at 0x54, aplay ran on it in round 9).
The images the build ships are listed once in `scripts/app-images.sh` (`APP_IMAGES="dv acap araw aplay
dvout"`; CMake and the build / package scripts copy them from `fpga/*/out` into `firmware/`, warning
for any not built). Keep it in step with this table.

## 3. What was removed (vendor paths)

- `firmware/` (vendor `fpga-ohci.bin`, `fpga-capture.bin`, `fpga-render.bin`, `fpga-rawcap.bin`,
  `fx2-marvin.bin`), `scripts/extract-bitstreams.py`.
- Core: `pinnacle_stream.*` (vendor DV stream), `p1394_transport_vendor.c` (EP 0x02 / 0x84 transport;
  `p1394_init` now selects a "none" transport until the tunnel is set), `p1394_transport_i2c_fpkt.c`
  (tunnel over the vendor firmware's config ops), `dv_reassembler.*` (EP 0x88 format),
  `pinnacle_fx2.*` (vendor FX2 download for the Deluxe), `protocol_data.h` (vendor bring-up
  sequences), `pinnacle_render.*`, `pinnacle_rawcap.*`, `rawcap_stream.*`; `pinnacle_device.c` lost
  `pinnacle_init_hardware*`, `pinnacle_ensure_fx2`, `pinnacle_probe_fpga`; `pinnacle_analog.*` keeps
  only the SAA7113 register model (pure); the model table lost the vendor file names and `warm_ok`
  (now `fx2_board`); `pinnacle_1394.h` lost the vendor-only calls (`p1394_send`, `_send_it`,
  `_parse_ep84`, `_vendor_alive`).
- Engine: `pin_rawsrc.*` (vendor rawcap live source), the session's vendor analog and software-decoder
  paths (replaced by the hook, §5).
- Programs: MarvinPlayoutDV, MarvinPlayoutAnalog, MarvinRawCapture. `src/playout` keeps its
  hardware-free modules (AV/C responder, CIP, CSR, deck, IT, sessions, tape) as a library with their
  tests, for phase 3 on `dvout`; `pout_out_file` no longer uses `dv_reassembler`. (MarvinPlayoutDV is back since
  2026-12-20 as the front end of `pin_dvplay_*` on dvout.)
- **Kept on purpose**: `pinnacle_cfg.*` and `pinnacle_fpkt.*` (the vendor config-channel ops) because
  `pinnacle_read_guid` reads the GUID with the vendor firmware before the takeover (fx2-own-firmware.md
  §12.4) and MarvinFpgaTool's older commands and `fx2-restore-vendor` use them. `fx2-restore-vendor`
  stays a MarvinFpgaTool-only recovery command: it is self-contained (core
  `pinnacle_fx2fw_restore_vendor` + the user's own EEPROM dump in docs/datasheets); the app never calls
  it. The safety guard `pinnacle_cfg_request_forbidden` is unchanged; its test was fixed to the rule of
  commit e3928b9 (at most one address byte for op 02 to 0xA0-0xAF; the test still expected the
  500/700's two-byte random read to pass, a stale expectation, not a code bug).

## 4. API and GUIs

- `pin_api.h`: `pin_capture_image_available(PIN_CAPTURE_IMAGE_ACAP / _ARAW, why, cap)` (2026-12-19, §9
  item 3: araw not offered on phones).
- `pin_api.h`: new `pin_input_available(input, why, cap)`; new status `PIN_ERR_UNSUPPORTED`
  (appended, ABI-compatible). Everything else unchanged (`pin_set_firmware_dir` now points at our
  images). 2026-12-19 (§5): `pin_get/set_analog_conceal`, `pin_analog_conceal_defaults`,
  `pin_get_analog_stats`, `pin_format_analog_stats`, `pin_playout_*`.
- GUIs (Windows C#, macOS Swift, Android Java/JNI): the S-Video / Composite choices are disabled with
  the core's reason (tooltip / caption), a saved or scripted analog input falls back to DV; data-driven,
  so the inputs come back by themselves once the core has an analog source. macOS built; Windows and
  Android reviewed but not built here. 2026-12-19 (§5): the core has its source, so the inputs are
  enabled; Windows / macOS show the decoder choice only where araw is offered
  (`pin_capture_image_available`); macOS built (swift build, release), Windows and Android not built.
- CLI / scripts: (until 2026-12-19) `-i svideo|composite` failed with exit 2 and the reason; now they
  capture (§5), and an analog USB dump replays. The replay device accepts
  `.dv`, `.ts/.m2t` and **dv image USB dumps** (`MCDVUSB1`, `src/engine/pin_dvsynth.h`); old EP 0x88
  dumps are refused.

## 5. Analog: capture and playout in the app (wired 2026-12-19, offline; nothing on hardware)

**The hook.** `src/engine/pin_asrc.h`: `open(ctx, pin_asrc_open_t *o, why)` (changed: the session loads
the image first and hands over `bu` with `bu->mode` = ACAP / ARAW, or a replay path, the USB queue, the
concealment policy, and for araw the software decoder library + its `mcd_config_t`), `set_input /
set_standard / set_picture / set_fixed_field_rate / set_audio_gain / get_status / geometry`, `run`,
`set_policy`, `counters`, `close`. `pin_asrc_frame_t` gained `damaged` / `rows_patched`.
`pin_api.c` registers `pin_asrc_anacap_ops()` at library init; each session takes it at open (it was never
copied into the session before: `s->asrc` stayed NULL).

**The source** (`src/engine/pin_asrc_anacap.{c,h}`), the sequence of `fw-acap-capture` (acap-image.md §13):
- open: alt 3, PA3 low, registers 00-03 (magic 4D, design 2 / 4), 3e; streams and coder (2a) off; SAA7113
  CE pulsed (5 + 60 ms) and `pinnacle_analog_decoder_regs`; araw: 0x11 | 0a (ADC bypass), 0x13 = 0, a fixed
  front-end gain (-3 dB to start; the decoder's `gain_step_db10` steers it with "Automatic video gain" on,
  else `PIN_CTL_VIDEO_GAIN`); `pin_acapout_image_regs` (composite araw decimated); the codec
  (`pin_acapout_codec_next`: no reset when BIT_CLK runs and it answers; else RESET# pulsed with the AC-link
  gate closed); `pin_acapout_ac97_init`; the line-in gain (AC'97 0x10: +12 .. -34.5 dB in 1.5 dB steps =
  `PIN_CTL_AUDIO_GAIN`'s range). A later image-register rewrite (input / standard) opens the gate again.
- run: `pin_anacap` per run (geometry and slot grid of the standard); a USB reader thread
  (`pinnacle_fpkt_read_loop`, the session's `session_usbq` queue) into a byte ring (2 x the queued reads,
  8-64 MB; phones at most 8 MB); the run thread (the session's worker) drains it into `pin_anacap_feed`;
  each slot goes to the session as YUYV (`pin_acapout_swap_pairs`) + its PCM; every 20 ms `pin_anacap_poll`,
  the araw coder register (`pin_anacap_coder_poll` -> 2a; composite araw: level 0), the decoder's gain
  request, the counters, the session's tick. pin_fpkt's reorder window is sized to the queue (16384 packets
  for acap). No data at all for 2 s = the stream stopped: an error (`stream_failed`), as round 6's silent
  stall. Stop: 04 = 0, the reader joined, what arrived drained, `pin_anacap_finish`, the summary logged.
- slot -> frame: REPEATED = a dropped frame (`same_as_previous`; `received` > 0 when a heavy frame arrived:
  counted "arrived short"); BLACK (no signal, or before the first frame) = black, not a drop (as the
  SAA7113's own black without a signal); DAMAGED (patched or PASS) = a frame **with errors**
  (`frames_error`); `A_FILLED` audio = `padded` (`err_audio_blocks`).
- status: SAA7113 0x1f (lock, 50/60 Hz, interlace; in ADC bypass (guess) the chip's sync detection still
  runs: check on hardware); a replay reports the stream's sync loss and the chosen standard.

**Which image** (`pin_asrc_use_raw`, pure, tested): araw only when the user chose the software decoder
(`PIN_CTL_DECODER` = 1, `--decoder software`), the platform offers araw (`pinnacle_mode_image`: never on
phones), the decoder library loads, and the input / standard are ones decode/ycdecode does (S-Video, PAL:
its config says composite and NTSC are "not done yet"); otherwise acap, with the reason logged
(`session: software decoder chosen, but ...`). An Auto standard that turns out NTSC on araw brings the input
up again as acap; S-Video -> composite on araw likewise (the input switch's reuse fails over to a new open).
The decoder choice re-brings the input up when it changes while READY (the old tick restarted it on every
tick with "software" set). **A capture never runs with the other decoder** (2026-12-20, `swdecapp`): the CLI
`--decoder software --capture X` captured with acap, because the script runner brought the input up before
it handed the session its settings, and the change was only looked at by the analog tick after the command
handling, while the capture start had already been taken. Now (a) the runner applies the settings given
before the first step (`--std`, the controls, `--sync-mode`) before the first `pin_set_input`, and the GUIs
set the saved standard and controls before `pin_set_input`, so the one bring-up opens with them; (b)
`pin_set_control(DECODER)` while READY shows PREPARING ("Switching the decoder") at once when the other
image is due (`analog_image_current_locked`: the choice with input and standard, as `pin_asrc_use_raw`
decides), so `pin_capture_start` needs the new READY; (c) the worker defers a capture start whose decoder
choice or chosen standard the source does not run yet, and checks the choice before the commands (a start
posted together with a change waits for the new bring-up); the runner does not time out a capture start
while the session prepares; (d) the choice cannot change while a capture is starting (`capture_active`).
The software decoder's own options (TBC, delay line, colour delay, H position, auto gain, force colour)
were taken at open only; they now apply while running (`pin_asrc_ops_t.set_swdec` -> `mcd_set_config`).
On the 510 an image switch on an open unit failed ("loading the FPGA image araw failed: STATE"): the
stream had left alt 3 and the firmware loads only at alt 0; `pinnacle_bringup_load` now selects alt 0
first (acap -> araw and araw -> acap in one session: both load in ~0.9 s, capture on the new image).
Measured (510 `...82338660`, VHS PAL composite, 2 min FFV1 each): `--decoder software`: araw loaded at the
first bring-up, araw slots 3011 (good 3005, damaged 1, repeated 5, unlocked 1), LONG 0 / SHORT 0, packets
lost 0, audio fill 0; hardware: acap slots 3005 (good 3001, unlocked 4), LONG 0 / SHORT 0, packets lost 0,
audio fill 0. Tests: `test_replay_analog_decoder`. GUIs: `pin_decoder_option_list` drops `PIN_CTL_DECODER` and the control is
disabled where araw is not offered; Windows / macOS show the choice only when
`pin_capture_image_available(ARAW)`; Android has no decoder options (acap only).

**Concealment and counters** (core-first): `pin_get/set_analog_conceal` (`heavy_percent`, `light`, `heavy`,
`missing`, `novideo` = PATCH / REPEAT / BLACK / PASS; defaults the owner's rule; settings `[Analog]
conceal_heavy_percent`, `conceal_light`, ... read at session open; a set while READY restarts the stream,
during a capture it applies at the next start), `pin_analog_conceal_defaults`, `pin_get_analog_stats`
(slots good / damaged / patched / repeated / black / no video, rows, lines LONG / SHORT / missing / VDROP,
sync losses, CLK, araw records / slips / decoder frames, audio fill / gaps, USB packets lost, speed; copied
by the worker each tick), `pin_format_analog_stats` (one line). No GUI shows them yet (owner: visual
comparisons later); the source logs `pin_anacap_summary` at every stop.

**Replay** (no hardware): a `MarvinFpgaTool fw-acap-capture --raw` dump opened as the replay device
(`pin_open(path)`, `MarvinCaptureCLI -d DUMP -i composite`) runs through the same source (registers
modelled, real-time pacing by the audio count, looped at the end); DV on such a dump is refused with the
reason. Checked here: a synthetic 6 s acap dump -> CLI -> AVI: 78 frames + 149760 samples (= 78 x 1920).
araw dumps need the decoder library.

**Analog playout** (`src/engine/pin_aplayout.{c,h}`, API in `pin_api.h`): there was no playout API at all
(the vendor `MarvinPlayoutAnalog` was a program, not core API), so it is a new object like `pin_player`:
`pin_playout_available(device_id, why)` (`pin_devsel_choose(PINNACLE_OUT_ANALOG)`: Deluxe / 700 / 710),
`pin_playout_start(device_id, opts, &p)` (source `PIN_PLAYOUT_TEST_CLIP` = the flash-and-beep A/V clip, or
`PIN_PLAYOUT_FILE`: 720 x 576 @ 25 or 720 x 480 @ 29.97, uncompressed YUY2 or anything FFmpeg decodes to
4:2:0 / 4:1:1 / 4:2:2, audio resampled to 48 kHz; other sizes refused with the reason, no scaling),
`pin_playout_get_status` (PREPARING / PLAYING / ENDED / FAILED, frames, stand-ins, the image's counters,
the host's lead), `pin_playout_stop`. It takes the unit itself (lock, our firmware, aplay via
`pin_session_load_image`): a session on the unit must be closed first. Its thread: alt 2, PA3 low; streams
and 20 off; SAA7113 out of reset and set up, VPO off (0x11 = 04, read back; every SAA / 20 write through the
`pin_aplay_guard_*` interlocks); ADV7179 reset and MR0-4 / TR0 / FSC for both outputs; codec out of reset
with the AC-link off; FX2OUT 0, chunk 31, parser reset, source host; 20 = RUN | PIXOE | AC-link (| NTSC);
AC'97 2a / 18 / 02; TR0 toggle; 04 = 1; then `pin_anaplay` -> 16 KiB chunks on EP 0x02 / 0x06 (8 in flight
per endpoint: the USB back-pressure paces it), underrun stand-ins only when the queue runs low, the status
block every 200 ms. The sequence is the one `round13-lib.sh r13_playout_config` runs by hand; never run
through the app.

**What remains**
- Hardware (round 13 `analog`): everything above. In particular the codec's no-reset path, the SAA7113
  status in ADC bypass, the stall rule (2 s), ring / queue sizes at 21.6 MB/s on macOS, Windows, Android.
- araw: needs the decoder library built into the package (`PIN_BUILD_DECODER`, nightly Rust); without it
  "Software" falls back to acap with the reason. The `chroma_delay` / `h_offset` units (tenths of a pixel /
  pixels) are passed as decoder samples (guess: check with marvindecode). The decoder's own status (lock,
  tip clip) is not shown.
- Playout: the CLI has `--playout FILE|avsync|avsync-ntsc` (2026-12-19 evening; set-up order proven on
  the 700, section 12); no GUI panel yet; file playout has no scaling and no 32 kHz DV audio test.
- Concealment / counters: no GUI surface (by design for now); the CLI has no options for them (settings
  file only).

## 6. Tests and replay coverage

- New: `test_pin_mode` (table per model, manifest policy, file search), `test_pin_dvunits` (DV exact,
  join / tail dropped, 1394 loss of whole frames, USB loss, HDV units / PID switch, discard),
  `test_pin_dvlink` (reader split, ring, loss marker, overflow), `test_pin_dvsynth` + 3
  `dvusb_roundtrip_*` (package D-B: the synthesizer bit-exact through pin_fpkt + pin_dvrec).
- **Replay coverage, what changed**: every replay test that ran on a vendor EP 0x88 dump now runs on a
  dv image USB dump made from the same sources (`make_dvusb` replaces `make_ep88`; `dvusb-*.bin`
  replaces `ep88-*.bin`: pal, ntsc, pal-ntsc, dv-hdv-dv, dv-stray, hdv-pid, pal-48k-32k, hdv-dv,
  pal-black-pal, black), through the same pin_fpkt -> pin_dvunits path as the live link, so the
  DV/HDV analysis (dv_error / hdv_error, frame-error stats, retry, scene split, mixed formats) keeps
  its coverage on the new path. `test_replay_dv_loss` / `test_replay_hdv_loss` build their lossy dumps
  with `pin_dvsynth` (1394 drops: DBC breaks) instead of `ep88_synth.h`. `test_replay_dv_baseline`
  compares with the source `.dv` instead of `replay_reassembler`'s output. Removed with the vendor
  format: `reassembler_ep88_*`, `test_reassembler_{mixed,loss,holes,blocks}` (the reassembler's own
  vendor-layer and sequence-placement tests; DV assembly is now `pin_dvrec`'s, covered by
  `test_pin_dvrec` / `test_pin_dvsynth`), `test_analog_assembler`, `test_fx2` (vendor FX2 download),
  `pinnacle_1394_vendor` (golden EP 0x02 bytes), the EP 0x84 parts of `test_p1394`, `test_render_*`,
  `test_rawcap_stream`. Not covered any more: the old reassembler's DV <-> HDV switch cool-down against
  stale ring contents (the new transport has no ring to re-read) and sequence-level hole placement
  (pin_dvrec places by block ID).
- Release ctest in this worktree: see the package report (all pass except `pin_images`, which needs
  the manifest regenerated for FX2 firmware 0.5 from main: the lead's step).

## 7. Needs hardware (`scripts/hw/round13-app.sh`)

Prerequisites: images built, manifest regenerated, a build of this branch.

1. `open` on a freshly replugged **500 and 700**: takeover without re-enumeration on **macOS**; the
   device list shows the same serial before and after; dv loads; link up. Then on **Windows** (WinUSB
   binding kept) and **Android** (USB permission kept across the takeover: no new permission prompt,
   no `USB_DEVICE_DETACHED`).
2. `open` on the **Deluxe**: RAM load + re-enumeration followed on its port path (macOS, Windows);
   Android: refused for `fd:N` with the message (expected).
3. `reopen`: our firmware found running, nothing loaded; the dv image loaded again.
4. `where`, `modes`: the source's name, oPCR connection, async AV/C over the tunnel (SPECIFIC
   INQUIRY answers, TRANSPORT STATE polls).
5. `capture` / `rewcap` / `retry` with a DV camcorder or deck (and the Deluxe's virtual deck): frame
   counts, 0 dropped on a clean tape, errors only where the tape is damaged, the rewind-then-PLAY flow,
   retry re-reads; compare a clean section byte for byte with `MarvinFpgaTool fw-dv-capture`. Includes
   the dv rev 4 recheck (pauses, watchdog restarts in the log as `dvlink: ...: IR restarted`).
6. `hdv` if an HDV source is available; `unplugfw` (bus change ends the capture with its reason).
7. `analog`: through the app now (§5): an optional replayed dump (`ANALOG_DUMP`), then acap on composite and
   S-Video and araw (S-Video PAL), 20 s each from a running source; GUIs: S-Video / Composite enabled.
8. 510 / 710 when available: the same `open` (untested with our firmware).

9. `guidheld`: the GUID check after another driver wrote a FOREIGN value into PCI config 70/74 since the
   box was powered (500/700: one POWER cycle + reload, then ours; Deluxe: refused with "replug"). `open`
   after a vendor-driver power-up (the vendor driver writes our value): "GUID check ours (dv, 0 power
   cycle(s))", no power cycle.
10. `usbab`: per read size (512 B, 4 KiB, 16 KiB at the same queued time, §10): AV/C round trips with the
    deck stopped (`--list-play-modes`; log `p1394: AV/C response .. in N ms`), then a 60 s DV capture.
    Pass: no AV/C timeout, 4 / 16 KiB idle round trips within ~5 ms of 512 B's (needs the ZLP firmware;
    without it 4 / 16 KiB may stall, which is the "before" of this A/B), captures equally clean.
11. Deluxe EEPROM refusal: not provoked on purpose (it would need a failing EEPROM read); the unit test
    covers it.

Decided 2026-12-19 (§9): aplay on the Deluxe, no power cycle in the normal open, phones acap only, no
Deluxe GUID fallback, the USB queue policy (§10).

## 8. Pre-hardware review fixes (2026-12-19, offline)

A review of the open path and the DV link before round 13. What changed, per finding:

- **B1, the Deluxe I2C bus.** `pinnacle_bringup_i2c_khz` (Deluxe 100 kHz, others 400) is set with I2C_SPEED and
  read back right after our firmware answers, before any I2C transfer of the open; a mismatch refuses the open.
  Firmware default change pending (fx2-own-firmware.md §19, datasheets missing). `round13-i2c400.sh` dumps and
  compares all 128 EEPROM bytes and needs `DELUXE_400K_OK=1` for 400 kHz on the Deluxe; `round13-app.sh` stops
  on a Deluxe log at 400 kHz. **Superseded 2026-12-19 by the I2C policy below (fw 0.7).**

**I2C policy (fw 0.7, 2026-12-19; fx2-own-firmware.md §21).** Every model's bus runs at 400 kHz, the MovieBox Deluxe
too: its ID EEPROM is an ST M24C01-W (400 kHz at 2.5-5.5 V) and the owner measured VCC 3.3 V and 2.7 kOhm pull-ups
(VIH 2.31 V against a 3.3 V high; tR 300 ns only at ~131 pF, the bus is ~50-70 pF, a guess). The bring-up sets the
speed with I2C_SPEED and reads it back before any I2C transfer of the open (unchanged); the policy is
`pinnacle_bringup_i2c_khz` (400 everywhere). **Fallback** if a Deluxe misbehaves at 400 kHz: settings
`[USB] deluxe_i2c_khz=100` (read by `pin_session_bringup_init` for the capture session and the analog playout;
100 or 400, anything else ignored; other models ignore it); the log shows `bringup: I2C 100 kHz (..., settings
override)`. No GUI control (a diagnostic setting). Unchanged safety rule: no EEPROM write path exists (the firmware
refuses every I2C write to 0xA0-0xAF; the Deluxe GUID read sends one address byte). The round-13 scripts dump all
128 ID-EEPROM bytes before and after every Deluxe run and stop on any change (`scripts/hw/deluxe-ee-guard.sh`).
- **S3, exactly the embedded build.** The takeover stamps an image id (first 8 bytes of SHA-256 over the image's
  used bytes, INFO block excluded) into INFO bytes 24-31 (`pinnacle_fx2fw_image_id`; default on, the tool's
  `fw-load` too). The firmware never reads INFO bytes 18-31 and returns all 32 as loaded, so fw 0.5 needs no
  change. At the open a running firmware of ours whose INFO lacks this build's id is reloaded (GUID from its
  INFO block on the 500/510/700/710; the Deluxe reads its ID EEPROM afterwards). A firmware of ours built for
  the other board is refused (it was a dead clause that went on as "already runs").
- **GUID.** The app's takeover refuses the load when the vendor firmware gives no GUID (`require_guid`):
  without it the FireWire side would publish a fallback GUID shared by every such unit on the bus.
- **S1, IR ring.** The 3-byte loss marker and the record after it are checked for space together (the old check
  could overrun the ring by 3 bytes and then loop in `take_iso`). Test: a ring of exactly 3 records, full.
- **S2, two boxes.** `pin_dvlink_poll_async`'s record buffer and `take_iso`'s record buffer are per link (were
  `static`). Test: two links on two threads, 40 DV frames each, exact; clean under TSan.
- **S4, bus reset.** The source's GUID (bus info block) is read when it is connected; after a reset it is looked
  for by GUID (old node ID first), and the connection is re-established with an increment when the reset cleared
  the plug's count (count 0); a count that survived is left alone (guess: a device that keeps it). A source that is
  gone, or a failed restore, clears `connected`, so the release never touches another node's plug, and
  `p1394_disconnect` never decrements a count of 0. From memory, the standards folder being empty: IEC 61883-1
  (connections restored by their owner within 1 s of a reset) and Linux `cmp_connection_update()` (re-runs the
  establish lock after a reset; its check refuses a plug that already counts a connection, which implies the
  count is cleared by the reset). The logic is one core function, `p1394_restore_connection` (with
  `p1394_node_guid`), used by `pin_dvlink` and by MarvinFpgaTool `fw-dv-capture` (`dvc_bus_reset`, which had
  the same bug); unit-tested against the tunnel's OHCI model (count 0 -> 1, a kept count left alone, wrong
  GUID = gone, no decrement from 0). On hardware: round 13 `unplugfw` and a bus reset by plugging a second
  node mid-capture.
- **S5, FCP write responses.** `dv_loop` serves the bus first (`pin_dvlink_service(0)`: queued event records,
  owed write responses) before taking IR records and before the watchdog's I2C reads. Timing log per answered
  FCP write: `p1394: FCP write response tl=.. to ....: event 0x.., N ms after the write arrived (max M)`
  (`owed_answered`, `owed_last_ms`, `owed_max_ms` in `pinnacle_1394_t`). Round 13: collect these lines; the
  camera's split timeout is about 100 ms (guess from IEEE 1394 SPLIT_TIMEOUT default).
- **S6, abandoned reader.** A reader thread that does not stop within 5 s marks the link abandoned: it is never
  brought up again and `pin_dvlink_free` leaks it (logged, `pin_dvlink_abandoned()` counts them) instead of
  freeing memory and a mutex the thread may still use.
- **pinnacle_fpkt read loop.** Completions run in whichever thread handles libusb events (also a synchronous
  EP1 transfer on another thread); the loop's state (`queued[]`, stats, parked flags) is now under a mutex.
- **Packaging.** `build.sh --no-source-images` / `build.ps1 -NoSourceImages` (`PIN_IMAGES_FROM_SOURCE=OFF`),
  passed by the three package scripts; build.sh/ps1 always pass the option explicitly so a package build does
  not stick to the next development build; Android always OFF.

## 9. Owner decisions 2026-12-19 (offline, unit-tested; nothing on hardware)

1. **aplay on the Deluxe: allowed.** The mode table already followed `analog_out` (700, 710, Deluxe);
   `test_pin_mode` now checks Deluxe / 700 / 710 yes, 500 / 510 refused ("no analog outputs"). Docs
   that said "700/710 only" fixed (aplay-image.md, own-bitstreams-plan.md, board-unknowns.md).
2. **No power cycle in the normal open; a GUID check after a FireWire image instead.**
   `pinnacle_bringup_load`: the unconditional POWER cycle (0.75 s) is gone (`power_cycle_first` removed).
   After dv or dvout (mode table column `fw1394`) is loaded and answers, `guid_verify`: the mode's
   streaming alt (column `stream_alt`: 3 for dv, 2 for dvout), PA3 low (the
   image's PCI layer runs only then), `p1394_tunnel_guid_check` (layer on, a bounded readiness wait on PCI
   config 00, our GUID in the vendor driver's order written
   into PCI config 70/74, read back, layer off; the same write / verify the link init's `program_guid`
   uses, now `guid_write_verify`), PA3 high and alt 0 again (a POWER cycle or a load needs alt 0). The decision is `pinnacle_bringup_guid_verify`
   (pure, with the hardware steps as ops): held = ours -> go on; another value -> on a board with the
   POWER op (500/510/700/710) one POWER cycle, the same image loaded again, checked again; still
   another value -> refused "unplug ... plug it in again" (`ERR_NOT_READY`); no POWER op (Deluxe) ->
   refused at once with "replug" and the held value. `b->guid_result`, `guid_held_*`,
   `guid_power_cycles` keep the result; the log has `bringup: GUID check ...`. Option `b->guid_check`
   (default 1). Analog modes skip it. The link init keeps its old behaviour (a held GUID is used, with a
   warning) for the tools.
   **GUID order (owner 2026-12-19, decided): the vendor driver's.** The vendor driver writes
   70 = bswap(stored hi), 74 = bswap(stored lo), the IEEE halves swapped (round 4, 700: `03969536
   00308d12`, host-1394-transport.md section 11). `p1394_tunnel_guid` (one function, comment states
   why) publishes exactly that: PCI config 70/74, OHCI GUIDHi/Lo and the bus info block of our config
   ROM (built from the same words, which the round-4 ROM reads of a vendor-driven box matched). So a box
   that ran the vendor driver on the same power-up already holds our value: the check says "ours", no
   power cycle. The company-id slot of the bus info block then holds chip-id bytes (`039695` on the
   700), non-standard but unique per box. The check still catches a foreign value (e.g. a Deluxe's
   shared constant GUID `ffff0101 0909a4a4` from the vendor firmware). Label-style serials come from
   the EEPROM GUID, not these registers; peers' GUIDs (`p1394_node_guid`, restore connection) stay as read.
   **Where the vendor order helps (review S4):** only on the 500 / 510 / 700 / 710, whose vendor
   firmware reads the box's own GUID. A Deluxe that ran the vendor driver on the same power-up holds the
   vendor firmware's constant `ffff0101 0909a4a4` and still needs a replug (no POWER op). And a box that
   ran an earlier build of ours that published the IEEE order (before 2026-12-19) on the same power-up
   now holds a "foreign" value: one POWER cycle (500 / 510 / 700 / 710) or a replug (Deluxe).
   **Readiness (review S1):** the check used to start ~10-20 ms after the PRST# release, in alt 0, with no
   probe that the chip had left reset. Now it runs in the mode's streaming alt (on the Deluxe the firmware
   sets the mode lines PD5 / PD6 per alt, and alt 0's pattern was never used with the FireWire chip
   active), and `p1394_tunnel_guid_check` first reads PCI config 00 until it answers `cfg.pci_id`
   (581111c1, Agere FW322/323; (guess) the Deluxe's FW323-06 gives the same) for at most
   `cfg.pci_ready_ms` = 1000 ms (from memory of PCI 2.2: a device may need up to 2^25 clocks after RST#).
   A master abort, 0 or ffffffff is "not ready yet"; another id is an error at once; no answer within the
   bound is an error (log `did not answer within`). A bounded wait on a defined condition, not a retry.
   Log `the FireWire chip answered after N ms` when it had to wait. The image's identity is not read
   again there: `load_bytes` already checked registers 00-01 (magic, design id).
   **Hardware unknown:** the check runs with PA3 low and streams off; every earlier run did PCI cycles
   with streams on. The I2C entry path does not need streams (replies over I2C 33-3a), and events while
   streams are off are discarded and counted (dv-image.md section 2), but this exact state is untested
   (round 13 `open`).
   Tests: `test_p1394_tunnel` `test_guid_check` (OHCI model: fresh chip, vendor-written value = ours, foreign value held,
   power cycle frees it, grant failures, layer off afterwards; a chip slow to answer (master aborts), 00
   reading 0, never ready (bounded, nothing written), another device id); `test_pin_bringup_guid` (no
   cycle when ours, one cycle then ours, Deluxe replug, still differs, failures).
3. **Phones: acap only.** A platform rule in the core's mode table (column `phone`): araw is not offered
   on PINNACLE_PLATFORM_PHONE (`pinnacle_platform_build()`: `__ANDROID__`, or `PIN_FORCE_PHONE` for the
   test). `pinnacle_mode_image` (and so `pinnacle_bringup_load`) refuses it there with "not offered on
   phones (analog capture uses acap there)"; `pinnacle_mode_image_on(model, mode, platform, ...)` for
   any platform. API: `pin_capture_image_available(PIN_CAPTURE_IMAGE_ACAP / _ARAW, why, cap)`. Tests:
   `test_pin_mode` (desktop + both platforms explicitly), `test_pin_mode_phone` (the same test with
   pinnacle_mode.c built with PIN_FORCE_PHONE), `test_pin_ui_api` (the API). The analog session wiring
   asks it where §5 says.
4. **Deluxe ID EEPROM read fails: the open is refused.** `read_guid_deluxe` lost both fallbacks (the
   constant FX2 RAM 0x78 GUID, and a GUID left in our firmware's INFO block); the decision is
   `pinnacle_deluxe_guid_from_ee` (tested: read, not read, blank, copies differ), the reason goes to
   `dev->guid_why`. `pinnacle_bringup_open` refuses any model without a GUID (`ERR_NOT_READY`, message
   names the EEPROM and says replug). Side effect: the device list of a *blank* Deluxe (no firmware yet:
   its EEPROM cannot be read) shows no serial instead of the constant "(not unique)"; once our
   firmware runs it shows the real one.

## 10. USB stream queue policy (owner 2026-12-19)

`pinnacle_mode_usbq(mode, platform, transfer_bytes, queued_ms, &q)` (src/core/pinnacle_mode.c): one
table row per mode, transfer size and the host stall the queue must cover. The images put whole
512-byte packets on EP2 and EP6 (whichever has room), so per endpoint = rate x time / 2.

| Mode | Size | Covers | Rate sized for | Per endpoint (desktop) |
|---|---|---|---|---|
| dv | 4 KiB with a ZEROLENIN firmware, else 512 B (clamped at run time) | 500 ms | 3.7 MB/s | 226 x 4 KiB, or 1807 x 512 B (0.9 MB; was 256 x 512 B = ~70 ms over both) |
| dvout (OUT) | 16 KiB (the image's chunk) | 250 ms | 3.7 MB/s | 29 x 16 KiB |
| acap | 8 KiB | 250 ms | 21.6 MB/s | 330 x 8 KiB (5.4 MB in all) |
| araw | 8 KiB | 400 ms | 11 MB/s coded (uncoded 28: ~160 ms) | 269 x 8 KiB |
| aplay (OUT) | 16 KiB | 250 ms | 21.6 MB/s | 165 x 16 KiB |

- **DV: 4 KiB, ended early by a zero-length packet** (owner 2026-12-19). Packets are fixed 512 bytes
  with a CRC, so the image cannot end a packet short. Before revision 5 a 4 KiB read completed only when
  8 packets had arrived, so while no DV flows (deck commands before PLAY, a stopped tape) an event record
  (AV/C answer, the camera's FCP request whose write response is due within ~100 ms) could wait forever;
  hence 512 B until now. dv revision 5 (dv-image.md section 15) pads a waiting stream after 0.55-1.1 ms and,
  after another 0.55-1.1 ms with no packet, sends a zero-length packet on each endpoint that got data
  (PKTEND), which ends the read: a lone record reaches the host within ~2.2 ms. During capture packets
  come every ~0.14 ms and no ZLP is sent (a trickle stream below ~0.9 MB/s can get ZLPs between its
  padded packets: harmless, dv-image.md section 15). `pinnacle_fpkt_read_loop` takes zero-length completions as
  normal (counted: `zero_length`, `short_transfers`; dvlink summary line) and resubmits.
  **Needs the FX2 firmware with ZEROLENIN on EP2/EP6 in alt 3** (EPxFIFOCFG 0x4C; fw up to 0.5 writes 0x48
  and the FX2 then ignores PKTEND on an empty buffer): pending until `fx2fw/` can be rebuilt
  (fx2-own-firmware.md section 19). Without it a read larger than 512 B LOSES data at idle, not only
  time (review S2). A runtime check, no compile-time switch: the firmware advertises
  `FX2FW_FEAT_ZEROLENIN` (0x80) in its PROBE reply (`pinnacle_fx2fw_has_zerolenin`); without it
  `pin_dvlink_new` clamps DV reads to 512 B with more transfers, same bytes queued
  (`pinnacle_mode_usbq_fw`; log `dvlink: DV reads .. -> 512 B`, and always `dvlink: FX2 firmware ZEROLENIN:
  yes|no`), also over a `[USB] dv_transfer_bytes` override. Note: `session: USB queue for dv` logs the
  value asked for, before that clamp. 512 B stays the fallback setting (`[USB] dv_transfer_bytes=512`).
  The round-13 `usbab` A/B (512 B / 4 KiB / 16 KiB) measures AV/C round trips with the deck stopped and a
  capture per size (log line `p1394: AV/C response .. in N ms`); it refuses to run on a firmware without
  ZEROLENIN.
- **Limits:** phones at most 8 MB for both endpoints (Android usbfs: `usbfs_memory_mb`, default 16 MB for
  all usbfs users of the system); elsewhere 64 MB; at most 8192 transfers per endpoint (guess: libusb's
  darwin backend sends a Mach message per submit, WinUSB an overlapped request; nothing above 256 was
  run). Linux usbfs turns reads over 16 KiB into scatter-gather (docs/reference/analog.md); all sizes here are at
  most 16 KiB. `q.capped` says when a limit cut the depth.
- **Overrides:** settings `[USB] <mode>_transfer_bytes`, `<mode>_queued_ms` (e.g. `dv_transfer_bytes=4096`),
  read by `session_usbq` in pin_session.c (logged: `session: USB queue for dv: ...`). MarvinFpgaTool keeps
  its own flags (`--transfers`, `--transfer-kb`, `--pause-ms`), and the stall tests keep their short queues.
- **Used by:** `pin_dvlink` (cfg `transfers`, `transfer_bytes`; 0 = the policy). The analog source and
  dvout take theirs from `session_usbq` when they are wired (§5).
- **Summary:** `dvlink: USB reads N x B per endpoint (~T ms of DV over both); longest with none queued:
  EP 0x82 a ms, EP 0x86 b ms; transfers ..., bytes ...` at every link stop (the INFO log).
- History respected: docs/reference/analog.md "USB transfer size matters" (vendor firmware, Intel xHCI: 64 KiB+
  lost data, 8 / 4 KiB none, depth was not the issue; the root cause there was CPU idle states);
  phase2-dv-capture.md (fw-dv-capture 256 x 512 B).


## 11. USB threads and vendor-era lessons (2026-12-19, offline; ctest only, not run on hardware)

Owner rules: **"the USB thread is only for USB"** (no file I/O, encoding, logging floods or anything that
can block there), and **keep every improvement made with the vendor bitstream / firmware** (removed with
the vendor stream code in 644783a). Lead's hardware result before this change (510, Mac, acap composite
300 s, Deluxe bars): M1 without files 0 lost / 0 drops / 0 VDROP / 0 fill; M2 with `--out` + `--raw` 16
"lost", 189 FPGA drops, 141 VDROP, 20,618 samples filled in 3 gaps. So on the Mac the synchronous writes
were the cause (acap-image.md 17.6).

### 11.1 What runs on which thread now

| Path | USB thread does | Moved off it |
|---|---|---|
| `pinnacle_fpkt_read_loop` (core) | reap, count, copy into a `pin_usbring` (cfg `ring_bytes`) or call `cb`, resubmit | `cb` and `tick` on the loop's **worker** (`pin_thread_create_normal`), fed in arrival order |
| MarvinFpgaTool `run_stream` (fw-stream, fw-acap-capture, rate, pinmon, trace) and fw-1394 / fw-dv-capture (`usb_main`) | the copy | pin_fpkt (CRC, merge), records, AVI / WAV / `--raw` / `--out` writes, DV files: worker. `--ring-mb N` (default 64), `--ring-mb 0` = the old way for A/B |
| `pin_dvlink` (app DV) | the copy | pin_fpkt parsing on the worker (ring 8 MB, ~2 s of DV) |
| `pin_asrc_anacap` (app analog) | `pin_usbring_put` only (no worker in the loop: its ring is the hand-off; the run thread takes) | already off; its private ring replaced by the core's `pin_usbring` |
| `fw-aplay-out` (tool, OUT) | was: generated the records in the completion callback (`ao_get`), printed there, polled I2C on the event thread | dedicated event thread `ao_events` (boosted, events only); `ao_cb` takes a ready chunk or parks the transfer (`host_empty`); the main thread generates (`ao_fill`), resubmits parked ones, polls, prints |
| `pin_aplayout` `od_events`, `pin_dvout` `fdo_writer_main` (OUT; fw-dv-out and the app) | events / chunk copies only (already) | nothing to move; boosted now |

`pin_usbring` (src/core/pin_usbring.c): one producer, one consumer, records `[u32 len][u8 ep][u64 arrival
ms][data]`. The producer never waits: no room = the transfer is thrown away and counted (`overflows`,
`overflow_bytes`; loop stats `ring_dropped_*`; the tool prints `ring drop` per second and fails the run
with exit 4). Only a replay ring (`block`) waits, and `close` releases it. A put after `close` is still
stored when it fits (the reads cancelled at the stop arrive after the source's `streams_off` closed it).
The worker's `tick` (pin_fpkt_poll) runs only when the ring is empty (or 1 s overdue), so a missing packet
is never given up while its data sits in the ring.

### 11.2 Stop artefact

- `on_xfer` delivers the data of a read cancelled at the stop (`LIBUSB_TRANSFER_CANCELLED` with
  `actual_length > 0`; counted in `cancelled_bytes`). libusb fills `actual_length` there on Linux (usbfs)
  and, as far as the darwin backend's code goes, on macOS; to be confirmed by the A/B (summary line
  `cut by the stop (delivered) A / B bytes` > 0).
- `pin_fpkt` counts the gaps decided only by `pin_fpkt_flush` as `cut_at_stop` (still in `lost`): the
  tool prints `N lost ... (M more cut at the stop)` with `lost - cut` and fails only on that;
  `pin_anacap` puts them in `packets_cut` (not `packets_lost`) and its summary's edges. Test:
  test_pin_fpkt `test_cut_at_stop` (the round-13 pattern: one endpoint's last read missing).
- 2026-12-20 (end-to-end run on main 9d18f08, araw composite on the 500): `audio ... fill 124 in 15 gaps` with
  `packets cut at the stop 15` (acap 0 / 0): the flush still delivered the packets the other endpoint sent
  past the cut, so each cut packet became a record hole and an audio gap filled with silence, counted as
  gaps. In that run the capture had stopped (file closed) before the stream ended, so the fill reached no
  file; but a stream that ends while a capture is open (input switch, close, standard restart: the source's
  run returns before `capture_end`) emits its last slots into the file, and with a longer cut one of them
  carried the fill (test_pin_anacap `run_stop_cut`, 400 packets: a slot with `A_FILLED`). Fix at the root:
  `pin_fpkt_flush` ends the stream at the first missing packet above the lowest endpoint's last one; it and
  everything behind it (missing or held) is `cut_at_stop`, nothing of it delivered. A gap every endpoint got
  past is still an ordinary loss. Tests: `run_stop_cut` (araw 40 / 400 packets, acap 40: fill 0 in 0 gaps,
  no slot filled, `packets_cut` >= the cut ones, `packets_lost` 0), test_pin_fpkt (`test_cut_at_stop`, and
  the random-loss runs expect the stream to end at such a cut).

### 11.3 A held USB thread is visible

`pinnacle_fpkt_loop_stats_t`: per endpoint `max_gap_ms` (longest between two **full** completions in a
row, so an idle stream does not count), `max_cb_us` (longest inside one completion), `max_events_gap_ms`
(longest between two returns of `libusb_handle_events` on the loop thread), each with the wall clock
(`*_at`, `pinnacle_fpkt_wallclock`); window copies for a per-second line (`pinnacle_fpkt_loop_window`).
`pinnacle_fpkt_loop_summary` gives one line: tool summary, `analog:` and `dvlink:` INFO logs (WARN when
the ring dropped); `pin_dvlink_stats_t` has `usb_max_gap_ms`, `usb_max_cb_us`, `usb_max_events_gap_ms`,
`usb_ring_dropped_bytes`. Reading a held thread: a big `usb gap` on **both** endpoints with a small `ev`
= completions held outside the loop thread (OS completion path); a big `ev` = the loop thread itself
was held; a big `cb` = our own work in the completion (should now be a few us).

### 11.4 Queue table in the tools

`pinnacle_mode_usbq_pick(mode, platform, transfers, transfer_bytes, &q)`: the row with the tool's flags as
overrides. fw-acap-capture uses it (acap: 330 x 8 KiB per endpoint, ~250 ms; araw 269 x 8 KiB, ~400 ms)
instead of 16 x 64 KiB, and prints `USB queue: ...`; `--transfers` (now 1..8192) / `--transfer-kb`
override. Desktop Linux: the total is capped at 14 MB (usbfs_memory_mb, 16 MB per system by default; the
vendor code kept 4 MB). Tests: test_pin_mode (pick rows, overrides, the Linux cap under `__linux__`).

### 11.5 Vendor-era lessons (removed code read at 644783a^)

| # | Lesson | Before | Now | Status |
|---|---|---|---|---|
| 1 | Boost the thread that runs `libusb_handle_events` (MMCSS "Capture" / user-interactive QoS / SCHED_FIFO 10 or nice -10) | pinnacle_analog.c:1005, pinnacle_stream.c:638, pin_rawsrc.c:357, pinnacle_render.c:981, pout_hw_session.c:414, pout_hw_link.c:597 | **was missing everywhere**; now pinnacle_fpkt.c:675 (all read loops; cfg `no_boost`), pin_aplayout.c:181 `od_events`, pin_dvout.c `fdo_writer_main`, marvin_fpga.c `ao_events` | ported |
| 2 | Linux: `/dev/cpu_dma_latency` = 0 or a keep-busy core (C-state exits were the real loss cause, analog.md "Power saving") | inside `pin_thread_boost` | same call as 1; `pin_host_perf`'s "keeps one core busy" text and `pin_set_cpu_keep_busy` are true / effective again | ported |
| 3 | macOS: the thread that completes transfers gets USER_INTERACTIVE QoS once | pinnacle_analog.c:855 `slot_cb` | pinnacle_fpkt.c:528 `on_xfer` | ported |
| 4 | WinUSB RAW_IO on the IN pipes while idle before the first submit, off at the end | pinnacle_analog.c:973 `set_raw_io` | pinnacle_fpkt.c:687 / :816 (`stats.raw_io`, `RAW_IO` in the summary) | ported; **on hardware (510, Windows, 11.7)**: every acap / dv read loop reports `raised, RAW_IO` |
| 5 | WinUSB PIPE_TRANSFER_TIMEOUT 3000 ms on OUT pipes (a killed process leaves the unit "in use" otherwise), after the last alt change | pinnacle_render.c:775 | pin_aplayout.c:123 `od_setup`; pin_dvout.c `fdo_pipe_timeout` after both alt-2 selects | ported (fw-aplay-out: not, the tool's alt is set by `--alt`); **on hardware (510, Windows, 11.7)**: fw-dv-out logs `driver-side transfer timeout 3000 ms on 2 endpoint(s)` (libusb 1.0.30 x64: the handle search finds WinUSB's handle) |
| 6 | Per-platform transfer size: Linux 4 KiB, macOS 64 KiB (8 KiB cost ~15 % of a core in the darwin backend), Windows 8 KiB | pinnacle_analog.c:790-845 | table: 8 KiB on every desktop (owner decision §10) | **Windows: 8 KiB kept** (measured 11.7: 4 KiB ~1.6x the CPU of 8 KiB, 64 KiB about half; all lossless); macOS / Linux: still open, measure the CPU there the same way before adding a row |
| 7 | Stay inside usbfs_memory_mb | pinnacle_stream.c:391 (4 MB) | pinnacle_mode.c:135 (14 MB on desktop Linux) | ported |
| 8 | A failed initial submit: run with what was queued ("only N of M"), fail only with none | pinnacle_analog.c:896, pinnacle_stream.c:643 | pinnacle_fpkt.c:720 (`queued_at_start`) | ported |
| 9 | `libusb_handle_events`: INTERRUPTED is no error, anything else ends the loop, logged | pinnacle_analog.c:1028, pinnacle_stream.c:689 | pinnacle_fpkt.c:803 | ported: one rule, `pinnacle_usb_events_failed()` (INTERRUPTED / TIMEOUT go on, anything else stops; NO_DEVICE = gone), used by the read loop, the app's playout OUT thread (pin_aplayout.c `od_events`: output marked failed, the producer stops with the reason, PIN_ERR_UNPLUGGED / PIN_ERR_USB) and fw-aplay-out's `ao_events` (RESULT FAIL, the error printed), and the DV playout's OUT writer (pin_dvout.c `fdo_writer_main`, fw-dv-out and pin_dvplay: the run fails with the reason, an unplugged unit = PIN_ERR_UNPLUGGED; transfers that never complete keep the run's state alive) |
| 10 | One thread delivers; the data is handed out off the callback | pinnacle_stream.c:383 | with `ring_bytes` the worker delivers; without it `cb` may still run on a thread doing a sync EP1 transfer (anacap's `ring_put`: harmless) | ported where it matters |
| 11 | Nothing but reap / resubmit on the USB thread; frames through a ring, files through `pin_writer` | pinnacle_analog.c:1063 | app: anacap ring, pin_writer; tool: now the worker (11.1) | ported |
| 12 | Threads made from a boosted thread start at normal priority | `pin_thread_create_normal` | the loop's worker uses it; pin_writer, sinks, closer already did | present |
| 13 | Bounded cancel at the stop; leak, never free, transfers that never come back | pinnacle_analog.c:925 | pinnacle_fpkt.c (2 x `PINNACLE_FPKT_CANCEL_MS`) | present |
| 14 | Name the failed status; NO_DEVICE = unplugged, not a stream error | pinnacle_stream.c:396 | pinnacle_fpkt.c:572 (`pinnacle_fpkt_status_name`, `stats.no_device`, the tool prints "the unit is gone") | ported: the session's own code `PIN_ERR_UNPLUGGED` (appended to pin_status_t; Windows' PinStatus mirror too) for a unit gone during a session (stream_failed: was PIN_ERR_NOT_FOUND) and for the playout's OUT side; test_replay_unplug, test_pin_playout |
| 15 | EP 0x84 STALL: clear_halt and resubmit | pinnacle_stream.c:441 | EP 0x84 is gone (events are fpkt records) | not applicable |
| 16 | Reads timeout 0, OUT finite | analog / render | pinnacle_fpkt.c (0), aplayout 2000, dvout | present |
| 17 | Zero-length / short completions counted, resubmitted | dv | pinnacle_fpkt.c | present |
| 18 | No `libusb_reset_device` at open | pinnacle_device.c:221 | pinnacle_device.c:202 | present |
| 19 | Kernel driver auto-detach; BUSY = in use; Android fd options | pinnacle_device.c | pinnacle_device.c:241-281 | present |
| 20 | `timeBeginPeriod(1)`, EcoQoS opt-out | tested (analog.md) | not in code | not applicable: measured no benefit |

### 11.6 Hardware A/B for the lead (before = 2fab139-era binary / `--ring-mb 0`; after = this tree)

`T = MarvinFpgaTool -d ID`. Note `date +%T` at the start; each run must cross several :08 / :38 marks.
Every "after" run should print `USB thread (raised ...)` in the summary.

Mac (510, usb:0-1, Deluxe bars into composite):

| Run | Command | Expect |
|---|---|---|
| M2-before | `$T fw-acap-capture acap.rbf --input composite --secs 300 --out /tmp/m2b --raw /tmp/m2b.raw --ring-mb 0 --transfers 16 --transfer-kb 64` | as the lead's M2 (drops / VDROP / fill at :08 / :38); the per-second `cb` column shows the write stalls (ms-scale) at those marks |
| M2-after | `$T fw-acap-capture acap.rbf --input composite --secs 300 --out /tmp/m2a --raw /tmp/m2a.raw` | M1's numbers: 0 lost, 0 FPGA drops, 0 VDROP, 0 fill; `ring drop 0`; `cut at the stop` 0 and `cut by the stop (delivered)` > 0; queue line `330 x 8192 B` |
| M2-after-64k | M2-after + `--transfers 16 --transfer-kb 64` | 0 drops too (the writes were the cause, not the queue); compare CPU (`top -pid`) with M2-after: the vendor-era note says 8 KiB reads cost ~15 % of a core on the darwin backend |

Linux (500 on usb:1-10, 700 as the source; files on the local disk):

| Run | Command | Expect |
|---|---|---|
| L-before | `$T fw-acap-capture acap.rbf --input svideo --secs 300 --out /tmp/lb --raw /tmp/lb.raw --ring-mb 0 --transfers 16 --transfer-kb 64` | round 13: VDROP every second, endpoints drifting apart |
| L-after | `$T fw-acap-capture acap.rbf --input svideo --secs 300 --out /tmp/la --raw /tmp/la.raw` | 0 VDROP / drops; `packets: EP 0x82` = `EP 0x86`; the log line `fpkt: USB thread priority ...; CPU idle-state limit ...` (if it says "keeping a core busy", the udev rule for /dev/cpu_dma_latency is missing) |
| L-after-4k | L-after + `--transfer-kb 4` | as L-after (the vendor-era Linux value) |

Pass beyond the counters: `rawloss.py` on the after dumps reports per-endpoint steps of 2 only and no
missing sequence numbers at the end. If an after run still shows events at :08 / :38 with `ring drop 0`,
small `cb` and a big `usb gap` on both endpoints at that second, the pause is in the OS completion path
(not our work): then raise the acap row's `queued_ms` (§10, 250 → ≥ 600 ms; acap-image.md 17.7 item 4).
The app: a 10 min analog capture to a file per rig; the `analog: USB thread ...` and `analog: host ring`
log lines must show no drops.

### 11.7 Windows on hardware (2026-12-19 evening, 510 ...03502862 on usb:2-1, nothing connected)

Windows 10 22H2, AMD host (two xHCI controllers), libusb 1.0.30 (MSYS2 UCRT64) on WinUSB, this tree's
`scripts\build.ps1` (ctest 141/141; Windows lacks only the bash / sdcc checks). The two
`VID_2304&PID_0223` nodes Windows lists are **two 510s**, not a stale node: Port 1 Hub 2 = usb:2-1
(...03502862, the test unit), Port 8 Hub 1 = usb:1-8 (...82338660, the Mac rig's 510, now on the
owner's VCR). Both on WinUSB (libwdi INF); the vendor's MarvinBus root device is still installed but
bound to nothing of ours.

| Check | Result |
|---|---|
| Open path (CLI, vendor firmware running) | takeover without re-enumeration, our FX2 firmware 0.7, `I2C 400 kHz (I2CTL 01)`, acap loaded (design 2, HDL rev 4), RAW_IO on; later opens: "0.7 already runs" |
| Listing (CLI) | `usb:2-1 ...03502862`, `usb:1-8 ...82338660` (label style) |
| dv (CLI, no FireWire peer) | GUID check `want 0035730e 00308d12, held .. (ours)`, 0 power cycles; dv rev 5, `ZEROLENIN: yes`, 226 x 4 KiB; node 0 of 1, "no source on the bus". `fw-1394`: GUID = the label serial, S400, root / IRM us (a ROM read of our own node fails: xferStatus 03, no loopback) |
| dvout (`fw-dv-out`, alone on the bus) | 3 of 4 runs RESULT OK (link_init ~280 ms, virtual deck, channel 63, writebacks clean); the first run (right after fw-1394 and a refused `regs`) failed link_init in 1879 ms with "p1394 tunnel: no reply to entry 105 (op 1)": not reproduced (repeat after dv, after dvout, with / without `--play`) |
| No-signal capture (CLI `-i composite --capture`, 10 s) | runs, status "no signal", exit 0, 250 frames written (the SAA7113's own black, Y 24-28); all 253 slots counted **good**, not `black` (open, below) |
| acap test generator, 300 s, `--out` + `--raw` (12.8 GB written) | **0 lost, 0 FPGA drops, 0 VDROP, 0 audio fill**, RESULT OK, endpoints equal (6322096 / 6322095 packets), ring drop 0, ring most held 1.2 of 64 MB; CPU 38.3 s (12.8 % of one core, writes included). Same as the Mac (M2-after) and Linux (L-after) results |
| held-thread stats (that run) | longest between full completions 28 ms (20:36:31, both EPs, `ev` 29 ms: the loop thread itself was held, during the file writes); longest event-loop gap 66 ms (at the start); `cb` up to ~2.1 ms in 43 of 300 seconds (also without files: 2.1-2.2 ms at 4 / 8 KiB, 0.7 ms at 64 KiB; the work is an 8 KiB copy, so most likely preemption of the boosted thread) |
| GUI (dist, `--debug`) | starts, lists both units (usb:1-8 under the owner's name "MV890"), DV / S-Video / Composite enabled (analog engine wired), composite no-signal panel sane, later "Locked · Composite · PAL" on the VCR. It opened usb:1-8, **the remembered unit** (not a GUI bug: below); the label of usb:2-1 in the list and a GUI capture were not checked |
| Unplug | not provoked (no replug allowed; the shell is not elevated for `pnputil /restart-device`) |

Read size, 60 s acap generator runs without files (`--transfer-kb N`, queue ~250 ms; process CPU incl.
~2 s set-up; all six RESULT OK, 0 lost, 0 VDROP, 0 fill):

| Size | Queue | CPU (two runs) | Share of one core |
|---|---|---|---|
| 4 KiB | 660 x 4 KiB | 5.0 / 7.5 s | 8-12 % |
| 8 KiB (table) | 330 x 8 KiB | 4.0 / 3.8 s | ~6.5 % |
| 64 KiB | 42 x 64 KiB | 1.9 / 2.9 s | 3-5 % |

Decision for Windows: **keep 8 KiB** (the vendor-era Windows value, lossless here and in the 300 s run;
64 KiB saves ~2 % of a core, but analog.md's history lost data with 64 KiB+ reads on Intel xHCI).

Fixed for Windows during this round: `pin_swdec.c` `bind()` clashed with winsock's; the decoder DLL is built
with `nightly-x86_64-pc-windows-gnu` when `nightly` (msvc) lacks the GNU target, and named
`marvindecode-<level>.dll` (as `pin_swdec_file_name` / build.ps1 expect: it had never reached dist);
`test_pout_cip_std` read 30 KB past its buffer at full HDV rate (crashed on Windows only); `pout_runner`:
winpthreads ends every timed wait on its 15.6 ms tick (also under `timeBeginPeriod(1)`; measured 100 x
1 ms waits = 1.56 s), so the 1 ms pump gap was 16 ms (each FCP / async request up to 16 ms later); on
Windows the gap is now a `Sleep()` under `timeBeginPeriod(1)` while the runner runs (max gap 2.1 ms).
The core's other timed waits are signalled or >= 20 ms, but any new sub-20 ms timed wait on Windows has
the same trap. MarvinFpgaTool `regs` / `rd` / `wr` / `stream` under our firmware said "needs a physical
USB power cycle" (op 06 is the vendor's): now names the fw-* commands. Windows package: dist less
MarvinFpgaTool (packaging/windows/README.md).

Open from this round:
- No-signal slots count as `good`: the acap source does not mark the SAA7113's free-running black as
  `black` / `no video`, though the session reports "no signal" (the CLI wrote 10 s of black, exit 0).
- ~~The GUI's start-up pick ignored `last_device=usb:2-1`~~ **Not a GUI bug** (guidev, 2026-12-20). The
  edit to `last_device=usb:2-1` was made with the agent's Bash tool, whose sandbox shows (and writes) its
  own copy of `%APPDATA%\PinnacleOSS\settings.ini` (seen there: 734 bytes, old flat keys); Windows
  programs (the GUI, PowerShell) see the real file (2333 bytes). The real file had
  `last_device=6463E804128D3000` (= usb:1-8, ...82338660, labelled MV890) and its mtime is
  2026-12-19 20:52:39.88, the second the GUI opened usb:1-8: so the GUI read the remembered unit,
  opened it and saved it again (`_loading` did not skip the save). Agents: read / edit user
  settings with PowerShell, not Bash. Still fixed from the review: the pick is now the core's
  (`pin_device_pick_initial`, test_pin_devpick; Windows and macOS call it), and a GUI no longer
  takes another unit silently: when the unit asked for (`--device`) or used last time is not
  connected or is in use elsewhere, the info bar says so and which unit was opened instead; a
  `last_device` value this version does not write (older versions', a replay file) is forgotten
  without a word.
- The ~2 ms `cb` on Windows; the one dvout link_init failure.

## 12. App-level hardware checks (2026-12-19 evening, Linux rig: 500 captures, 700 plays out)

Everything through MarvinCaptureCLI (session path, acap = the desktop default), the 700 playing the
source with the new `--playout` verb (section 7 caveat list updated). Results:

| Run | Result |
|---|---|
| acap composite 20 s, bars from the 700 | 500 frames, 0 errors / dropped; slots 504 all good; audio 967,680 samples = 504 x 1920 |
| acap S-Video 10 min to AVI | 15,000 frames, 0 errors, 0 dropped; slots 15,003 all good; LONG / SHORT / sync / CLK / slips 0; audio 28,805,760 = 15,003 x 1920, fill 0; packets lost 0; host ring overflow 0; longest completion gap 3 ms, longest in a completion 1.0 ms (at the start), event-loop gap 57 ms (at the start) |
| acap composite 10 min to AVI | 15,002 frames, 0 errors / dropped; slots 15,006 good; audio 28,811,520 = 15,006 x 1920; packets lost 0; completion gap 4 ms; longest in a completion 3.7 ms (EP 0x86, mid-run) |
| QR-clip drift, S-Video, FFV1, 61 min (new ring) | analog-engine.md 3 "A/V drift through the app": +0.520 ms in every minute, 0.000 ms/h. Capture side: 91,536 frames; slots 91,541 (good 91,533, damaged 6, repeated 2: all at the end where the playout stopped); LONG / SHORT / missing lines / sync / CLK / slips 0; audio 175,758,720 = 91,541 x 1920 (+ edges), fill 0; packets lost 0; ring thrown away 0; longest gap between completions 4 ms, **longest in a completion 430 us** (was 1.0-3.7 ms with the old ring), longest put 424 us of which 417 us waiting for the ring's lock, event-loop gap 55 ms (at the start) |
| araw S-Video 20.5 min, QR clip (2026-12-20, after fixes 7 and 8; the host has Rust now) | 30,753 frames, 0 errors, 0 dropped; slots 30,760 (good 30,759, 1 black = no video at the very start); LONG / SHORT / missing / sync / CLK / slips 0; audio 59,059,200 = 30,760 x 1920 (- tail), fill 0; packets lost 0; longest in a completion 74 us; longest put 48 us (43 us lock wait); decoder library x86-64-v3. QR analysis: 0 missing, 0 duplicate, 0 audio missing; offset **+2.240 ms** constant, 0.000 ms/h; but +36.48 and +13.96 ms in two more 80 s runs: the araw slot grid starts at the stream start, open (analog-engine.md 3) |
| 700 capture (problem 6, S-Video field boundary) | not run: the 700 has no source on this rig |

Handoff-2026-12-19 problems seen / not seen: **3** (one 27 ms completion): not seen again; the longest
was 3.7 ms. **10** (a burst): not seen. **6**: not testable (above).

### 12.1 Fixes from these runs

1. **Field-rate register written every tick** (c654eb4): the session compared the wanted fixed field
   rate with `analog_cfg.fixed_field_rate` but never stored it after `set_fixed_field_rate`, so SAA7113
   register 08 was rewritten and "analog field rate fixed at 50 Hz" logged ~40 times a second (1,010 lines
   in 20 s). Now stored; replay test counts 1-2 such lines.
2. **File playout: audio one frame early, frame 0 silent** (fb8ca71): `pin_playout` pushed at most one
   frame's samples per frame, so a video-first file (our own AVIs) never caught up the first frame's
   audio. Now the audio is pushed up to `pin_anaplay_frame_sample(frames)` from the file's start. Test:
   both interleavings, 0 samples of silence.
3. **MarvinCaptureCLI `--playout FILE|avsync|avsync-ntsc [--playout-time DUR]`** (5b1edfc): analog
   playout through `pin_playout_*`; parser and status text in the core (pin_script, `pin_format_playout_status`).
   On the 700: `--playout avsync --playout-time 15`: 375 frames, 0 underruns.
4. **USB ring lock held during copies** (359b796 instrumentation, 2d6d082 fix): `pin_usbring_put` (the
   SCHED_FIFO USB thread) waited for the ring's lock while the normal-priority consumer, preempted, held
   it during its 8 KiB copy out: a priority inversion inside a completion. Single producer / single
   consumer, so both copies now run outside the lock (the lock guards head / used / counters; a reset
   bumps a generation so a copy that raced it is voided); the lock is priority-inheriting where the
   platform has it (Linux, Apple, Android API 28+). Test: a 48 MiB take held the producer 36.5 ms on the
   old ring, now it does not; a 200k-record race test. The summary shows `longest put` / `of it waiting for
   the ring's lock` so a hardware run can confirm. Hardware (61 min S-Video, host loaded by other agents'
   simulations): longest in a completion 430 us vs 1.0 / 3.7 ms in the two 10 min runs on the old ring.
   **A/B on the 500 (2026-12-20), same load** (10 min acap composite, the 700 playing the A/V clip, six
   busy loops on the 6-core host): old ring (instrumented, `dist-a`): longest in a completion **2,938 us**,
   longest put 2,933 us of which **2,931 us waiting for the ring's lock**; new ring: longest in a
   completion **164 us**, longest put 157 us (73 us lock wait). Both 15,000 frames, 0 errors, 0 lost.
   The remaining wait is the holder's few counter updates (PI-boosted); 417 us once in the 61 min run
   under heavier foreign load.
5. **Playout OUT queue** (f7eae58): 8 x 16 KiB per endpoint (~12 ms lead) underran under host load (other
   agents' simulations on all 6 cores): 14,455 late lines in 6.5 min, seen in the capture as 57
   missing / undecodable frames and 301 frames of missing audio. The queue now comes from the mode table's
   aplay row like every read path (`pin_session_usbq`, now public; 250 ms over both endpoints = 165 x
   16 KiB each; settings `[USB] aplay_queued_ms`). Lead ~4,060 lines. Run 2 (61 min, load average 4-14):
   0 underruns for 15 min, then **one** event at 15:00 of the playout: 41,859 late lines within ~3 s
   (lead went -4,078 / -6,286 lines, i.e. the playout thread was off the CPU for 2-3 s at load average
   12.8), none after. A 250 ms queue cannot cover a multi-second hold; (9ffc4f5) now logs every pass of
   the playout loop over 100 ms with where the time went (source / lines + USB / status poll / sleep), so
   the next one says whether it was the file read, the decode or scheduling. **Open:** the playout loop
   (decode + line build) runs at normal priority on purpose (USB threads only do USB); whether the hold
   was the scheduler or the disk is not known yet. Check with the new log (5 min `--playout qr.mkv
   --playout-time 5:00` while the host transcoded and ran simulations, load average 11): 0 underruns,
   longest pass 41 ms (source 19, lines + USB 10, status poll 15 ms), none over 100 ms.
6. **Cut file playout ended in silence** (c74621b): with `--playout-time`, the last frame's audio stored
   after its picture was never read: 1,536 samples of silence at the end (seen on the 700). Now the source
   reads on to the next picture before the end. Test: cut after 8 frames, both interleavings.
7. **araw never loaded after acap** (c7634eb): the session's switch to the software decoder loaded araw
   with acap's capture alt still selected; the FX2 firmware refuses FPGA_BEGIN outside alt 0 (STATE):
   "loading the FPGA image araw failed: STATE (nSTATUS 0, CONF_DONE 0)" every time. `pinnacle_bringup_load`
   now selects alt 0 first. Checked on the 500.
8. **`--decoder software` was dropped or came late** (bc2665d, b68fdd0): set right before a capture start
   the choice was checked only after the posted commands, so the capture ran on acap without a word; and
   the script runner brought the input up on acap before applying a `--decoder` given before the first
   action, then switched. Now the session checks the choice before the posted commands and logs a switch,
   and the runner applies a pre-step `--decoder` before the input comes up (araw at once). Replay tests:
   decoder set + capture start at once = 1 switch before CAPTURING (0 before); a script with `--decoder
   software` = 0 switches (1 before).
9. **Playout start underran** (8ce6c88): the streams went on before the source's first pass, so a slow
   first read / GOP (37 ms in the source at 11:31) showed as 701 underruns at the start. The timeline now
   starts after the first pass has filled pin_anaplay. On the 700: 0 underruns on four uncached copies.
