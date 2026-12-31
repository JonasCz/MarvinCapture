# Tested camcorders and decks

Every DV / HDV camcorder and deck this project has had on FireWire, with what was measured and what it did wrong. A
value is for one unit and one tape, not for the model. "not measured" means nobody looked; "-" in a table the same.

**Units.** Speeds are multiples of normal play speed. Where DVCAM or LP makes it matter, *SP* says tape speed against
SP play (DVCAM play is 1.5x SP) and *timecode* says how fast the timecode runs. "s (SP)" is a length of tape in
seconds at SP speed: the ABSOLUTE TRACK NUMBER / 300. Operands are AV/C PLAY (`c3`) and WIND (`c4`) bytes.

**How it was measured.** The full tables below are from 2026-12-31 (DSR-1500, MV890, HDR-HC1E), with
`scripts/hw/deckprofile.c`: it sends commands and logs TRANSPORT STATE, TIME CODE, ABSOLUTE TRACK NUMBER and every
frame. The logs, without most of the frames:
[handoff/retry-deck-model/2026-12-31/](handoff/retry-deck-model/2026-12-31/). Older values carry their date. What the
retry does with all this: [retry.md](retry.md).

## Overview

| Device | System | Tapes seen | On unit | Last tested | How far |
|---|---|---|---|---|---|
| Sony DSR-1500 (DVCAM deck) | PAL | DVCAM, DV with HDV recordings | 700-USB | 2026-12-31 | wind, search, slow, seek profile; retry once |
| Canon MV890 (DV camcorder) | PAL | DV SP and LP, an NTSC tape | - | 2026-12-31 | wind, search, slow profile; retries, whole tapes |
| Sony HDR-HC1E (HDV camcorder) | 1080i/25 and /30 tapes | HDV | 500-USB (2026-12-27) | 2026-12-31 | wind, search, slow profile; retry |
| Canon HV10 (HDV camcorder) | 1080i/25 | HDV | - | 2026-12-29 | wind and search times; captures, retry |
| Canon HV20 | - | - | - | - | only in an example log line |
| Canon ZR85 (MiniDV camcorder) | NTSC | DV, a PAL tape | - | 2026-12-29 | probe, seek, slow play, forward search |
| Panasonic NV-GS17 (DV camcorder) | PAL | DV SP and LP, DVCAM | 510-USB (2026-12-18) | 2026-12-27 | slow play, retries, whole tape |
| Samsung camcorder (no model name) | PAL | DV | 500-USB | 2026-12-24 | command timing, slow play, seek |
| Sony camcorder (names itself only "Sony") | - | DV | 510-USB | 2026-12-24 | slow play |
| "Canon HDV camcorder" (early tests, unnamed) | 1080i/25 | HDV | 510-USB | 2026-10-03 | deck control, capture |
| "DV camcorder" (early tests, unnamed) | 25 fps | DV | 510-USB | 2026-12-09 | deck control, capture |

## Comparison

### Winding (FF / REW)

| | DSR-1500 | MV890 | HDR-HC1E | HV10 (2026-12-28) |
|---|---|---|---|---|
| Full speed, SP | 128x (85x timecode, DVCAM) | 29.8x (timecode: 30x SP, 45x LP) | 41.4x | about 29x |
| Tape moves after | 0.8 to 1.0 s | 2 s | 5 s | FF / REW do nothing for 3 to 5 s |
| Then, to full speed | 3 to 4 s | about 12x for 3 to 4 s | about 6 s more | - |
| Near the tape's start (REW) | about 30x at 150 to 100 s of tape, 7x over the last 80 s or less | slows only in the last seconds | slows evenly from about 1250 s before it, 27x at the start | - |

All slow down when nearing an end, not when leaving one. A rewind of the DSR's whole 38 min DVCAM tape takes about
50 s. At the end of an FF the DSR winds back for about 1 s by itself.
That FF slows down near the tape's end as REW does near its start was seen on the DSR and HC1E only by the time it took: the same
blank stretch took FF about 10 s longer than the REW leaving it (their positions say nothing there). The three measured on 2026-12-28 (HC1E, HV10,
MV890, winds of 3 to 10 s only) reached about 29 to 35x there:
[reference/retry-deck-model.md](reference/retry-deck-model.md#measured-times).

### Run-on after PLAY from a wind

How far the tape goes on, in s (SP), by the speed it had when PLAY was sent.

| | DSR-1500 | MV890 | HDR-HC1E |
|---|---|---|---|
| REW | 51 to 67 from 128x (once 4); 8.5 from 33x; 1.3 to 2.4 from 7 to 19x | 10 to 11 from 28 to 30x (once 3); 1.7 from 17x | 4 to 5 from 25 to 38x |
| FF | 51 to 69 from 120 to 134x; 77 from 96x | 14 to 17 from 24 to 30x | 5 to 9 from 24 to 42x |
| First picture after PLAY | about 1.1 s (0.6 to 1.3; twice 4 s) | 4.3 to 5.4 s; up to 12 s after a REW to near the start | FF 2 to 2.7 s (twice 0.1), REW 4.7 to 5.7 s |

### Search (PLAY `39`-`3f` forward, `49`-`4f` back)

All three measured answer every operand; how many speeds there are shows only by trying.

| | DSR-1500 (timecode) | MV890 | HDR-HC1E |
|---|---|---|---|
| Forward, operands 1 to 7 | 2.2, 3.3, 5.0, 7.2, 10, 30, 30x | 1-3: 1.9x; 4-7: 11.8x | 1-3: 1x; 4-7: 8.0x |
| Back, operands 1 to 7 | 2.2, 3.1, 4.8, 7.5, 9.8, 32, 32x | 1-3: 1.8x; 4-7: about 9x, moves after 4 s | 1-3: 1.1x; 4-7: 8.0x |
| Run-on after PLAY (s SP) | 0.7 to 16, more the faster | 4 to 7: about 3 forward (once 8), 4 to 5 back | 4 to 7: 2 to 3 forward, 4 to 5 back |
| First picture after PLAY | 0.3 to 1.2 s | 4 to 7: 0.4 to 0.5 s forward (once 5.5), 4 s back | 4 to 7: 0.5 to 0.7 s forward, 1.3 to 1.6 s back |
| Pictures | 25 a second, encoded by the deck (every block STA 14), right timecode; track number missing in about half | 25 a second, blocks marked (forward all frames, back part of them) | the camera's own |

On 2026-12-28 the HC1E searched at 6.8x forward and 6.7x back (by timecode, over 3 to 10 s), not 8.0x; the MV890 back
at 11.8x. HV10 (2026-12-28): 8.0x forward, 7 to 8x back, operands 4 to 7 one speed, 1 to 3 play at 1x.

### Slow play

| Device | Speeds (slow 1 .. 6, slowest) | Pictures |
|---|---|---|
| DSR-1500 (timecode) | 0.51, 0.33, 0.24, 0.16, 0.12, 0.057, 0.024x | the tape's, each frame repeated, stream always 25/s |
| MV890 | all 0.333x | the same, 1/3 |
| HDR-HC1E, HDV | taken (`c3 35` / `c3 33`), moves at about 0.2x (slow 1) and 0.1x (slowest) | none to speak of; `c3 65` (reverse 1x) does send |
| HV10, HDV | one speed for every mode | encoded by the camera, each about 3 times, DTS from 0 |
| ZR85, Samsung | 1/3 | the tape's, repeated |
| NV-GS17 | slow 1, 2: 1/5; slower: 1/15, mostly damaged | the tape's, repeated |
| Sony camcorder | slow 1, 2: 1/3; 4, 6, slowest: 1/10 | the tape's, repeated |

Sound, packs, damage and which mode the app picks: [slow-play.md](slow-play.md).

### Position reporting (2026-12-31)

| | DSR-1500 | MV890 | HDR-HC1E |
|---|---|---|---|
| TIME CODE while winding | yes | yes | yes |
| ABSOLUTE TRACK NUMBER status, also winding | yes | yes | yes |
| Track numbers seen | medium flag bf 0; first frames 2844 | bf 1; first frames negative (8388536 = -72) | bf 1; starts near 0 |
| Per frame in the stream | +18 (DVCAM) | +12 SP, +8 LP | - (HDV) |
| TIME CODE search | yes | no | no |
| ABSOLUTE TRACK NUMBER search | yes | not tried | not tried |
| RELATIVE TIME COUNTER status | yes | no | no |
| Eject on command (says so; not tried) | yes | yes | yes |
| Stopped | keeps sending the last picture, 25/s | sends nothing | sends nothing |
| Paused from PLAY | sends the picture | sends the picture | - |

The other probe answers hardly differ (nearly everything is IMPLEMENTED), so they say little.

### Blank tape (2026-12-31)

| Device | TIME CODE | Track number |
|---|---|---|
| DSR-1500 | stays at the last value while it winds on; stopped, can report a place of long ago until the tape moves (said 00:00:00:22 with the tape about 36 min in) | the same |
| MV890 | rejected | a guess (bf 0): starts 57 % too high and counts on about 1.5 times too fast |
| HDR-HC1E | `ff ff ff ff` | 0, bf 0 |

## The devices

### Sony DSR-1500

PAL DVCAM deck on the 700-USB. Its ROM has no vendor name; the log says "Sony". The "Sony DSR on the 700-USB" and the
"Sony (700-USB)" column in [slow-play.md](slow-play.md) are probably this deck.

- **TIME CODE search** (`00 20 51 20 FF SS MM HH`) works (2026-12-31). It winds there by itself and stands in PAUSE
  (`c3 7d`) repeating exactly the frame asked for.
  - 14 s back: first clean picture of the place after 3.4 s, on the frame after 5 s. 115 s back: 5.5 s and 7 s. From
    the start to 00:35:00:00: 30 s. From 00:33:03 back to 00:00:03:00: 37 s, the last minute of tape at about 5x.
  - It winds in search mode (tape threaded, about 85x by the timecode over long ways; TRANSPORT STATE `c3 3f` /
    `c3 4f`) with pictures all the way: 25 a second, every block STA 14 (re-encoded), right timecode. The last few
    frames are played at a crawl with clean pictures (STA 0).
  - ACCEPTED comes only on arrival. Our AV/C layer stops waiting after about 10 s; the deck goes on and arrives all
    the same.
- **ABSOLUTE TRACK NUMBER search** (`00 20 52 20 LL MM HH ff`, HHMMLL = number * 2 + flag) works too: about 500 s away
  in 10 to 12 s, on the right frame. PLAY after a search: picture after 0.3 to 0.5 s.
- In DV search pictures the track number is missing in about half of the frames (all ones).
- IMPLEMENTED for all 36 PLAY operands and WIND stop / rewind / FF; no WIND high speed rewind (`c4 45`)
  (2026-11-30). `slow-rev-1` about 1/2x, `slowest-rev` about 1/30x, `x1-rev` 1x; it sends DV the whole time.
- With nothing to play (2026-12-29): stopped, the last frame again and again, bit for bit, with its timecode; also for
  seconds in tape it cannot read. PLAY over blank tape after a recording sends nothing, the state stays
  `IN_TRANSITION` `c3 75`.
- An HDV recording comes as frames with most blocks marked bad, no timecode or an old one, and stills of several
  seconds.
- Retry on the deck (2026-12-29, one short tape): reverse search, landing, joining, unreadable stretches and the end of
  the recording worked. REW, FF and mending a section completely were not exercised there.
- More: [reference/deck-control.md](reference/deck-control.md#every-play--wind-mode-from-the-command-line).

### Canon MV890

PAL DV camcorder. The tape of 2026-12-31 was SP for the first 27 minutes, then LP.

- About 4 frames of STA 14 only, some with a wrong timecode, as it leaves PLAY for a wind or goes from slow play to
  PLAY, and about a second of them after a search.
- One slow speed for all seven modes. A few frames get a wrong timecode in slow play. Unflagged wrong audio blocks in
  slow play: 4 in 6 s (2026-12-24). Slowed frames: AAUX speed `ff`, VAUX SOURCE CONTROL PC3 `3d` (normal `fd`).
- PLAY during a search: 5 to 7 s of tape go back before it plays, 1 s if the search had just begun. Slow play takes
  about 1 s of tape to start, PLAY out of it about 1.2 s (2026-12-25).
- Full-speed search pictures are whole blocks of the tape, unchanged, from about 1.4 s of it (2026-12-28,
  [retry-deck-model.md](reference/retry-deck-model.md#picture-fingerprints)). Two reads of a frame: the same
  fingerprints.
- Reads an LP tape cleanly that the NV-GS17 loses audio on: one damaged frame in 2 of 4 passes, a different one each
  time.
- Plays an NTSC tape at the right speed, as PAL frames with 1 of 6 tape frames dropped and two block rows unused
  (2026-12-29, [deck-control.md](reference/deck-control.md#a-tape-of-the-other-system-pal--ntsc)).

### Sony HDR-HC1E

HDV camcorder. The tape of 2026-12-31 was 1080i at 29.97 (DTS steps of 3003), earlier ones 1080i/25.

- Slows a REW over a long stretch before the tape's start (see Winding); the slowest of the three to start moving.
- Search pictures are encoded by the camera (about 44 KB, 110 KB in play) and their clock runs on from the last picture
  played, as if the tape went on (2026-12-28). The retry keeps them out.
- No slow motion over FireWire: TRANSPORT STATE shows another slow mode than asked and no pictures come
  ([deck-control.md](reference/deck-control.md#slow-play-on-an-hdv-tape-sony-hdr-hc1e)).
- 675 of 675 pictures read twice were equal byte for byte.
- OUTPUT SIGNAL MODE answers `9a` (HDV 1080i, -50) when stopped, also with the 29.97 tape in: no way to tell the
  frame rate before it plays.
- Its link took 497 write responses of ours late (109 to 360 ms) in 77 minutes without losing anything (2026-12-28,
  [core-runtime.md](reference/core-runtime.md)).
- Retry (2026-12-28, pictures marked as damaged by a test switch): both places mended with one wind each, search `4f`.

### Canon HV10

HDV camcorder. Not measured on 2026-12-31.

- GOP header timecode always 00:00:00:00; AUX-V has timecode and date, 1 to 6 pictures after the picture began to
  arrive ([hdv.md](reference/hdv.md#aux-v-timecode-recording-date-rec-start)).
- Timecode and DTS run on across new recordings (only the recording date and REC ST tell).
- From pause to play the first picture is cut off.
- Search: its clock jumps, no pictures for up to 4 s; pictures can look the same for up to 6 s. Back: 5.5 to 8 s of
  dead time.
- Slow play is no use for HDV re-reads (one speed, pictures re-encoded).
- After PLAY its DTS runs on, starts at 0 or is the tape's, for a second or two.
- Not known: whether two reads of a picture are bit for bit equal.

### Canon HV20

Only an example log line (`dvlink: source node 1, Canon HV20`) in [usage.md](usage.md) and [retry.md](retry.md),
there since 2026-11-20. No test or measurement of it is written down.

### Canon ZR85

NTSC MiniDV camcorder.

- Probe (2026-11-23): eject, every PLAY operand asked, WIND rewind / FF / stop and RECORD IMPLEMENTED; no WIND high
  speed rewind, no TIME CODE search, no relative counter; no answer to MEDIUM INFO and unit POWER.
- Reverse search `4f` about 7x, after about 3 s of IN_TRANSITION. Forward search: 5 landings at most 0.5 s off
  (2026-12-29).
- TIME CODE is answered while searching and rewinding, REJECTED when stopped and in blank tape; where it answers, it
  agrees with the pictures.
- Winds on a long way after STOP (told to stop at about 00:03:16 rewinding, stood at 00:02:55).
- Slow play 1/3; AAUX speed `ff`, PC3 `3c` (normal `fc`).
- Plays a PAL tape as NTSC frames: bottom rows missing in 4 of 5 (2026-12-29).

### Panasonic NV-GS17

PAL DV camcorder.

- LP tape at normal speed: about 80 % of the audio blocks damaged, under 0.5 % at 1/5 (2026-12-23,
  [slow-play.md](slow-play.md#what-it-is-good-for)).
- In a dropout on a DVCAM tape: 50 frames for 41 timecodes, repeated and skipped timecodes, two neighbouring frames
  mixed in one ([retry.md](retry.md)).
- Two slow speeds in effect. PLAY during a search: 3 to 5 s of tape back. Slow play takes about 0.6 s to start, PLAY
  out of it about 1.5 s.
- Accepted a PLAY sent at once after a 44 s rewind and stopped 2 s later (2026-12-15; the cause is a guess).
- Shown "Stopped" for over a minute while DV arrived, after a reverse search, an unanswered PLAY, STOP and PLAY
  (2026-12-18, [open](handoff/open-items.md)).
- A still frame of about 40 ms while playing on, which is no tape end (2026-12-19).

### Samsung camcorder

PAL DV, no model name in its ROM (vendor `0000f0`), S100. All 2026-12-24.

- Busy (`ack_busy`) for about 200 ms after our write response; leaves some commands unanswered (right after a read or
  lock, or 150 to 400 ms after a bus reset); never answers MEDIUM INFO and POWER status.
- REJECTS transport commands while the mechanism changes mode (for 3 to 7 s). Does not re-send FCP responses
  ([deck-control.md](reference/deck-control.md#busy-camcorders)).
- Slow play from STOP: accepted, says it plays, no picture. From PLAY it works.
- Hung twice on slow play straight from a reverse search (until switched off). The app sends PLAY first.
- Flags all its damage at normal speed (STA `E`); in slow play 2 and 8 wrong audio blocks without a mark.
- `--seek`: 4 of 4 landed, 0 to 1.3 s off.

### Sony camcorder

Names itself only "Sony" (2026-12-24). Not the DSR-1500: other slow speeds.

- At normal speed it skips about every 20th tape frame and mixes the next frame's blocks in without a mark; 18 % of the
  video blocks wrong on the tape tried. Clean at 1/10 ([slow-play.md](slow-play.md#what-it-is-good-for)).

### "Canon HDV camcorder" (early tests)

Company ID `0x000085`, on the 510-USB (2026-09-25 and 2026-10-03). Which model is not written down, nor whether all
these tests had the same unit (SUBUNIT INFO was NOT_IMPLEMENTED once, answered later).

- Answers NOT_IMPLEMENTED when it means busy; ACCEPTED means received, not done.
- TIME CODE answers while winding, REJECTED at the tape's start. ATN status works; no TIME CODE or ATN search.
- GOP header timecode always zero.
- Details: [deck-control.md](reference/deck-control.md#verified-on-the-canon-hdv-camcorder).

### "DV camcorder" (early tests)

On the 510-USB, short tape. Model not written down.

- Winds at about 20x. TIME CODE REJECTED during FF, at the ends and in blank tape; during REW only the alternating poll
  got one.
- Stays in PLAY into blank tape. At the tape's end it rewound by itself, sending reverse pictures, then stopped
  (2026-12-09).
- TIME CODE search NOT_IMPLEMENTED; one ABSOLUTE TRACK NUMBER form was accepted, late, and it went somewhere.
- Details: [deck-control.md](reference/deck-control.md#verified-on-the-dv-camcorder).

## Taken over from others, not tested here

Handled in the code from what the frames say (rules from dvrescue's dvmerge, [retry.md](retry.md#camera-quirks),
`src/engine/dv_error.h`):

- **Samsung VP-D340**: re-encodes all it sends (every video block STA 14).
- **Sony DSR-1500P**: mutes unreadable audio as 0x0000 without an error code; patches it with another block's payload.
- **JVC** (and others): the same patched audio.

## How to measure another one

Build the core, then `scripts/hw/deckprofile.sh` (Git Bash) puts `deckprofile.exe` next to it. From the core build
folder (`build/windows-x86_64/core`), with a tape loaded:

```sh
./deckprofile.exe SERIAL out.csv rew stopped:420 play w:10 ff stopped:420 rew stopped:420 stop
```

Read the winds with `docs/handoff/retry-deck-model/2026-12-31/run.py out.csv`.
