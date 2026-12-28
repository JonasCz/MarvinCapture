# Retry of bad sections

A DV or HDV capture with **Retry errors** on (GUI: "DV error repair" / "HDV error repair" in the DV / HDV tab,
the mode behind its gear; `MarvinCaptureCLI --retry` (2 re-reads) or `--retry-attempts N`; `pin_capture_opts_t.retry`) reads a
damaged stretch of tape again, and keeps the best of every read in the file: DV block by block,
HDV GOP by GOP. It replaces the old "capture passes" (capture the whole tape N times, merge
afterwards with dvrescue): only the damaged spots are read again, the merge happens during the
capture, and the result is one file, also for MOV / MKV / AVI.

The GUIs have two settings, separate for DV and HDV: **Attempts per section** and **Ignore damage at start/end/scene
changes** (N seconds). Everything else is automatic (the CLI can still set it: `--retry-window`,
`--retry-preroll`, `--retry-store`, `--retry-on`, `--retry-mode`, `--retry-wind`, see
[cli.md](cli.md)).

It needs deck control: "Automatic rewind & capture" in the GUI (Manual capture never retries), a
camera that takes AV/C transport commands, and not a capture to standard output. Analog captures
have no retry.

## How it works

The code is `src/engine/pin_retry.[ch]` (hardware-free, unit-tested against a simulated tape and
deck in `tests/engine/test_pin_retry.c`); the session feeds it the units and drives the deck for it
(`retry_tick()` in `src/engine/pin_session.c`).

1. **Hold back.** Every DV frame / HDV picture goes through a FIFO before it reaches the file:
   in memory for the first minute held, beyond that in a temporary file next to the output, deleted
   afterwards (`--retry-store auto`, the default; `ram` or `file` to force one). A DV frame is one slot, an HDV GOP (from a picture with a sequence header to the next) is
   one slot. Normally a slot leaves about a second after it arrived: those frames are the anchor a
   re-read is lined up on.
2. **A section opens** at the first bad slot. What counts as bad (`--retry-on`):
   - *Any damage* (default, the only choice in the GUIs): DV video blocks with any STA error or concealment (2-15), audio carrying
     the error code, the Sony partial mute, missing blocks (lost in transit, zero-padded), whole
     frames lost in transit; HDV pictures with TEI, a continuity gap, a lost or broken PES, data
     lost in transit, and what depends on them in the GOP (`hdv_error.c`). What the tape's own
     error correction fixed completely (STA 0) is not damage, and neither is a block a re-read
     replaced with a clean copy: such a frame is not counted in "error frames" either (the frame
     is analysed again as it goes to the file).
   - *Uncorrected errors only*: DV STA 7 / 15, missing blocks, the audio error code, lost frames;
     HDV as above (HDV has no concealment flags).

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

   Independent of the setting, a recording's end is retried once: a section that opens there
   again when the signal ends (within 10 s of the end that was retried, e.g. the frames a re-read
   brought after the section, a little different on every read) is kept as read. Before this, the
   end of a recording could be retried over and over, each time as a new section with attempts of
   its own.

   **The end of the tape.** Many camcorders rewind by themselves when the tape runs out, sending
   reverse search pictures (timecode going back) and then, stopped, one still frame again and
   again. The session keeps those out of the capture (`pin_playdir.h`, for any capture, with retry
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
3. **The section grows** while more damage follows within the **join gap**, and the join gap
   follows the damage, to spend as little time as possible: it starts at about a second, so a lone
   bad spot is re-read at once (one short rewind). Each section that starts soon after the previous
   one ended (closer than the measured cost of a retry cycle, about 10 s until measured, or twice
   the join gap) doubles it: on a damaged stretch the sections get longer and one rewind takes many
   bad spots. A long clean stretch halves it again, back to short rewinds. The section is retried
   when the clean run after the last bad slot reaches the join gap (at most 30 s), when it reaches
   the **longest section** (automatic: the whole tape with the temporary file, 600 s in memory;
   `--retry-window` 10-3600 s sets one), or when the signal ends (the end of the recording).
4. **Wind back** (by reverse search or REW, see "Winding back" below), then PLAY a **preroll**
   before the section (see "Preroll" below). While a retry winds,
   the deck's TIME CODE is asked every 0.2 s: it shows when the deck really winds (a deck plays on
   for a moment after REW, and a PLAY in that moment leaves the tape where it is, so PLAY never goes
   out before the timecode goes back; a deck that answers nothing while winding gets a second), it
   measures the wind speed, and PLAY goes out when the tape will be a preroll before the section.
   Without timecode answers it is the wind time at the speed learned so far (20x before the first
   measurement). A **stop lead** is learned from where the deck landed against where it should have
   (the deck winds on until it takes PLAY). Landing after the start of the damage winds back again
   (at most three times per attempt); a deck that played from before the section, but whose
   re-read lines up by timecode only after the first bad frame (the timecode unreadable there on
   this read), is not late: the re-read goes on from there, not wound again. A PLAY the deck refuses straight from winding is retried
   after a STOP. A stale frame right after PLAY (the one shown before the wind, sent once more) is
   not taken for the landing: two frames in a row must agree. Frames the deck sent before the wind
   took effect, arriving late, are the next frames of the tape and are kept.
5. **Re-read and mend.** The re-read is lined up with the held slots by key: the DV subcode timecode,
   the HDV decode time stamp (DTS) of the GOP's first picture (the Canon writes 00:00:00:00 into
   every GOP header; the DTS is what the tape carries). A unit without a readable key takes the slot
   after the previous one, or the slot its distance from the last keyed one says; a key between two
   held slots is a frame or GOP the first read lost in transit, and is put in. DV is merged block by
   block (`dv_error_block_map()`: the better grade wins), an HDV GOP is replaced whole when the
   re-read has fewer damaged pictures (or as many, and more of them). HDV continuity counters are
   re-phased where reads join (`pin_retry_cc_fix_t`), so the raw `.m2t` and the MOV / MKV repair
   (`sink_hdvmux.c`) see one continuous stream; the PAT / PMT at the start of a file follow the
   file's own order (`hdv_psi_out`).
   **Timecodes in a dropout** (DV, `keys_repair()`). In a dropout the deck loses its hold of the tape. The Panasonic NV-GS17
   with a DVCAM tape sends 50 frames for 41 timecodes then (it seems to fall back to DV speed, 1/1.5 of DVCAM's, and to catch up), repeats and skips some, and mixes two neighbouring frames in one; other
   decks may show old timecodes. Lined up by those, a third of the re-read's good frames found no place. So before a re-read,
   where the timecodes before and after the damage can be relied on (undamaged pictures that follow each other), and the
   number of frames that came (the time that passed) is 0.6 to 1.6 times what the timecodes say, the frames between get
   the timecodes they must have, as many as possible keeping their own. A frame that had another one is replaced as a whole.
   Frames too many are taken out once the re-read has the ones around them; missing ones the re-read puts in. If the numbers do not fit
   (a recording that begins there), everything is left as read. The log has a line `timecodes in a dropout` for
   each. In the re-read itself a damaged frame whose timecode does not go on from the one before is not used.
   On an NV-GS17 tape with a dropout of 2 to 3 s every minute or so (2026-12-27, 7.5 minutes, one re-read of each plus the other
   speeds): of 298 damaged frames 6 were left, with 27 sound blocks in all, and every timecode followed the one before.
   Without this, 39 % of such frames stayed bad.
   A frame with half of its picture damaged or more has no say in scene changes either (scene split, "ignore damage").
6. **Again, or go on.** When the re-read runs past the section, the section is done if it is clean.
   Otherwise, with **attempts** left (default 2, 1-10), it winds back again, now to the first slot
   still bad, also after an attempt that mended nothing (a head clog can take several passes to
   clear). Then the section leaves the FIFO and the capture
   simply goes on: what the deck plays now is the tape after the section, so nothing is read twice
   into the file and nothing is skipped.

### Slow re-reads (DV)

"Retry errors, with slow play" (`--retry-slow`, `retry_slow`): the tape plays at normal speed, every re-read in slow
play ([slow-play.md](slow-play.md)). Used on two whole tapes (Canon MV890, Panasonic NV-GS17, 2026-12-25). What those logs
led to (the lead-in at normal speed, each speed once, the deck's own concealed frames) is tested in the simulation
(`test_pin_retry`), **not on a deck yet**.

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
  every 30 s of it) with the delay taken out (`src/engine/pin_sndalign.[ch]`, `sound_mend()` in `pin_retry.c`):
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

### Preroll

How far before the section PLAY goes out is learned per way of winding (`--retry-preroll 0`, the
default; 1-30 s sets one): until a landing was measured it is 3 s for reverse search and 6 s for
REW; then it is twice the **scatter** of the landings plus a second for the deck to settle after
PLAY (at least 1 s). The scatter is how far landings fall from where they were aimed (after the
stop lead took out the bias): a landing further off than the scatter so far widens it at once (a
landing too late costs a whole wind), a closer one narrows it by 30 %. Only landings whose PLAY went
out on a measured speed count. With search pictures to aim by, a DV deck typically ends up at
1.5-2.5 s; a deck that rewinds blind keeps a wider one.

### How far the tape moves with a command

A transport command moves the tape before it takes effect, differently on every deck. Measured in seconds of tape, by
timecode, and kept across the captures of a session (`pin_retry_learned_t`):

| Command | Canon MV890 | Panasonic NV-GS17 | Used for |
|---|---|---|---|
| PLAY during a search, until it plays | 5 to 7 back, only 1 if the search had just begun | 3 to 5 back | when PLAY goes out |
| slow play, until it plays slowly | about 1 | about 0.6 | how long before the section slow play is asked for: this plus 0.8 s, 1.3 to 6 s (2 s until measured) |
| PLAY in slow play, until normal speed | about 1.2 | about 1.5 | how much good tape is held after the damage: this plus 0.8 s, at least 2.5 s |

(From the logs of 2026-12-25.) PLAY during a search waits until the tape has moved for 0.4 s: from then on the distance is
steady. If slow play begins only after the damage, the section gets one more attempt, with slow play asked for earlier.

### Winding back

Automatic (`--retry-wind auto|search|rew`, `retry_wind`, `pin_retry_back_t`; the GUIs always use
automatic):

- **Reverse search** (AV/C PLAY with a FAST REVERSE operand, `00 20 c3 4f` .. `c3 49`): the deck
  searches back with the tape threaded on the drum. Most camcorders unload the tape partly on STOP
  and wind it unloaded, and load it again for PLAY; each retry by STOP / REW / PLAY is a load
  cycle of the mechanism. A search goes from PLAY to searching and back to PLAY without one. A DV
  deck also sends pictures while it searches, each with its subcode timecode: the engine reads
  where the deck is from them, 25 times a second (`search_picture()`), besides the TIME CODE
  answers.
- **Rewind** (WIND rewind, `c4 65`), as before.
- **Automatic** (default): reverse search, REW when the search would take over a minute and twice
  as long as a REW (a whole-tape pass from the end of a long recording).

A deck can take a few seconds to go from play to searching back (the Canon ZR85: about 3 s
IN_TRANSITION, sending nothing). The wind time counts from when the deck is seen moving back (a
search picture or TIME CODE half a second or more behind where the wind began), and PLAY waits
for that up to 6 s. A PLAY that went on the time alone while the wind showed positions teaches
neither the stop lead nor the landing scatter (on the ZR85 such landings were 10 s off and
inflated the preroll to 25 s).

**Search pictures of an HDV deck.** While it searches back, and for a moment after PLAY, a deck can send low-resolution
pictures whose DTS runs on from the last one played, as if the tape went on (Sony HDR-HC1E). So nothing that arrives between
the deck winding back (TIME CODE going back, or TRANSPORT STATE saying so) and the tape playing again is tape: what was held
since the wind command is dropped again (`tail_cut()`; the re-read brings it), and a GOP that claims a place the deck cannot
be at yet, by TIME CODE and the time since PLAY, is no landing (`not_there_yet()`); for 8 s after PLAY at most, 30 s where TIME
CODE proves that the tape went back: a deck that took PLAY before it moved just plays on, and that is the tape. Before this (2026-12-28) such pictures went
into the file, every landing looked too late, and after the section was given up nothing was let go until the capture ended.
A section given up with the tape wound back: what plays again is left out up to where the file already is (`skip_unit()`).
A deck may say that it searches before the tape moves (Canon HV10: up to 3 s), so PLAY goes out too early and the landing is
late: each further wind of the attempt is 1.5 s longer (`LATE_WIND_S`). A re-read that comes nearer to the section is
waited for, however long it takes.

`test_hdv_any_deck()` runs decks made up by chance (speeds, delays, how far they run on, what they report and how late, what
their search pictures' clock does); `test_pin_retry decks 1000 [FIRST]` runs more of them, `PIN_TEST_LOG=1 ... decks 1 N` shows
one. No picture may be missing. Known to be left: a deck that does not tell where it is while it winds can get some tape
twice.

Which search the deck has is found by trying: the operands are sent fastest first (4F FASTEST
REVERSE, then FAST REVERSE 6 .. 1: 4E .. 49), each with one NOT_IMPLEMENTED retry instead of
five. One the deck refuses (NOT_IMPLEMENTED, REJECTED, no answer) is marked and the next goes out
at once; one it accepts but does not go back with (it plays on forward for 3 s, or the landing
shows it did not move) is marked too; with none left it is REW. The first that winds back is kept.

What a wind takes is learned **per way of winding** (`pin_retry_learned_t`): the speed (from the
search pictures, the TIME CODE answers and where the re-read landed), how far the tape runs on after PLAY, and how far that
scatters (the preroll). With the position known (search pictures, TIME CODE), PLAY goes out that much tape early; only a
wind timed blind uses the **stop lead**, in seconds of winding. The scatter is measured against where the landing was
expected from where PLAY went out. All of it, and which operands failed, is kept
across the captures of a session for the same camera (vendor and model from the configuration
ROM), not yet across sessions.

A reverse search shows in TRANSPORT STATE as `c3 49` .. `c3 4f`; `pin_deck_state_from_avc()`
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

Not tried on a camcorder yet: how fast real decks search, whether they send pictures and answer
TIME CODE while searching (DV, and above all HDV), and how they go from search to PLAY.

### Modes (CLI)

- **Each bad section** (`--retry-mode section`): as above. Quickest for a tape with a few bad spots.
- **Whole tape, then re-read** (`whole`): holds everything from the first damage to the end of the
  recording (the signal away for 15 s) in a temporary file, then winds back once and re-reads it,
  pass after pass, each pass from the first frame still bad. Far fewer rewinds and stops: less wear
  on the deck and the tape (the GUI says so under the choice). The file is written when the passes
  are done, and the output drive needs room for the tape twice. This is the old "capture passes,
  merge afterwards with dvrescue", done in one go.
- **Automatic** (`auto`, the default): each section; once the tape turns out very poor (three
  sections in a row that start right after the previous one while the join gap is already at its
  longest, each with damage over more than that join gap: a lone bad frame does not count) the rest of the capture is done as
  a whole tape, in a temporary file, until two minutes of clean tape follow: then what is held is re-read and it goes on by
  sections.

If the temporary file cannot be written (drive full, no permission), the engine goes on in memory,
with sections only (`retry_stats.spool_failed`).

While it winds back and re-reads, the no-signal timeout and the time limit stand still, the status
says what it does (`retry_phase`, `pin_format_retry_status()`: "Retry 2/3: re-reading 14s at
slow 2 (0.33x), 5 bad frames left", or "trying slow 2" while that speed is being measured), and a `PIN_EVT_RETRY` reports each change. The status keeps the counts (`retry_sections`,
`retry_fixed`, `retry_partly`, `retry_failed`, `retry_mended`, `retry_rewinds`, the learned
`retry_wind_speed`, `retry_whole_tape`, `retry_spool_bytes`) after the capture, and `pin_format_retry_tooltip()` has them as text. Frame
counts are those of what reached the file: a mended frame is counted once, as it is now; a frame a
re-read found after it was lost in transit is taken off `frames_dropped`.

The writer queue is never flooded (a full queue would end the capture): what leaves the FIFO is
held to a quarter of the queue's capacity in backlog (`retry_budget()`), while new frames queue
behind it; at the end of a capture the FIFO drains the same way (`pin_retry_flush_some()`), however
much a whole-tape retry holds. The backlog includes what the MOV / MKV writer has taken and not checked yet (16 MB at most),
and the session's lock is released in between, so the GUI goes on. If the output file fails meanwhile, what is still held goes
raw into a file beside it, `NAME-rest.m2t` / `.dv`, and the message at the end names it.

## The log: how well it works

The log (the GUIs' [log file](usage.md#the-guis-log-file), `MarvinCaptureCLI --debug`) has what is needed to judge and
tune the automatic choices:

- **Start:** the settings, and what is known of the deck's winding from earlier captures.
- **Per section:** where it is (tape seconds, timecodes), why it is re-read now, bad frames, damaged video and sound
  blocks, and those of video on even and odd tracks: one head's damage is on every other track.
- **Per wind:** the distance, the way (search operand or REW), the speed (measured or guessed), stop lead and preroll;
  what PLAY went on (a search picture, TIME CODE, the wind time, the tape start); the landing against its aim, when the
  tape began to move back and played forward again, and what was learned from it.
- **Per slow mode measured:** its speed, and "as fast as one before" where it is not tried on its own.
- **Per attempt:** the speed it read in (`normal speed`, `slow-fwd-2`, ...), frames mended (made better, not always
  whole) and left, damaged blocks before and after, how much of what it read was damaged, and the time by phase. "Finding
  it" is from PLAY to the section's start, the preroll included.
- **Slow re-reads:** when slow play took effect, the delay of late sound, and when the deck was back at the tape's speed,
  with how much held tape was left then (an extra wind follows if it was none and frames are missing).
- **At a section's end:** what is still bad, by timecode; why it was given up, if it was.
- **At the capture's end** (`in all`): mended by which attempt, the time by phase, how far landings were off, and per
  speed: re-reads, time, damage read, frames mended.

```
session: retry: section 2: 59.0-62.7 s of tape (3.7 s), 5 bad frame(s), join gap 1.0 s, re-read because clean tape followed; damaged blocks: video 900 (even/odd tracks 450/450), sound 0; at 01:01:00:00-01:01:00:04 (5)
session: retry: section 2 attempt 1/2: wind back 11.2 s (deck at 62.7 s, section at 59.0 s, preroll 7.5 s) by REW, speed 10.5x, stop lead 0.00 s
session: retry: PLAY after 1.5 s of winding, on TIME CODE (deck -5.4 s from the section start, aim -7.5 s)
session: retry: landed 5.4 s before the section (aim 7.5 s, error -2.10 s; PLAY went on TIME CODE, -5.4 s from the section start) after 1.5 s of winding by REW, moving back after 0.6 s, forward again 1.4 s after PLAY: speed 10.6x, stop lead -0.14 s, scatter 2.10 s -> preroll 6.7 s next
session: retry: section 2 attempt 1/2 (slow-fwd-1): 0 mended, 5 bad left; damaged blocks: video 900 -> 900; read 30 frame(s), 5 damaged, 1.67 % of the blocks; 20.7 s (winding 1.5, finding it 15.7, reading 3.5)
...
session: retry: section 2: all mended after 2 attempt(s), 0 of 5 bad left; damaged blocks: video 900 -> 0; 2 wind(s) back, 90.2 s (winding 2.8, finding it 68.5, reading 15.1, back to the tape's speed 3.9)
session: retry: in all: slow-fwd-1: 2 re-read(s), 52.0 s; read 144 frame(s), 5 damaged, 0.35 % of the blocks; 5 mended
```

(From the simulated deck of `test_pin_retry`; `PIN_TEST_LOG=1` prints its whole log.)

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
- **Silent mute** (Sony DSR-1500P writes 0x0000 instead of the error code): a partial zero pattern in
  the first channel pair is concealed audio.
- **Copied audio** (JVC, DSR-1500P and others patch an unreadable audio block with another block's
  payload, without saying so): a non-constant payload that occurs twice in a frame, or the same
  block of the previous frame repeated, is *suspect*. A suspect block is replaced by a clean copy
  from a re-read, but never asks for a re-read by itself: a periodic test tone looks the same.
- **No timecode in the HDV GOP header** (Canon): the DTS lines re-reads up, the deck's TIME CODE poll
  finds the section while winding.
- **Decks that give no timecode while winding** (the DV camcorder answers during REW only to the
  alternating poll): the wind time at the learned speed.

The camera's name is read from its configuration ROM at bring-up (`p1394_read_identity()`: vendor and
model textual leaves, IEEE company and model id) and logged
(`dvlink: source node 1, Canon HV20; channel 63 ...`); the status carries it
(`camera_name`), the retry tooltip shows it. The wind speed and the cost of a retry cycle are learned
per session (kept across captures while the device is open); they are not stored per model yet.

## Testing it without a dirty tape

`PIN_TEST_RETRY_DAMAGE=12-12.2,30-30.3` (seconds of the capture, HDV) makes the pictures there count as damaged by a loss in
transit when they are first read: with a camera and a clean HDV tape, `MarvinCaptureCLI --retry --play --capture x.m2t` then
winds back and re-reads them. Sony HDR-HC1E, 2026-12-28: both places mended with one wind each (search 4F, about 5.7x, runs on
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
`PIN_TEST_RETRY_REPLAY`).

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

Still to know: a real camcorder's REW / PLAY timing and its TIME CODE answers while winding (the DV
camcorder answers only every other poll during REW), HDV DTS between reads on a real tape, the join
gap on a really damaged tape. On this deck a retry costs about 20 s: a 25x wind cannot stop closer
than about 10-15 s before the section (wind delay plus the time to see it moving), so that much is
read twice. Reverse search (see "Winding back") is meant to land closer; tested only against the
simulated deck in `test_pin_retry.c` and MarvinPlayoutDV's `--reverse-search`, not on a camcorder.
