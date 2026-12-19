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
  - every open raises PA3 (`pinnacle_fx2fw_open`), sets the model's I2C speed and reads it back (§8 B1:
    Deluxe 100 kHz), then the GUID is read (INFO block / the Deluxe's ID EEPROM). The boot EEPROM is
    never written (core guard and firmware unchanged).
- **Image per mode** (`pinnacle_bringup_load`): the mode's image (table below) is looked for by its
  file name in: `pin_set_firmware_dir()`, settings `Paths/firmware_dir`, `firmware/` next to the core
  library, `firmware/` next to the executable, then (development builds, CMake option
  `PIN_IMAGES_FROM_SOURCE`, default ON) the source tree at the manifest path. It must be the listed
  bytes for that name (`pin_image_verify`, else refused with the reason). Before the first load of an
  open that loaded our firmware: a POWER cycle (FPGA and FW3226 start clean; a GUID a vendor driver
  left in the FW3226 is cleared; the Deluxe has no POWER op and skips it). Then
  `pinnacle_fx2fw_load_image` (power on, PRST# held, IFCLK switched while nCONFIG is low, PRST#
  released only for dv at 30 MHz: the policy comes from the manifest entry) and registers 00-03 read
  back (magic 4D, design id). A mode whose image runs already is not loaded again.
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
- **Analog**: no analog input in this version (owner accepted). `pin_set_input` refuses S-Video /
  Composite with the new `PIN_ERR_UNSUPPORTED`; `pin_input_available()` says why; the GUIs grey them
  out (§4). The session keeps its whole analog pipeline behind a hook (§5).

## 2. Mode / image table (`src/core/pinnacle_mode.c`)

| Mode | Image (manifest name) | Models | State |
|---|---|---|---|
| DV (DV/HDV capture) | `dv` (design 1, 30 MHz, PRST# released) | all | wired (session) |
| DVOUT (playout + virtual deck) | `dvout` | all | **reserved**: phase 3, separate image (another package); refused "not in this version" |
| ACAP (analog capture) | `acap` (design 2, 48 MHz) | all | image + engine module (`pin_anacap`, package E); session wiring: next step (§5) |
| ARAW (raw + coder) | `araw` (design 4, 48 MHz) | all | as ACAP |
| APLAY (analog playout) | `aplay` (design 3, 48 MHz) | analog out: 700, 710, Deluxe | engine module (`pin_anaplay`); app wiring later |

Direct LLC (`acap`, `araw`) until the VCR comparison picks between them and the `_pll` builds. The
same image on every model (one FPGA pinout on all boards); a model column goes into the table the
day one needs another image. **aplay on the Deluxe**: the brief said "700/710 only", but the table
follows `analog_out`, which the Deluxe has (it ran aplay on hardware, round 8): **owner to confirm**.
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
  tests, for phase 3 on `dvout`; `pout_out_file` no longer uses `dv_reassembler`.
- **Kept on purpose**: `pinnacle_cfg.*` and `pinnacle_fpkt.*` (the vendor config-channel ops) because
  `pinnacle_read_guid` reads the GUID with the vendor firmware before the takeover (fx2-own-firmware.md
  §12.4) and MarvinFpgaTool's older commands and `fx2-restore-vendor` use them. `fx2-restore-vendor`
  stays a MarvinFpgaTool-only recovery command: it is self-contained (core
  `pinnacle_fx2fw_restore_vendor` + the user's own EEPROM dump in docs/datasheets); the app never calls
  it. The safety guard `pinnacle_cfg_request_forbidden` is unchanged; its test was fixed to the rule of
  commit e3928b9 (at most one address byte for op 02 to 0xA0-0xAF; the test still expected the
  500/700's two-byte random read to pass, a stale expectation, not a code bug).

## 4. API and GUIs

- `pin_api.h`: new `pin_input_available(input, why, cap)`; new status `PIN_ERR_UNSUPPORTED`
  (appended, ABI-compatible). Everything else unchanged (`pin_set_firmware_dir` now points at our
  images).
- GUIs (Windows C#, macOS Swift, Android Java/JNI): the S-Video / Composite choices are disabled with
  the core's reason (tooltip / caption), a saved or scripted analog input falls back to DV; data-driven,
  so the inputs come back by themselves once the core has an analog source. macOS built; Windows and
  Android reviewed but not built here.
- CLI / scripts: `-i svideo|composite` fail with exit 2 and the reason; the replay device accepts
  `.dv`, `.ts/.m2t` and **dv image USB dumps** (`MCDVUSB1`, `src/engine/pin_dvsynth.h`); old EP 0x88
  dumps are refused.

## 5. Analog: the hook (next step, not wired)

`src/engine/pin_asrc.h` is the session's analog source interface: `open(ctx, bringup, cfg)` (load
`PINNACLE_MODE_ACAP` / `_ARAW` with `pinnacle_bringup_load`, set up decoder / codec / image registers),
`set_input / set_standard / set_picture / set_fixed_field_rate / set_audio_gain / get_status /
geometry`, `run(ctx, sink, stats, stop)` (streams on, delivers frames `pin_asrc_frame_t` and audio
`pin_asrc_audio_t` in output order with stand-ins flagged, a `tick` every ~20 ms; streams off on
return), `close`. The session's analog pipeline (preview, meters, writers, counters, signal gaps,
standard re-check, half width) drives it unchanged. Registration: `pin_session_set_analog_source(ops)`
before sessions open (NULL: no analog input; `pin_input_available` then says why).

Wiring it (package E's modules are on main: `pin_anacap`, `pin_anacap_swdec.h`, `pin_anaplay`;
analog-engine.md §5): write `src/engine/pin_asrc_anacap.c` implementing these ops: a USB reader thread
(as `pin_dvlink`'s) feeding `pin_anacap_feed`, `pin_anacap_poll` + the coder register poll in the
tick, the slot callback (UYVY frame + PCM; queue and copy) converted to `pin_asrc_frame_t` (YUYV: swap)
and `pin_asrc_audio_t`, the image / SAA7113 / AC'97 set-up of `fw-acap-capture` (`pin_acapout_*`),
`pinnacle_analog_decoder_regs` for the decoder; araw through `pin_anacap_swdec` when the software
decoder library loads. Then register it in `pin_api.c` at library init and test with a synthesized
acap record stream (as `test_pin_anacap` does) through the session. Analog playout (aplay) needs an
API of its own (there is none in `pin_api.h` today).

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
7. `analog`: refused with the reason (no hardware needed). GUIs: S-Video / Composite greyed out.
8. 510 / 710 when available: the same `open` (untested with our firmware).

Open questions for the owner: aplay on the Deluxe (§2); whether the power cycle before the first
image load of a fresh takeover should stay (it costs ~0.75 s and clears a stale FW3226 GUID; guess:
keep); the transfer depth (256 x 512 bytes per endpoint, ~70 ms of DV) is the tool's value and may want
deepening if `max_queue_empty_ms` shows host stalls.

## 8. Pre-hardware review fixes (2026-12-19, offline)

A review of the open path and the DV link before round 13. What changed, per finding:

- **B1, the Deluxe I2C bus.** `pinnacle_bringup_i2c_khz` (Deluxe 100 kHz, others 400) is set with I2C_SPEED and
  read back right after our firmware answers, before any I2C transfer of the open; a mismatch refuses the open.
  Firmware default change pending (fx2-own-firmware.md §19, datasheets missing). `round13-i2c400.sh` dumps and
  compares all 128 EEPROM bytes and needs `DELUXE_400K_OK=1` for 400 kHz on the Deluxe; `round13-app.sh` stops
  on a Deluxe log at 400 kHz.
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
