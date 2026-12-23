# Half speed play (DV)

Some decks track certain tapes better in slow play. The tape is played at 0.5x and the file still comes out
at normal speed, in every DV format, raw `.dv` included.

- GUI (Windows, macOS): **Play tape at 0.5x** under "DV/HDV error repair...". The Play button and
  "Automatic rewind & capture" then play at half speed (AV/C PLAY slow-fwd-1, `c3 37`). Greyed out for HDV and on a
  deck that says it has no such play (`deck_half_speed` in the status, asked once per camera). A deck that
  refuses the command anyway gets the normal PLAY, and a tape that turns out to be HDV too.
- CLI: `--double-speed --play-mode slow-fwd-1 --capture tape.dv --wait captured=00:10:00 --stop`. The flag only
  corrects the file; the script plays the tape. With `--retry`, retries play slowly as well.
- API: `pin_capture_opts_t.double_speed`, `pin_set_half_speed_play()`, `pin_half_speed_allowed()`.

## What the deck sends

Measured on a Sony deck, PAL LP, 48 kHz (2026-12-23):

| | first copy | second copy | normal play |
|---|---|---|---|
| video blocks, timecode | the tape's | the same, bit for bit | |
| audio | slowed down 2:1, an octave lower | goes on | |
| AAUX SOURCE CONTROL, PC3 | `90` (speed 0x10) | `90` | `a0` (0x20) |
| VAUX SOURCE CONTROL, PC3 | `7d` (FF 0: show one field twice) | `fd` | `fd` |

## What goes into the file (`src/engine/dv_half.[ch]`)

- Each tape frame once, its compressed video untouched. A block damaged in one copy comes from the other.
- The audio of both copies, low-pass filtered, every second sample kept, packed into the DIF audio blocks
  again (`dv_audio_insert()`). It is 0.5 ms late (half the filter).
- Speed and FF flag as in a normal play.

Copies are matched by timecode, without one by their video, not by counting. Frames that come once
pass unchanged, so a capture of a tape playing at normal speed is not harmed. When one copy is lost in transit the video
is kept and the frame's audio marked as error: it counts as a frame with error and a retry re-reads it.
A slow play slower than 0.5x gives the right video but wrong audio.

Preview, meters and monitor show what the deck plays, at half speed. Everything in the capture is tape
time: elapsed time, time limit, no-signal timeout (5 minutes are 10 real ones), scene split, `captured=`.

A deck may conceal errors in slow play without saying so; a retry then has nothing to go by. Whether this deck
does is not known: the test tape had no errors. The audio of two reads never matches sample for
sample, so a retry mends a frame's audio whole, not block by block (`pin_retry_cfg_t.audio_whole`).

## Tests

`test_dv_half`, `test_replay_half`, and the capture above replayed through it (video identical). Not tested on hardware
yet: the slow PLAY sent by a capture or a retry, NTSC and 32 kHz tapes.
