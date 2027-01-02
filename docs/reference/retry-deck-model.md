# Retry: what decks do, and the measurements

What is known about camcorders and decks that the retry of bad sections has to live with: measured times, picture
fingerprints, the quirks to expect. How the engine uses it: [../retry.md](../retry.md). The design it came from:
[../handoff/retry-deck-model.md](../handoff/retry-deck-model.md).

The goals of the engine, in this order: no frame lost, doubled or out of order, whatever the deck does; nothing
specific to one camera, also for quirks not seen yet; as little time as possible; as little wear of deck and tape as
possible.

Per device, with the newer measurements of 2026-12-31: [../tested-players.md](../tested-players.md).

## Measured times

2026-12-28, three camcorders, 3 to 4 lengths (3 to 10 s) of each full-speed mode. Tool and logs:
[../handoff/retry-deck-model/](../handoff/retry-deck-model/) (not in git). *Dead time* is what a mode costs besides
the tape it passes: the start, and from PLAY to the first good picture.

| | Sony HDR-HC1E (HDV) | Canon HV10 (HDV) | Canon MV890 (DV) |
|---|---|---|---|
| Search forward: speed, dead time | 6.8x, 1.7 s | 8.0x, 2.6 s | 11.8x, 0.7 s |
| Search back: speed, dead time | 6.7x, 2.5 s | 7 to 8x, 5.5 to 8 s | 11.8x, 6.5 s |
| FF: speed once it runs, dead time | about 35x, 8.6 s | about 29x, 9 s | about 30x, 8 s |
| REW: the same | about 33x, 10 s | about 29x, 9.7 s | about 30x, 8.8 s |
| Landings off the straight line, forward / back | 0.7 / 0.2 s | 1.3 / 3.8 s | 0.3 / 0.9 s |
| Pictures in search | own, 44 KB (110 in play), clock runs on from the last picture played | own, clock jumps; none for up to 4 s | blocks of the tape |
| TIME CODE while it winds | yes | yes | yes |
| The seven search operands | 1 to 3 play on at 1x; 4 to 7 are one speed | the same | 1 to 3 about 2x; 4 to 7 are one speed |

- Going on forward is quicker than turning round, on all three: 0.7 to 2.6 s against 2.5 to 8 s.
- It is also more exact on the two Canons, not on the Sony.
- FF and REW do nothing for 3 to 5 s (unthreading, it seems), then run about four times as fast as search on the HDV
  cameras, 2.5 times on the MV890. FF beats forward search from 60 s (HC1E), 72 s (HV10), 142 s (MV890) of tape on;
  REW beats reverse search from about 60, 33 and 49 s on.
- How far FF and REW run on after PLAY was not looked at closely. They start slowly, so their distance is no straight
  line in time; TIME CODE tells.
- An operand answered with ACCEPTED can mean plain PLAY, and four operands can be one speed. Which modes a deck
  really has is found by trying.

## Picture fingerprints

What was read once is known by its picture, with no timecode at all (`src/engine/marvin_tapemap.h`).

| | Fingerprint | Memory for an hour |
|---|---|---|
| DV | 64 hashes a frame, of the picture data of 64 of its 1620 video blocks (without the ID bytes, which decks change between reads) | up to 39 MB with the rest of the map |
| HDV | one 64-bit hash of a picture's video packets without their headers | up to 7 MB |

Measured on the MV890's re-reads of 2026-12-28 (16 reads of 5 spots, 161 to 452 frames each, three of them in slow
play):

- The same frame in two reads: all 64 hashes equal in the median, normal speed or slow. Counted as found from 30 % on:
  93 % or more of the frames of two reads, the lowest with 42 %. Not looked into: the rest, at the ends of a read or
  badly damaged.
- Another frame: none equal in the median. Only frames the deck sent twice matched each other.
- HDV (HDR-HC1E, HV30; 2027-01-02): the video of every whole picture was equal byte for byte in up to eight reads, with the same
  DTS. The packets between it (clock, sound, tables) come in another order on every read: with them in the hash no picture
  was ever found again, and the HC1E was taken for a deck that does not send the same data twice.

Limits: it only knows tape read before. Black, blue or still pictures are alike, so a fingerprint found at more than
one place does not count.

Search pictures (MV890, 328 pictures of 4 searches at full speed, forward and back): the deck puts each together from
whole blocks of the tape, unchanged, from about 1.4 s of it. Every block looked at was found again in the frames read
in play, and the block hashes gave the picture's place to within about 0.8 s (20 frames). For this all blocks of a
frame are needed (about 580 MB an hour with 4 bytes each). The engine does not do this. HDV decks encode search
pictures themselves: none of them was equal to a picture of the tape (HDR-HC1E, HV10).

## Quirks to expect

| Class | Seen | Possible | Shown by |
|---|---|---|---|
| Commands | refused; accepted and ignored; not answered while searching; PLAY refused from a wind | must be sent twice; INTERIM for seconds; only valid from one mode; a wind that only STOP or only PAUSE ends | no predicted effect |
| Transitions | 0 to 6 s until the tape moves, silent or playing on; runs on 0 to 9 s after PLAY; 0.3 to 5 s until a picture | depends on the length of the wind; leaves slow or pause by itself (drum protection); stops just as a section is done; standby | landing off the prediction; a change nobody asked for |
| Position | none; 1 to 3 s old; silent while winding; the state before the movement; one timecode in several recordings | frozen; a tape counter | comparison with stream keys |
| Stream clock | runs on, starts at 0, starts at 0 with PLAY; zero GOP timecode; a stale frame after PLAY | wraps; jumps at scenes; no timecode at all | a place outside the limit; units that do not follow |
| Search and slow pictures | none; the tape's; low resolution; encoded by the deck; one speed for every slow mode; concealed frames at a change | right keys but wrong field order | measured speed; share of damage; repeats |
| Tape ends, gaps | rewinds or stops by itself; blank after a recording | a blank gap between the deck and the section; a wind that ends in the next recording, whose timecodes are those of held tape; stops after minutes of blank | no signal while it plays |
| Sound | late in slow play, by channel; muted; copied blocks | another sample rate in slow play | the delay search fails |
| Bus | answers up to 0.8 s late; losses while the mechanism moves | a bus reset during a wind | a reset; a gap in the stream |

## Wear

The drum turns at the same speed in play, search, slow and pause, so its wear goes with the time the tape is threaded,
whichever of them it is. That is why the quickest plan is mostly also the gentlest. The rest is the mechanism: motors,
gears, and most of all threading. A change of direction counts as 10 s, twice what it was first set to: a preference for
fewer of them (owner), not a measurement.

The formula is in [../retry.md](../retry.md#when-it-goes-back). Its numbers are guesses: nothing measured or published
stands behind them.

## When a sweep pays (estimate)

Worked out from the measured times above (1 s of damage; preroll 1.5 to 4 s back and 1.5 to 2 s forward, assumed; the way back by REW). Not
checked on a deck. A visit goes back to one place; a sweep goes back once for several.

| | A visit | Sweep is quicker up to | with wear counted |
|---|---|---|---|
| HDR-HC1E | 7 s | 16 s apart | 97 s |
| HV10 | 14 s | 55 s | 148 s |
| MV890 | 11 s | 67 s | 192 s |
| MV890, slow re-reads | 18 s | 81 s | 206 s |

Places further apart than that are quicker one by one. The engine works this out itself from what it has learned. How long
it waits for a next place that has not come yet is another question: [../retry.md](../retry.md#when-it-goes-back).
