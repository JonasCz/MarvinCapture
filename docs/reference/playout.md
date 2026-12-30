# DV and HDV playout over FireWire (MarvinPlayoutDV)

`MarvinPlayoutDV` plays a `.dv` (DV) or `.m2t` / `.ts` (HDV) file out of the unit's FireWire port as a
**virtual tape deck**, on every model. It is a separate program next to `MarvinCaptureCLI` (owner
decision 2026-12-20: not a CLI verb) and a thin front end of the core's `marvin_dvplay_*` API
(`src/api/marvin_api.h`). It runs on our own `dvout` FPGA image; the image (IT engine, OUT records,
registers, events) is described in [fpga-dv.md](fpga-dv.md), the host 1394 stack in
[host-1394.md](host-1394.md). Analog playout is the separate program `MarvinPlayoutAnalog`
([../cli.md](../cli.md#analog-playout-marvinplayoutanalog), [core-runtime.md](core-runtime.md#analog-playout-in-the-app),
[fpga-aplay.md](fpga-aplay.md)).

**Status:** DV PAL / NTSC and HDV played byte-identical (DV) / picture-exact (HDV) into a second Marvin,
as a virtual deck driven over AV/C and through bus resets ([Hardware results](#hardware-results)). Not
tried yet: a camcorder or a PC as the receiver / controller, mixed tapes, recording to tape.

## Usage

```
MarvinPlayoutDV [-d ID] [--play] [--channel N] [--for DUR] [--log FILE] [--debug] FILE
MarvinPlayoutDV tape.dv                         # wait for the recorder, play on its PLAY
MarvinPlayoutDV --play --channel 63 tape.dv     # a recorder that only listens
```

| Option | |
|---|---|
| `-d`, `--device ID` | the unit (an id or serial as `MarvinCaptureCLI --list-devices` shows it); default the first one |
| `--play` | the deck plays at once when the stream runs, for a recorder that sends no PLAY |
| `--channel N` | send at once on channel N (1-63) instead of waiting for a recorder to connect; 63 needs no isochronous resource manager (IRM), any other channel and the bandwidth are allocated at the IRM |
| `--for DUR` | stop DUR after the first PLAY (`HH:MM:SS`, `80s`, `1m30s`, `2h` or seconds) |
| `--log FILE`, `--debug` | log to a file too; one plain status line per second plus the debug log |

One file; AVI / MOV are not read. Ends when the file has played to its end after a PLAY, or with Ctrl+C.
Exit codes: 0 played, 1 usage or a file it cannot play, 2 device, 4 the stream had a fault (frames late on
FireWire), 5 nothing sent (no recorder connected), 130 Ctrl+C. The command line and help text live in the
core (`marvin_dvplay_parse_args`, `marvin_dvplay_help`; test `test_marvin_dvplay`).

The developer tool `MarvinFpgaTool fw-dv-out FILE...` runs the same engine with more options: several
files as one tape, `--secs`, `--stall-ms` (forced underruns), `--queue-ms`, `--zero-len`, `--no-debt`,
`--no-cycle-match` ([fpga-tool.md](fpga-tool.md)).

## What it does

- The unit appears on the bus as a tape deck with the file as its tape. A controller (a capture program,
  a camcorder or deck set to record from DV in, or another Marvin running `MarvinCaptureCLI --rew --wait
  --play --capture ...`) connects our output plug and sends PLAY, STOP, wind and search like to any deck.
- It sends the stream as a camcorder does: IEC 61883-2 (DV) or 61883-4 (HDV), one isochronous packet per
  bus cycle. Stopped or winding: empty CIP packets (DV), nothing (HDV). Paused: the paused frame repeated
  (DV), nothing (HDV).
- **Bus reset:** the IT context stops until the controller connects again (IEC 61883-1: the owner restores
  the connection); the virtual deck keeps running meanwhile, like a real deck whose tape keeps moving. The
  frames played during the interruption are not sent and are counted ("N frame(s) not sent ... intended,
  not a loss"; `frames_skipped_resets`). Owner decision.
- **Root hold-off:** the link init's bus reset sets our PHY's RHB, so our node becomes root and cycle
  master. Why: an IT context only fetches with cycle starts; when an idle Marvin (or a PC without a running
  stack) is root, no cycle starts come and nothing is sent. A camcorder as root is cycle master itself.

## How it runs

`marvin_dvplay_*` (`src/engine/marvin_dvplay.c`): one thread per playout takes the unit's lock, opens it with
our firmware (`marvin_hw_bringup_open`), loads dvout (`marvin_session_load_image`: manifest, model and platform
rules, the [GUID check](core-runtime.md#guid-check-after-a-firewire-image)), then runs `marvin_dvout_run`
(`src/engine/marvin_dvout.{c,h}`), the engine MarvinFpgaTool `fw-dv-out` runs too. Its report goes to the log,
its progress into `marvin_dvplay_status_t`.

`marvin_dvout_run`:

1. Alt 2, PA3 low, drain on, events held with fault notices; link up over the I2C tunnel with the AV/C
   config ROM; `pout_tun_link` serves the target side (plug registers, FCP).
2. Two threads (`src/playout/pout_runner`): the **producer** runs the playout session (deck, tape read,
   `pout_cip`, `marvin_itrec` OUT records, IT start / stop); the calling thread **pumps the link** every
   ~1 ms. Why: an AV/C command must be answered within 100 ms and must not wait for a frame period or an OUT
   back-pressure wait. One fair link lock serializes the tunnel (I2C) and p1394 calls; the deck has its own
   lock; order link, then deck; back-pressure waits hold no lock. The pump publishes the link state
   (connection, bus resets) and reads the per-second IT status itself, so the producer takes the link lock
   only for IT reset / start / stop and a bus reset's re-scan. Why: when the producer took the link lock
   every period, the FCP answer of an AV/C STOP (~60 ms) blocked it longer than the ~49 ms of DV queued
   ahead, and the image sent ~90 underruns while frames were queued.
3. **FCP batching:** up to 5 tunnel queue-port entries per I2C write (our firmware takes 61
   bytes = 5 x 12 per write). Measured: AV/C answers mean 52.5 ms, max 58 ms, none over 100 ms (unbatched:
   mean 76 ms, max 85 ms).
4. **OUT stream:** 16 KiB chunks (32 x 512-byte packets, register 61 = 1f) alternated between EP 0x02 and
   EP 0x06, ~500 ms queued as for the capture (`marvin_hw_mode_usbq`'s dvout row: 57 transfers in flight + 2 chunks
   waiting per endpoint; settings `[USB] dvout_queued_ms`), a 3000 ms OUT transfer timeout (fatal). The queue is
   bounded in bus cycles too (`cyc_max`): a chunk of blank tape lasts 157 ms, one of DV 4.4 ms. The context starts
   after 12 chunks or 500 ms of blanks, not after a full queue. What the deck gives goes out ~500 ms later, so
   `marvin_dvout` takes that off the deck's play and pause delays and off the timecode it reports while playing
   (`output_lag`): PLAY to picture stays 1.0 s, PAUSE and STOP take ~0.5 s instead of 0.3 s. The writer thread (`fdo_writer_main`) is boosted and only does USB; a libusb event
   error ends the run with the reason, an unplugged unit = `MARVIN_ERR_UNPLUGGED`.
5. Start / stop of the IT context (reset, template, prefill, cycleMatch start, stop):
   [fpga-dv.md](fpga-dv.md).

A run fails the check (exit 4) on underruns while data was queued; underruns after the last data (deck
stopped, file ended) are normal.

## Code layout

| File | What |
|---|---|
| `src/cli/marvin_playout_dv.c` | `main()`: the command line (from the core), Ctrl+C, status lines |
| `src/engine/marvin_dvplay.{c,h}` | the API: unit, firmware, image, thread, status, exit codes; options and help text |
| `src/engine/marvin_dvout.{c,h}` | the engine: link, virtual deck, OUT writer, IT engine control, report |
| `src/engine/marvin_itrec.{c,h}` | OUT record writer, dvout register map and status decoding, a C model of the IT engine (tests) |
| `src/playout/pout_cip` | IEC 61883-2 / -4 packetizer: a frame in, one packet per bus cycle out (CIP header, DBC, SYT / SPH, empty packets) |
| `src/playout/pout_tape` | the tape: files, frame index, timecode per frame, timecode -> frame, frame reads; mixed formats |
| `src/playout/pout_deck` | the transport model with timing (pure, fake-clock testable) |
| `src/playout/pout_avc` | AV/C target: command frame in, response frame out, deck command applied |
| `src/playout/pout_csr` | plug registers (oMPR / oPCR / iMPR), incoming requests -> responses, the AV/C config ROM |
| `src/playout/pout_tun_link` | the target side over any p1394 transport (the dvout tunnel): request handler, owed responses, bus resets, AV/C latency |
| `src/playout/pout_runner` | producer thread + link pump, the two locks |
| `src/playout/pout_session` | the playout loop: deck -> tape -> packetizer -> output once per frame period; hooks for the device |
| `src/playout/pout_script` | the action sequencer and its argument parser (used by the session; MarvinPlayoutDV exposes only `--play` / `--for`) |
| `src/playout/pout_switch` | what happens when a mixed tape changes format |
| `src/playout/pout_out.h`, `pout_out_file.c` | output interface; the file output (tests: packets taken apart again, CIP DBC checked) |
| `src/playout/pout_dirt` | test seam `POUT_TEST_DIRT`: tape frames sent damaged, for testing a capture's retry |

`src/playout` builds into `marvin_playout_pure` (no libusb); each `tests/playout/test_*.c` is a ctest
test. The packetizer was proven on hardware before dvout and is not duplicated.

## Virtual deck

### Config ROM

Controllers look for an AV/C unit directory: unit spec ID `0x00A02D`, software version `0x010001`. The
playout's ROM carries it (`pout_csr_config_rom`, built by the core's `p1394_config_rom_build`, the same
layout as the capture ROM, IEEE 1212 CRCs); the capture's ROM has Pinnacle's own specifier
([startup.md](startup.md#our-config-rom)). The bus info block's GUID follows
[the vendor order](core-runtime.md#guid-check-after-a-firewire-image).

### Plug registers and connections

| Register | Address | Content |
|---|---|---|
| oMPR | `0xFFFFF0000900` | data rate capability, broadcast channel base 63, 1 output plug; read only |
| oPCR[0] | `0xFFFFF0000904` | online, broadcast, point-to-point count, channel, data rate, overhead ID (controller-writable by compare-swap lock), payload 122 quadlets (DV) / 146 (HDV) |
| iMPR | `0xFFFFF0000980` | 0 input plugs (the deck only plays; RECORD is rejected) |

Transmission is wanted while oPCR[0] is online and either broadcast is set or the point-to-point count is
above 0 (`pout_csr_tx`). Incoming quadlet / block reads, compare-swap locks (extended tcode 2) and FCP
command writes to `0xFFFFF0000B00` are answered; anything else gets `address_error` (`type_error` for the
wrong request type on a plug). The AV/C response goes to the controller's FCP_RESPONSE
(`0xFFFFF0000D00`). Config ROM and IRM register reads never reach the host: the OHCI core answers them.
All requests are split transactions (acked pending) and are answered within the 100 ms split timeout.
A local connection (`--channel`) sets the broadcast connection itself; a channel other than 63 is
allocated at the IRM (`BANDWIDTH_AVAILABLE` / `CHANNELS_AVAILABLE` at `0xF0000220` / `224` / `228`).
Bus resets clear the plugs and drop what was owed to the old generation.

### AV/C target

`pout_avc` answers what the Canon HDV and the DV camcorder answered ([deck-control.md](deck-control.md))
and what Windows asked at enumeration ([startup.md](startup.md)): UNIT INFO (tape recorder; company ID 0,
which some controllers may dislike), SUBUNIT INFO, PLUG INFO, INPUT / OUTPUT PLUG SIGNAL FORMAT (DV SD
625-50 / 525-60, or MPEG-TS for HDV, [hdv.md](hdv.md)), TRANSPORT STATE, PLAY (forward, pause, reverse
search when enabled), WIND (FF, REW, stop), TIME CODE status and **TIME CODE search** (a file seeks, so
unlike the tested decks the virtual deck does it), MEDIUM INFO; RECORD is REJECTED, vendor-dependent
commands NOT_IMPLEMENTED. Every answer byte without a recorded camera answer behind it is marked "guess"
in `pout_avc.c`.

## The timing model

A guess until a real receiver has been tried; `pout_deck_timing_t` holds it (`pout_deck_timing_defaults`).

| What | Default |
|---|---|
| stop or pause -> play | 1.0 s before the picture starts |
| play -> pause or stop | 0.3 s; play goes on meanwhile |
| FF / REW | 30 times real time, starting 0.5 s after the command; stop at the end / start of the tape |
| timecode search | wind to the target, 1.5 s settle, end paused there |
| reverse search (off unless `rsearch_speed` > 0) | starts 0.5 s after the command, winds back, sends the frame under the head each period (DV), reported as PLAY `49`..`4F`; PLAY brakes at once, picture after the play delay |
| end of the tape in play | STOP |

A command changes the state a controller sees at once (as AV/C decks do after ACCEPTED); what comes out
follows after the delay. **In PLAY the tape advances exactly one frame per frame period sent**, so a late
loop iteration never drops or repeats a frame; the bus pace decides, the wall clock only drives mode
changes and winding. Pausing freezes on the frame sent last; PLAY after it sends that frame once more.
HDV starts playing at the GOP start at or before the requested frame, so what goes out can be up to a GOP
behind the deck's timecode.

## Tapes that mix formats

The engine plays several files as one tape (`fw-dv-out a.dv b.m2t c.dv`; MarvinPlayoutDV takes one file).
Each file is one recording in its own format and keeps its own timecode base (a file without timecode
continues from the previous file's last label, rescaled to the new base). The deck counts tape frames, one
per output period; its wind speed uses the first file's frame rate.

**What a real camera sends when its tape switches format has not been observed.** The guess lives in one
table (`src/playout/pout_switch.c`): when the next frame is in another format, (1) **gap**: no packets for
`gap_s` (the deck keeps playing, so those frames are lost like a running tape), (2) the stream starts again
in the new format (new CIP header, DBC from 0) with **blank** time of empty packets, (3) frames go on (HDV
from its GOP).

| Switch | Gap | Blank | Bus reset | Restart IT | Why |
|---|---|---|---|---|---|
| DV <-> HDV | 1.0 s | 0.2 s | no | yes | camcorders with an "i.LINK conversion" setting switch the stream with the tape and warn of an interruption; packet size and CIP format change |
| DV PAL <-> NTSC (also HDV 50 <-> 60 Hz) | 0 | 0.5 s | no | no | the stream goes on; the deck re-locks its servo |
| HDV 1080i <-> 720p | 0.5 s | 0.2 s | no | no | same CIP format, the encoder chain restarts |

From the switch on, the OUTPUT PLUG SIGNAL FORMAT answer and the oPCR payload follow the new format; on
dvout the new format's template record goes before its first packet. Bandwidth and packet sizes of a mixed
tape are sized for HDV (584-byte packets) up front, so the IRM allocation does not change mid-stream.
Tests: `test_pout_switch`, `test_pout_session`. Real-camera behaviour to check:
[open-items.md](../handoff/open-items.md#cameras-tapes-drives-and-hosts-not-yet-tried).

## What is a guess

- The timing model and the format-switch table (above).
- AV/C answers without a recorded camera answer; UNIT INFO company ID 0.
- That a controller finds the node from the AV/C unit directory alone; the oPCR field widths for HDV.
- HDV: timecode from the GOP headers (not the aux stream); a "frame" is a slot of 1/fps on the PCR
  timeline (720p50/60: two pictures per slot); the last frames of an HDV tape are not sent.
- SYT: `pout_cip` puts a DV frame's SYT at its start + 3 cycles (PAL, offset 0) or + 2 cycles with the
  exact 4004/15 offset (NTSC), inside IEC 61883-2's 450 us; a camcorder recording our stream is the real
  test. Speed: S100 by default.

## Hardware results

On dvout (2026-12-19 / 20; details and the IT measurements in [fpga-dv.md](fpga-dv.md)):

| Run | Result |
|---|---|
| 700 (dvout) -> 500 (dv capture), PAL 60 s, channel 63, script mode | 745 frames byte-identical in sequence + the cut last frame; 0 underruns while data was queued |
| virtual deck: PLAY / STOP over AV/C from the capturing box | OK, AV/C max 49 ms; 422 frames identical + the cut edge |
| bus reset at 10 s, issued by the capturing process | sender: "the deck ran on from frame 175 to 185, 10 frame(s) not sent"; receiver: 535 frames identical, in order on each side of the gap, the reset gap counted apart from loss |
| `MarvinPlayoutDV -d ... --for 20 pal60.dv` into `fw-dv-capture --play` on the 500 | exit 0, 380 frames sent, AV/C max 47 ms; 372 byte-identical in sequence + the cut edge |
| 510 -> 500 / Deluxe, 700 from Mac and Linux hosts | PAL, NTSC, HDV byte-identical; forced underruns lose nothing; cross-host (Linux sender, Mac receiver) identical |
| 500 (dvout rev 3) -> 700 (`MarvinCaptureCLI --play --capture`), NTSC | 20 frames byte-identical |

### Vendor bitstream results 2026-11

Measured with the vendor bitstream and the old program (510 -> 500, then the Deluxe as player): DV PAL and
NTSC bit-exact, HDV 1080i50 picture-exact (per-frame MD5 of the decoded pictures; the TS bytes differ
because the stream is re-paced), virtual deck and script mode, a bus reset mid-stream survived. Lessons
that still hold:

- Without a cycle master no cycle starts come and the IT context never runs (the root hold-off above).
- A stale IntEvent.cycleInconsistent keeps a cycle-matched IT context inactive for good (OHCI 9.5.1); the
  link sets it when it first takes over the other unit's cycle starts, whose timer is seconds apart. Until
  2026-12-20 the start did not clear it: with the other unit idle, playout often failed at once ("bulk OUT on
  EP 02 timed out (6144 of 16384 bytes), no data writeback"). Not a receiver dependency: broadcast on
  channel 63 needs no listener.
- Bus resets must be taken from the interrupt event at once, not from SelfIDCount (which lagged ~1.5 s): a
  controller reconnects within milliseconds of its reset, and a late rescan wiped the new connection
  (virtual deck: PLAY, 0 frames sent).
- Once the last tape frame was missing in virtual-deck captures (499 / 500, 598 / 599); with the Deluxe as
  player the last frame arrived (716 / 716, 150 / 150), and the dvout runs above end with the cut edge only.

## Not tested yet

1. A DV camcorder in VCR / DV-in mode as the receiver (picture on the camcorder), and replugging it while
   playing.
2. A PC as the controller (Windows MSDV, WinDV, Linux dvgrab): node found, plug connected, PLAY / STOP /
   FF / REW / timecode search.
3. HDV to a real HDV camcorder.
4. A mixed tape against a capture program, compared with a real camera ([open-items.md](../handoff/open-items.md#cameras-tapes-drives-and-hosts-not-yet-tried)).
5. Recording to tape: AV/C RECORD to the camcorder while playing ("export to tape").
