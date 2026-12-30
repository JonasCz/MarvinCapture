# Retry: when to go back, and how to return

Implemented 2026-12-30: how it works is in [../retry.md](../retry.md#when-it-goes-back). **Left: real decks** (below). This page keeps why
it was done so, and the simulation results. Tools: [retry-hold/](retry-hold/).

Goals, in this order: no frame lost, doubled or out of order; little time; little wear, where a change of direction counts
most (owner, 2026-12-29: lean slightly towards avoiding them, not excessively). No fixed thresholds where the deck or the tape can tell.

## What was wrong

1. **The deck always played back to where the capture was**, also when all damage was mended. On the ZR85 tape of 2026-12-29
   this took about 300 of the 1036 s of retries.
2. **The plan assumed that it searches.** A wait in vain was costed as about 20 s for 86 s of tape; it took about 95 s.
3. **The wait was "the largest known distance + 0.5 s".** Nothing says that the next one may be longer: 83, 85 and 84 s gave
   86 s, and the next place came after 104 s.
4. **Holding looked too cheap where REW is usable:** its speed was counted without its fixed cost.
5. **A bug that forward searches bring out:** on an HDV deck whose clock runs on during search (as the Sony HDR-HC1E's does), search
   pictures could be taken for the landing, and get into the file.
6. **More forward winds land past the end of what is held.** Where the next recording begins there and its timecode starts at 0 as
   well, its places were taken for places in the held one, and tape was lost.

## What is implemented

| Step | Where |
|---|---|
| 1. HDV landings are not taken from a clock that runs on | `runs_on()`, `picture_there()`, `locate()` in `marvin_retry_travel.c` |
| 2. The return by the cheapest way; with damage and attempts left, back at once | `rt_reread_covered()`, `leave_quickly()` in `marvin_retry_section.c`; `choose_forward()` in `marvin_retry_travel.c` |
| 3. The wait by expected cost | `marvin_plan_hold()` in `marvin_retryplan.c` |
| 4. A change of direction counts 10 instead of 5 | `MARVIN_PLAN_WEAR_TURN` |
| 5. Status "winding forward"; the wait with its reason and the return in the log; docs | `MARVIN_RETRY_PHASE_FORWARDING`, `hold_plan()`, `rt_return_log()` |
| 6. The deck in the next recording, not read yet, is recognized and brought back | `found_after_end()`, `past_end_by_tc()`, `still_after_end()` in `marvin_retry_travel.c` |
| 7. The start of the next recording at the end of a re-read is new tape; what is left out there is counted | `stray_is_new()`, `rt_reread_tick()` in `marvin_retry_travel.c` |

The wait `w` is the one with the least

    J(w) = sum over g <= w of p(g) x [more to go back + pass(g) + read]  +  p(g > w) x [back(w) + pass(w) + read]

with `p(g)`, the distance to the next place, from the last 16 distances. What is fixed in it: the blur (0.8 on a log scale), the ageing (0.85)
and the weight of the unknown (one distance). Over a wide range of them (blur 0.5 to 0.8, ageing 0.75 to 0.95, weight 0.3 to 3) the result
changed by at most 4 % in the model.

A change of direction at 10 is a preference, not a measurement. In the model, the new rules against the old ones (time / changes of
direction, mean over six decks and eight kinds of tape):

| Turn counts | Time | Changes of direction | HDR-HC1E alone |
|---|---|---|---|
| 5, as before | 0.70 | 1.02 | 0.61 / 1.55 |
| x 1.5 | 0.72 | 0.80 | 0.66 / 1.05 |
| **x 2** | **0.73** | **0.70** | **0.71 / 0.84** |
| x 3 | 0.77 | 0.57 | 0.80 / 0.65 |
| x 5 | 0.84 | 0.43 | 1.01 / 0.47 |

x 2 is the least at which none of the six decks turns more often than before, on average.

How the place is found: [../retry.md](../retry.md#finding-the-place).

## Left: real decks

Nothing of this was tried on a real deck.
Forward search was used on one deck so far (ZR85: 5 landings, at most 0.5 s off). One dirty tape each on the ZR85 or MV890 (slow re-reads) and
the HC1E (HDV), before a release. What else is open: [open-items.md](open-items.md#retry).

## What was simulated

**Model** (`sim.cpp`): retries as events with costs. Six decks (ZR85, MV890 with slow and normal re-reads, HDR-HC1E, HV10, one without
search), tapes of eight kinds: isolated errors, clusters, one ruined stretch, periodic, steadily bad, changing quality, a mix, and **19 real
captures** from the logs of 2026-12-25 to 29. Re-reads that do not mend are in it. Checked against the ZR85 log: 975 s for 1036 s, with the same
27 trips. Costs with wear, relative to the best possible for someone who knows the tape (tapes not used for choosing; turns at 5). "Before" is the engine before the change:

| Rule | Mean | Worst kind of tape |
|---|---|---|
| Before | 1.43 | 1.61 |
| Before, with the return costed as played | 1.35 | 1.48 |
| Always at once | 1.59 | 1.95 |
| Before, returning by search (step 2 alone) | 1.18 | 1.27 |
| Returning by search, fixed wait 5 / 15 / 30 / 60 s | 1.43 / 1.29 / 1.25 / 1.26 | 1.72 / 1.41 / 1.49 / 1.63 |
| ... hold only if the last distance was short | 1.42 | 1.47 |
| ... wait until the wait costs what a visit does | 1.41 | 2.00 |
| ... one pass at the end of the tape | 1.45 | 2.07 |
| ... learned rate of errors (from the second opinion) | 1.12 | 1.18 |
| **... steps 2 and 3** | **1.10** | **1.16** |

With the deck's figures wrong by about 35 %: 1.11.

**The engine itself** on its simulated deck (`bench.c`), 42 tapes:

| | Time in retries | Winds back | Forward |
|---|---|---|---|
| Before | 33819 s | 703 | 684 |
| **Implemented** | **27338 s (-19 %)** | **652 (-7 %)** | **807** |

By kind of tape, measured with a prototype of steps 2 to 4 (26869 s, 649 winds back, 825 forward; step 2 alone: 28278 s, 716, 848), not again with what is
implemented: ZR85 tape, slow: 884 -> 686 s, winds back 27 -> 31 (its errors are far apart: lone visits are right there). Isolated errors: no change.
Periodic errors, slow: fewer seconds (-21 %) but 67 winds back for 31.

**Random decks** (`test_marvin_retry_decks`), how many fail (tape lost, doubled or out of order, or another check):

| Seeds | Before | Implemented |
|---|---|---|
| 0-1023 | 13 | 7 |
| 1024-3999 | 38 | 15 |
| 20000-20799 | 10 | 4 |
| 40000-42999, not used for tuning | 41 | 23 |

Of the first three rows one failed only after the change: 3991 (the deck dies in the middle of a sweep, and its dropouts are not re-read); of the
last one seven.
The seeds that are left, by cause: [open-items.md](open-items.md#retry).

## Limits

- The wear numbers are guesses. The model has no late landings and no deck that misbehaves; the engine's tests have.
- 19 real captures are from a few cameras, one owner's tapes, some of them the same tape twice.
- Unplugging the device during a wait or a return was not simulated.
