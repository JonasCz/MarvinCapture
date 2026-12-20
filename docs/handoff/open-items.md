# Open items

One list of what is still open, across the project. Each item says where it came from; ids from earlier
lists (C9, E5, G3, ...) are kept so old notes still find them. Remove an item when it is done (say so in the
commit). The current truth of each area is in the `docs/reference` pages linked.

## Session handoff 2026-12-20

The "Open" list of [handoff-2026-12-20.md](handoff-2026-12-20.md#4-open) (items 1-9) still applies; in
short:

1. Owner: confirm the field-parity rule while the decoder's F flag is stuck; try the GUI device pick on
   hardware ([core-runtime.md](../reference/core-runtime.md#windows-on-hardware): the GUI remembers the VCR
   box usb:1-8).
2. Windows installer not built end to end; macOS GUI changes of that session not compiled.
3. Recording-start colour sweep at 12.7 s of the VCR capture (outside the FLL range).
4. 30 MHz AC-link development images: a runt in the critical sample could exceed setup (never seen).
5. aplay is full (96 % LEs, 13 / 13 M4K): anything new there needs a trim.
6. Analog playout: 2 of 8 DV-source runs had 97-175 late lines in the first second.
7. Cleanup E5 / C9 / C11 (below); MarvinPlayoutDV takes one file, `.dv` / `.m2t` / `.ts` only.
8. SAA7113 lock-setting A/B with the VCR; VCR comparison acap vs acap_pll, araw vs araw_pll.
9. Deluxe full flow, the 710, behaviour without external power.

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

## App integration

Hardware checks not yet done through the app ([core-runtime.md](../reference/core-runtime.md)):

- Android: the takeover keeps the USB permission (no new prompt, no `USB_DEVICE_DETACHED`); acap capture on
  a phone at 21.6 MB/s within the 8 MB usbfs budget.
- Deluxe through the app: RAM load + re-enumeration followed on its port path (macOS, Windows); 710 at all.
- GUID check after another driver wrote a foreign value into PCI config 70/74 (500/700: one POWER cycle +
  reload, then ours; Deluxe: refused with "replug").
- DV read size A/B with the ZEROLENIN firmware (512 B / 4 KiB / 16 KiB at the same queued time): AV/C round
  trips with the deck stopped (`p1394: AV/C response .. in N ms`) and a 60 s capture per size.
- DV capture through the app from a camcorder or deck (frame counts, rewind-then-PLAY, retry re-reads),
  HDV, a bus reset mid-capture (`p1394_restore_connection` with a real camera), FCP write-response timing
  lines from a camera that writes FCP acked pending.
- Unplug during a capture and during a playout on hardware (`PIN_ERR_UNPLUGGED`; only replay-tested).
- macOS / Linux: CPU per read size (4 / 8 / 64 KiB) as measured on Windows, before adding a per-platform
  row to the queue table.
- Windows: `cb` up to ~2.1 ms inside a completion (an 8 KiB copy: most likely preemption of the boosted
  thread); one dvout `link_init` failure ("no reply to entry 105 (op 1)") not reproduced.
- Analog playout: whether the one 2-3 s hold of the playout thread under heavy host load was the scheduler
  or the disk (the per-pass log now says where the time goes).
- araw: the software decoder's `chroma_delay` / `h_offset` are passed as decoder samples (guess: tenths of a
  pixel / pixels); check with marvindecode.
- No GUI for analog playout, DV playout, concealment or the analog counters (CLI: `--playout` only;
  concealment from the settings file only). File playout: no scaling, no 32 kHz DV audio test.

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
  delete them? `aplay30.rbf` is in `scripts/images-manifest.py` but not tracked in git: decide.
- Stale comments: `scripts/re/drive-table.txt` header (still describes the bitstream check and 24 mA for
  unlisted pads), the `pin_fpkt.h` REG_FX2 comment (disagrees with `regs_common.v`), build.sh "lint on the
  Mac".

### dv and dvout, host 1394 ([fpga-dv.md](../reference/fpga-dv.md), [host-1394.md](../reference/host-1394.md))

- `fw-dv-out --play --channel 63` with the other unit idle often fails at once (bulk OUT on EP 02 timed out,
  6144 of 16384 bytes; the IT context never starts): 5 of 6 runs, more often when not root. It ran when the
  receiver's link came up first.
- Cancelled USB reads that never come back after an IR restart: root cause unknown (counted as
  `stuck_transfers`, `cancel_failed`).
- The IR parser's resync (dv revision 4) has not been seen on a real FW3226 IR FIFO overflow; redo the
  forced-pause runs (5 / 20 ms).
- regAccessFail, postedWriteErr and cycleTooLong were never raised by the FW3226 for real, only set by
  software.
- dvout not tested on hardware: zero-length underrun packets (60 b2), S400, a camcorder recording our stream
  (the SYT test).
- The zero-length packet after idle has not been checked on a USB analyser or `usbmon`; no record that the
  read-size A/B (512 B / 4 / 16 KiB) ran.
- dvout's copies of dv_core / pci_core / pci_target could be folded back into the shared files the next
  time dv is rebuilt anyway (needs a seed search).

### acap and araw, codec ([fpga-acap.md](../reference/fpga-acap.md), [codec.md](../reference/codec.md))

- VCR comparison: acap vs acap_pll and araw vs araw_pll on a tape with head-switch steps, pause / play and
  search (LONG / SHORT lines, CLK, register 35, SLIP); acap_diag on the VCR to separate the SAA7113's own
  irregular lines from ours (also handoff-2026-12-20 §4).
- SYNTH / RESYNC on a real LLC or EAV stop (SAA7113 reset, VCR stop or unplug) and TIMEOUT on an LLC stop:
  simulated only.
- The SAA7113's NTSC BT.656 line numbering in acap (active from 16/17 assumed): not checked on a still.
- araw30 never run on hardware; the 30 MHz AC-link images have a critical-sample setup limit (documented,
  never seen).
- The host's Y/C phase rule in `pin_acap` can misfire on saturated chroma; a sync-tip run rule (24 in a row,
  as the FPGA slip guard uses) would be safer. Minor: the phase is searched only at the start and after CLK.
- Free-run clamp: with HPLL open the clamp is mistimed; ideas listed, none tried.
- Codec: the BT.656 predictor sets 8-11 were trained on colour bars only (refit before use); decoder speed on
  a phone not measured.
- If araw needs room: a `regs_common` option without the EP6 counter (~150 LEs), a per-stream flush threshold
  in `pkt_in`. Composite 864-pair records code 1.5 % better; the host keeps 432.

### aplay and the analog engine ([fpga-aplay.md](../reference/fpga-aplay.md), [analog-engine.md](../reference/analog-engine.md))

- NTSC geometry: pin_acap's NTSC rows start at frame lines 20 / 283, aplay's content window is 23-262 /
  285-524; make them agree after a check on hardware.
- Phones: measure anabench with threads on an arm64 phone before araw is offered there; acap as the phone
  default is a guess.
- Software decoder speed (profile, SIMD, thread scaling; goal: real time on a 4-core laptop); a full 3-D
  comb is not built.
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
- The 700 unit ...60200246: its right line-out path is dead (codec pin, jack or trace).

### FX2 firmware ([fx2-firmware.md](../reference/fx2-firmware.md))

- Firmware 0.6's alt-3 ZEROLENIN never checked directly on hardware (an idle dv stream ends reads with a
  ZLP; the app's 4 KiB DV reads).
- Firmware 0.7, the Deluxe at 400 kHz: not run on hardware (does the dv tunnel's config ROM read fall from
  2.7 s to ~1.3 s?).
- Firmware 0.8's FPGA_STAMP keep / adopt path: not run on hardware.
- PA1 as the power enable is unmeasured on the 510 / 710 (measured on the 700 and 500).
- The 500 ms power-cycle off time is a guess.
- The 510 (0223) and 710 (0224) boot-EEPROM dumps don't exist yet: read them with `ee-dump`, add them to
  `pinnacle_fx2ram_eeprom_name`.
- 510 HS bmAttributes / bMaxPower unknown (`pinnacle_fx2fw_expected_power`).
- Suspend is not implemented: real idle or leave it.
- Deluxe: the nets of PD4-PD7 and FX2 pin 79 (WAKEUP) unknown; the M24C01-W WC pin 7 unmeasured
  (informational).
- Assumed, not measured: the FW3226 tolerates a 48 MHz PCLK while held in PRST#; whether FX2 bit ops on IOx
  read the pins (the firmware avoids them).
