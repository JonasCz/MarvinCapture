# Open items

One list of what is still open, across the project. Each item says where it came from; ids from earlier
lists (C9, E5, G3, ...) are kept so old notes still find them. Remove an item when it is done (say so in the
commit). The current truth of each area is in the `docs/reference` pages linked.

## Owner checks and release

From the session handoffs of 2026-12-17 to 2026-12-20 (since deleted; their lasting facts are in the
reference pages).

- **Field parity while the decoder's F flag is stuck: the owner confirms the rule** (asked 2026-12-20).
  marvin_acap follows the host's own field alternation and takes F only after 4 disagreeing field starts in a
  row ([analog-engine.md](../reference/analog-engine.md#fields-without-a-field-start)).
- **GUI device pick on hardware** (owner): the initial pick in the core (`marvin_device_pick_initial`) makes
  the GUIs say when the remembered unit is absent or in use instead of silently opening another; try it
  with the remembered unit unplugged and in use ([core-runtime.md](../reference/core-runtime.md#windows-on-hardware);
  the Windows GUI remembers the VCR box usb:1-8). Edit user settings with PowerShell: a Bash-sandbox copy of
  settings.ini once made a false "GUI ignored last_device" report.
- **Release not built end to end:** the Windows installer (`scripts/package-windows.ps1` downloads libwdi
  and the WDK) was not built, its contents only checked by hand; the macOS GUI changes of 2026-12-19/20 were
  not compiled (no Mac); Android is unchanged in behaviour. The release is the GUIs, MarvinCaptureCLI,
  MarvinPlayoutDV, MarvinPlayoutAnalog and the decoder library; MarvinFpgaTool, MarvinUSBtest, anacheck and anabench are
  developer tools only (owner, 2026-12-20).
- **The round-13 hardware check scripts are in the git history** (`scripts/hw/round13-*.sh`, `deluxe-ee-guard.sh`,
  `raw-dump-packets.py`, removed 2026-12-27): get them back for the hardware checks that used them
  (analog, app flow, 400 kHz I2C, Deluxe EEPROM compare).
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
| C9 | 1394 transport ops sized for two transports: `p1394_phy_read`'s generic PhyControl fallback and the reply pump in `p1394_reg_read` (`marvin_hw_1394.c`); make `phy_read` / `self_ids` required and drop the fallbacks (the tunnel supplies both; tests use FAKE_OPS) | DV path, medium risk: needs a DV capture run |
| C10 | `FALLBACK_GUID_HI/LO` (`p1394_transport_tunnel.c`): fail instead (bringup already refuses a unit without a GUID); 4 uses incl. tests | test churn, no user effect |
| C11 | DV read-size clamp for firmware without ZEROLENIN (`marvin_hw_mode_usbq_fw`, `marvin_hw_fx2fw_has_zerolenin`, `marvin_dvlink.c`): the bringup always loads this build's firmware, which has it; only tool paths without `bu` could still need it | DV path, needs a DV run |
| C12 | Minimal FX2 firmware builds embedded in the core (`src/core/fx2fw_images/*_minimal.*`, ~6.5 KB): move into `src/devtools` (needs a registration hook in `marvin_hw_fx2fw_embedded`) | small gain |
| C13 | fx2fw: alt 1 "vendor's 2x2 mixed layout" in `apply_alt` (unreachable with `ALT_MASK` 0x0D) and `I2C_EE_100K` | a firmware rebuild = new image ids and hashes, review, hardware re-check |
| C14 | `wait_back_dev` (Deluxe re-enumeration, `marvin_hw_fx2ram.c`) probes with the vendor cfg op f8, 2 s x 5 stale replies: use `marvin_hw_fx2fw_probe` | Deluxe open path; needs the Deluxe |
| C15 | `CFG_TIMEOUT_MS` 2000 x `CFG_STALE_REPLIES` 4 (`marvin_hw_cfg.c`): a unit that does not answer costs ~10 s in `marvin_hw_read_guid`'s vendor branch; shorter identify timeout | needs the rig: identify on a cold unit |
| E5 | Session-level bus-reset poll (`marvin_session.c`, `bus_pending` / `bus_sig`: SELF_ID_COUNT every 0.5 s) though `marvin_dvlink_service()` already counts resets and restores the connection; drive `bus_changed` from the link | live DV path (stop rule for a moved cable), medium-high risk; needs hardware |
| E6 | Pluggable analog source (`marvin_session_set_analog_source`, `g_asrc`, the `!s->asrc` branches and "not available in this build" texts): `marvin_api.c` always registers `marvin_asrc_anacap_ops()`; call it directly | marvin_session.c / analog engine |
| E8 | API without a front end: analog concealment get / set / defaults and analog stats (the replay tests use them); analog playout `marvin_playout_*` (CLI only since 2026-12-19, no GUI) | owner: wire into the apps or drop |

## DV capture bugs from testing

- **The pacing for busy camcorders was tried on the Samsung only** (2026-12-24, same page). To check on a Canon
  and a Panasonic: rewind / play / stop, `--list-play-modes`, `--seek`; a REJECTED transport command is now
  repeated for 8.4 s.
- **Deck shows "Stopped" while the camera plays, after a retry's PLAY went unanswered** (510, Panasonic
  NV-GS17, 2026-12-18). The shown deck state comes only from TRANSPORT STATE answers
  (`marvin_session.c`); after a reverse search, an unanswered PLAY (`c3 75`), then STOP + PLAY 60 ms apart, it
  stayed "Stopped" for over a minute while DV with advancing timecode arrived. Either the camera keeps
  answering "stopped", or the polls fail; `p1394_avc_response_matches` also lets a TRANSPORT STATE query take
  any `c1`-`c4` transport answer. Done so far: failed polls are logged (once per run, `marvin_deck_pollfail_note`).
  Next: an AV/C trace (CLI `--debug` on the NV-GS17: reverse search, then STOP and PLAY close together);
  then any of: count a running DV stream with advancing timecode as PLAYING for the shown state; in the
  retry's recovery wait until STOP has taken effect before PLAY. Source: dv-fixes-todo-from-testing item 2.
- (Item 1 of that list, tape end on a still-frame blip, is fixed: `marvin_tapeend` counts "left PLAY" only after
  3 s without a break; not yet tried on a camera.)

## Retry

The retry of bad sections was rebuilt after [retry-deck-model.md](retry-deck-model.md) (2026-12-28). What it does:
[retry.md](../retry.md).

- **On a real deck** (Sony DSR on the 700-USB, 2026-12-29, one short tape with DV and unreadable HDV recordings): reverse
  search, landing, joining, unreadable stretches and the end of the recording work. The last run: 4 winds, all found by the
  first, 2:52 of tape, 16 frames missing. Damage that a re-read mends completely was not on that tape. **Not tried on any
  deck:** REW with the new engine, FF, the pauses, most fallbacks, giving up and waiting, HDV. Forward search: 5 landings on a ZR85
  (2026-12-29), at most 0.5 s off. Picture fingerprints on the HV10: whether two HDV reads are bit-identical there is not known.
- **Before a release, on real decks:** the wait by expected cost, the return by search or FF
  ([retry.md](../retry.md#when-it-goes-back)), the HDV clock rule and the way back out of the next recording
  ([retry.md](../retry.md#finding-the-place)) ran only on the simulated deck. One dirty tape each on the ZR85 or MV890 with slow re-reads
  (`--retry-slow`) and on the HDR-HC1E (HDV): every frame once, landings of the return, no search pictures in the file.
  In the log: `grep -E "bad place at|at the end of what is held|landed"`. More: [retry-hold-plan.md](retry-hold-plan.md).
- The wear numbers are guesses, the 10 for a change of direction a preference. No source for real ones is known.
- Periodic errors with slow re-reads: less time in retries (-21 % with the prototype), but about twice the winds back (67 for 31).
  Accepted for now (owner, 2026-12-30).
- `--seek 00:02:20:00` from that tape's start failed ("the tape ends at 00:00:19:13"): FF in the damaged part. Not looked into.
- HDV: where another recording begins whose clock is up to 10 minutes ahead, right after a re-read, the difference is
  reported as missing though nothing is.
- `marvin_retry_cfg_t.gentle` (wear counts three times) is in the engine; no option offers it.
- **Not run on a deck yet (2026-12-31): track numbers in the engine, the deck's own search to a place, the wind profile, the learned
  lead-in, going back to the tape's start.** All only in the simulation, whose decks have the winds measured on the DSR-1500, MV890 and
  HDR-HC1E ([tested-players.md](../tested-players.md)). To try: a tape with real dropouts in the DSR-1500 (search to a place, `grep "by cue\|stands where\|landed"`),
  one in the MV890 (`grep "track number\|lead-in"`), an HDV one at 29.97 in the HDR-HC1E. Whether the flag bit in a track number
  search matters on a tape with bf 1, and the drop-frame bit in a TIME CODE search on an NTSC tape, is not known.
- **Written 2027-01-01, not built, no test run yet, not on a deck:** learning from the rewind before a capture (`marvin_rewlearn.h`; the log says
  `the rewind showed how the deck winds`) and SP / LP / DVCAM in the status bar (`marvin_tapespeed.h`). To look at on the decks: whether they
  answer as often as they are asked during that rewind (three questions in turn, every 0.2 s), and whether the rewind ends as before.
- What is left on whole cassettes ([retry.md](../retry.md#random-decks-on-a-whole-cassette)), seeds not used for tuning (from 20000 on), hostile decks
  left out; the engine of before (`02a23e3`) on the same decks in brackets:

  | Decks | Tapes | Fail | Gave up a section | Landing error, 90 % (s) | Saved values dropped |
  |---|---|---|---|---|---|
  | `place` | 1313 | 1.8 % (10.7) | 9.9 % (21.4) | 9.5 (15.2) | |
  | `series`, three tapes each | 789 | 3.0 % (10.5) | 11.4 % (22.4) | 7.8 (12.3) | 9.5 % of 2nd and 3rd tapes (15.8) |
  | `real dsr1500` | 240 | 1.3 % (13.3) | 3.8 % (20.8) | 1.3 (30.7) | |
  | `real mv890` | 240 | 0 (5.4) | 1.7 % (8.8) | 5.6 (5.8) | |
  | `real hc1e` | 240 | 0 (1.7) | 0.4 % (3.3) | 5.7 (5.6) | |
  | plain | 525 | 0 (0.2) | 7.8 % (8.8) | 8.6 (9.0) | |

  - Nearly all of the fewer failures come from the track numbers and from playing on before the capture's start (seeds 0-799: 10.4 -> 2.0 % with
    these alone, 1.9 % with all). The rest makes landings exact and retries shorter. How often each quirk occurs is still a guess.
  - Of the sections given up, nearly half are on decks that die or refuse every wind.
  - Fail now but not before: 20209, 20219, 20243, 20249, 20297, 20485, 20771, 21118, 21255. Not looked into. Known: 83 (HDV, REW only, silent while it
    winds: does not end), 733, 563, 33, 1, `real hc1e` 195 (9 pictures of a recording's last GOP missing, not reported).
  - A deck that dies while winding (217, 487, 591).
- The saved values are still dropped wrongly on some decks: it is the same deck on all three tapes of a series.
- **Random decks that still fail** (`test_marvin_retry_decks 1 SEED` shows one), of the seeds 0-3999 and 20000-20799: 26, where the
  engine of before 2026-12-30 had 61 (0-1023: 13 -> 7, 1024-3999: 38 -> 15, 20000-20799: 10 -> 4).
  - 177 (DV slow, does things by itself): 2 frames missing at a cut between two recordings that both start at 00:00:00:00. Not reported.
  - 664, 689 (HDV): 2 and 4 pictures missing at a recording change inside a GOP.
  - 757 (DV, whole tape: 175 frames doubled or out of order), 795 (DV slow, whole tape: the run does not end): diagnosed at least in part, not fixed.
  - Decks that die or cannot rewind, with dropouts: 217, 487, 1495, 2365, 2994, 3127, 3433, and 3991, which failed only
    after the change (dies in the middle of a sweep, the dropouts are not re-read).
  - Not looked into: 1273, 1481, 1490, 1833, 1954, 2931, 3471, 3846, 3918, 20223, 20701, 20771, 20780.
  - Tape missing, but the engine says 0: 177, 1954, 2365, 2994, 3127, 3433, 3918.
- Other random decks, measured 2026-12-29 and not again as a whole since (`test_marvin_retry_decks 80 S`, S = first seed + 0, 1000 .. 13000;
  1120 decks each), failures with quirks the code knew / one or two new ones / hostile decks (they must only end):

  | First seed | Before the rebuild | After the review | 2026-12-29 |
  |---|---|---|---|
  | 100000 (tuned with) | 104 / 139 / 6 | 5 / 7 / 0 | 2 / 2 / 0 |
  | 900000 | 116 / 107 / 3 | 8 / 15 / 1 | 6 / 6 / 0 |
  | 1600000 | | 2 / 18 / 0 | 1 / 11 / 0 |
  | 1700000 | | 6 / 14 / 0 | 5 / 11 / 0 |

  Of the large ones 1712021, 1303057, 1709053 and 1709065 pass now.
- Of 3000 random decks not used for tuning (40000-42999) 23 fail, where the engine of before 2026-12-30 had 41. Failing only after the
  change: 40691, 40817 (HDV search pictures in the file: the deck goes dead, or ignores commands), 41097, 41843, 42411, 42509, 42925 (tape
  missing). Fewer reported than missing: 41097 (0 of 1), 42411 (135 of 1210), 42509 (9 of 31).
- A re-encoding camera and recordings with the same timecodes: tape of another recording can still be appended past the end of what is
  held, where there is no date to compare with (45411, 35859). Without a usable date (none, always the same, or starting
  again at every power-on) only the timecode and what a wind can reach tell recordings apart; 6048 such and other tapes with a retry
  at a recording change lost nothing.
- Tried and measured, not taken: a time limit on every step of the way back (gives up what would have been found), one
  blind wind only, keeping what was seen after a wind command in the tape map (more doubled frames on fresh decks), STOP
  after 2.5 s instead of 5 s when a deck winds on after PLAY (no gain).
- Not done: a wind command refused straight from PLAY is not tried again from STOP (design: the fallback "from
  STOP"). Built and measured on 960 random decks (2026-12-29), for REW, FF and the first search operand: 29 failed
  instead of 13 (frames lost around the extra STOP and PLAY, HDV continuity breaks, decks that die after so many
  winds). The simulation has no deck that takes winds only from STOP, so it shows the cost only.
- The flight recorder's playback was only run on dumps of the simulation. What it cannot reproduce:
  [retry.md](../retry.md#the-flight-recorder).
- A deck that stops by itself during a re-read is now brought back to the end of what is held also when it was at
  the tape's real end; that costs a few seconds there.
- From the review of 2026-12-29 (Fable), left as they are:
  - `reread_slot()` takes a key later than the section's last as "past the section" even in the middle of one that
    spans recordings. Not seen to go wrong.
  - A wind command that waits for the answer to another is planned from where the deck was when it was asked for.
  - For DV `tc_lag` is never learned (TIME CODE is not asked while it plays); the lag ends up in the run-on.
  - A deck that takes all 7 searches and plays on costs 7 x 7 s at the first section of every capture.
  - The state of a journey is spread over many flags (`joining`, `join_wait`, `at_start`, `steps`, ...) and it is
    decided in several places whether units kept aside are the tape. One enum and one function would be clearer.
- The capture simulation has no NTSC tape (only the drop-frame arithmetic has a test).
- Slow play starts too early on a deck that sends concealed frames after a search (from the design; not checked
  since).

## Found by the tests

- **A settings save is lost when another process has `settings.ini` open** (Windows, 2026-12-24). `marvin_fs_rename()`
  (`src/core/marvin_fs.c`) calls `MoveFileExW` once; Windows refuses (error 5) while the target is open, also when it was
  opened with full sharing, and the callers only log it or nothing. It makes `test_marvin_platform_api` fail now and then
  (5 of 300 under load); with a second process reading the file through `marvin_settings_read()` 551 of 1236 saves failed.
  Who holds the file otherwise is not known (a virus scanner?). A rename tried again for up to 1 s: 0 of 330.
- **An EP1 command sent from the read loop's own tick can be lost at the stop** (`marvin_hw_fpkt_read_loop()` without a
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
  trips with the deck stopped (`p1394: AV/C in the last ..`) and a 60 s capture per size.
- DV capture through the app from a camcorder or deck (frame counts, rewind-then-PLAY, retry re-reads),
  HDV, a bus reset mid-capture (`p1394_restore_connection` with a real camera), FCP write-response timing
  lines from a camera that writes FCP acked pending; a byte compare against a capture of the same tape by
  another program, and an hours-long soak (DV and HDV). In round 13 one virtual-deck run had 6 damaged
  frames early in PLAY while a hub event dropped another box off USB; it did not repeat.
- Unplug during a capture and during a playout on hardware (`MARVIN_ERR_UNPLUGGED`; only replay-tested).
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
  filters, `--wss` / `--cgms`, `--volume`); only the model tests in `test_marvin_playout` cover them.

## Cameras, tapes, drives and hosts not yet tried

Seen so far: one Canon HDV camcorder (1080i/25), a few DV camcorders (25 fps), analog PAL composite / S-video
and NTSC composite. "In code" = covered by ctest on synthetic data only.

### App open path and FireWire

- 2026-12-30, neither built nor tested when written: the `MARVINCAPTURE_*` fields (`sink_tags.c`; MOV now has QuickTime's `mdta` metadata
  instead of `(c)nam`: see whether Explorer, VLC and QuickTime still show the title and the HDV date).
- 2026-12-30, neither built nor tested when written: `cameras.ini` (`marvin_camstore`: learned winding per deck, dropped when the deck
  winds otherwise; the deck tooltip and its reset; slow play speeds in the menus), the retry's temporary file with reads and writes in
  turns (a long section going to the output while the tape plays on), the muxers' own 1 MB output (`marvin_sink_avio_open()`), and the
  IR watchdog standing still while the deck winds (`dv_quiet()`; no `IR restarted` lines in a long REW).
- 2026-12-30, not run on hardware: the bus served while the worker waits for a drive (`off_thread()` / `serve_link()`: a
  capture's end with a long writer queue, an output drive that spins up), a layer fault ending a capture (write
  register 3b in mid-capture), a long retry with the temporary file on a slow drive. The fault of that day was most likely
  the keep-alive (that log did not have 3b / 3c; the new error line does).
- Open path per model: takeover without re-enumeration (500-USB, 700-USB), an open when our firmware already
  runs, the POWER cycle before the first image load, a missing or wrong image file (the message), close and
  reopen, a replug; how long the open takes. Android (`-d fd:N`; the Deluxe cannot be opened from a descriptor).
- Deck control: every transport command, TIME CODE while winding.
- Bus resets with a camera: cable moved, camera off and on, power save, tape loaded; during a capture
  (`MARVIN_STOP_CAMERA_LOST`) and while waiting for the first frame.
- Other bus layouts: two nodes (only the first that answers oMPR is taken), a source that wants an allocated
  channel or has several output plugs, S200 / S400.
- **Slow re-reads** (`--retry-slow`, [retry.md](../retry.md#slow-re-reads-dv)): used on two tapes (2026-12-25) and
  changed since. Check: slow play begins before the damage (lead-in), landings within about 1.5 s with several
  slow modes per wind, no concealed frames left (Canon MV890), the search for the best speed, the return to
  normal speed without another wind, a refused `--slow-speed`, and on a deck that slows the sound down (Sony) the
  delay correction, also with 32 kHz 12-bit. See also [Retry](#retry).

### HDV

- **HDV MOV / MKV and the repaired transport stream from a real tape** ([hdv.md](../reference/hdv.md#repaired-transport-stream)):
  a clean tape was fine (Canon HV10, 2026-12-29); a worn one (error count against a raw `.m2t` of the stretch), the files in Resolve, CPU on a
  slow computer and a phone (`reencode_behind`), the `aspect_hdv` setting, a repaired `.m2t` played out over FireWire.
- **Scene split on a real tape**: works on a Canon HV10's (AUX-V). Not tried: other cameras (Sony), a blank stretch over
  1 s. The retry's own scene changes (`--retry-ignore`) still go by the clock alone, which runs on across the HV10's recordings.
- AUX-V at 29.97 Hz (drop frame) is only tested with made-up packs; HDV1's embedded packs (PID `0x0F02`) are not read.
- A titled raw `.m2t` in MediaInfo and an editor (the added SDT).
- **1080i/29.97** and bottom field first (drop-frame GOP timecode `;`, TIME CODE, `--wait timecode=`);
  **720p** (JVC): other PIDs, GOP timecode at 50 / 60; **24p / 25F / 30F**: `repeat_first_field` is not read, so
  rate, length, split and MOV / MKV timing are probably wrong.
- PAT / PMT are parsed from single packets (`hdv_scan_pat_pmt()`): a section split over two packets (possible on
  other makers' cameras) is cut short. HDV audio at 44.1 / 32 kHz or mono has no test.

### DV

- Error counts on a worn live tape against what is visible (the Sony and Samsung quirks in `dv_error.c` come from
  files); frames lost at a real dropout.
- 16:9 DV and a 4:3 / 16:9 change mid-tape; 32 kHz 12-bit and 4-channel audio, an audio mode change mid-tape
  (keep a short NTSC 12-bit recording as `tests/data/dv-ntsc-32k.dv`); 24p / 24pA tapes (DVX100, Canon 24F);
  DVCAM, DVCPRO25, Digital8 (also as decks).
- **Tapes that mix DV and HDV, or PAL and NTSC** (in code): what the camera or deck sends at the switch (bus
  reset, gap, garbage, plug / format change timing), then set MarvinPlayoutDV's format-switch defaults to match
  ([playout.md](../reference/playout.md#tapes-that-mix-formats)); the same for an HDV format or PID change.

### Other makers' cameras and decks

- Never tried: Sony HDV, JVC, Panasonic HDV, dedicated decks. Record per device in
  [deck-control.md](../reference/deck-control.md): UNIT INFO, SUBUNIT INFO, transport-state bytes per mode, TIME
  CODE answers in camera and VCR mode, oMPR / oPCR, an AV/C `--debug` log, a short capture.
- Code assumptions to watch: the tape subunit is at `0x20` (SUBUNIT INFO is never sent), camera vs VCR mode is
  not detected, absolute track number is not used, and there is no "deck not responding" status.

### Analog

- NTSC S-video, PAL-M, PAL-N, NTSC-J and SECAM sources; weak or jittery sources with `--std auto`.
- The standard changing during a capture (the restart happens only while READY).
- A capture of an hour or more with a real signal, audio checked to the end.

### Drives, hosts and GUIs

- FAT32 stick (the detection itself is untested; analog stops at 4 GiB), a nearly full, slow, network or pulled
  drive (also analog AVI / FFV1), an 8-hour capture per OS, a DV AVI over 1 GiB in an editor.
- Android on a phone (never run with the box): permission and attach intent, unplug, thermal, Android 11-16,
  16 KB pages, the MediaCodec encoder, HDV MOV / MKV. Windows on Arm, Intel macOS, AMD / ASMedia / Renesas USB
  controllers, hubs, a live capture with each hardware encoder, the CLI when its console closes or at logoff.
- Sleep, resume and USB autosuspend are not handled.
- GUIs: aspect / title / scene-split enable states and tooltips; Windows logoff / shutdown during a capture; the
  stop dialog when a file cannot be finished (all three).
- **Live sound buffer** (`marvin_monbuf.c`, 2026-12-25): listen on all three GUIs, stable and unstable tape, analog
  and DV: no crackle, `audio monitor: N gap(s)` only when the source stops, lip sync.

### Test gaps and open decisions

- No scripted AV/C / bus-reset seam for the session's deck code; no USB seam for libusb; CI runs only on manual
  dispatch and has no sanitizer builds.
- Decide: detect 24p (and remove pulldown)? A
  12-bit <-> 16-bit audio change starting a new file, and format cuts counting as scene numbers: wanted? An
  analog standard change mid-capture: new file, stop or carry on? Sleep: stop with "device lost"?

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
- **AV/C TIME CODE drop-frame bit** (`marvin_deck_parse_timecode`, bit 6 of the frame byte as SMPTE 12M /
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
- The host's Y/C phase rule in `marvin_acap` can misfire on saturated chroma; a sync-tip run rule (24 in a row,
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
  `marvin_hw_fx2ram_eeprom_name`.
- The 710's expected HS power (`marvin_hw_fx2fw_expected_power`) is a guess, as the 700 (80 / C8), until its dump exists.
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
  (`MARVIN_STOP_DECODE_SLOW`, [analog-engine.md](../reference/analog-engine.md#keeping-up)).
