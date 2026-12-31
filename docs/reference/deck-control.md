# Deck control (AV/C over FCP)

> Since 2026-12-19 the app runs on our own FX2 firmware and `dv` FPGA image, no vendor files.
> AV/C deck control works the same way over it: the host 1394 stack sends the same transactions
> through the image's PCI tunnel ([startup.md](startup.md#the-open-path),
> [host-1394.md](host-1394.md)). The tests and logs below
> were made with the vendor bitstream; the EP 0x02 / EP 0x84 / EP 0x88 details are that
> bitstream's and are kept as reference.

**Status (2026-09-25): working.** Tested on a Canon HDV camcorder (company
ID `0x000085`, 1080i/25 HDV tape) with `pindeck`, a deck-control tool since
removed (the traffic shown below is what `MarvinCaptureCLI --debug` prints for
the same commands):

- Play, Pause, Stop, FF, Rewind, TRANSPORT STATE and TIME CODE all work.
- Every command is answered on a **single send**, within a few
  milliseconds, and takes effect immediately.
- That was confirmed independently of the camera's replies by the vendor bitstream's
  EP 0x88 stream: about 3.6 MB/s of HDV while the tape moves, 0 when stopped.
- The GUI and `MarvinCaptureCLI` use it through the session engine (`marvin_deck`).
- The capture flow (rewind first, time limit, no-signal stop) was
  also verified on a Pinnacle 510-USB with a DV camcorder (short tape), see
  "Capture flow in the session engine" and "Verified on the DV camcorder".
- A Canon HDV camcorder with an HDV tape was tested again on a Pinnacle 510-USB
  (2026-10-03): rewind, FF, PLAY, STOP, capture with timecode waits, see
  "Verified on the Canon HDV camcorder".

The transport lives in the core library:
[`src/core/marvin_hw_1394.c`](../../src/core/marvin_hw_1394.c) provides
`p1394_avc()`. It relies on the start-up described in
[startup.md](startup.md). Over our `dv` image it runs on the tunnel transport
(`src/core/p1394_transport_tunnel.h`); the vendor bitstream's message framing on
EP 0x02 / 0x84 (reference) is in [host-1394.md](host-1394.md).

Output of the removed `pindeck` (`state play wait:6 timecode pause state ff
wait:3 rew stop`); `MarvinCaptureCLI --debug` prints the same bytes as
`debug: AV/C -> 00 20 c3 75` and `debug: AV/C <- ACCEPTED 09 20 c3 75`:

```
device up (5.4 s), camera is node 1
[  5.652] step state
  <- STABLE          0c 20 c4 60          transport: WIND stop
[  5.662] step play
  <- ACCEPTED        09 20 c3 75          PLAY forward
  [  7.673] EP 0x88:    219.6 KB/s        (tape threading)
  [  9.703] EP 0x88:   3664.8 KB/s
[ 11.669] step timecode
  <- STABLE          0c 20 51 71 06 33 01 00   time code 00:01:33:06
[ 11.672] step pause
  <- ACCEPTED        09 20 c3 7d          PLAY forward-pause
[ 13.695] step state
  <- STABLE          0c 20 c3 7d          transport: PLAY forward-pause
[ 13.703] step ff
  <- ACCEPTED        09 20 c4 75          WIND fast-forward
  [ 15.719] EP 0x88:      0.0 KB/s
...
```

## Where the recipe came from

No new capture was needed. The old replayed start sequence already
contained about 45 complete AV/C transactions: the ones Windows'
`avc.sys`/`msdv.sys` issued while enumerating the camera, including
TRANSPORT STATE (`01 20 d0 7f`). Deck control is the same transaction with
a different payload.

MarvinBus64.sys contains **no AV/C or FCP code at all**, so there was
nothing vendor-specific to reverse: our driver plays the role of `avc.sys`.
The relevant decompile functions:

- `REQUEST_ASYNC_WRITE` = `FUN_00013ad0`.
- Header builders `FUN_00034d60` (tcode 0), `FUN_00035250` (tcode 1) and
  `FUN_000354b0` (tcode 9).
- The IRB table is at VA `0x4c000`.

`MarvinCaptureCLI --debug` prints this traffic (`AV/C -> ...` for each command
frame, `AV/C <- ACCEPTED ...` for the response, the ctype name first). Raw
AV/C probing of arbitrary frames (the old `pindeck raw:<hex>` and `reg:<ohci
offset>` steps) is no longer available from a shipped tool; the debug log shows
the traffic of the normal commands only.

## Sending a packet (AT request context)

With the vendor bitstream (reference). Over our `dv` image the host writes the same OHCI
descriptors into the image's PCI target RAM through tunnel entries, and the completions come
back as event records ([host-1394.md](host-1394.md)).

`p1394_submit()` sends each transaction cold, one at a time, from RAM slot
`0x11c0`, as one EP 0x02 transfer:

1. type 2: OHCI `0x184` (ATreq.ContextControlClear) = `0x8000` (run).
2. type 8: the descriptor block into device RAM at `0x11c0`.
3. type 2: OHCI `0x18c` (ATreq.CommandPtr) = `0x11c0 | Z`.
4. type 2: OHCI `0x180` (ATreq.ContextControlSet) = `0x9000` (run|wake).

It then waits for the xferStatus writeback. A busied request is sent again, see "Busy camcorders" below.

The vendor driver *chains* blocks through three slots instead
(`0x11c0`/`0x11e0`/`0x1200`), patching the previous block's branch word.
Since we wait for each status anyway, chaining buys nothing.

| form | block | Z | status writeback |
|---|---|---|---|
| quadlet write (tcode 0) | `120c0010 0 0 0` + 4 header quadlets (data in q3) | 2 | base+0x0c |
| write response (tcode 2), quadlet read (tcode 4) | `120c000c 0 0 0` + 3 header quadlets | 2 | base+0x0c |
| block write (tcode 1), lock (tcode 9) | `02000010 0 0 0` + 4 header quadlets + `100c<len> <base+0x30> 0 0` + payload | 3 | base+0x2c |

**The OHCI AT header:**

- `q0 = tl<<10 | rt<<8 | tcode<<4 | spd`. rt is 1 (retry_X) in every packet we send: "Software should set
  rt to retry_X" (OHCI 1.1, 7.8). Requests carried 0 (retry_1) until 2026-12-24.
- `q1 = dest<<16 | offset_hi`; for responses, `dest<<16 | rcode<<12`.
- `q2 = offset_lo`.
- `q3 = len<<16 | extended tcode` for block/lock, or the data quadlet for a
  quadlet write.

**Payload bytes, including the data quadlet of a quadlet write, go in wire
order** (`00 20 c3 75` as bytes), because `noByteSwapData` is cleared.

**Completion** is a type-9 write to the status address on EP 0x84. Bits
20:16 of the value are the OHCI event:

| code | event |
|---|---|
| `0x11` | ack_complete |
| `0x12` | ack_pending |
| `0x14` | ack_busy_X (retried) |
| `0x03` | evt_missing_ack (no node at that address) |

## Receiving (AR contexts)

With the vendor bitstream (reference); over our `dv` image every DMA write of the FW3226 comes
back as an event record instead of a type-9 message.

**Buffers.** The AR request buffer is device RAM `0x3000`–`0x4fff`, and the
AR response buffer is `0x5000`–`0x6fff`.

**Arrival.** Every received packet arrives promptly as a type-9 message
into those ranges:

1. 4 header quadlets;
2. the payload, in wire order;
3. a trailer quadlet whose bits 20:16 are the ack our link sent.

**Where each answer lands:**

- The camera's responses to our reads and locks, and its write responses,
  land in the AR response buffer.
- Its FCP reply is a write to our `0xFFFFF0000D00` in the AR request
  buffer, acked `ack_pending`. We owe it a write response (tcode 2, its
  tlabel, rcode 0), which `p1394_answer_owed()` sends (while capturing,
  `p1394_async_service()` on every read-loop tick, without waiting and
  before the next queued AV/C command).

## AV/C commands (VCR subunit, `0x20`)

| step | bytes | observed on the Canon |
|---|---|---|
| play | `00 20 c3 75` | ACCEPTED. The stream runs at ~210 KB/s for ~3 s while the tape threads, then 3.6 MB/s. |
| pause | `00 20 c3 7d` | ACCEPTED; state `c3 7d`; the still frame keeps streaming |
| stop | `00 20 c4 60` | ACCEPTED; the stream drops to 0 within ~1 s |
| ff | `00 20 c4 75` | ACCEPTED; state `0b … c4 75` (IN_TRANSITION) while winding |
| rew | `00 20 c4 65` | ACCEPTED; likewise |
| search (time code control) | `00 20 51 20 FF SS MM HH` | NOT_IMPLEMENTED on the DV camcorder and on the Canon HDV (see below) |
| state (status) | `01 20 d0 7f` | `0c 20 <transport opcode> <mode>` |
| unit info | `01 ff 30 ff ff ff ff ff` | `0c ff 30 07 20 00 00 85` (VCR, Canon) |
| subunit info | `01 ff 31 07 ff ff ff ff` | `0c ff 31 07 20 38 ff ff` on the DV camcorder and on the Canon HDV camcorder of 2026-10-03; an earlier Canon HDV unit (first tests, `pindeck`) was recorded as NOT_IMPLEMENTED, so it varies by unit |
| time code (status) | `01 20 51 71 ff ff ff ff` | `0c 20 51 71 FF SS MM HH` (BCD) while playing; on the Canon HDV also while winding, REJECTED at the start of the tape |

## Reverse search and other transport commands

Checked against the AV/C Tape Recorder/Player Subunit Specification 2.4 (1394 Trade Association
TA 2004005; clause numbers below are that document's); the general rules (ctype, response codes,
SPECIFIC INQUIRY) are in the AV/C General Specification 4.1 (TA 2001012). M / R / O: mandatory,
recommended, optional in the spec. **Not in IEEE 1394 itself**, which defines the bus, the
packets and the CSR / configuration ROM, not AV/C. Values marked *untested* have not been sent to
a real deck.

PLAY (`00 20 c3 <operand>`):

| operand | meaning | here |
|---|---|---|
| `75` / `7d` | FORWARD / FORWARD PAUSE (M) | used, both test decks |
| `65` / `6d` | REVERSE (x1) / REVERSE PAUSE (O) | untested |
| `30` / `40` | NEXT FRAME / PREVIOUS FRAME, jog (R) | untested |
| `31` / `41` | SLOWEST FORWARD / SLOWEST REVERSE (R) | untested |
| `32`-`37` / `42`-`47` | SLOW FORWARD / SLOW REVERSE 6..1 (O; 1 is the fastest slow speed) | untested |
| `38` / `48` | X1 / X1 REVERSE (O) | untested |
| `39`-`3e`, `3f` | FAST FORWARD 1..6 (O), FASTEST FORWARD (**M**) | the retry skips good tape with these; not tried with it on a camcorder |
| `49`-`4e`, `4f` | FAST REVERSE 1..6 (O), FASTEST REVERSE (**M**) | the retry winds back with these ([retry.md](../retry.md#winding-back)); not tried with it on a camcorder |

Speeds rise with the number: SLOWEST <= SLOW 6 <= .. <= SLOW 1 <= X1 <= FAST 1 <= .. <= FAST 6 <=
FASTEST (4.15). Only FASTEST FORWARD / REVERSE are mandatory. A deck with one speed in a group may
answer NOT IMPLEMENTED to the others, or take them all as FASTEST; one with several must take every
FAST n and map it to a speed it has. TRANSPORT STATE (4.29, Table 46) answers `c3 <mode>`: the
actual speed, or with one speed only the UNSPECIFIED code (`4f` for any fast reverse, `3f` fast
forward, `31` / `41` slow), so it need not echo what was sent. `marvin_deck_state_from_avc()` maps
`49`-`4f` to REWINDING and `39`-`3f` to FAST_FORWARD.

WIND (`c4`, 4.30): `60` STOP, `65` REWIND, `75` FAST FORWARD (M), `45` HIGH SPEED REWIND (O). The
spec: "All of the WIND subfunctions typically cause the transport mechanism's playback and record
head(s) to be unloaded from the medium" -- unlike PLAY's search modes, which play with the heads on
the tape. This is why the retry prefers reverse search.

Other tape subunit commands, all *untested* (neither test deck has been asked):

| command | bytes | note |
|---|---|---|
| LOAD MEDIUM (4.10, O) | `00 20 c1 60` eject, `31` open tray, `32` close tray | optional; camcorders mostly eject by hand (a mechanical door); a stand-alone deck (DSR / GV series) may take it. TRANSPORT STATE says `c1 60` when no cassette is in (shown as "No tape"). Used: the Eject button / `--eject`, see below |
| RECORD (4.18) | `00 20 c2 75` record, `7d` record pause (M for a recorder), `31`-`38` / `41`-`48` insert areas | the former MarvinPlayoutDV rejected it; nothing here records to tape |
| MEDIUM INFO (4.12, R) | `01 20 da 7f 7f` | answer: cassette type (`31` DV standard, `32` MiniDV, `33` DV medium, `60` none) and tape grade / write protect (`30` / `40` may record, `31` / `41` inhibited) |
| RELATIVE TIME COUNTER (4.22, R) | `01 20 57 71 ...` status, `00 20 57 20 ...` search | the deck's counter, where TIME CODE is blank |
| ABSOLUTE TRACK NUMBER (4.3) | `01 20 52 71 ...` status (M for DV), `00 20 52 20 <ATN> <medium>` search (R) | status works on the Canon; the last byte is the medium type (`0b11111` + 3 bits for DV, so `ff`, Table 11), as in the one form the DV camcorder accepted (`00 20 52 20 00 00 01 ff`; the 3 bytes before are the 23-bit track number and a flag bit, Fig 11) |
| TIME CODE (4.28) | `00 20 51 20 FF SS MM HH` search (R for DV), status M | NOT_IMPLEMENTED on both test decks; a deck ends a search paused |
| SEARCH MODE (4.23, R) | `01 20 50 7f` | which search runs (TIME CODE, ATN, ...) |
| OUTPUT SIGNAL MODE (4.14, status M) | `01 20 78 ff` | the stream it sends: `00` / `80` DV 525-60 / 625-50, `10` / `90` HDV HD1 (720p) -60 / -50, `1a` / `9a` HDV HD2 (1080i) -60 / -50 (Table 21): DV or HDV before PLAY |
| POWER (unit, AV/C General 11.1, O) | `00 ff b2 70` on, `60` off | camcorders in VCR mode often refuse off |
| SPECIFIC INQUIRY | ctype `02` with any command | answers IMPLEMENTED (`0c`) or NOT_IMPLEMENTED (`08`) without doing it: a way to ask which search operands a deck has before sending one (the retry tries instead, since inquiry support itself varies) |

All tested camcorders and decks, with later measurements (the DSR-1500 does search by TIME CODE): [tested-players.md](../tested-players.md).

## Camera behaviour (Canon HDV)

- **NOT_IMPLEMENTED means "busy".** While the mechanism changes mode (for
  example tape threading after PLAY, or mid-rewind), the camera may answer
  transport commands and TRANSPORT STATE with NOT_IMPLEMENTED (`08`), where
  it should say REJECTED or INTERIM. `marvin_deck` retries transport commands
  up to 5 times, 0.7 s apart.
- **ACCEPTED means received, not done.** A TRANSPORT STATE sent a few
  milliseconds after STOP can still report the old mode (`STABLE PLAY`);
  about a second later it reports IN_TRANSITION or the new mode.

## Lessons that cost time

- **The replayed start sequence caused the "one command behind" effect.**
  With the old 232-packet replay, the camera seemed to execute each command
  only when the next one arrived, so a double send was needed.
  - The replay answered the camera's replies with the tlabels of a
    *different* camera, recorded in Windows. The real replies stayed
    unanswered, the camera kept re-sending them, and our commands were
    queued behind them.
  - With the generated start-up ([startup.md](startup.md)) this does not
    happen. The double send, the throw-away flush query and the "wait for
    quiet" were all removed.
- **A write response has a 12-byte (3-quadlet) header.** Sending it with
  reqCount 16 wedges the AT context: it stays `active`, `wake` is never
  consumed, and every later transaction silently goes nowhere.
- **Answer every FCP response.** Unanswered responses are re-sent about
  every 110 ms, with a new tlabel, indefinitely (Canon; a Samsung does not re-send). A command sent while
  one is still pending gets `ack_busy_X`. `p1394_avc()` answers them before each
  command, between the resends of a busied one and while waiting.
- **Match responses to commands** by subunit and opcode. The exception is
  TRANSPORT STATE, whose response *replaces* the opcode with the transport
  mode (`0c 20 c4 60` = WIND/stop).
- **The camera must be on the bus.** Start-up now reports it: "1394 bus has
  2 node(s)", "camera is node 1".

## Busy camcorders

Measured on a Samsung camcorder (vendor `0000f0`, no name in its ROM, S100; Pinnacle 500-USB, 2026-12-24) with a
test command that logged every packet with a microsecond clock and the link's own time stamps. In one
afternoon's logs 391 of 2128 commands never reached it (`FCP command not delivered (event 0x14)`); the Canon,
Panasonic and LP tape logs have 0 in 4704.

**1. It is busy after our write response.** It writes its FCP response (always tlabel 0), our link acks it
ack_pending (OHCI 1.1, 3.3.2 demands that for this address range), we send the write response, it acks that
ack_complete, and from then on it answers every request with `ack_busy_X` for about 200 ms.

| our side | next command met busy |
|---|---|
| write response as always (20-35 ms after its packet) | 37 of 40, until 216 ms after our response |
| rt 0 / rt 1 in the command | 37 / 39 of 40 |
| hardware retries (ATRetries) 15 / 0 | 39 / 38 of 40 |
| rt 0, or a wrong tlabel, in the write response | 19 / 18 of 20 |
| write response 40 ms / 260 ms later | 38 of 40 / 11 of 12 |
| write response on the bus 0-1 ms after its packet (prepared in advance) | 19 of 22 |
| ... 1-4 ms / 4-50 ms | 38 of 45 / 160 of 176 |
| write response before its packet | 0 of 123 |
| **no write response at all** | **0 of 40**, and it does not re-send its packet |
| next command 250 ms later (tape stopped), 300 ms later (playing) | 0 of 40, 0 of 25 |
| tape playing | 78 of 80, until 240 ms |

So the packet that a correct requester must get (IEEE 1394-2008 7.3; every OHCI host sends it) is what
blocks the camera, however early it comes. Neither our latency, the retry code, the label nor the resend
rate matters: the fault is the camera's. Our part was giving up: 8 resends without a pause
took 150-250 ms, about as long as it is busy, so roughly every second command of a series was lost.
Not sending the write response would avoid it, but violates the standard, and a Canon re-sends for ever.

**2. It leaves some commands unanswered** (acked ack_complete, no FCP response; AV/C General 4.1 clause 8 demands one
within 100 ms): a command right after a read or lock of ours, 15 of 105 (50 ms or more after it: 0 of
120); a command 150-400 ms after a bus reset, 18 of 115 (600 ms or more: 0 of 55). The session's first command
came right after the plug's lock and in that window. MEDIUM INFO (`01 20 da 7f 7f`) and POWER status
(`01 ff b2 7f`) it never answers.

**3. It rejects transport commands while the mechanism changes mode** (REJECTED, `0a`: "the target's present
state does not permit execution", AV/C General 4.1 clause 9): 4.6 s after a REW, about 3 s after a PLAY, about 7 s
after a reverse search ran into the start of the tape. A STOP in that
time has to be repeated; the tape winds on meanwhile (18 s of tape).

What the stack does (`P1394_BUSY_*`, `P1394_*_SETTLE_MS` in `marvin_hw_1394.h`, for every camera):

- A busied request goes out again as the same packet every 20 ms for up to 1 s (4 times the longest busy
  time seen). Write responses that come up in between go first. A busied write response is repeated only
  within the split timeout (100 ms).
- No AV/C command earlier than 1 s after a bus reset or 50 ms after our last read or lock.
- A transport command answered REJECTED is repeated like NOT_IMPLEMENTED, 0.7 s apart, 12 times
  (`MARVIN_DECK_REJECT_RETRIES`), so a real refusal (no cassette) is reported after 8.4 s.
- `avc_fail` keeps apart: not delivered because busy, not delivered at all, delivered but not answered.
  The messages follow (`marvin_deck_fail_text()`: "the deck stayed busy and did not take PLAY"); "refused"
  is only said when the deck answered so.

Before and after, same tape:

| | commands | not delivered | unanswered without the two it never answers |
|---|---|---|---|
| `--list-play-modes` twice, before | 141 | 62 (41 of 80 modes "no answer") | 2 |
| `--list-play-modes` twice, after | 120 | 0 (both lists equal, 40 of 40) | 0 |
| rewind, play, stop, play, stop, rewind, before | 93 | 12 | 1 |
| the same, after | 78 | 0 | 0 |

`--seek` after the fix: 4 of 4 landed, 0 to 1.3 s off. The camera's reading of the tape came and went (the same place: every
frame damaged, later 476 of 476 clean, then damaged again); a seek to 00:01:00:00,
where that pass gave no readable timecode for 3 s before the target, was still winding back and forth when the test
stopped it after 110 s. A capture with 4 to 5 commands a second,
293 of 298 of them resent, lost no frame (1127 of 1127, timecodes continuous).

**Slow motion does not start from STOP on it.** PLAY slow-fwd-1, slow-fwd-6, slowest-fwd and
`--play-mode slow` are ACCEPTED from STOP, TRANSPORT STATE says `c3 31`, and no picture comes for 15 to 20 s
(in the recording as well as at the tape start). From PLAY slow-fwd-6 gives pictures at once. All commands were delivered. The
session sends PLAY first on such a deck ([slow-play.md](../slow-play.md#starting-from-a-stopped-deck)).

The other cameras were not attached. For them the changes mean: the first command up to 1 s later after the
link comes up, retry_X in the request header, repeated REJECTED answers; the busy path does not run (no
`ack_busy` in their logs).

## Capture flow in the session engine

`src/engine/marvin_session.c` drives the deck during a capture (`dv_tick()`, run
from the stream loop's tick hook, about every 100 ms). Rules that matter:

- **One AV/C transaction at a time, through `marvin_deck_async_t`.** It only
  advances while `deck_busy` is set, and the 1 Hz TRANSPORT STATE poll reuses
  the same struct. Always send commands with `deck_send()`, never by starting the
  struct directly: that was why "Automatic rewind & capture" never
  sent PLAY and why Stop was lost when a capture ended (the next poll
  overwrote the command before it was sent). `deck_send()` drops an in-flight
  status query, or queues behind an in-flight command.
- **Automatic rewind & capture** (`start_deck` + `rewind_first`): REW at once
  (no stream needed), poll the state until STOPPED (BOT), wait 2.5 s, then PLAY, then open
  the file as soon as the first frame says DV or HDV (a stopped deck sends
  nothing, so the stream kind is unknown until PLAY: REW must not wait for it
  and PLAY does not wait for a stream either). BOT is accepted only 3 s after REW was
  acknowledged, because a status query right after REW can still say
  "stopped". The 2.5 s (`MARVIN_DECK_REWIND_REST_S`, `marvin_deck_rewind_rested()`) let the
  mechanism settle: a Panasonic NV-GS17 (2026-12-15) accepted a PLAY sent at once after a
  44 s rewind and reported "stopped" 2 s later, so the capture ran into the no-signal
  timeout. That the early PLAY was the cause is a guess, and the delay has not been tried on
  the camera yet. The session is REWINDING during the rewind, then internally READY
  (PLAY sent, waiting for the first frame) before CAPTURING. The API reports
  CAPTURING for that gap (`visible_state()`: READY with `capture_want_start`),
  so no UI or script sees an idle session. `last_data_s` (no-signal timer) is
  reset when the capture starts, so the minutes of rewinding never count as
  "no signal".
- **The deck's own rewind at the end of the tape is no tape.** Seen on the DV
  camcorder (2026-12-09): at the tape's end it went to REW (`c4 65` in the
  TRANSPORT STATE poll, no command sent), then stopped (`c4 60`), sending reverse
  search pictures and a still frame meanwhile. `marvin_playdir.h` keeps units whose
  timecode goes back a second time in a row, or repeats, out of the capture and
  out of "signal" (see retry.md, "The end of the tape"). Reasoned from the log
  and unit-tested; the capture with it has not run on the camcorder yet.
- **NOT_IMPLEMENTED is never a deck state.** The answer (08) echoes the
  command; it must not be mapped to a transport state.
- **A refused rewind is not a finished one.** A transport command still
  answered 08 or REJECTED (0a) after its retries, or not answered, is FAILED
  (`marvin_deck_judge_answer()`), and only an accepted one sets `deck_cmd_done_s`
  (`marvin_deck_rewind_finished()`). A REW that fails before the capture
  ends it with `MARVIN_STOP_ERROR` ("the camera did not rewind
  the tape") instead of sending PLAY where the tape is. While the capture
  rewinds, `marvin_deck()` takes only Stop, which ends the capture. Reasoned from
  the code, not tried on a deck that refuses REW: to test on hardware.
- **Stopping.** The no-signal timeout (`idle_stop_minutes`; time since data
  last arrived) and the time limit (`max_duration_minutes`, capture time,
  `elapsed_s`) end the capture: they close the file and, if `start_deck`, send
  Stop. Neither runs while a retry winds back and re-reads.
  `marvin_status_snapshot_t.idle_stop_remaining_s` / `duration_remaining_s` give
  the seconds left (-1 = off); `marvin_format_remaining()` formats "5m30s".
- **Manual stop.** `marvin_capture_stop()` sends deck Stop only if the capture was
  started with `start_deck`. `marvin_capture_stop_ex(s, MARVIN_STOP_DECK_NO | _YES)`
  overrides that either way (the GUI's "continue tape" / "stop tape" buttons);
  the Stop goes through `deck_send()` like every other deck command.
- **Retry of bad sections** (replaces multi-pass; [retry.md](../retry.md)). The
  retry engine (`marvin_retry.c`) asks through `retry_tick()` for a reverse or forward search (PLAY
  `49`-`4f` / `39`-`3f`, sent with `deck_send_bytes()` and one NOT_IMPLEMENTED retry), REW, FF,
  PLAY, STOP or PAUSE. `retry_tick()` also tells the engine what TRANSPORT STATE says, when the
  deck refused a command (`retry_cmd_failed`) or reached BOT (`marvin_deck_rewind_finished()` from
  the retry's REW). The state stays CAPTURING. The TIME CODE poll runs while the
  tape winds (no stream) and, for HDV without GOP timecode, during play; every
  answer is kept as `deck_tc_frames` for the engine (where to stop winding, the
  deck position of an HDV section); while a retry winds it asks every 0.2 s.
  Tried on the bench against MarvinPlayoutDV's virtual deck (vendor bitstream; the program was
  removed 2026-12-19; retry.md, "Bench results"), not yet on a camcorder: REW then PLAY straight from winding, how
  far a real deck runs on after REW and PLAY, its TIME CODE answers while
  winding.
- **Why it ended.** Every end of a capture goes through `capture_end()`, which
  closes the file, sends Stop if asked, and reports a `marvin_stop_reason_t` with a
  ready-made sentence (`MARVIN_EVT_CAPTURE_ENDED`, `stop_*` in the status). See
  usage.md "When a capture stops by itself".
- **Bus reset during a capture.** The bus watch (`SelfIDCount` every 0.5 s)
  runs while a capture is active too. A topology change while the capture is
  under way (file open, or rewinding for it) ends it with `MARVIN_STOP_CAMERA_LOST`
  (no deck Stop: the node may have changed) and then re-scans as when idle. A
  capture still waiting for its first frame keeps waiting. Untested.
- **End of the tape (`marvin_tapeend.c`).** The deck "left PLAY by itself" when,
  after it played forward with pictures arriving for 2 s, it reports stopped,
  rewinding, fast forward or no tape, or plays without the pictures going
  forward (its own reverse search), with no transport command of ours in the
  3 s before (any command, `cmd[0] == 0x00`, starts it over). It counts only
  once that lasted 3 s (`MARVIN_TAPEEND_SETTLE_S`) without a break: pictures played
  forward arriving again, or PAUSED, start the wait over (a damaged stretch that
  repeats one timecode looks like a still frame for a few dozen ms while the
  camera plays on; 2026-12-19). PAUSED is not an
  end. The snapshot has it as `deck_left_play`; a script's `tape-end` waits for
  it, and an "Automatic rewind & capture" (start_deck) ends with
  `MARVIN_STOP_END_OF_TAPE` when it is set, once the retry is idle (a held section at
  the end is re-read first), without a deck Stop. A camcorder that keeps PLAY
  into blank tape never triggers it: the no-signal timeout covers that. Not yet
  tested on a camera.
- **Blank section at the start.** A capture started while the deck is already
  in a blank section never gets a first frame and stays "capturing" (internally READY). With
  `start_deck` (the engine sent PLAY itself) the no-signal timeout runs from that PLAY
  (`waiting_first_frame()`, `idle_since()`) and ends it with `MARVIN_STOP_NO_SIGNAL`; without it the
  wait has no limit (the user may still have to press play). Reasoned from the code, not tried on
  a deck: the replay has no deck.
- Not yet verified on hardware: `marvin_capture_stop_ex` variants (GUI only) and
  bus reset / camera loss during a capture.
- The deck's own timecode while winding is described under "Timecode while
  winding" below.

## Timecode while winding

TIME CODE (`01 20 51 71 ff ff ff ff`, answered `0c 20 51 71 FF SS MM HH`) is
the only position the deck reports over AV/C. While the tape winds there is no
DV stream (the camera sends 0 bytes), so the timecode display would stay empty.
`dv_tick()` therefore alternates TRANSPORT STATE and TIME CODE polls (0.5 s
apart, so each every second) while the deck is REWINDING or FAST_FORWARD and no
signal is arriving, and once more after the winding stopped. An IN_TRANSITION
(`0b`) answer is accepted as well as STABLE (`0c`); NOT_IMPLEMENTED, a short
answer or `ff` (no readable time code) leaves the last value on screen. While a
stream with its own timecode runs, the stream's value is used instead.

On the Canon HDV camcorder TIME CODE answers while winding in both directions
(see "Verified on the Canon HDV camcorder"). While an HDV stream plays whose GOP
headers carry no timecode (all zeros), the same poll runs during PLAY and capture.

On the DV camcorder TIME CODE answers during PLAY and when stopped mid-tape,
and is REJECTED (0a) during FF, at the start/end of the tape and in blank
sections. During REW a single poll was REJECTED, but the engine's alternating
polling did show a live timecode while rewinding. The parsing is covered by
`tests/engine/test_marvin_deck.c`.

## Verified on the DV camcorder

Pinnacle 510-USB on Windows, DV camcorder with a short tape (about 5 min
recording):

- **TRANSPORT STATE** answers: stopped/wind-stop `0c 20 c4 60`; PLAY
  `0c 20 c3 75`; PAUSE `0c 20 c3 7d`; FF winding `0c 20 c4 75`; REW winding
  `0b 20 c4 65` (IN_TRANSITION) at the first poll, then `0c 20 c4 65`. REW
  reaching the start and FF reaching the end both end in `c4 60` (briefly
  `0b 20 c4 60` right at the end), so the `c4 60` mapping to STOPPED is right.
- **Wind/stop commands** ff `00 20 c4 75`, rew `00 20 c4 65` and stop
  `00 20 c4 60` all answer ACCEPTED (09). Wind speed is about 20x; a full
  rewind of the ~5 min recording took about 100 s.
- **Playing into blank tape:** the state stays PLAY (`c3 75`) and TIME CODE
  answers REJECTED (0a); the deck does not stop at the end of the recording.
- **No usable seek.** TIME CODE control (`00 20 51 20 FF SS MM HH`) is
  NOT_IMPLEMENTED and the deck does not move. ABSOLUTE TRACK NUMBER control
  (opcode 0x52, operand 0x20) is mostly NOT_IMPLEMENTED/REJECTED; one form,
  `00 20 52 20 00 00 01 ff`, was ACCEPTED late (about 10 s) and the deck seeked
  somewhere (ended in pause at 00:01:49:07), encoding not understood; while
  seeking the deck stopped answering status for a few seconds. Position the
  tape by FF/REW plus timecode polling instead.
- **Capture checks passed:** rewind-first capture (REW with live timecode, then
  PLAY, the file starts at the first frame); the time limit; no-signal stop (the capture stopped 1 min after the recording
  ended and the deck was stopped).

## Verified on the Canon HDV camcorder

Pinnacle 510-USB on Windows, Canon HDV camcorder (company ID `0x000085`), HDV
tape (1440x1080 25 fps, 7+ minutes recorded), 2026-10-03:

- **TRANSPORT STATE** answers: REW accepted with `09` (ACCEPTED), then state
  `0b 20 c4 65` (IN_TRANSITION) for about 2 s, then `0c 20 c4 65`; FF `0b`/`0c 20
  c4 75`; PLAY `0b`/`0c 20 c3 75`; PAUSE `0c 20 c3 7d`; stopped `0b` right after
  STOP, then `0c 20 c4 60`.
- **TIME CODE** (`01 20 51 71 ff ff ff ff`) answers while winding and counts down
  during REW (and up during FF, where the first poll right after the command was
  REJECTED), and is REJECTED (`0a`) at the start of the tape. Unlike the DV
  camcorder's FF, it keeps answering while winding. The engine's alternating
  TRANSPORT STATE / TIME CODE poll therefore shows a live timecode while winding.
- **The HDV stream's GOP timecode is 00:00:00:00 in every GOP** on this camera, so
  the status line showed a constant zero while capturing. The engine takes the timecode from AUX-V
  ([hdv.md](hdv.md#aux-v-timecode-recording-date-rec-start)), which this camera sends; a GOP timecode only once it has
  shown a non-zero value; and where a stream has neither, or with retry on, it keeps polling TIME
  CODE (0.5 s, alternating with TRANSPORT STATE) while the HDV plays, so timecode
  waits (`--wait timecode=HH:MM:SS:FF`) work during capture. See [hdv.md](hdv.md).
- **SUBUNIT INFO** is implemented on this unit: `0c ff 31 07 20 38 ff ff`.
- **No seek.** TIME CODE control (`00 20 51 20 FF SS MM HH`, several variants) and
  ABSOLUTE TRACK NUMBER control are NOT_IMPLEMENTED; ABSOLUTE TRACK NUMBER status
  works (`0c 20 52 71 ...`).
- **Conclusion:** neither tested deck (the DV camcorder, this Canon HDV) supports
  AV/C search, so there is no `--seek`; position the tape by FF/REW plus timecode
  polling.
- Capture flow verified: `--rew --wait --play --wait timecode=00:00:20:00 --capture t.ts
  --wait timecode=00:00:40:00 --stop` (the capture started at the deck's 00:00:20, the wait
  for 00:00:40 ended the capture after about 19 s, exit 0), and repeated
  `--ff --wait wallclock=00:00:40 --stop --rew --wait` rounds.

## Tool

`MarvinCaptureCLI` (`--rew`, `--ff`, `--play`, `--pause`, `--stop`, `--wait`,
[cli.md](../cli.md)) and the GUI drive the deck through `marvin_deck`. The tape keeps
doing whatever it was last told when the program exits (`--stop` also stops
it), and the camera's plug is released on exit. `--debug` logs every AV/C
exchange and the link layer; see [cli.md](../cli.md#log-file-and-stopping). The old
`pindeck` tool (with its `raw:`, `reg:` and `subunits` steps and the
`PINNACLE_DEBUG_1394` levels) is gone, and so is the per-record EP 0x84 dump of the
vendor bitstream.

## A tape of the other system (PAL / NTSC)

Measured 2026-12-29 (DV, SP): an NTSC tape in a Canon MV890 (PAL), a PAL tape in a Canon ZR85 (NTSC). Both play it
at the right tape speed and send DIF frames of the camera's own system, filled with the tape's compressed blocks as read.

**Detection** (`marvin_tapesys.c`, warned once per tape): the DSF bit of the DIF header is the camera's system,
the 50/60 bit (PC3 bit 5) of the VAUX source pack 0x60 and AAUX source pack 0x50 is the tape's. An unset
pack (all FF, in the frames the ZR85 conceals) would read as PAL and is ignored; 10 frames in a row are needed.

Blocks go by picture position: superblock row r and column c of the tape's frame land in row r, column c of the
camera's, so they sit in another DIF sequence (`(r - off[m]) mod 12` in PAL, `mod 10` in NTSC, off = 2, 6, 8, 0, 4 for
macroblock m of a segment). Audio, subcode and VAUX stay in the sequence (track) they came from. Putting the
blocks back needs no re-encoding.

| | NTSC tape, PAL camera | PAL tape, NTSC camera |
|---|---|---|
| Frames | 1 of 6 dropped, the others whole | all there, every 6th output frame is empty (STA 0xE) |
| Picture | rows 10 and 11 of 12 unused (STA 0xE) | rows 10 and 11 (bottom 96 lines) missing in 4 of 5 frames, rows 0 and 1 too in one of them; the 5th is complete, its rows 10 and 11 sent as rows 0 and 1 of the output frame before |
| Other passes | which frame is dropped depends on where PLAY started (nearly the same ones after each full rewind); three passes from different points had all 458 frames of a stretch | which frame is complete changes with each PLAY; a whole picture needs all five cases |
| Slow play | drops about 1 of 7, mixes two frames in some | no better |

Merging passes needs more than the timecode: at some frames these cameras repeat the last one or send none. The
app only warns; it does not repair such captures.

## Open items

- Send the AV/C inquiries Windows sent (UNIT INFO, plug signal format) and
  OUTPUT SIGNAL MODE (`01 20 78 ff`, mandatory status, see the table above) to
  detect DV versus HDV and the camera's capabilities before capture.

## Eject

Once per camera (when it is found on the bus) the session asks whether it ejects on command, with
a SPECIFIC INQUIRY of LOAD MEDIUM eject (`02 20 c1 60`; AV/C General 4.1: a deck answers it
without acting on it): IMPLEMENTED (`0c`) or NOT IMPLEMENTED (`08`). The status says so
(`deck_can_eject`: 1, 0, -1 not known yet), and the GUIs show an **Eject** button next to the
transport buttons only for a deck that can (`marvin_deck_eject_button()`; macOS also has Deck >
Eject). `MARVIN_DECK_CMD_EJECT` sends `00 20 c1 60`, after a WIND stop when the tape moves. The CLI
action `--eject` does the same, and fails (exit 3) on a deck that cannot. Not tried on hardware.

## Playback speed menu

The "..." button next to Eject in the GUIs lists normal speed (`c3 75`), fast forward 1 to 6 and fastest
(`c3 39`-`3f`, "7") and slow forward 1 to 6 and slowest (`c3 37`-`31`, "7"), then the same in
reverse: normal speed (`c3 65`), fast (`c3 49`-`4f`) and slow (`c3 47`-`41`); the table is `SPEEDS` in
`src/engine/marvin_deck_modes.c`, the API `marvin_deck_speed_*()`. Each is in the probe below: NOT IMPLEMENTED
sets its bit in the status's `deck_speed_missing`, which greys it out; without a clear answer it stays
enabled (normal speed always does). The decks measured so far answer IMPLEMENTED for all of them, whatever speeds they really have
([slow-play.md](../slow-play.md)). The deck reports a slow mode as playing, so Play is disabled then and
"Normal speed" is the way back. Fast reverse is reported as rewinding. Not tried on hardware.

## What a deck supports (probe)

Once per camera the session sends a SPECIFIC INQUIRY for each tape command it might use, and a few
status queries (`marvin_deck_probe()` in `src/engine/marvin_deck.c`), one per idle poll slot, and logs
the answers at INFO ("what the deck supports"; `MarvinCaptureCLI --debug`). The eject answer is
the status's `deck_can_eject`.

Canon ZR85 (NTSC MiniDV camcorder, 2026-11-23): IMPLEMENTED for LOAD MEDIUM eject, every PLAY
operand asked (forward, pause, reverse 65 / 6d, x1 48 / 38, frame steps, slow, fast forward and
reverse 39-3f / 49-4f), WIND rewind / fast forward / stop and RECORD; NOT IMPLEMENTED for WIND
high speed rewind, TIME CODE search and the relative time counter; no answer to MEDIUM INFO and
unit POWER; OUTPUT and INPUT SIGNAL MODE `00` (SD 525-60). A deck may answer IMPLEMENTED for a
whole group of PLAY speeds and use the one it has (AV/C Tape 2.4, 4.15). In a capture the
reverse search `c3 4f` searched back at about 7x with search pictures, after about 3 s in
IN_TRANSITION; TIME CODE is answered while searching and rewinding, REJECTED when stopped and in
blank tape.


## Seeking (`--seek`) and the frame rate

`--seek` (`src/engine/marvin_locate.c`) winds with FF / REW, watches the deck's TIME CODE, and plays the
last stretch by the pictures' timecode. It does not use the deck's own TIME CODE search (of the decks tested only the
DSR-1500 has it: [tested-players.md](../tested-players.md#sony-dsr-1500)).

On the Canon ZR85 (NTSC) it first landed at 5/6 of the timecode and reported success (2026-12-23):
asked for 00:03:56:00, paused at 00:03:16;21; asked for 00:03:14:00, paused at 00:02:41;19. The deck
was right, the arithmetic was not. A stopped deck sends no pictures, so whether the tape is 25 or 30
frames per second is not known yet (`is_60hz` is 0 until the first pictures). The seek turned its
target into a frame count at 25 (236 s = 5900) and compared it with the pictures' counts at 30 (frame
5901 = 196.7 s). PAL decks never showed it, nor did a second seek in the same run.

- Positions in the seek are ticks (150 a second), so the whole seconds do not depend on the rate; the
  target's frames are worked out again when the rate becomes known. **Do not compare frame counts made
  before and after the first picture.** `s->deck_tc` keeps the TIME CODE answer as the deck gave it.
- A PAUSE more than 2 s from the timecode, by the pictures, fails with exit 3.
- The ZR85's TIME CODE answers agree with the pictures (winding, stopped, starting to play). It winds
  on for a long way after STOP: told to stop at about 00:03:16 while rewinding, it stood at 00:02:55.
- Landings on the ZR85 after the fix, by the pictures' timecode, each in a new run: back to
  00:03:30:00 and 00:02:30:00, forward (FF) to 00:04:05:15, 2 to 3 frames early; a hop back of 10 s
  to 00:04:00:10, 7 frames late. The 2 s failure is covered by the unit test only.

## Every PLAY / WIND mode from the command line

`--play-mode NAME` sends any PLAY (`c3`) or WIND (`c4`) operand of the spec by name, `--avc-play OP`
/ `--avc-wind OP` any operand byte, and `--list-play-modes` asks the deck with a SPECIFIC INQUIRY
(ctype `02`) for each named mode and prints IMPLEMENTED / NOT IMPLEMENTED / REJECTED / no answer
(docs/cli.md). The table is `marvin_deck_modes.c` (`marvin_deck_mode_*()` in `marvin_api.h`); the commands
go out through the session like the other deck commands (`marvin_session_deck_bytes()`, which keeps
the deck's answer so a refusal ends the script with exit 3). Like the other transport actions they
close an open capture first and are refused while a capture runs.

Sony DSR-1500 (PAL DVCAM deck, 2026-11-30, `--list-play-modes`): IMPLEMENTED for all 36 PLAY
operands (30-4f, 65, 6d, 75, 7d) and WIND stop / rewind / fast forward; NOT IMPLEMENTED for WIND
high speed rewind (`c4 45`). An undefined operand (`--avc-play 0x50`) is answered NOT IMPLEMENTED.
What the deck sends when it has nothing to play (measured 2026-12-29 on the 700-USB, a tape with DV and HDV recordings):
stopped, the last frame it read again and again, bit for bit the same, with that frame's timecode. In PLAY over blank tape
after the recording, nothing; it answers `IN_TRANSITION 0b 20 c3 75` all the while (we show "Playing"). Colour bars, which
it can send too, were not seen. Of an HDV recording it makes frames with most blocks marked bad, no timecode or one of a while ago, and stills of up to several seconds.
`marvin_playdir` takes such a still for no signal after a second, `marvin_tapeend` for the tape's end after 15 s, the retry
engine for no picture after 3 frames. A still is one tape frame with both its fields, so it combs where the picture moved.

Tried from a stopped deck, watching the stream timecode in the status line:

| mode | answer | TRANSPORT STATE | tape speed seen |
|---|---|---|---|
| `slow-rev-1` (`c3 47`) | ACCEPTED, IN_TRANSITION ~1 s | `c3 47` | about 13 frames/s backwards: about 1/2 x |
| `slowest-rev` (`c3 41`) | ACCEPTED | `c3 41` | about 1 frame per 1-2 s backwards: about 1/30 x |
| `x1-rev` (`c3 48`) | ACCEPTED | `c3 48` | about 25-27 frames/s backwards: 1 x |

The deck sends DV the whole time (the timecode in the status moves), and reports the mode it was
given, not an UNSPECIFIED code.

## Slow play on an HDV tape (Sony HDR-HC1E)

HDV tape, camera in tape mode, 500-USB, each mode sent from PLAY and captured for 15 s (2026-12-27).
All modes answer IMPLEMENTED; TRANSPORT STATE shows another mode than the one asked:

| mode | answer | TRANSPORT STATE | stream |
|---|---|---|---|
| `slow-fwd-1` (`c3 37`) | ACCEPTED | `c3 35` | stops after a few packets (one decodable frame), tape timecode stands |
| `slow-fwd-6` (`c3 32`) | ACCEPTED | `c3 33` | nothing |
| `slowest-fwd` (`c3 31`) | ACCEPTED | `c3 33` | nothing |
| `slow-rev-1` (`c3 47`) | ACCEPTED, IN_TRANSITION | `c3 48` (x1 reverse) | I frames only (422 in 15 s), picture moving at about 1 x backwards |

So there is no slow motion over FireWire for HDV here. `--play-mode slow` sends normal play for an HDV
stream (checked: 45 s, no errors).
