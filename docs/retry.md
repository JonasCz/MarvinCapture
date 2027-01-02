# Retry of bad sections

A DV or HDV capture with **Retry errors** on (GUI: "DV error repair" / "HDV error repair" in the DV / HDV tab,
the mode behind its gear; `MarvinCaptureCLI --retry` or `--retry-attempts auto|auto:N|N`; `marvin_capture_opts_t.retry`) reads a
damaged stretch of tape again, and keeps the best of every read in the file: DV block by block,
HDV GOP by GOP. It replaces the old "capture passes" (capture the whole tape N times, merge
afterwards with dvrescue): only the damaged spots are read again, the merge happens during the
capture, and the result is one file, also for MOV / MKV / AVI.

The GUIs have two settings, separate for DV and HDV: **Attempts per section** ("Auto, up to 3", the default, and "Auto, up to 5":
another attempt only if the last one made something better; 1 to 5: all of them while damage is left; "None": no retry) and **Ignore damage at start/end/scene
changes** (N seconds). Everything else is automatic (the CLI can still set it: `--retry-window`,
`--retry-preroll`, `--retry-store`, `--retry-on`, `--retry-mode`, `--retry-wind`, see
[cli.md](cli.md)).

It needs deck control: "Automatic rewind & capture" in the GUI (Manual capture never retries), a
camera that takes AV/C transport commands, and not a capture to standard output. Analog captures
have no retry.

## How it works

The engine is hardware-free and unit-tested against a simulated tape and deck. The session feeds it the units and
drives the deck for it (`retry_tick()` in `src/engine/marvin_session.c`).

| File in `src/engine` | What is in it |
|---|---|
| `marvin_retry.[ch]` | API, settings, what comes in (push, tick), flush, HDV continuity counters |
| `marvin_retry_fifo.c` | the held frames: slots, the temporary file, letting them go; keys |
| `marvin_spool.[ch]` | the temporary file on a thread of its own |
| `marvin_rewlearn.[ch]` | what the rewind before a capture tells about how the deck winds |
| `marvin_camstore.[ch]` | what was learned about each deck, in `cameras.ini` |
| `marvin_retry_section.c` | sections and attempts, when to go back, edges of recordings, scene changes |
| `marvin_retry_merge.c` | grading what arrives, merging a re-read into what is held |
| `marvin_retry_sound.c` | the late sound of a slow re-read |
| `marvin_retry_slow.c` | the slow modes |
| `marvin_retry_travel.c` | winding and finding the place; units kept aside; fallbacks; giving up |
| `marvin_retry_log.c` | the debug log and its totals |
| `marvin_retry_priv.h` | what these files share, and the fixed limits |
| `marvin_deckmodel.[ch]` | what is known about the deck, per way of winding |
| `marvin_tapemap.[ch]` | what was read of the tape: places, recording runs, picture fingerprints |
| `marvin_retryplan.[ch]` | what a plan costs in time and wear |
| `marvin_flightrec.[ch]` | the flight recorder |

The measurements behind the deck model are in [reference/retry-deck-model.md](reference/retry-deck-model.md).

1. **Hold back.** Every DV frame / HDV picture goes through a FIFO before it reaches the file:
   in memory for the first minute held, beyond that in a temporary file next to the output, deleted
   afterwards (`--retry-store auto`, the default; `ram` or `file` to force one). A DV frame is one slot, an HDV GOP (from a picture with a sequence header to the next) is
   one slot. Normally a slot leaves about a second after it arrived: those frames are the anchor a
   re-read is lined up on.
2. **A section opens** at the first bad slot. What counts as bad (`--retry-on`):
   - *Any damage* (default, the only choice in the GUIs): DV video blocks with any STA error or concealment (2-15), audio carrying
     the error code, missing blocks (lost in transit, zero-padded), whole
     frames lost in transit; HDV pictures with TEI, a continuity gap, a lost or broken PES, data
     lost in transit, and what depends on them in the GOP (`hdv_error.c`); in both, muted sound (below). What the tape's own
     error correction fixed completely (STA 0) is not damage, and neither is a block a re-read
     replaced with a clean copy: such a frame is not counted in "error frames" either (the frame
     is analysed again as it goes to the file).
   - *Uncorrected errors only*: DV STA 7 / 15, missing blocks, the audio error code, lost frames;
     HDV as above (HDV has no concealment flags), but no muted sound.

   **Ignore damage at start/end/scene changes** N seconds (`--retry-ignore N`, old name
   `--retry-ignore-start`; `retry_ignore_s`, 0-600, default 5 = on, 0 = off): slots that start
   within N seconds of tape of an edge of a recording count as clean, so they open no section and
   a re-read that covers them (the anchor before a later section) asks for no further attempt for
   them. Their damage is still counted and kept as read. The edges:
   - the start of the capture (a deck needs a moment to lock on after PLAY, a leader);
   - the end of a recording: the signal gone for 2 s (blank tape after it). Partial frames there
     are normal. The last N seconds held are marked when it goes; a section held only for them is
     let go without a retry. Where the signal comes back, the next N seconds too;
   - a scene change: the timecode (HDV: the DTS) or the DV recording date and time jumps by more
     than a second, confirmed by 3 DV frames / 2 HDV GOPs in a row that follow each other (a frame
     with a garbled timecode is no scene change), N seconds before and after it.

   Independent of the setting, a recording's end is retried once: when the signal ends within 10 s
   of tape of an end that was retried (e.g. after the frames a re-read brought after the section, a
   little different on every read), the damage held is kept as read. What counts is where the tape
   ends, not where the damage is: damage in the first seconds of the next recording is retried.

   **The end of the tape.** Many camcorders rewind by themselves when the tape runs out, sending
   reverse search pictures (timecode going back) and then, stopped, one still frame again and
   again. The session keeps those out of the capture (`marvin_playdir.h`, for any capture, with retry
   or without): a unit whose timecode (HDV: GOP DTS) goes back (by more than two frames) a second
   time in a row within 10 s of the last frame played forward, or the same timecode ten times in a
   row, is not tape, nor are the keyless units after it, until frames follow each other forward
   again. A frame or two back or a timecode repeated now and then is tape: damaged tape garbles
   its timecode, and those frames belong in the file. They do not count as signal either, so the
   retry engine sees the recording end there (the last N seconds are kept as read, see above) and the
   no-signal stop ends the capture. One step back alone is still tape (a new recording whose
   timecode was reset looks the same). Before this, the search pictures went into the file as
   frames with every block an error, each re-read played to the tape's end again, the deck rewound
   again, and a new section opened, without end. Losses in transit while the deck does this, or
   while a retry winds back or re-reads, are not counted as dropped (the file does not miss them).
3. **The section grows** while more damage follows. When to go back is decided by cost (see "When it goes back"):
   the section is retried when enough clean tape followed the last bad slot, when the held tape reaches 1200 s
   (`--retry-window` where set: that long, shorter or longer; 600 s at most in memory), when the drive of the temporary file is nearly full (see
   "Disk space"), or when the signal ends (the end of the recording).
4. **Wind back** (by reverse search or REW, see "Winding back"), then PLAY a **preroll** before the section, and
   find the place (see "Finding the place").
5. **Re-read and mend.** The re-read is lined up with the held slots by key: the DV subcode timecode,
   the HDV decode time stamp (DTS) of the GOP's first picture (the Canon writes 00:00:00:00 into
   every GOP header; the DTS is what the tape carries). A unit without a readable key takes the slot
   after the previous one, or the slot its distance from the last keyed one says; a key between two
   held slots is a frame or GOP the first read lost in transit, and is put in. DV is merged block by
   block (`dv_error_block_map()`: the better grade wins), an HDV GOP is replaced whole when the
   re-read has more good pictures (or fewer damaged ones). It is never put together from several reads: a camera that cannot read
   on sends nothing more until a GOP begins (HDR-HC1E, HV30), so the longer of two reads has all that the shorter one has. HDV continuity counters are
   re-phased where reads join (`marvin_retry_cc_fix_t`), so the raw `.m2t` and the MOV / MKV repair
   (`sink_hdvmux.c`) see one continuous stream; the PAT / PMT at the start of a file follow the
   file's own order (`hdv_psi_out`).
   **Timecodes in a dropout** (DV, `rt_keys_repair()`). In a dropout the deck loses its hold of the tape. The Panasonic NV-GS17
   with a DVCAM tape sends 50 frames for 41 timecodes then (it seems to fall back to DV speed, 1/1.5 of DVCAM's, and to catch up), repeats and skips some, and mixes two neighbouring frames in one; other
   decks may show old timecodes. Lined up by those, a third of the re-read's good frames found no place. So before a re-read,
   where the timecodes before and after the damage can be relied on (undamaged pictures that follow each other), and the
   number of frames that came (the time that passed) is 0.6 to 1.6 times what the timecodes say, the frames between get
   the timecodes they must have, as many as possible keeping their own. A frame that had another one is replaced as a whole.
   Frames too many are taken out once the re-read has the ones around them; missing ones the re-read puts in. If the numbers do not fit
   (a recording that begins there), everything is left as read. The log has a line `timecodes in a dropout` for
   each with frames too many, missing or with a wrong timecode, and one for all the others of a section together. In the re-read itself a damaged frame whose timecode does not go on from the one before is not used.
   On an NV-GS17 tape with a dropout of 2 to 3 s every minute or so (2026-12-27, 7.5 minutes, one re-read of each plus the other
   speeds): of 298 damaged frames 6 were left, with 27 sound blocks in all, and every timecode followed the one before.
   Without this, 39 % of such frames stayed bad.
   A frame with half of its picture damaged or more has no say in scene changes either (scene split, "ignore damage").
6. **Again, or go on.** When the re-read passed a bad place and a long stretch of good tape lies before the next one
   in the section, or before the end of what is held, the deck may skip over it (forward search or FF, see "When it goes
   back"). When the re-read passed the last damage, the section is done if it is clean. Otherwise, with **attempts** left, it winds back again, now to the first slot still bad. With a fixed number (1-10) also after an
   attempt that mended nothing (a head clog can take several passes to clear); with "Auto" (`while_better`) only when the last one left
   fewer damaged blocks, pictures or places than it found, if only within a frame or GOP. Then the section leaves the FIFO and the capture simply goes on: what the deck plays now
   is the tape after the section, so nothing is read twice into the file and nothing is skipped.

   **Hard limits**, whatever the attempts and speeds left: a section gets at most 4 attempts more than set, and no
   more once the tape of its first bad frame was read that often. Once slow play has read the same 10 s of tape for a
   minute (all attempts of the section together), the section goes on at normal speed, with no more slow speeds.

### Slow re-reads (DV)

"Retry errors, with slow play" (`--retry-slow`, `retry_slow`): the tape plays at normal speed, every re-read in slow
play ([slow-play.md](slow-play.md)). Used on two whole tapes (Canon MV890, Panasonic NV-GS17, 2026-12-25). What those logs
led to (the lead-in at normal speed, each speed once, the deck's own concealed frames) is tested in the simulation
(`test_marvin_retry`), **not on a deck yet**.

- **The lead-in is played at normal speed**: PLAY goes out first, slow play about 2 s of tape before the section
  (learned, see "How far the tape moves with a command"; a second before the first bad frame is part of it), going by the timecode of what arrives.
  Without a readable one it begins after 1 s of tape. In slow motion the way there took 75 to 81 % of the retry time.
  The learned preroll is 1.5 s longer than for normal re-reads.
- With the speed on "Auto" the first slow re-read also looks for the deck's best speed. It plays on past its section
  until that is found, and the section grows by that tape (here the lead-in is played slowly, the search needs it). If damage is left then, in the section or in the tape
  after it, the section gets one attempt more than set, at the speed found.
- **Other speeds** ("Auto" only): a section that the speed found does not mend is read at the deck's other speeds too, one
  wind each, until it is mended or all were tried, and then once more at the best one, also with fewer attempts set.
  Decks have fewer speeds than the seven modes (Canon MV890 one, NV-GS17 two). A mode not known yet is measured on the way to
  the section (about 4 s, the preroll is longer for it); if it is as fast (within 20 %) as one the section was read in, the next mode follows at
  once, without another wind. One the deck refuses is left out. A speed that mends at least half of what
  was left, and has no more damage in what it read of the section, is used from then on. With "Slow play whole tape, retry errors"
  the same, and the tape plays on at the better speed.
- **Back to normal speed** within tape that was read already: at least 2.5 s of good tape after the damage are held before
  the deck winds back (normal retries: 1 s). Once the re-read passed the damage, and 8 frames more where late sound is
  measured, the deck is told to play normally (or, with damage left, winds back at once). What it skips or sends with
  late sound on the way costs nothing then. Frames at the end of the held tape that the deck damaged itself as it left PLAY
  for the wind (see "Camera quirks") are read there, at normal speed.
- Only if it is not back by the end of the held tape (damage at the end of a recording, the search for the
  best speed, a slow deck) can frames be missing (the timecode jumps) or damaged after it. Then the deck winds back
  once more and reads over the seam at normal speed: one pass, whatever it brings. What is still damaged after it is a new
  section.
- **A deck that slows the sound down** (Sony, 700-USB) sends it late, each channel by its own time
  ([slow-play.md](slow-play.md#what-decks-send)). The picture is mended at once, the sound at the end of the re-read (or
  every 30 s of it) with the delay taken out (`src/engine/marvin_sndalign.[ch]`, `sound_mend()` in `marvin_retry_sound.c`):
  - The delay is measured in every re-read, per channel, on up to 12 undamaged frames before and after the damage. Their
    samples are looked for in the slow read from 20 ms before to 187 ms after. At most 5 % may differ, and
    no second place may have even half of them right: silence and tones that repeat are no match.
  - Both sides measured: they must agree to the sample, or the frames between must have an unknown length that explains
    it. One side is enough if the damaged frames say how many samples they have.
  - Where the slow read is one constant value (silence) as far as the delay can reach, no delay is needed.
  - Not measured: the first read's sound stays, only the picture is mended. If nothing else is damaged, no
    further attempt is spent on it.
  - Late sound never goes into the file as it is. Frames only the slow read has carry the error code until their sound is
    lined up, or until the seam is read at normal speed.
  - 32 and 44.1 kHz and 12 bit work the same; with 12 bit a pair of channels is mended together or not at all.

### When it goes back

Tape that plays while a section is held costs nothing. A wind costs time and wear. So the engine works out both from
what it knows of the deck (`marvin_retryplan.h`), all in seconds:

    cost = time + wear
    wear = 0.2 x seconds the heads touch tape in retries + 10 x changes of direction + 2 x other changes
         + 30 x unthreading (STOP, REW, FF)

**The wear numbers are guesses.** Nothing measured or published stands behind them. They only decide between plans
that take about the same time. A change of direction counts high on purpose: slightly more time for fewer of them.

- **Waiting for the next bad place.** At each new bad place the wait with the least expected cost is chosen
  (`marvin_plan_hold()`). A place that comes while it waits is read in the same sweep. If none comes, the tape waited for
  is passed twice more, and the next place gets a wind back of its own. How far off the next one is, is taken to be like
  the last 16 distances, each blurred (about times or divided by 2.2), newer ones weighing more, plus the weight of one
  distance spread over everything from 0.5 s to an hour: what is not known of the tape. So with nothing known the wait is
  a few seconds, it can be longer than the longest distance seen, and far apart places are not waited for. It is at least
  1 s (slow re-reads: 2.5 s or more) and at most 180 s, and by itself a section holds 1200 s at most: what a stop by the
  user would leave unmended (`--retry-window` may set more).
- **A visit or a sweep.** A visit goes back to one place. A sweep holds several places, goes back once and then
  forward over all of them. Longer waits give sweeps.
- **Good tape in a sweep** (4 s or more) is played, searched over forward or wound over with FF, whichever is
  cheapest. In a slow re-read it is played at normal speed when that saves 8 s or more.
- **Back** by reverse search or REW, whichever is cheaper.
- **Again, with damage left and attempts too:** as soon as the last bad place and 1 s of good tape after it are read
  (slow re-reads: without that second, but with the late sound), from there. The tape held after it is not played first.
- **The return.** When nothing in the section is to be read again, the rest of what is held is played, searched over
  or wound over with FF, whichever is cheapest, as between two places. The aim is the end of what is held less the preroll.
  Frames the deck damaged itself as it left PLAY are read on the way, at normal speed. A slow re-read that winds
  needs no command for normal speed; one that plays on gets it. A landing past the end winds back again. If the way
  forward fails, the deck is brought back as after giving up (see "When the deck misbehaves"); the section stays mended.
- **A forward speed not measured yet** is a guess: the wind aims half the way short.

### Preroll

How far before the section PLAY goes out is learned per way of winding (`--retry-preroll 0`, the default; 1-30 s sets
one). Until a landing was measured it is 3 s for a search and 6 s for REW and FF. Then it is the **lead-in** plus twice
the **scatter**: how far landings fall from where they were expected. A landing further
off than the scatter widens it at once, a closer one narrows it by 30 %. A second wind of the same attempt goes
further back, so the same plan is never tried twice.

**The lead-in** is how much tape this deck has to play before its reading is good enough to mend. It starts at 1.5 s and is
learned per deck (`marvin_dm_lead_mended()`), by the first bad place of each re-read:

- Mended three times with about that much: a quarter less, down to 0.5 s.
- Not mended with less than 1.5 s before it: read again with 1.5 s or twice as much, one attempt more than set if need be.
  Mended then: the shorter one was too short, the lead-in stays above it (tried again only after 8 good ones, a little lower).
  Not mended then either: it is damage on the tape, and the lead-in stays as it was.

### The deck model

Nothing about a camera is built in. Every command is a prediction (when the tape moves, how fast, how far it runs on,
when pictures come), and what comes is compared with it (`marvin_deckmodel.h`). Learned per way of winding: each of the
7 reverse and 7 forward search operands, REW, FF, and the deck's own search to a place.

| Value | What it is |
|---|---|
| works | a way that was refused or did not wind is not used again in this capture, and is tried once more in the next |
| speed | times real time, from search pictures, TIME CODE, and from blind winds (time and tape wound) |
| start | seconds from the command until the tape moves |
| run-on | tape from PLAY until it plays, by the speed the deck had at PLAY (the last 8) |
| play | seconds from PLAY to the first picture of the tape |
| miss | landing against what was expected; its spread makes the preroll |

Also learned: the age of a TIME CODE answer, and how far the tape moves until slow play begins and ends. A source of
positions that two landings contradict is not used any more.

**REW and FF have no one speed** ([tested-players.md](tested-players.md#winding-ff--rew)): they take seconds to get up to it, slow
down towards the end of the tape they are winding to (a DSR-1500 from 128x to 7x), and run on after PLAY as far as they were fast
(60 s of tape, or 2). So:

- Where places are seen on the way, the speed is that of the last half second, and the run-on that of winds that ended at such a speed.
- What was seen is kept as a **profile**: shares of the full speed by the time since the tape moved (5 steps), and by the distance to
  the end ahead (8 steps, 10 to 1280 s of tape). One stands in for the other direction until that is measured. It tells where a wind is that
  shows no places, and when it is about to slow down.
- Where the tape starts is known when the capture began with a rewind, when a REW ran into it, or from track numbers that say
  they were never broken. What was seen on the way to an end not known yet is put in once it is.
- All of it counts in tape length, not timecode: an LP tape passes 1.5 times as fast by its timecode, a DVCAM one 0.67 times. The track
  numbers say which it is.

**The rewind before a capture** ("rewind and capture", with retry on) is watched (`marvin_rewlearn.h`): the deck is asked for
TIME CODE and the track number while it rewinds, and at the tape's start the speed of REW, how it gets up to it and how it
slows down towards the start go into the model, so that the first retry knows them. Jumps in the numbers and blank tape are left
out; the track number is taken if there are enough answers, else TIME CODE (as if the tape were in SP). A rewind too short to reach
full speed gives only a speed in place of the guess. Not learned from it: how far the deck runs on after PLAY, and the searches. The log says
`the rewind showed how the deck winds`. A rewind by a script (`--rew --wait`) is not watched.

**Kept in `cameras.ini`** (`marvin_camstore.h`), beside `settings.ini`, written at the end of each capture with a retry and
read when a deck is connected and rewind and retry is on; without it, it is neither read, used, shown nor written. It
belongs to the deck, not to the capture unit:

- One section a deck, named by its FireWire GUID. A GUID that cannot be one (all zeros or ones, in the vendor's or the
  chip's part) is written down but not gone by: then the section is `model VENDOR MODEL`. A deck with neither, only a
  vendor's name ("Sony"), is not kept, and starts afresh after every change on the bus.
- A deck not seen before begins with the values of the one of its model that was used last.
- The 100 used last stay (`used`), for a camera that has another GUID at every power-up.
- It is a start, not the truth: until two landings agreed with it, one far off (a search by more than 8 s and 30 % of the
  wind, plus the scatter, or at under 0.6 or over 1.7 times the speed; REW and FF only when much faster, or 4 times slower, for they are
  slower near the tape's ends) drops what is known of that kind of wind, searches or REW and FF, and it is measured afresh (`retry: this deck does not wind as the saved values say`). What was not known yet is
  added by whichever capture finds it out.
- Also in it: the slow play mode that read best last. Which one does depends on the tape too, so it is only the first one tried, in the next
  session and in each further capture: without damage, only faster ones are tried after it; with damage, all as usual
  (`marvin_slowtry_start()`). And whether slow play starts only from PLAY; whether a wind ends only after a STOP or PAUSE; and what the deck
  said it can do (eject, slow play, the speeds missing), shown at once and asked again all the same.
- The measured speeds of the slow play modes are in it too. They are shown in the slow play entries of the playback speed menu and of
  "Speed to use for slow play": `Slow play 1 (fastest, 0.5x)`, `(not supported)`, `(unknown)` (`marvin_format_deck_speed_label()`).
- The deck item of the status bar has the values in its tooltip; a click there resets them while no capture runs
  (`marvin_reset_deck_learned()`). A deck reset does not take another one's values either.

### How far the tape moves with a command

A transport command moves the tape before it takes effect, differently on every deck. Measured in seconds of tape, by
timecode:

| Command | Canon MV890 | Panasonic NV-GS17 | Used for |
|---|---|---|---|
| PLAY during a search, until it plays | 5 to 7 back, only 1 if the search had just begun | 3 to 5 back | when PLAY goes out |
| slow play, until it plays slowly | about 1 | about 0.6 | how long before the section slow play is asked for: this plus 0.8 s, 1.3 to 6 s (2 s until measured) |
| PLAY in slow play, until normal speed | about 1.2 | about 1.5 | how much good tape is held after the damage: this plus 0.8 s, at least 2.5 s |

(From the logs of 2026-12-25.) PLAY during a search waits until the tape has moved for 0.4 s: from then on the distance
is steady. If slow play begins only after the damage, the section gets one more attempt, with slow play asked for
earlier.

### Winding back

Automatic (`--retry-wind auto|search|rew`, `retry_wind`, `marvin_retry_back_t`; the GUIs always use
automatic):

- **Reverse search** (AV/C PLAY with a FAST REVERSE operand, `00 20 c3 4f` .. `c3 49`): the deck
  searches back with the tape threaded on the drum. Most camcorders unload the tape partly on STOP
  and wind it unloaded, and load it again for PLAY; each retry by STOP / REW / PLAY is a load
  cycle of the mechanism. A search goes from PLAY to searching and back to PLAY without one. A DV
  deck also sends pictures while it searches, each with its subcode timecode: the engine reads
  where the deck is from them.
- **Rewind** (WIND rewind, `c4 65`).
- **Automatic** (default): the cheaper of the two by time and wear. REW wins on long ways only.

**A deck that can search to a place by itself** (AV/C TIME CODE or ABSOLUTE TRACK NUMBER search; of the decks tested the DSR-1500) is
told the place, where that costs less: it winds there, pauses on that very frame, and PLAY follows. Back and forward. The
preroll is then the lead-in alone. It is told a track number, else a timecode, and only one that was read at a single place. Its command is
answered on arrival, so after 10 s without an answer it is not taken for lost; TRANSPORT STATE says "paused" when it is there. One that ends
over 2 s off, or does not arrive, twice, is not used any more in this capture. Only with `--retry-wind auto`.

Which search the deck has is found by trying: the operands are sent fastest first (4F FASTEST
REVERSE, then FAST REVERSE 6 .. 1: 4E .. 49), each with one NOT_IMPLEMENTED retry instead of
five. One the deck refuses (NOT_IMPLEMENTED, REJECTED, no answer) is marked and the next goes out
at once; one it accepts but does not wind with (it plays on) is marked too; with none left it is
REW. The forward operands (3F, 3E .. 39) are found the same way, when there is good tape to skip.

While a retry winds, TRANSPORT STATE, TIME CODE and ABSOLUTE TRACK NUMBER are asked in turn, one every 0.13 s. What it is compared with is the timecode of the tape read: DV's own, for
HDV that of the stream (Sony), or where the stream has none (Canon) TIME CODE asked for while the tape plays. PLAY goes out when the tape will be
a preroll before the section: by the positions seen (search pictures, TIME CODE), else by the wind
time at the speed learned so far. Not before the deck can be moving: a deck plays on for a moment
after the command, and a PLAY then leaves the tape where it is.

A reverse search shows in TRANSPORT STATE as `c3 49` .. `c3 4f`; `marvin_deck_state_from_avc()`
maps it to REWINDING (forward search `c3 39` .. `3f` to FAST_FORWARD). The retry tooltip says
which search the camera takes and its speed ("Reverse search: PLAY 4D, 9x real time"), and how
many winds were by search and by REW (`retry_searches`, `retry_search_op`, `retry_search_speed`).

What the AV/C Tape Recorder/Player Subunit Specification 2.4 (TA 2004005) says (see
[deck-control.md](reference/deck-control.md#reverse-search-and-other-transport-commands)): FASTEST REVERSE
(`4f`) is **mandatory** for every tape subunit, FAST REVERSE 1..6 optional, faster with the
number; a deck may take any FAST n as its only speed, so the first probe normally succeeds and the
others are for decks that do not follow the spec. WIND "typically" unloads the heads from the
tape; PLAY's search does not. TRANSPORT STATE reports the speed the deck really uses, which may
differ from the one sent. The spec says nothing on whether TIME CODE answers or a stream come
while searching.

Measured on three camcorders with a tool of its own, not yet with the retry engine:
[reference/retry-deck-model.md](reference/retry-deck-model.md#measured-times).

### Finding the place

**Units after a wind command are kept aside** (in memory) until it is clear what they are. They are the tape when the
deck turns out not to wind. They are dropped when a place further back shows that it did (the re-read brings them).
This also covers a deck that keeps playing for a moment, a stale frame after PLAY, and search pictures of an HDV deck
whose clock runs on as if the tape went on (Sony HDR-HC1E).

A place is tape seconds since the capture's start. A timecode alone is never a place: home tapes start at
00:00:00:00 again after the camera was off. The tape map (`marvin_tapemap.h`) keeps, for everything read:

- **Timecode** (DV subcode, HDV DTS) in **recording runs**, stretches where it goes on as the tape does. A timecode
  gives one candidate per run; the one nearest to where the deck can be is taken.
- **Picture fingerprint**: DV 64 block hashes per frame, HDV one hash per picture. A picture found at one place only
  tells the place, whatever the timecode says. A picture that differs from what was read at its timecode is another
  place, and is never merged.

- **Track number** (ABSOLUTE TRACK NUMBER: in every DV frame; for HDV the deck is asked every 2 s while it plays). It counts the tracks
  from the tape's start on and goes on over recordings whose timecodes all begin at 0. See below.

Two units in a row that follow each other must agree, at a place the deck can have reached (told to wind back, it is
not further on than if it had played on). A place past what is held counts only after 1.5 s of pictures that follow.

**Search pictures with a clock that runs on** (HDV) can have timecodes of held tape after a wind forward. So a timecode
that such a clock would have by now, counted from the last picture the deck played (up to 1 s more), is no place until a
picture there is the one read before, or 15 s have passed since PLAY. The same goes for the first 8 GOPs with a clock below
5 minutes, which may be one the deck started at 0. A picture that differs from the one read at its timecode is not
tape. An HDV deck that does not send the same data twice for the same tape is noticed (still another picture 15 s after PLAY, and none
was ever the same in this capture; not while it says that it does not play), and then only timecodes count.

Three frames in a row or more whose timecode is of held tape but whose picture is nowhere on it (DV) are another
recording with the same timecodes. That stays so until the stream breaks, also where it runs past the end of what is
held and there is no picture to compare with. On HDV one such picture is enough for the part past the end.

The recording date and time say it as well (DV): more than 5 s off from what was read at that timecode is another recording,
and of several places with the same timecode the one with the right time is meant. For a camera that re-encodes this is the only
sign, since a picture that differs says nothing there. A tape without a date has none, and a date that is always the same (the camera's
backup battery is empty) says as little. One that starts again whenever the camera is switched on counts where it differs; next to a
restart in the middle of a recording it is not known. Where the
picture is the one read there before, the place is right whatever the date says.

**A timecode that is on the tape several times** (DV) counts only after 50 frames, if no picture has told the place by then. It is
then the place nearest to where the deck should be; after a wind that ended at the tape's start, to the time played since.
After a wind forward no place more than 5 s before where it began counts.

**The track number** is never taken for absolute: a break can start it again, blank tape makes a camera guess, and some tapes have it constant or not at
all. The map keeps stretches where it goes on at the rate of a recording mode (300, 200 or 450 a second). Then it tells which of several places with a
timecode is meant, the place while winding when TIME CODE is silent or says something else, and, most of all, that what plays is **before the capture's start**
or after the end of what is held: such tape never goes to the file. While winding only numbers that go the way of the wind count, at a speed
that a deck can have: in blank tape they stand still (DSR-1500), are 0 (HDR-HC1E) or run on by a guess (MV890). A place that a picture contradicts twice ends
their use for the capture.

**Before the capture's start.** A deck that was seen winding back from the held tape, and then plays nothing, or tape that is nowhere on it, can only
be before the capture's start. It plays on until the capture's tape comes, for as long as it can have wound too far (30 minutes at most), and is
not wound back again.

**From the tape's start.** When nothing tells the place any more, and the capture began within 5 minutes of the tape's start ("Automatic
rewind & capture", or known from a REW that ran into it), the deck is wound all the way to the start, and goes on from there: the one place that
needs no telling. That is done after a minute of blank tape, after two winds that did not find the end of what is held, instead of giving
a section up after three, and where the deck played nothing for 20 s and then stopped by itself: that is the tape's end. Once in a section, and once on
the way back after it.

**Badly damaged DV** has no two units that follow each other: the deck shows old frames and the timecode stands still
and jumps. There the timecodes since PLAY tell the place together: at least 10 of them over 2 s that agree on where the
tape must be, played at normal speed. An old frame is late and none is early, so the furthest ones count.

**Without a wind the deck can only be further on.** After a re-read has confirmed a place, and until a wind is told or
seen, timecodes of tape before it do not count, blank tape is the blank after the recording, and 3 s of pictures that
are nowhere on the held tape are new tape, taken from their first frame on. A timecode that is further on, after such a
blank, is not enough by itself for 4.5 s.

**What came after a wind command is the tape, unless something showed a wind** (DV): a deck that ignores the command
near a recording's end plays over blank tape into the next recording. Nothing of that is dropped. Once some of what it
played there was dropped, what follows is the tape only if its timecode goes on without a jump.

A landing after the start of the damage winds back again (at most three times per attempt). A deck that played from
before the section, but whose re-read lines up by timecode only after the first bad frame (the timecode unreadable
there on this read), is not late.

After retries have driven the deck, tape that was read already and plays again (a camera that rewound by itself) is
recognized by its picture and left out, from the first unit after the re-read or the way back on. That
takes 5 pictures in a row that go on (HDV: 2): in damage a deck shows a single old frame again.

#### In the next recording, not read yet

A wind forward can land past the end of what is held, and a deck told to wind back there can play on first. If another
recording begins there, and its timecode starts at 0 too, its timecodes are those of held tape. The deck is taken to be
in it when one of these holds:

- **After a wind:** 3 s of undamaged pictures that follow each other are nowhere on the tape read. Only after a wind that can have
  ended there: one forward, or a reverse search from the end that was too short to reach the capture's start. After any other
  command given at the end (REW too), if nothing showed that the deck wound, such pictures count once nothing has told the
  place for 30 s or more. HDV search pictures are nowhere on the tape either. So on HDV this counts from 15 s after
  PLAY on, if a picture was the same before in this capture and TRANSPORT STATE does not say that the deck does something else.
- **After the command to wind back from the end:** the deck still plays (3 units or TIME CODE answers in a row that go
  on), at a timecode more than 5 s off what the held recording would have there. DV goes by the pictures' timecode, HDV by TIME CODE.
  For DV, TIME CODE counts too: it told a held place until now, and no held place with the new timecode can have been
  reached since the command (at most 60x real time, plus 5 s).
- **DV, told to wind back in blank tape:** the first picture is a recording's first frame, and nothing showed that the deck wound.

A timecode that jumps further than any wind gets in that time is a change of recording, not a sign that the tape moves back. A DV landing
that fits both the next recording and a held place is the one nearer to where the deck can be.

It then winds back again, from there. On the way back a timecode that comes down without a jump is still in that recording. After a
jump the wind has left it, and timecodes are places on held tape again. Until then, no timecode is taken for a place before the
capture's start. What was read of the new recording meanwhile is dropped, and read when the capture gets there.

#### At the end of a re-read

Within 2 s of the end of what is held, and with no wind since, the next recording may begin in the middle of the re-read.
Units that do not fit what is held are kept. When 0.9 s of undamaged pictures among them are nowhere on the tape read,
they are new tape from the first unit of that stream on, also where it begins with still, black or damaged pictures. If the
first frame after what is held goes on from such a unit (DV), both are new tape.

### When the deck misbehaves

A **surprise** is a failed prediction: nothing happened, something else, at another place, or something nobody asked
for. It is logged with what every source said, and the next fallback follows:

| What fails | What it does |
|---|---|
| Command not answered | looks whether it worked (PLAY: 3 s, and tape that plays is enough); else sends it once more, or STOP and PLAY |
| Command refused | next search operand, then REW; forward: plays over the good tape |
| Accepted, the deck plays on | search: next way. REW: STOP, then once more. Forward: plays over the good tape |
| Deck stops winding by itself | PLAY, and finds the place |
| PLAY does not end the wind, or is refused | STOP then PLAY, then PAUSE then PLAY; which of them it took is remembered for the capture. That it still winds is seen in TRANSPORT STATE, or (DV) in 2.5 s of pictures in a row whose timecode goes the way of the wind, faster than play |
| No picture after PLAY | STOP and PLAY if it stands; else blank tape: before the capture's start it plays on, after the recording it winds back further |
| Pictures, but the place is not known | reads on; then winds back again |
| Landed too late | winds again, further |
| Landed far too early | forward search or FF to a preroll before the section, where that costs under 0.6 of playing there; with a speed not measured yet, aimed half the way short. Once in an attempt; while going back after giving up only over more than 60 s; never in the pass over the seam |
| Landed past everything read | drops it and winds again |
| The deck did not wind | counts against that way; winds again |
| The same picture with the same timecode for more than 3 frames (DV) | that is no picture: the deck has nothing to read. A Sony DSR sends the last frame for as long as it is stopped, and for seconds in tape it cannot read |
| Re-read stops, gets stuck, or the deck changes mode by itself | ends the attempt; brings the deck back. Pictures sent before a change of mode are still read (up to 1 s) |
| Paused or stopped by itself just as a section was done | brings it back to the end of what is held |
| A slow or search mode does nothing or is refused | another one; at last normal speed |

Each attempt has a time budget (400 s plus 6 s per second of tape held), looked at before each further wind. Two
sections in a row that took more than 4 minutes and 5 times what was planned, or one that took more than 15 minutes,
end the retries of this capture, as the pause below.

**Tape the deck cannot read** (HDV on a DV deck, a ruined stretch): when at least 40 % of a section of a second or more
is still bad after its re-reads, and they mended less than a fifth, the damage that follows is kept as read. Once 3 s of
tape were good, sections are retried again.

**Giving up without loss.** The first read stays as it is, with its damage. The deck is brought back to the end of
what is held, at normal speed (at most 6 winds; on blank tape each goes twice as far as the last), and the capture goes on from the first frame that is not held.

If the deck cannot be brought back, the engine sends no more commands and **waits for tape that goes on**. Nothing
goes to the file until it is clearly new tape, or known tape shows where the deck is. (On HDV, 30 s with a clock past
the end of what is held are enough.) The status says so ("Not
recording: ... waiting for new tape", `retry_paused` 2), and the no-signal and tape-end stops work as in any capture.

Frames of the tape known to be left out are counted as **missing**: in the status, the retry tooltip, the log and
the sentence at the end of the capture. They are found by a jump of the timecode where two reads meet, or counted as
they are let go. That includes the last re-read at a recording's end: if it comes within 2 s of the end of what is held and then gets
no further for 10 s, though pictures come, those pictures are left out and counted. A loss at the change to a recording whose
timecode starts again cannot be seen in the timecode. After **3 sections in a row** given up for what the deck did (not for damage
that stays), retry **pauses**: no more sections in this capture, which goes on. The status and a warning in the log
say so. The next capture tries again.

### Modes (CLI)

- **Each bad section** (`--retry-mode section`) and **Automatic** (`auto`, the default): as above. The two do the
  same now: AUTO no longer turns to holding the whole tape by itself.
- **Whole tape, then re-read** (`whole`): holds everything from the first damage to the end of the
  recording (the signal away for 15 s) in a temporary file, then winds back once and re-reads it,
  pass after pass, each pass from the first frame still bad. Far fewer rewinds and stops: less wear
  on the deck and the tape. The file is written when the passes are done, and the output drive needs
  room for the tape twice. This is the old "capture passes, merge afterwards with dvrescue", done in
  one go.

### Disk space

What is held in the temporary file must go into the output yet, and needs as much room again. When the free space
(less what the capture keeps in reserve) falls below the held tape plus 1 GiB, what is held is re-read and written,
in every mode.

The temporary file is written and read on a thread of its own (`marvin_spool`), so a slow drive never holds up the
capture thread, which also serves the FireWire link. Tape stays in memory until it is written; what is about to go to
the output, and what a re-read is about to be merged into, is read back ahead. Reads and writes take turns and go in pieces of up to
4 MB (what is to be written gathers for 1.5 s at most): with reads always first, nothing at all was written while a section of 20 minutes
went to the output (2026-12-30). Tape that is due but not back yet goes
with a later frame. `MARVIN_TEST_SPOOL_DELAY_MS` makes every read and write take that long.

If the temporary file cannot be written (drive full, no permission), the engine goes on in memory, with sections only
(`retry_stats.spool_failed`, a line in the log). The same when more than 256 MB wait for the drive, until no more than 32 MB do.

While it winds back and re-reads, the no-signal timeout and the time limit stand still, the status
says what it does (`retry_phase`, `marvin_format_retry_status()`: "Retry 2/3: rewinding 14s, 5 bad frames", "winding forward",
"re-reading 14s at slow 2 (0.33x), 5 bad frames left", or "trying slow 2" while that speed is being measured), and a `MARVIN_EVT_RETRY` reports each change. The status keeps the counts (`retry_sections`,
`retry_fixed`, `retry_partly`, `retry_failed`, `retry_mended`, `retry_rewinds`, `retry_missing` (frames the deck could not be brought back to), `retry_unread` (HDV: frames in dropouts that no read got over), `retry_paused`, the learned
`retry_wind_speed`, `retry_whole_tape`, `retry_spool_bytes`) after the capture, and `marvin_format_retry_tooltip()` has them as text. Frame
counts are those of what reached the file: a mended frame is counted once, as it is now; a frame a
re-read found after it was lost in transit is taken off `frames_dropped`.

The writer queue is never flooded (a full queue would end the capture): what leaves the FIFO is
held to a quarter of the queue's capacity in backlog (`retry_budget()`), while new frames queue
behind it; at the end of a capture the FIFO drains the same way (`marvin_retry_flush_some()`), however
much a whole-tape retry holds. The backlog includes what the MOV / MKV writer has taken and not checked yet (16 MB at most),
and the session's lock is released in between, so the GUI goes on. If the output file fails meanwhile, what is still held goes
raw into a file beside it, `NAME-rest.m2t` / `.dv`, and the message at the end names it.

## The log: how well it works

The log (the GUIs' [log file](usage.md#the-guis-log-file), `MarvinCaptureCLI --debug`) has what is needed to judge and
tune the automatic choices:

- **Start and end:** the settings, and what is known of the deck (`retry: known before:`, `retry: learned:`): each way of winding,
  how far it ran on from which speed, how REW and FF get up to speed and slow down near the tape's end, the lead-in.
- **Track numbers and the tape's start:** where the numbers begin anew and at what tape speed (the first 12 times), how far
  before the capture the tape starts, and when they are given up because they told a wrong place.
- **The deck's own search:** what the deck says it can search to; per wind the number or timecode it was told, the tape
  position that is, and what the deck answered where it stands; why it is not used, when that changes.
- **Per bad place** (`retry: bad place at`): how long it waits for the next one, the expected cost of that and of going back
  at once (with wear), and the distances known. Not with a wait that was set (`marvin_retry_cfg_t.join_s`), nor in the mode `whole`.
- **Per command:** why. A wind back has its estimated cost and that of the other way (search or REW) and, at a section's
  first, one sweep against a visit for each place; a wind forward what playing, search and FF would cost.
- **Per section:** where it is (tape seconds, timecodes), why it is re-read now, bad frames, damaged video and sound
  blocks, and those of video on even and odd tracks: one head's damage is on every other track.
- **Per wind:** the distance, the way (search operand or REW), speed and preroll; what PLAY went on (a search picture,
  TIME CODE, the wind time); the landing against its aim, and what was learned from it.
- **Where a wind was seen** (`retry: seen in the wind by`): up to 20 places with the time after the command and what told
  them (`p` picture, `t` TIME CODE, `n` track number), the top speed, the speed at PLAY, and how many places were not believed.
  This is the deck's speed profile; nothing here means a blind wind.
- **Lead-in:** with how much tape before the damage a re-read mended it or did not, and what follows from that.
- **Place lost:** back to the tape's start, or why not.
- **Per attempt:** the speed it read in (`normal speed`, `slow-fwd-2`, ...), frames mended (made better, not always
  whole) and left, damaged blocks before and after, how much of what it read was damaged, and the time by phase.
- **Where the deck model was wrong** (`retry: model off by`, a landing further off than allowed for): what was assumed of
  the way (speed, start, run-on, time to the first picture, from how many landings), what it was this time, what PLAY
  went on, and what is assumed from now on.
- **More than one try** (`retry: tries:`): when a place (a section, or the end of the held tape) was not found by the
  first wind, one line for each wind with its time and why it did not do. At the end of the capture: places found by the
  first wind, winds and seconds lost, by reason. `grep -E "tries:|model off|surprise"` on a log gives what to improve.
- **The way to the end of what is held** (`retry: at the end of what is held`): from where, how long it took, played or by
  which wind, and where that landed.
- **Surprises and fallbacks:** what was expected, what the sources said, what follows.
- **At a section's end:** what is still bad, by timecode; why it was given up, if it was.
- **At the capture's end** (`in all`): mended by which attempt, the time by phase, how far landings were off, and per
  speed: re-reads, time, damage read, frames mended.
- **Also at the end:** what was learned of each way of winding (value, spread, count), the surprises by kind, the
  fallbacks used, and what the retries were estimated to take against what they took (a rough estimate: the plan's
  way back and reading to the section's end).

No line is longer than 400 characters.

### The flight recorder

The last 2 minutes of commands, answers, polls and units are kept in memory (`marvin_flightrec.h`) and written to the log
as `retry: fr ...` lines at a surprise, when a section is given up or the way back is not found, and at a landing far off (15 s and
three times what was allowed for; the deck's own search: 2 s), the first 10 times in a capture. Such a log can be played back into the engine
(exactly only while the record has no gap: with more than 2 minutes between two dumps, what came between is not there):
`test_marvin_retry play FILE` (`tests/engine/retry_play.h`) makes units up from the entries and checks that the engine
sends the same commands in the same order. A record that begins in mid-capture is compared from the first section that
begins in it, with the settings and the deck model recorded then. Not in the record, so a playback can differ: the track
numbers of DV frames (about one a second is written, as `N` with b 2 or 3, only to be read), the
sound of slow re-reads, the distances between earlier bad places, the held tape from before the record, and the blind
winds the model's speed was worked out from (only the speed). Pictures are made up: only whether a unit showed the
tape's own picture at its timecode is kept for runs of units.

Each line starts with `session: `. From the simulated deck (`MARVIN_TEST_LOG=1`); the lines of one section and the end:

```
retry: section 3: 43.0-45.2 s of tape (2.2 s), 4 bad frame(s), join gap 1.0 s, re-read because clean tape followed; damaged blocks: video 720 (even/odd tracks 360/360), sound 0; at 01:00:44:00-01:00:44:03 (4)
retry: section 3 attempt 1/2: wind back 3.3 s (deck at 45.2 s, section at 43.0 s, preroll 1.1 s) by search 4d, speed 8.0x, runs on 2.5 s of tape
retry: PLAY after 1.1 s of winding, on a search picture (deck at 43.9 s, to land at 41.9 s)
retry: landed at 41.4 s of tape, 0.5 s before the aim, 0.1 s off what was expected; 3.8 s wound in 1.1 s by search 4d, moving after 0.7 s, playing 1.3 s after PLAY: speed 8.0x, runs on 2.5 s, off by up to 0.1 s -> preroll 1.2 s next
retry: section 3 attempt 1/2 (normal speed): 0 mended, 4 bad left; damaged blocks: video 720 -> 720; read 55 frame(s), 4 damaged, 0.73 % of the blocks; 6.2 s (winding 1.1, finding it 2.9, reading 2.2)
...
retry: section 3: all mended after 2 attempt(s), 0 of 4 bad left; damaged blocks: video 720 -> 0; 2 wind(s) back, 12.2 s (winding 2.1, finding it 5.7, reading 4.4)
retry: in all: 3 section(s): 3 mended, 0 partly, 0 unchanged; 14 bad frame(s) at first, 0 left; mended by attempt 1: 10, 2: 4, 3: 0, later: 0
```

Other lines, from other decks:

```
retry: bad place at 11.2 s of tape: wait 27.0 s for the next one, est with wear 12; going back after 1.0 s 23; distances known (s): 1.5, 1.5
retry: at the end of what is held, 80.2 s of tape, from 20.2 s in 35.8 s: 1 wind(s), by search 3f, landed 30.7 s before it
retry: section 3 attempt 2/2: forward 18.4 s to the next bad place at 101.2 s, by search 3f, speed 15.0x, preroll 3.8 s
retry: the deck is told to go by itself to track number 24179, which is at 71.1 s of tape
retry: the deck stands where it was told to go after 6.7 s; its last answers: TIME CODE 00:00:14:04, track number 24174
retry: seen in the wind by cue (s after the command:s of tape; p picture, t TIME CODE, n track number): 3.4:76.0p 3.8:75.0p 4.6:72.5p 6.0:71.1p
retry: surprise: the deck still winds 5.0 s after PLAY. By search 4f, 8.3 s after the command, 5.0 s after PLAY; the deck should be at 130.0 s of tape (give or take 2.0), TRANSPORT STATE says winding back, TIME CODE shows no movement, last unit 0.0 s ago
retry: section 2: given up (the deck refused or did not answer PLAY) after 2 attempt(s), 2 of 2 bad left; damaged blocks: video 360 -> 360; 3 wind(s) back, 69.8 s (winding 9.3, finding it 56.4, reading 4.2); still bad: 01:03:36:02-01:03:36:03 (2)
retry: the deck does not come back to the end of what was read (no picture after PLAY): waiting for tape that goes on
```

### The flight recorder

The engine keeps the last 2 minutes of commands, answers, TRANSPORT STATE, TIME CODE and one entry per unit (time,
key, recording time, size, HDV damage, what was done with it; no picture data). What was unexpected (above) writes them to the log, at
most 10 times in a capture, as lines that begin with `fr` (format: `marvin_flightrec.h`). Each entry is written once.

```
retry: fr 13.499999999999757 C search 4f
retry: fr 13.54~20.49 U 175 a dv k=90331+1 c=1000013@19,25*6 l=144000
retry: fr 14.509999999999735 S playing
```

From a dump to a test: `marvin_flightrec_parse()` reads the lines back (the log's prefix and other lines are skipped).
To play them into the engine see above; for a quirk of its own, read what the deck did from the entries, give the simulated deck
(`tests/engine/retry_sim.h`) that behaviour, and add the test to `test_marvin_retry.c` or a quirk to
`test_marvin_retry_decks.c`.

## Camera quirks

Quirks are handled from what the frames say, so they work for any camera (the rules come from
dvrescue's dvmerge; see `dv_error.h`):

- **Re-encoding cameras** (Samsung VP-D340: every video block STA 14). A block counts as concealed
  only where its payload equals the previous frame's same block (stuck concealment); new picture
  data is good. Without this every frame of such a camera would ask for a re-read. Which kind the source is, is found out
  once per capture, from the tape as it plays: 100 such frames in a row, or 25 others. Until then it is taken for one that
  re-encodes. Frames read while the deck winds or re-reads do not count.
- **Decks that conceal whole frames as they change speed or direction** (Canon MV890: about 4 frames of STA 14 only as
  it leaves PLAY for a wind or goes from slow play to PLAY, some with a wrong timecode, and about a second of them after a
  search). They are damage like any other and are replaced by a clean read.
- **Decks that re-encode in slow play only** (none seen yet). Every block is STA 14 there, so nothing tells a damaged block
  from a good one, and re-encoded blocks do not fit between the tape's own. Such a slow mode is not used; if all of the deck's
  are like that, re-reads are done at normal speed. Known only once normal play was seen not to be re-encoded.
- **Muted sound** (`marvin_mute.[ch]`): digital silence of 20 ms to 5 s with sound on both sides, where no recording starts
  (Sony DSR-1500P writes 0x0000 instead of the error code; HDV: [hdv.md](reference/hdv.md#muted-sound)). Whether it is a mute shows
  only when the sound is back, so a silence is held that long, and then its frames / GOPs are bad. A re-read with sound
  replaces them. One with the same silence ends it: that is what the tape has, no more attempts are spent on it
  ("the re-read has the same silence"), and it stays an error. A re-read that brings silence where there was sound does not replace
  the sound (DV), or is read again (HDV). The flight recorder's dumps do not have the mutes, so a capture with some does not play back the same.
- **Copied audio** (JVC, DSR-1500P and others patch an unreadable audio block with another block's
  payload, without saying so): a non-constant payload that occurs twice in a frame, or the same
  block of the previous frame repeated, is *suspect*. A suspect block is replaced by a clean copy
  from a re-read, but never asks for a re-read by itself: a periodic test tone looks the same.
- **No timecode in the HDV GOP header** (Canon): the DTS lines re-reads up, the deck's TIME CODE poll
  finds the section while winding. AUX-V has the timecode too, but only after the GOP began to arrive: a GOP's is reckoned from the
  last pack and the DTS since ([hdv.md](reference/hdv.md#aux-v-timecode-recording-date-rec-start)).
- **The timecode in search pictures** (Sony HDR-HC1E, Canon HV30): while the deck searches, AUX-V tells with every picture where the
  tape is. It takes the place of the TIME CODE poll then: 13 to 22 places in a wind of 2 s, before 1 or 2.
- **Search pictures with a clock that runs on** (Sony HDR-HC1E, HDV): see "Finding the place".
- **Decks that give no timecode while winding** (the DV camcorder answers during REW only to the
  alternating poll): the wind time at the learned speed.

The camera's name is read from its configuration ROM at bring-up (`p1394_read_identity()`: vendor and
model textual leaves, IEEE company and model id) and logged
(`dvlink: source node 1, Canon HV20; channel 63 ...`); the status carries it
(`camera_name`), the retry tooltip shows it. What was learned about the deck is kept in `cameras.ini`
([The deck model](#the-deck-model)).

## Testing

| Test | What it does |
|---|---|
| `test_marvin_retry` | cases of its own on the simulated tape and deck. ctest: 9 shards (`shard I 9`); `decks N [FIRST [WAIT [1]]]`: N random HDV decks, with a set wait in s, 1: none sends the same data twice |
| `test_marvin_retry_decks` | random decks, DV, DV slow and HDV. ctest: 16 shards of 4 decks (seeds 0-63), and between them the seeds in `AGAIN` (in the test): decks that once lost tape, at least one for each cause |
| `test_marvin_retry_physics` | the simulated deck itself: wind speeds along the tape, track numbers in SP, LP and DVCAM |
| `test_marvin_deckmodel`, `test_marvin_tapemap`, `test_marvin_retryplan`, `test_marvin_flightrec` | the parts on their own |

`test_marvin_retry_decks N [FIRST]` runs N decks from seed FIRST; `MARVIN_TEST_LOG=1` with N = 1 shows one deck. Classes:

| Class | Which seeds | What must hold |
|---|---|---|
| existing quirks only | even | every unit of the tape once, in order; no search picture or made-up frame; continuity and sound unbroken; nothing held once a section is done; the run ends |
| with new quirks ("realistic") | odd, three of four | the same, with one or two new misbehaviours: ignored or late commands, the deck does something by itself, slow transitions, no forward search or FF, bus reset, frozen TIME CODE or a counter, and so on |
| hostile | odd, one of four | all of them by chance and often: it must only end and hold nothing; the report counts how many cost tape |

A frame lost in transit that never came again, or that a dead deck did not play, may be missing when the engine says
so. Seeds that still fail:
[handoff/open-items.md](handoff/open-items.md#retry).

### Random decks on a whole cassette

`test_marvin_retry_decks place N [FIRST]` runs the same random decks with the capture somewhere on a 60 or 80 min cassette, SP or
LP. On top of the deck's quirks: winds slower near the end they go to, a slow start of every wind, a run-on that grows with the speed, recorded
or blank tape before the capture, the ABSOLUTE TRACK NUMBER in the frames, from the deck, or neither, with restarts, guessed values and
blanks, a deck that can search to a place by itself, and one that needs some tape before it reads well. `series` plays three tapes per deck and carries the learned
values on. `real dsr1500|mv890|hc1e N [FIRST]` are the three decks as measured ([tested-players.md](tested-players.md)), without other quirks. How often
each quirk occurs is a guess. None of these modes is in ctest, as some decks fail.

`scripts/retry-decks.py` runs many of them in parallel at idle priority and compares two builds on the same seeds:

```
python scripts/retry-decks.py run build/windows-x86_64/core/src/engine/test_marvin_retry_decks.exe a.csv --variant place --count 800
python scripts/retry-decks.py compare a.csv b.csv
```

`run` ends with 0 also when decks failed, with 2 after a crash. The current figures:
[handoff/open-items.md](handoff/open-items.md#retry).

### Without a dirty tape

`MARVIN_TEST_RETRY_DAMAGE=12-12.2,30-30.3` (seconds of the capture, HDV) makes the pictures there count as damaged by a loss in
transit when they are first read: with a camera and a clean HDV tape, `MarvinCaptureCLI --retry --play --capture x.m2t` then
winds back and re-reads them. Run with the engine of before the deck model: Sony HDR-HC1E, 2026-12-28: both places mended with one wind each (search 4F, about 5.7x, runs on
6.7 s of tape after PLAY), 1530 pictures, the DTS without a jump. Canon HV10, the same day: both mended, the second with
two winds (4F, 5 to 7x); its DTS after PLAY runs on, starts at 0 or is the tape's, for a second or two. The HV10's slow play is no
use for HDV re-reads: whichever slow mode is asked for it plays at one speed and sends pictures it encodes itself, each
about three times, with a DTS that starts at 0 and nothing of the tape's own data.

### The virtual deck

Not possible in this version: `MarvinPlayoutDV` ran on the vendor bitstream and was removed on
2026-12-19. The virtual deck comes back on our `dvout` image ([playout.md](reference/playout.md)); its
dirt seam (`src/playout/pout_dirt.h`) is still in the tree. How it worked:

`MarvinPlayoutDV` on a second unit was a virtual deck that answers AV/C (PLAY, REW, TIME CODE, wind at
`--wind-speed`). Its test seam `POUT_TEST_DIRT=FROM-TO[:READS],...` sends the given tape frames damaged
on their first READS reads (default 1; 0 = every read), as dirt a second pass wipes off
(`src/playout/pout_dirt.h`):

```sh
# unit A: a 10-minute DV tape with dirt at 1:00 (one read), 4:00 (two reads) and a crease at 7:00
POUT_TEST_DIRT=1500-1510,6000-6003:2,10500-10501:0 MarvinPlayoutDV tape.dv
# unit B
MarvinCaptureCLI --input dv --retry-attempts 3 --rew --wait --play --capture out.dv --wait nosignal=00:00:30 --stop
```

With `--reverse-search 4c:12` on the playout side the retries wind back by search: the debug log
shows `c3 4f`, `c3 4e`, `c3 4d` refused (NOT_IMPLEMENTED) on the first retry, `c3 4c` taken, and
only `c3 4c` after that.

Expected: three sections, two mended (the second after two attempts), one unchanged after three
attempt; `out.dv` has every frame of `tape.dv` once. Add `--retry-mode whole` for one pass to the
end and re-reads from 1:00 (two rewinds in all).

`tests/engine_replay/test_replay_retry.c` checks that a capture through the retry engine writes the
same file and counts as one without it (DV and HDV, the replay device has no deck: seam
`MARVIN_TEST_RETRY_REPLAY`).

## Bench results (2026-11-20, 510-USB as virtual deck, 500-USB capturing)

Made with the vendor bitstreams on both units, before our own firmware and images.

MarvinPlayoutDV (wind speed 30x, plays on 0.5 s after REW, 1 s from PLAY to the first frame) with
`POUT_TEST_DIRT`, `MarvinCaptureCLI --retry-attempts`; checked frame by frame against the tape
(`build/bench/check_dv.py`, `check_hdv.py`, `tei.py`, `cc.py`, not in git):

| tape | result |
|---|---|
| DV PAL 120 s, clean | 2999 frames = tape 0..2998 identical, no section |
| DV, dirt at 0:30 (1 read), 1:00 (2 reads) + 1:01 (1 read), crease at 1:30 | every frame once, in order; the dirt mended, the crease left; 3 sections, 4 rewinds, 212 s |
| the same, `--retry-mode whole` | the same frames (3000), 4 passes, 474 s |
| HDV 1080i50 60 s, dirt at 0:15, 0:30 (2 reads), crease at 0:48, raw `.m2t` | 1499 pictures identical to the tape; TEI only at 0:48; video and audio continuity counters unbroken across the joins; 5 rewinds |
| the same into HDV MOV | the dirt pictures identical to the tape; the crease's GOPs re-encoded by the MOV repair, as without retry |

What the bench taught (fixed): PLAY sent before the deck had started winding; a frame sent before
the wind arriving after PLAY taken for the landing; the stale frame after PLAY; wind speeds learned
from near-zero wind times; the distance played into blank tape at the end of a recording; a 2-read
spot given up after one fruitless attempt.

Still to know: a real camcorder with the retry engine of today (see open items). On this deck a retry costs about 20 s: a 25x wind cannot stop closer
than about 10-15 s before the section (wind delay plus the time to see it moving), so that much is
read twice. Reverse search (see "Winding back") is meant to land closer.
