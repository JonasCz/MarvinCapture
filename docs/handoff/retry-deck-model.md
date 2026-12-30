**Implemented (2026-12-28).** Current documentation: [../retry.md](../retry.md) and [../reference/retry-deck-model.md](../reference/retry-deck-model.md); open: [open-items.md](open-items.md#retry).

# Retry: a model of the deck, and the fastest plan (design, not implemented)

Proposal of 2026-12-28 for `src/engine/marvin_retry.c`. Nothing here is in the code. What the code does today: [../retry.md](../retry.md).

Goals, in this order: no frame lost, doubled or out of order, whatever the deck does; nothing specific to one camera, also for quirks
not seen yet; as little time as possible; as little wear of deck and tape as possible.

## Why

- Knowledge about the deck is spread over about 30 flags (`tc_seen`, `wind_seen`, `tail_ok`, `gated`, `go_pos`, ...). Each new
  quirk added another.
- When to re-read is decided by streak rules, not by time. Canon MV890, DV, slow re-reads, 2026-12-28: 3 h 12 min of retries.
  Most of it was one pass over 4290 s held for 61 bad frames in 27 places: about 2 h 50 min, 34 mended, not finished.

## The mechanism: prediction against observation

1. Every command makes a prediction: what should be seen, and when. A reverse search: the state changes within `L_ack`, the
   position starts to fall after `L_start`, at speed `v`; after PLAY, tape comes within `L_play`, at the predicted place.
2. Every parameter is an estimate with a spread and a count, per way of winding or playing, and starts wide. Each wind gives one
   pair (time from the command to PLAY, tape wound), whatever the deck reports: `d = v * (T - L_start) + run_on`.
3. Every source (stream key, TIME CODE, TRANSPORT STATE, search picture keys) has a trust value, checked against the stream keys in
   normal play, which costs nothing. One that contradicts landings twice is not used for positions any more.
4. A surprise widens the spread, is learned from, and changes the next plan. The same plan is never tried twice.
5. When it goes wrong, the fallbacks below, in order.
6. Two rules hold whatever the model believes: every frame of the tape is written once, in order; and a section has a time budget.


### Position

`x(t) = x_fix + v * (t - t_fix)`, with an uncertainty that grows with speed and time, and one hard limit: a deck told to wind back is
never further on than if it had played on.

| Source | Gives | Trusted |
|---|---|---|
| Picture fingerprint (below) | the exact place, on tape read before | several frames in step; not for pictures that repeat |
| Stream key, two units in a row that follow | the place, or one for each run that has the key | within the limit |
| DV search pictures | the place while winding | when keys go back |
| TIME CODE | the place some time ago (lag measured in normal play) | with an uncertainty of lag x speed |
| TRANSPORT STATE | that the command was taken | never as movement |
| Time | the place, by the fit above | always |

### Picture fingerprints

What was read once is known by its picture, with no timecode at all. Per DV frame: a 32-bit hash of the picture data of 64 of its
1620 video blocks (without the ID bytes, which decks change between reads, and the STA byte). Per HDV picture: one 64-bit hash of its data.

| | Size |
|---|---|
| DV | 256 bytes a frame, 23 MB an hour (PAL), 28 MB (NTSC) |
| HDV | 8 bytes a picture, under 1 MB an hour |

Small enough to keep for the whole tape, in memory. Looking a frame up among all others is a scan of those bytes (estimated at a few
milliseconds an hour of tape); normally only near the predicted place.

Measured on the MV890's re-reads of 2026-12-28 (16 reads of 5 spots, 161 to 452 frames each, three of them in slow play):

- The same frame in two reads: all 64 hashes equal in the median, normal speed or slow. Counted as found from 30 % on: 93 % or more of the
  frames of two reads, the lowest with 42 %. Not looked into: the rest, at the ends of a read or badly damaged.
- Another frame: none equal in the median. Only frames the deck sent twice matched each other.
- HDV (HDR-HC1E): 675 of 675 pictures read twice were equal byte for byte.

So a landing is certain when, say, 3 frames in a row match in step with a quarter of their hashes or more. And it answers the HDV
question directly: on tape that was read before, a picture that matches nothing is not the tape (a search picture, or a damaged one).

Search pictures (measured 2026-12-28, MV890, 328 pictures of 4 searches at full speed, forward and back): the deck puts each together
from whole blocks of the tape, unchanged, from about 1.4 s of it. Every block looked at was found again in the frames read in play, and
the block hashes gave the picture's place to within about 0.8 s (20 frames), with no timecode. For this all blocks of a frame are
needed, not 64 of them (about 580 MB an hour with 4 bytes each), so only for the tape near where the deck is going, a few minutes.

HDV decks encode search pictures themselves: none of them was equal to a picture of the tape (HDR-HC1E, HV10).

Limits: it only knows tape read before. Black, blue or still pictures are alike, so a fingerprint that occurs often in the capture does
not count.

### The same timecode twice

Normal on home tapes: the camera was off in between and starts at 00:00:00:00 again. So a timecode is never a place by itself.

- The tape is a list of *runs*: stretches where the key goes on. A place is tape seconds since the capture's start; each slot knows its run.
- A key, or a TIME CODE answer, gives one candidate place for every run that has it. The candidate is chosen by the predicted place, then by
  the fingerprint, the recording date and time, and the units around it. No clear winner: read on, do not merge.
- TIME CODE jumping while winding is the tape passing from one run to another, not a surprise and not a change of direction.
- Lining up a re-read needs the run and the key, never the key alone. Skipping what was read before (`skip_unit()`) goes by place.

### Units after a wind command

They are kept aside until it is clear what they are: tape, when the deck turns out not to wind; dropped, when an earlier place shows
that it did. Giving up puts back what joins on.

## Quirks

| Class | Seen | Possible | Shown by |
|---|---|---|---|
| Commands | refused; accepted and ignored; not answered while searching; PLAY refused from a wind | must be sent twice; INTERIM for seconds; only valid from one mode | no predicted effect |
| Transitions | 0 to 6 s until the tape moves, silent or playing on; runs on 0 to 9 s after PLAY; 0.3 to 5 s until a picture | depends on the length of the wind; leaves slow or pause by itself (drum protection); standby | landing off the prediction; a change nobody asked for |
| Position | none; 1 to 3 s old; silent while winding; the state before the movement; one timecode in several recordings | frozen; a tape counter | comparison with stream keys |
| Stream clock | runs on, starts at 0, starts at 0 with PLAY; zero GOP timecode; a stale frame after PLAY | wraps; jumps at scenes; no timecode at all | a place outside the limit; units that do not follow |
| Search and slow pictures | none; the tape's; low resolution; encoded by the deck; one speed for every slow mode; concealed frames at a change | right keys but wrong field order | measured speed; share of damage; repeats |
| Tape ends, gaps | rewinds or stops by itself; blank after a recording | a blank gap between the deck and the section; stops after minutes of blank | no signal while it plays |
| Sound | late in slow play, by channel; muted; copied blocks | another sample rate in slow play | the delay search fails |
| Bus | answers up to 0.8 s late; losses while the mechanism moves | a bus reset during a wind | a reset; a gap in the stream |

## Surprises

A surprise is any prediction that fails: nothing happened, something else happened, too early or late, at another place, or something
happened that nobody asked for. The engine does not need to know why. In every case:

1. **Hold on to the tape.** Units from now on are kept aside, nothing goes to the file until the place is known.
2. **Look.** Wait out the longest time seen for this step, then ask TRANSPORT STATE and TIME CODE, and compare what arrives: does it move,
   which way, is it tape?
3. **Find the place** by the table above. Without one: PLAY at normal speed and read until a fingerprint or a key tells.
4. **Learn**: widen what was wrong, count it against the way (from this mode to that one) or the source.
5. **Next fallback** for that step. Never the same command with the same timing twice, unless it was not answered at all.

### Fallbacks

| What fails | In order |
|---|---|
| A command is not answered, or the bus was reset | look first: it may have worked; send it once more; reconnect and look again |
| Refused | from PLAY; from STOP; another operand; the other way (search, REW) |
| Accepted, nothing happens | wait up to the longest start seen, 6 s at first; send it again; STOP, a pause, then it again; another way |
| Winds, but cannot be stopped by PLAY | STOP, then PLAY; PAUSE, then PLAY |
| Lands too late | wind again, longer by the miss and what the start took; REW instead of search; back to a place known for certain further ahead |
| Lands far too early | play on when that is cheaper than another wind; else forward search; learn the run-on |
| Plays, but no picture | wait `L_play`; it is blank tape: wind on by time; STOP and PLAY |
| Pictures, but the place is unknown | read on until known; wind back further; line up by distance and pictures; not merged when in doubt |
| Slow or search mode does harm, or nothing | another speed; normal speed |
| Goes to another mode by itself | look; stopped at the start or the end is a known place; else PLAY from here and find the place |
| A re-read mends nothing | another speed, once; then it is damage on the tape |
| All of that, or the time budget is spent | give up without loss |

**Giving up without loss:** the first read stands as it is, with the damage. PLAY at normal speed, find the place, leave out what the file
has, go on from the first frame it does not have. If the deck is past that: wind back once more. If that fails too: go on, and report the
frames missing by timecode, in the log, the status and the message at the end.

What failed is not used again in this capture, but tried once more in the next. After three sections in a row given up, retry pauses for
the rest of the tape, with a message: the capture goes on, and the deck is spared.

### The log

It must be enough to find the cause without the camera. At info level, always on:

- one line per command: what, from which mode, why (the plan and its estimated cost, and the next best plan);
- one line per result: predicted and seen, for each time and place, and the source that told;
- one line per surprise: what was expected, what came, what the sources said (each with its age), which fallback follows;
- at the end: all learned values with spread and count, the surprises by kind, the fallbacks used, estimated and real time.

And a flight recorder in memory: the last 2 minutes of commands and answers (bytes), polls, and one short entry per unit (arrival time, kind,
key, recording time, size, damage, fingerprint, what was decided about it). A surprise writes it to the log, at most 10 times in a capture. A
unit test can play such a record back, so a problem from the field becomes a test.

## What a plan costs: time and wear

Tape that plays while a section is held costs nothing. All plans are made of the same pieces, each learned per deck: winding `D / v`,
reading `s / speed`, preroll, and the change from one mode to another, `T(from, to)`.

`T` is a table, not one number, learned pair by pair.

### Measured

2026-12-28, three camcorders, 3 to 4 lengths (3 to 10 s) of each full-speed mode; tool and logs in [retry-deck-model/](retry-deck-model/).
*Dead time* is what a mode costs besides the tape it passes: the start, and from PLAY to the first good picture.

| | HDR-HC1E (HDV) | HV10 (HDV) | MV890 (DV) |
|---|---|---|---|
| Search forward: speed, dead time | 6.8x, 1.7 s | 8.0x, 2.6 s | 11.8x, 0.7 s |
| Search back: speed, dead time | 6.7x, 2.5 s | 7 to 8x, 5.5 to 8 s | 11.8x, 6.5 s |
| FF: speed once it runs, dead time | about 35x, 8.6 s | about 29x, 9 s | about 30x, 8 s |
| REW: the same | about 33x, 10 s | about 29x, 9.7 s | about 30x, 8.8 s |
| Landings off the straight line, forward / back | 0.7 / 0.2 s | 1.3 / 3.8 s | 0.3 / 0.9 s |
| Pictures in search | own, 44 KB (110 in play), clock runs on | own, clock jumps; none for up to 4 s | blocks of the tape |
| TIME CODE while it winds | yes | yes | yes |
| The seven search operands | 1 to 3 play on at 1x; 4 to 7 are one speed | the same | 1 to 3 about 2x; 4 to 7 are one speed |

- **Going on forward is quicker than turning round**, on all three: 0.7 to 2.6 s against 2.5 to 8 s. The owner was right.
- It is also more exact on the two Canons, not on the Sony.
- FF and REW do nothing for 3 to 5 s (unthreading, it seems), then run about four times as fast as search on the HDV cameras, 2.5 times on the MV890. FF
  beats forward search from 60 s (HC1E), 72 s (HV10), 142 s (MV890) of tape on; REW beats reverse search from about 60, 33 and 49 s on.
- How far FF and REW run on after PLAY was not looked at closely. They start slowly, so their distance is no straight line in time; TIME CODE tells.

Which modes a deck really has is found by trying, like its slow speeds: an operand answered with ACCEPTED can mean plain PLAY, and four operands
can be one speed. So: 7 first (the fastest); FF and REW when a way is long enough to be worth it; the lower ones only when 7 fails.

### The plans compared

1. **A visit for each place**: back, re-read, on. Two changes of direction each.
2. **One sweep**: hold until several places have come together, back once, then forward over all of them: re-read the bad ones, pass the
   good tape between them at normal speed or, where it pays, in forward search. Two changes of direction in all.
3. **The whole tape** as one sweep at the end. The same plan with the longest hold.

Passing a good stretch g in a sweep: play it, search over it or FF over it, whichever is cheapest: `min(g, F_search + preroll + g / v_search,
F_ff + preroll + g / v_ff)`, F the dead time.

A sweep beats visits when, for the average distance g between places, `g / v_back + pass(g) < V`, V the fixed part of a visit. The way
back is one long REW. Worked out with the measured values (1 s of damage; preroll 1.5 to 4 s back, 1.5 to 2 s forward, assumed):

| | A visit | Sweep is quicker up to | with wear counted (below) |
|---|---|---|---|
| HDR-HC1E | 7 s | 16 s apart | 49 s |
| HV10 | 14 s | 55 s | 93 s |
| MV890 | 11 s | 67 s | 118 s |
| MV890, slow re-reads | 18 s | 81 s | 132 s |

So sweeps pay, how much depends on the deck, and that is what the model is for. **Places further apart than that are quicker one by
one**, also with FF between them: 159 s apart on the MV890 in slow play, a visit is 18 s and its share of a sweep 27 s. Long rewinds for far
apart places save turns and threading at best, not time. (An earlier version of this plan said 100 s for all, from an assumed dead time of 8 s.)

What a sweep also saves, not in the numbers: landings that miss. A visit on the HV10 that lands late costs another 10 to 20 s.

So the engine looks at the held places after each new one, estimates both plans, and goes back when waiting longer is not expected to make
things cheaper, by the last 16 distances between places. What limits the hold: free disk space, and how much a stop by the user would leave
unmended. Estimated before forward search was considered: 25 to 30 min instead of 3 h 12 min for that tape.

### Wear

    cost = time + wear
    wear = 0.2 * seconds the heads touch tape in retries  +  5 * changes of direction  +  2 * other changes  +  30 * unthreading (STOP, REW, FF)

in seconds. The drum turns at the same speed in play, search, slow and pause, so its wear goes with the time the tape is threaded, whichever
of them it is. That is why the quickest plan is mostly also the gentlest. The rest is the mechanism: motors, gears, and most of all
threading. **The numbers are guesses**; nothing measured or published stands behind them. They only decide between plans that take
about the same time. One setting would do: "gentle on the deck", which multiplies wear by 3.

Hard limits besides: the same spot is read at most so many times (the attempts set, 4 more for other speeds), no slow play or pause on
one spot for over a minute, and the pause after three failed sections above.

## Steps

Not a rewrite: merging, sound and slow-mode search stay (about 2500 of 4000 lines). Each step ships alone, tested on random decks first.

0. Measured, see above. Still open: how far FF and REW run on after PLAY; DV decks other than the MV890.
1. The log and the flight recorder, first: every later step needs them. Plays back in the unit test.
2. Units after a wind command kept aside; giving up without loss (replaces `tail_cut()`, `cut_due`, `skip_*`).
3. Runs and fingerprints: places instead of keys, the same timecode twice.
4. The model itself behind the same API, with the fallback table (replaces `LATE_WIND_S`, `SEARCH_PICS_S`, `not_there_yet()`, the go / gate block).
5. The plans by cost: visits and sweeps, forward search, wear (replaces the join gap doubling, `dense_*`, `WHOLE_*`, `last_span`).
6. Slow re-reads: the way to the section at normal speed, equal speeds not measured again.

Until step 5: automatic could stop turning to the whole tape at all, a change of a few lines.

## Review notes

- Checked against the log: the times of the whole-tape pass, the damage in it, slow play sent about 5 s after PLAY whatever the
  distance, "retry cycle 225.1 s" at the end, `marvin_get_status` waiting 400 s (the build before `finish_file()` released the lock).
- Not checked: the time estimates,  and why slow play starts early (probably `LEAD_BLIND_S` with concealed frames).
- The stopgaps of 2026-12-28 learn nothing: a deck that starts late costs an extra wind in every section.
- New in the random decks since: a deck that plays on while it says that it winds. It lost tape on 332 of 4000 decks; fixed.
- The random decks must also do, at any moment and unasked: ignore a command, take it late, stop, change mode. Nothing may be lost.
- Still to add there: DV; forward search; a stop by itself; a bus reset during a wind; frozen TIME CODE; the same timecode twice; a blank gap; tapes
  longer than 144 s that do not start at the beginning.

## Bugs still open

- One long wind makes `cycle_s` so large that all damage counts as dense, also in the next capture.
- Slow play starts too early on a deck that sends concealed frames after a search.
- Holding the whole tape does not look at the free disk space (from reading the code).
- Measuring slow modes that turn out equal costs time in each section, and a landing made meanwhile widens the preroll.
