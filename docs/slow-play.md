# Slow motion play (DV)

Some decks read certain tapes much better in slow motion. The tape plays slowly and the file still comes out at
normal speed, in every DV format, raw `.dv` included.

- GUI (Windows, macOS): "DV error repair", mode **Slow play whole tape** (with or without retries). "Automatic rewind
  & capture" then plays slowly, at the **Speed to use for slow play**: "Auto" finds the best one, one the deck refuses counts
  as "Auto". For "Manual capture" choose the speed in the "..." menu: the file comes out at normal speed too.
  The Play button always plays at normal speed. Greyed out on a deck that says it has no slow motion
  (`deck_slow_play` in the status, asked once per camera); HDV does not have it.
- Only the re-reads of a retry in slow play: mode **Retry errors, with slow play**, see [retry.md](retry.md#slow-re-reads-dv).
- CLI: `--double-speed --play-mode slow --capture tape.dv --wait captured=00:10:00 --stop`. The flag corrects
  the file, `--play-mode slow` finds the deck's best slow mode; `slow-fwd-1` etc. ask for one. Retries play slowly
  too, at the speed asked for.
- API: `marvin_capture_opts_t.slow_play`, `retry_slow`, `slow_play_speed`; `marvin_repair_*()`, `marvin_slow_speed_*()`,
  `marvin_deck_speed()`.

Speeds and quirks per camcorder and deck: [tested-players.md](tested-players.md).

## What it is good for

PAL LP tape, Panasonic NV-GS17, the same 7.5 s twice at each speed, at two places (2026-12-23):

| damaged audio blocks | normal | 1/5 speed |
|---|---|---|
| 00:00:11 | 81 %, 79 % | 0.0 %, 0.0 % |
| 00:31:56 | 80 %, 80 % | 0.2 %, 0.4 % |

The video was clean in both. At normal speed every second track lost all its audio, the others more than half: probably
the head meets the track badly where it enters, and in slow motion it passes each track several times. Two
normal passes merged, as a retry does, still had 74 %.

It depends on the deck, not only the tape: a Canon MV890 reads the same tape, at the same two places, without that
damage at normal speed (2026-12-24; its video and sound equal the Panasonic's slow captures bit for bit). What it had was a
single damaged frame in 2 of 4 normal passes over 00:31:55, a different frame each time and gone on the next read; none in
its two slow passes, too few to say that slow motion prevents them. A retry mends such a frame. A Samsung (names itself only
"Samsung") reads it nearly as well: 3 damaged frames in two 20 s passes at normal speed, none flagged in slow motion.

A Sony camcorder (names itself only "Sony"; 510-USB, 2026-12-24) gains the most, but only at its slower speed:

| wrong blocks, same tape | video | of these without a mark | audio |
|---|---|---|---|
| normal speed | 18 % | 4 % of all | 38 % |
| 1/3 (slow 1, 2) | none (3 blocks in one of 4 runs) | | 8 %: nearly all of track 0, that is 1/6 of one channel |
| 1/10 (slow 4, 6, slowest) | none | | none |

At normal speed it skips about every 20th tape frame, and the blocks without a mark are the next frame's (few the previous
one's), mixed into the picture. At 1/3 all copies of a frame lack the same sound, so neither the copies nor a retry bring
it back. `--play-mode slow` and the GUI take 1/10 there (slow 4), after about 24 s of trying; checked on these recordings, not on
the camera yet. Until 2026-12-24 they took 1/3: the lost sound is only 0.5 % of all blocks.

**Not every error is flagged.** Compared bit for bit with the clean read at 00:31:50 to 00:32:09:

| in slow motion | wrong audio blocks without a mark |
|---|---|
| Samsung, two passes of 10 s | 2 and 8 |
| MV890, 6 s | 4 |
| Panasonic, two passes of 7 s | none |

All copies of the frame carry the same wrong bytes, so they reach the file. Wrong video without a mark: none on any of them.
At normal speed all of the Samsung's damage was flagged, its video replaced by the block of the frame before (STA `E`).
It did not re-encode anything there.

## What decks send

Measured 2026-12-23 and 24. The video is never encoded again: bit for bit the tape's, each frame several times.

| | Sony (700-USB) | Canon ZR85 (NTSC), MV890 (PAL), Samsung (PAL) | Panasonic NV-GS17 | Sony camcorder (510-USB) |
|---|---|---|---|---|
| slow-fwd-1 | 1/2 | 1/3 | 1/5 (4 to 6 copies) | 1/3 |
| slower ones | not measured | slow 2, 4, slowest (PAL ones also slow 6): 1/3 | slow 2: 1/5; slow 4, 6, slowest: 1/15, most frames damaged | slow 2: 1/3; slow 4, 6, slowest: 1/10 |
| sound | slowed down | repeated with the frame | repeated with the frame | repeated with the frame |
| AAUX speed | `90` (normal `a0`) | `ff` (all three) | `ff` | `1f` at 1/3, `11` at 1/10 |
| VAUX SOURCE CONTROL PC3 | `7d` / `fd` (normal `fd`) | `3c` (normal `fc`); PAL ones `3d` (normal `fd`) | `7d` (normal `fd`) | `1d` / `3d` (normal `fd`) |

All answer IMPLEMENTED for every slow mode, so that says nothing about the speed.

The Sony's slowed sound is a linear interpolation: every other sample is the tape's, the ones between are
means. It comes late against the picture: left 2881 and right 1921 samples of the tape (60 and 40 ms) when slow
play starts from pause or stop (11 of 12 runs, two tapes), 3392 / 2432 when it starts from play, 4486 / 3526 once. The delay is **left in the file** when the whole tape plays slowly; slow
re-reads of a tape that plays at normal speed take it out ([retry.md](retry.md#slow-re-reads-dv)).

## What goes into the file (`src/engine/dv_slow.[ch]`)

- Each tape frame once, its compressed video untouched; a block damaged in one copy comes from another.
- Repeated sound as it is. Of slowed sound, the tape's samples: which of two is the mean is found from the
  samples themselves.
- Speed, FF / FS flags, recording and audio mode as in a normal play.

Checked with the captures above against normal speed: Panasonic, video and sound identical; Canon the same but for
a few frames whose timecode the camera gets wrong; Sony, video identical and every sample (at its
delay). Camera data packs (VAUX 70, 71) are missing: the decks leave them out in slow motion.

Copies are told by timecode and video, not by counting, so the speed may vary. Frames that come once pass
unchanged. With slowed sound, a frame of which a copy was lost has its audio marked as error.

## Which slow mode (`src/engine/marvin_slowtry.[ch]`)

Tried from slow-fwd-1 on, while the tape plays (what arrives goes into the capture at any speed, with that mode's damage).
One that is refused, stands still or plays at normal speed is out. One without any damage ends the trial: slower ones cannot
beat it. Otherwise all are tried, then:

- **Two shares:** the damaged blocks of the picture and those of the sound, each of its own kind. Judged is what goes into the
  file, after the copies of a frame were merged. The worst tape frame of the sample does not count: a dropout costs a whole
  frame, 5 % of a sample of 20, in any mode.
- **Best** is the smallest sum of the two shares.
- **Similar** is a mode whose picture and whose sound each have at most 0.75 points more damage than the best mode's, or at most
  half as much again. The fastest similar mode is taken, of equally fast ones the first.

Why these limits (any 20 tape frames in a row of the recordings, from 1.8 s after the command on):

| same deck, same speed | damaged sound | |
|---|---|---|
| Panasonic 1/5, LP tape | 0 to 0.5 % | by chance: under 0.75 |
| one sound block lost in every frame | 0.9 % (NTSC 1.1 %) | a real loss: over 0.75 |
| Sony camcorder 1/3 | 5.7 to 8.3 % | varies by a factor of 1.46: under 1.5 |

The picture had no damage left after merging in any of them.

A mode is measured for 3 s and at least 20 tape frames, but for 10 s at most (16 frames at 1/15), after 2 s for the speed to
change: 5.5 s at 1/3, 10.5 s at 1/10, 13 s at 1/15. One that is already worse than an earlier one, even if the rest of its sample
were clean, is left at once. **The longest trial is about 90 s**: seven modes at 1/15, all equally damaged.

What the program's code chooses from the recordings (2026-12-24; the modes that were not recorded, slow 3 and 5, taken as their
neighbours). **Checked on recordings, not on a deck**:

| | slow 1 | slower ones | takes | after |
|---|---|---|---|---|
| Sony camcorder | 1/3, sound 8.3 % | slow 2: 1/3, 8.0 %; slow 4, 6, slowest: 1/10, clean | slow 4 | 24 s |
| Panasonic, SP tape | 1/5, clean | slow 2: 1/5, clean; slow 4, 6, slowest: 1/15, sound 16.7 % | slow 1 | 6 s |
| Panasonic, LP tape, 00:00:11 | 1/5, sound 0.49 % | slow 2: 1/5, 0.39 %; the others as on the SP tape | slow 1 | 35 s |
| MV890, Samsung, ZR85 | 1/3, clean | 1/3, clean | slow 1 | 5 s |
| Sony (700-USB) | 1/2, clean | not recorded | slow 1 | 5 s |

The result holds until another camera is attached, or until a retry finds a speed that mends a section this one does not
([retry.md](retry.md#slow-re-reads-dv)). The log has the lines (`slow motion: ...`), with both shares.

## Starting from a stopped deck

`marvin_slowstart_*` in `src/engine/marvin_slowtry.[ch]`. A Samsung takes slow play from STOP, says it plays slowly and sends no picture; the tape stands still. From PLAY it works
(2026-12-24, slow 1, 6 and slowest). So slow play goes out first; if no frame comes within 7 s of the deck taking it, PLAY
goes out, and slow play as soon as frames arrive. That is remembered until another camera is attached: PLAY is
always first then. After a rewind the wait is 30 s, for a blank start of the tape (about 8 s of tape at 1/3): black frames
count as frames, but a deck may send nothing there. A longer blank start gives a wrong verdict, which costs the first
seconds at normal speed. The same goes for a mode given by name (`--play-mode slow-fwd-6`, the GUIs' speed menu); not
for slow reverse.

**Never slow play straight from a reverse search** (what a retry winds back with): the Samsung hung twice. It said "paused",
played slowly for a while, and refused every command, STOP too, until it was switched off. After a search or a reverse
speed PLAY goes first on every deck, slow play once pictures arrive (tried on the Samsung: no hang).

"Automatic rewind & capture": REW, 2.5 s rest, slow play as above (never normal speed first, unless the deck is known to
need it), and the modes are tried while the capture records.

Slow play as the first command after connecting was sent as normal PLAY until 2026-12-24 ("not asked yet" was taken
for "has none"); now it is tried.

## Time

Preview, meters and monitor show what the deck plays. Everything in the capture is tape time, by the measured
speed: elapsed time, time limit, no-signal timeout, scene split, `captured=`. At 1/5, 5 minutes without signal are 25 real ones.

The Panasonic does flag errors in slow motion; whether the Sony does is not known. The slowed sound of two
reads differs, so a retry mends a frame's audio whole then (`marvin_retry_cfg_t.audio_whole`).

## Tests

`test_dv_slow`, `test_marvin_slowtry`, `test_replay_slow`; live on both Canons with `--play-mode slow`, and on the Samsung also started by "Automatic rewind & capture" (through the
API) and by a retry (two re-reads after a reverse search: PLAY, then slow play; 200 frames mended). Not tested on
hardware: the choice of the mode by picture and sound, a blank tape start, a deck whose slow-fwd-1 does not work, 32 kHz tapes.
