# Open items

One list of what is still open, across the project. Each item says where it came from; ids from earlier
lists (C9, E5, G3, ...) are kept so old notes still find them. Remove an item when it is done (say so in the
commit). The current truth of each area is in the `docs/reference` pages linked.

## Owner checks and release

From the session handoffs of 2026-12-17 to 2026-12-20 (since deleted; their lasting facts are in the
reference pages).

- **Field parity while the decoder's F flag is stuck: the owner confirms the rule** (asked 2026-12-20).
  pin_acap follows the host's own field alternation and takes F only after 4 disagreeing field starts in a
  row ([analog-engine.md](../reference/analog-engine.md#fields-without-a-field-start)).
- **GUI device pick on hardware** (owner): the initial pick in the core (`pin_device_pick_initial`) makes
  the GUIs say when the remembered unit is absent or in use instead of silently opening another; try it
  with the remembered unit unplugged and in use ([core-runtime.md](../reference/core-runtime.md#windows-on-hardware);
  the Windows GUI remembers the VCR box usb:1-8). Edit user settings with PowerShell: a Bash-sandbox copy of
  settings.ini once made a false "GUI ignored last_device" report.
- **Release not built end to end:** the Windows installer (`scripts/package-windows.ps1` downloads libwdi
  and the WDK) was not built, its contents only checked by hand; the macOS GUI changes of 2026-12-19/20 were
  not compiled (no Mac); Android is unchanged in behaviour. The release is the GUIs, MarvinCaptureCLI,
  MarvinPlayoutDV, MarvinPlayoutAnalog and the decoder library; MarvinFpgaTool, MarvinUSBtest, anacheck, anabench and the round-13 scripts are
  developer tools only (owner, 2026-12-20).
- **Behaviour without external power** (owner, 2026-12-19): the Deluxe (self-powered, descriptor 0 mA)
  dropped off USB mid-run when its supply was cut by accident. Check per model what a box does on USB power
  alone (does it enumerate, what the core reports) and when the supply goes away during a capture or a
  playout; the app should say "no power" instead of a silent drop.
- **Deluxe full flow and the 710:** see [App integration](#app-integration).

## Code cleanup

Leftovers of the vendor era that were left for a later pass (checked against the code 2026-12-20: all still
present).

| Id | What | Why it waits |
|---|---|---|
| C9 | 1394 transport ops sized for two transports: `p1394_phy_read`'s generic PhyControl fallback and the reply pump in `p1394_reg_read` (`pinnacle_1394.c`); make `phy_read` / `self_ids` required and drop the fallbacks (the tunnel supplies both; tests use FAKE_OPS) | DV path, medium risk: needs a DV capture run |
| C10 | `FALLBACK_GUID_HI/LO` (`p1394_transport_tunnel.c`): fail instead (bringup already refuses a unit without a GUID); 4 uses incl. tests | test churn, no user effect |
| C11 | DV read-size clamp for firmware without ZEROLENIN (`pinnacle_mode_usbq_fw`, `pinnacle_fx2fw_has_zerolenin`, `pin_dvlink.c`): the bringup always loads this build's firmware, which has it; only tool paths without `bu` could still need it | DV path, needs a DV run |
| C12 | Minimal FX2 firmware builds embedded in the core (`src/core/fx2fw_images/*_minimal.*`, ~6.5 KB): move into `src/devtools` (needs a registration hook in `pinnacle_fx2fw_embedded`) | small gain |
| C13 | fx2fw: alt 1 "vendor's 2x2 mixed layout" in `apply_alt` (unreachable with `ALT_MASK` 0x0D) and `I2C_EE_100K` | a firmware rebuild = new image ids and hashes, review, hardware re-check |
| C14 | `wait_back_dev` (Deluxe re-enumeration, `pinnacle_fx2ram.c`) probes with the vendor cfg op f8, 2 s x 5 stale replies: use `pinnacle_fx2fw_probe` | Deluxe open path; needs the Deluxe |
| C15 | `CFG_TIMEOUT_MS` 2000 x `CFG_STALE_REPLIES` 4 (`pinnacle_cfg.c`): a unit that does not answer costs ~10 s in `pinnacle_read_guid`'s vendor branch; shorter identify timeout | needs the rig: identify on a cold unit |
| E5 | Session-level bus-reset poll (`pin_session.c`, `bus_pending` / `bus_sig`: SELF_ID_COUNT every 0.5 s) though `pin_dvlink_service()` already counts resets and restores the connection; drive `bus_changed` from the link | live DV path (stop rule for a moved cable), medium-high risk; needs hardware |
| E6 | Pluggable analog source (`pin_session_set_analog_source`, `g_asrc`, the `!s->asrc` branches and "not available in this build" texts): `pin_api.c` always registers `pin_asrc_anacap_ops()`; call it directly | pin_session.c / analog engine |
| E8 | API without a front end: deck modes (`pin_deck_mode_*`, `pin_deck_send_mode`), `pin_set/get_sync_mode`, concealment get / set / defaults, analog stats, `pin_software_decoder_info/_benchmark`, `pin_player_info`, `pin_script_step_text`, `pin_update_check` (Android uses `pin_update_check_json`); analog playout `pin_playout_*` (CLI only since 2026-12-19, no GUI) | owner: wire into the apps or drop, per group |
| E9 | `#if 0` dv_blank pass in `pin_session.c` and the unused `pass_index` (`pin_session_priv.h`) | pin_session.c |
| G3 | Dead GUI interop declarations: Windows `Native.cs` (`DeckStateName`, `FormatInfo`, `FormatRetryStatus`, `FormatRetryTooltip`, `FormatTimeLeft`, `DeviceLabelClean`, `MonitorAvailable`, `SetFirmwareDir`), macOS `Pin.swift` (`deckStateName`, `formatRetryStatus`, `formatRetryTooltip`, `formatTimeLeft`), Android `Core.java` + `marvin_jni.c` (`setLogLevel`, `logFileWrite`, `formatQualityHint`, `formatRemaining`, `stateIsCapturing`, `previewEnable`) | delete when all three GUIs are next built |

## DV capture bugs from testing

- **The pacing for busy camcorders was tried on the Samsung only** (2026-12-24, same page). To check on a Canon
  and a Panasonic: rewind / play / stop, `--list-play-modes`, `--seek`; a REJECTED transport command is now
  repeated for 8.4 s.
- **Deck shows "Stopped" while the camera plays, after a retry's PLAY went unanswered** (510, Panasonic
  NV-GS17, 2026-12-18). The shown deck state comes only from TRANSPORT STATE answers
  (`pin_session.c`); after a reverse search, an unanswered PLAY (`c3 75`), then STOP + PLAY 60 ms apart, it
  stayed "Stopped" for over a minute while DV with advancing timecode arrived. Either the camera keeps
  answering "stopped", or the polls fail; `p1394_avc_response_matches` also lets a TRANSPORT STATE query take
  any `c1`-`c4` transport answer. Done so far: failed polls are logged (once per run, `pin_deck_pollfail_note`).
  Next: an AV/C trace (CLI `--debug` on the NV-GS17: reverse search, then STOP and PLAY close together);
  then any of: count a running DV stream with advancing timecode as PLAYING for the shown state; in the
  retry's recovery wait until STOP has taken effect before PLAY. Source: dv-fixes-todo-from-testing item 2.
- (Item 1 of that list, tape end on a still-frame blip, is fixed: `pin_tapeend` counts "left PLAY" only after
  3 s without a break; not yet tried on a camera.)

## Found by the tests

- **A settings save is lost when another process has `settings.ini` open** (Windows, 2026-12-24). `pin_fs_rename()`
  (`src/core/pin_fs.c`) calls `MoveFileExW` once; Windows refuses (error 5) while the target is open, also when it was
  opened with full sharing, and the callers only log it or nothing. It makes `test_pin_platform_api` fail now and then
  (5 of 300 under load); with a second process reading the file through `pin_settings_read()` 551 of 1236 saves failed.
  Who holds the file otherwise is not known (a virus scanner?). A rename tried again for up to 1 s: 0 of 330.
- **An EP1 command sent from the read loop's own tick can be lost at the stop** (`pinnacle_fpkt_read_loop()` without a
  ring, 2026-12-24): the tick still runs after the reads were cancelled. Nothing in the product sends one there today;
  `fpkt_ep1_sharing` fails by it very rarely (1 of 60 on 4 cores with 6 copies).

## App integration

Hardware checks not yet done through the app ([core-runtime.md](../reference/core-runtime.md)):

- Android: the takeover keeps the USB permission (no new prompt, no `USB_DEVICE_DETACHED`); acap capture on
  a phone (~9 MB/s coded, up to 23 with pure noise) within the 8 MB usbfs budget.
- Deluxe through the app: RAM load + re-enumeration followed on its port path (macOS, Windows), then its
  full flow (DV capture, analog capture, analog playout); the 710 at all (supported like the 700, the 510 like
  the 500: owner).
- GUID check after another driver wrote a foreign value into PCI config 70/74 (500/700: one POWER cycle +
  reload, then ours; Deluxe: refused with "replug").
- DV read size A/B with the ZEROLENIN firmware (512 B / 4 KiB / 16 KiB at the same queued time): AV/C round
  trips with the deck stopped (`p1394: AV/C response .. in N ms`) and a 60 s capture per size.
- DV capture through the app from a camcorder or deck (frame counts, rewind-then-PLAY, retry re-reads),
  HDV, a bus reset mid-capture (`p1394_restore_connection` with a real camera), FCP write-response timing
  lines from a camera that writes FCP acked pending; a byte compare against a capture of the same tape by
  another program, and an hours-long soak (DV and HDV). In round 13 one virtual-deck run had 6 damaged
  frames early in PLAY while a hub event dropped another box off USB; it did not repeat.
- Unplug during a capture and during a playout on hardware (`PIN_ERR_UNPLUGGED`; only replay-tested).
- macOS / Linux: CPU per read size (4 / 8 / 64 KiB) as measured on Windows, before adding a per-platform
  row to the queue table.
- Windows: `cb` up to ~2.1 ms inside a completion (an 8 KiB copy: most likely preemption of the boosted
  thread); one dvout `link_init` failure ("no reply to entry 105 (op 1)") not reproduced.
- Analog playout: whether the one 2-3 s hold of the playout thread under heavy host load was the scheduler
  or the disk (the per-pass log now says where the time goes).
- araw: the software decoder's `chroma_delay` / `h_offset` are passed as decoder samples (guess: tenths of a
  pixel / pixels); check with marvindecode.
- No GUI for analog playout, DV playout, concealment or the analog counters (command line only: MarvinPlayoutAnalog, MarvinPlayoutDV;
  concealment from the settings file only). File playout: no scaling, no 32 kHz DV audio test.
- MarvinPlayoutAnalog (2026-12-21, out of MarvinCaptureCLI --playout) not yet run on hardware: stdin (NUT
  from ffmpeg), `--bars` (the image's bars with no host stream), `--loop`, `--hold`, and every encoder /
  codec option beyond the PAL / NTSC defaults (`--std` pal-n / ntsc-j / pal-60 / ntsc-443, `--output`,
  filters, `--wss` / `--cgms`, `--volume`); only the model tests in `test_pin_playout` cover them.

## DV playout

[playout.md](../reference/playout.md):

- Not tried: a DV camcorder as the receiver (and replugging it while playing), a PC as the controller
  (Windows MSDV, WinDV, dvgrab), HDV to a real HDV camcorder, a mixed tape against a capture program and a
  real camera's format switch, AV/C RECORD to a camcorder ("export to tape").
- MarvinPlayoutDV takes one file and has no action script (the engine has both; `fw-dv-out` takes several
  files).
- AV/C UNIT INFO company ID 0 (some controllers may dislike it); the timing model and the format-switch table
  are guesses until a real receiver / camera has been seen.

## Older code reviews

Testing items of the November 2026 reviews that still apply (the rest was vendor-path code, now removed,
or done):

- **N11 (rest), analog long gap on a slow drive:** a gap of N seconds is written as stand-ins and needs
  about N x 21 MB/s / (drive or encoder rate) to drain; more than the writer queue's ~25 s still ends the
  capture as DISK_SLOW. Test: unplug the S-Video cable for 30 s during an uncompressed AVI and an FFV1
  capture onto a USB 2 stick or SD card.
- **AV/C TIME CODE drop-frame bit** (`pin_deck_parse_timecode`, bit 6 of the frame byte as SMPTE 12M /
  IEC 61834): play an NTSC drop-frame tape; the display should show `;`.
- **V4, HDV continuity aliasing at 16 lost packets** (`hdv_demux.c` `ts_packet()`, `hdv_error.c`): a loss of
  exactly 16k packets of a PID passes the CC check. Raw HDV is covered by the DBC count; HDV MOV / MKV pass
  such a damaged picture unrepaired. Test: count DBC holes with no CC gap in real HDV dumps with dropouts;
  if any, carry a loss marker unit to `sink_hdvmux`.
- **Windows device lock:** a second logged-on user opening the device should get BUSY (same user: checked).
- **Z1, Windows paths:** checked with `LongPathsEnabled` 1 and the UTF-8 code page; left: both switched off,
  the GUI, `FILE_SHARE_DELETE` on read-only opens, running from a folder over 260 characters.
- **E7, Android output volume:** MediaProvider accepting every capture extension in `Movies/MarvinCapture`
  on Android 11-15, and a file left by a previous install.

## From the other reference pages

Collected when the handoff docs were folded into docs/reference (2026-12-20). The page in brackets holds
the background.

### FPGA images, drive strength ([fpga-images.md](../reference/fpga-images.md))

- aplay's VPO setting (4 mA, slow slew) was never compared with 24 mA fast on any model; only the 700 has run
  it since the change.
- Optional: the dv / dvout PCI drive (24 mA fast, as the vendor uses) against Altera's 16 mA.
- Optional A/B: hold the codec or SAA7113 in reset while dv runs (BIT_CLK pad 93 sits next to the PCI clock
  pad 92).
- The 48 MHz bulk ceiling (~40 MB/s) is a figure in principle; never measured.
- Untracked dev images left in `fpga/*/out` (`acap_fdslow`, `acap_fd16`, `acap_sda24`, `acap_diag_fdslow`,
  `acap_diag_fd16`, `aplay_vpo24`, `dv_pci16`, `dv_rev2`, `dv_rev3`): their drive-table entries are gone;
  delete them? The removed 30 MHz images (`acap30*`, `araw30*`, `acap_diag30*`, `aplay30*`)
  likewise.
- Stale comments: `scripts/re/drive-table.txt` header (still describes the bitstream check and 24 mA for
  unlisted pads), the `pin_fpkt.h` REG_FX2 comment (disagrees with `regs_common.v`), build.sh "lint on the
  Mac".

### dv and dvout, host 1394 ([fpga-dv.md](../reference/fpga-dv.md), [host-1394.md](../reference/host-1394.md))

- Cancelled USB reads that never come back after an IR restart: root cause unknown (counted as
  `stuck_transfers`, `cancel_failed`).
- regAccessFail, postedWriteErr and cycleTooLong were never raised by the FW3226 for real, only set by
  software.
- dvout not tested on hardware: zero-length underrun packets (60 b2), S400, a camcorder recording our stream
  (the SYT test).
- The zero-length packet after idle has not been checked on a USB analyser or `usbmon`; no record that the
  read-size A/B (512 B / 4 / 16 KiB) ran.
- Playout after a bus reset (fixed 2026-12-22 on Windows, 500 -> 510: [host-1394.md](../reference/host-1394.md) "FIFO
  reset between two runs"), still to do: the new alt 3 / alt 2 order on Linux and macOS and on the Deluxe.
- `fw-dv-capture` counts the frame cut by a bus reset as damage (`RESULT: CHECK`, one partial frame) when the player's
  node number (SID) changes with the reset: the new CIP counts as a format change, not as a gap after the reset.
- dv revision 9 and dvout revision 5 ([fpga-dv.md](../reference/fpga-dv.md)), still to do: a real camera or deck (only
  dvout has been the source), an hour of DV and HDV with an analog capture on the same USB controller (9 minutes with CPU and
  disk load: the IR FIFO never passed a quarter), macOS, Linux and Android hosts, the MovieBox Deluxe and the 700.

### acap and araw, codec ([fpga-acap.md](../reference/fpga-acap.md), [codec.md](../reference/codec.md))

- **acap coder and audio through the FX2 (HDL revision 8, firmware 0.9), still to check**:
  - The direct audio route on a real MovieBox Deluxe.
  - EP1 audio with commands running on macOS and Linux hosts, and on Android (line decode time on arm64, EP1
    completions, drops).
  - A real tape through acap revision 8: only DVD content and test patterns ran. NTSC.
  - Coder A's ratios for an S-Video tape, worn tapes and tuner snow ([codec.md](../reference/codec.md#coder-a-ratios)).
  - Unplugging the unit while audio runs.
  - The "audio codec's clock stands still" warning on a unit whose BIT_CLK does not run.
- **MarvinUSBtest** ([usbtest.md](../usbtest.md)): not run on macOS or Linux with a unit, on other units than the 510, behind a
  hub, or on another host controller; not built on macOS. Whether it ships later is the owner's decision.
- VCR comparison: acap vs acap_pll and araw vs araw_pll on a tape with head-switch steps, pause / play and
  search (LONG / SHORT lines, CLK, register 35, SLIP); acap_diag on the VCR to separate the SAA7113's own
  irregular lines from ours. Decides direct LLC vs PLL1 ([fpga-acap.md](../reference/fpga-acap.md#llc-clock-direct-or-pll1)):
  the loser's images go. In the same session (owner: later) an A/B of the SAA7113's line-sync setting on the
  VCR (`--sync-mode vtr` vs `tv`, [analog.md](../reference/analog.md#worn-tapes-field-id-foet)).
- Recording-start colour sweep in the 2026-12-20 VCR capture (at 12.7 s): the colour carrier moves by
  -5 % .. +0.3 % within 0.3 s, outside the software decoder's FLL range (`decode/ycdecode`), so the colour is
  wrong for that moment.
- SYNTH / RESYNC on a real LLC or EAV stop (SAA7113 reset, VCR stop or unplug) and TIMEOUT on an LLC stop:
  simulated only.
- The host's Y/C phase rule in `pin_acap` can misfire on saturated chroma; a sync-tip run rule (24 in a row,
  as the FPGA slip guard uses) would be safer. Minor: the phase is searched only at the start and after CLK.
- Free-run clamp: with HPLL open the clamp is mistimed; ideas listed, none tried.
- Codec: the BT.656 predictor sets 8-11 were trained on colour bars only (refit before use); decoder speed on
  a phone not measured.
- If araw needs room: a `regs_common` option without the EP6 counter (~150 LEs), a shorter hold-back in
  the packetizer (`acap_pkt`). Composite 864-pair records code 1.5 % better; the host keeps 432.

### aplay and the analog engine ([fpga-aplay.md](../reference/fpga-aplay.md), [analog-engine.md](../reference/analog-engine.md))

- Phones: measure anabench with threads on an arm64 phone before araw is offered there; acap as the phone
  default is a guess.
- Software decoder speed and a full 3-D comb: see [To-do](#to-do-owner-not-started).
- aplay is full (2802 / 2910 LEs = 96 %, 13 / 13 M4K since the lossless line coding, HDL rev 2): anything
  new in aplay needs a trim first.
- Analog playout from a DV source: 2 of 8 runs had 97-175 late lines in the first second (steady state
  clean; 2026-12-20).
- Concealment tool (render the strategies side by side for given USB stall lengths): not built (owner: not
  now).
- araw dump replays repeated about half their slots; probably fixed by the decoder wait, not re-checked on
  an NTSC araw replay.
- aplay EP 0x02 "transfer timed out (6656 of 16384 bytes)": playout stopped after ~3 s twice with main's
  `aplay.rbf` (md5 600a0d1a) while another build (d9600841) played fine. Unexplained.
- Deluxe at 4 mA on pads 57 / 61 with 10 gated codec starts, bars + tone captured on the 500: not run.
- SLOTREQ (register 20 b5) never tested; the status-IN variant `aplay_si` does not fit (292 / 291 LABs).
- Deluxe DAC-to-jack wiring not traced; both outputs live at once not confirmed on the Deluxe.
- Splitting the A/V delay into DAC vs ADC (composite into the 500's audio L, beep on R); helpful: an aplay
  register that latches `bc` at the flash edge, anacheck printing u.

### FX2 firmware ([fx2-firmware.md](../reference/fx2-firmware.md))

- Firmware 0.6's alt-3 ZEROLENIN never checked directly on hardware (an idle dv stream ends reads with a
  ZLP; the app's 4 KiB DV reads).
- Firmware 0.7, the Deluxe at 400 kHz: not run on hardware (does the dv tunnel's config ROM read fall from
  2.7 s to ~1.3 s?).
- Firmware 0.8's FPGA_STAMP keep / adopt path: not run on hardware.
- The 710 has not run our firmware; it is the 510's PCB with the video-out parts populated (the 510 works),
  so almost certainly the same.
- The 500 ms power-cycle off time is a guess.
- The 710 (0224) boot-EEPROM dump doesn't exist yet (`ee510.bin` does): read it with `ee-dump`, add it to
  `pinnacle_fx2ram_eeprom_name`.
- The 710's expected HS power (`pinnacle_fx2fw_expected_power`) is a guess, as the 700 (80 / C8), until its dump exists.
- Suspend is not implemented: real idle or leave it.
- Deluxe: the nets of PD4-PD7 and FX2 pin 79 (WAKEUP) unknown (on the 500/510/700/710 PD4-PD7 are the FPGA
  loader pins); the M24C01-W WC pin 7 unmeasured
  (informational).
- Assumed, not measured: the FW3226 tolerates a 48 MHz PCLK while held in PRST#; whether FX2 bit ops on IOx
  read the pins (the firmware avoids them).

### Device buffer fill ([device-buffers.md](../reference/device-buffers.md))

- B and D not run on hardware: device-buffers.md "To check on the unit". Register 34 read mid-stream (twice,
  equal reads taken): not run on hardware either.
- Not done (owner's choice): (A) an FX2 `FIFO_STAT` op for the EP2 / EP6 buffers; (C) register 34
  clear-on-read and synchronised, a record-FIFO high-water register.
- The FW3226's share of the dv average is not measured (9c gives the longest Retry run, not the time).

## To-do (owner, not started)

- **PAL-60 from a real source** (a PAL tape deck or player that makes it): Auto and the fixed setting with both
  decoders are tested on synthetic signals and the chip's rejection of NTSC 4.43 only; the 700 cannot make one.
- **Full 3-D transform comb** (Transform PAL 3-D / NTSC 3-D) in the software decoder, with one frame of
  latency (owner, 2026-12-20: that latency is fine). The past-only 3-D frame comb exists (default on stable
  sources, `decode/ycdecode/README.md`); a full 3-D FFT as ld-chroma-decoder's transformpal3d or
  vapoursynth-composite's transform3d needs the fields after the output field. The project is (A)GPL-3, so
  GPL-3 sources (vapoursynth-composite, ld-decode / tbc-tools, vhs-decode) may be used directly; record the
  origin. Measure against the 2-D and past-only 3-D combs on the synthetic set (zone plate, multiburst,
  panning) and the real captures; keep real time together with the speed work below.
- **Software decoder speed** (owner: later). Measured 2026-12-20 (Ryzen 9 5950X, ~45 % loaded): past-only
  3-D comb 3.7x real time on 8 threads (2-D 4.6x), tape comb 1.0x on 1 thread / ~6x on 8, 1-D 1.6x on 1
  thread: marginal on a slow computer. Profile per stage and thread; SIMD (x86-64 v2 / v3 builds exist,
  NEON for macOS arm64), data layout, fewer passes and allocations, thread scaling 1-16; keep the
  determinism tests. Goal: comfortably real time on a 4-core laptop-class CPU, with the full 3-D comb.
  Until then a decoder that cannot keep up stops the capture cleanly and suggests the hardware decoder
  (`PIN_STOP_DECODE_SLOW`, [analog-engine.md](../reference/analog-engine.md#keeping-up)).
