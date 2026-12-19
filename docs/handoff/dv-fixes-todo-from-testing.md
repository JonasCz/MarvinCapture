# DV fixes to do, from testing

Bugs found while capturing DV tapes with the Windows GUI (Pinnacle Studio 510-USB, Panasonic NV-GS17,
retry of bad sections on). Diagnosed from the GUI logs only, no code changed yet. Line numbers are as of
fc64c54.

## 1. Tape-end detection ends the capture on a short still-frame blip (camera keeps playing)

**Seen:** 2026-12-19, log `MarvinCapture-20261219-143150-22520.log`. The capture ended with "Capture
stopped after capturing 4m51s, because the camera stopped at the end of the recording". The camera
was in fact still playing, and the deck status said PLAYING the whole time (no Deck event from the
last retry PLAY at 14:39:53 until the user acted at 14:46:20).

**What happened:**

1. Damaged tape right at a scene change (01:04:52). Every frame was all bad (1620 video errors), and
   the camera sent the same timecode, 01:04:52:24, about 10 times in a row.
2. `pin_playdir_feed` takes `PIN_PLAYDIR_REPEAT` (10) repeats of one timecode as a still frame:
   14:40:16.676 "the deck is not playing forward". 40 ms later, at 16.716, "plays forward again",
   after 2 units.
3. During that 40 ms `pin_tapeend_observe` saw deck == PLAYING && not_forward. That counts as
   "left PLAY", so it set `ended = 1`.
4. `ended` is latched: `pin_tapeend_observe` returns early once it is set (`pin_tapeend.c:39`), and
   forward play coming back does not clear it.
5. `pin_session.c:4405` waits `PIN_TAPEEND_SETTLE_S` (3 s) after `ended_t` and then ends the capture
   without checking again: 16.676 + 3.0 = 19.679, the exact time of "the deck left PLAY by itself
   (now not playing forward)".

**Fix:**

- Main fix: clear `ended` if forward units arrive during the settle time, or count the end only once
  not_forward (or STOPPED/REWINDING/...) has lasted the whole settle time. A real end of tape (still
  frame, rewind, no signal) stays that way for seconds, so it is still caught.
- Optional: don't count repeated timecodes as a still frame when those frames are badly damaged
  (a dropout repeats the subcode).
- Test in `tests/engine/test_pin_tapeend.c`: a not_forward blip of under 1 s while PLAYING, then
  forward play → not ended.

**Done (2026-12-19, not yet tried on a camera):** `pin_tapeend_observe` now counts "left PLAY" only
once it lasted `PIN_TAPEEND_SETTLE_S` (3 s) without a break (`left_since`); units played forward
arriving (whatever the last poll said), PAUSED, or anything else that is not "left" start the wait
over, and a transport command of ours still resets it. `ended` is set only then (`ended_t` = when it
left) and latches as before, so `deck_left_play` / a script's `tape-end` also come 3 s after the
deck left PLAY. `pin_session.c` no longer waits on its own after `ended_t` (nothing stale to wait
on). Tests in `tests/engine/test_pin_tapeend.c`: the 40 ms blip of the log then forward play, two
sub-second blips, a stray "stopped" poll while forward pictures arrive, a short stop then play, a
pause breaking the wait, a command during the wait → not ended; rewind / stop / reverse search /
still frame then no pictures lasting 3 s → ended. The optional "damaged frames are no still frame"
variant was not done: `pin_playdir` sees only timecodes, it would need the frame's error counts
passed in, and the settle time already covers the seen case.

## 2. Deck shows "Stopped" while the camera plays, after a retry's PLAY was not answered

**Seen:** 2026-12-18, log `MarvinCapture-20261218-153953-3388.log`. Capturing and the picture was
moving, but the tape panel and status bar said "Panasonic NV-GS17 — Stopped" for more than a minute,
until the end of the capture.

**What happened (log lines 285–291):**

1. Retry section 2: the deck was in reverse search (PLAY 4f), and the retry sent PLAY (`c3 75`). No
   answer within 3 s: "the deck did not answer the command c3 75". The deck went on searching back
   for about 3 s more (4.9 s of winding instead of 1.8 s; it landed 23.9 s early, preroll learned as
   30 s).
2. The retry then sent STOP, and PLAY 60 ms later. Both were accepted (Deck events 1, 2 at
   15:41:51.38).
3. At 15:41:52.582 (the next 1 Hz poll) the state went back to STOPPED (Deck event 1), and nothing
   changed it after that, although DV with advancing timecode kept arriving.

**Why it stays:** `s->deck` is set only from deck answers (`pin_session.c:4277`). It would be
corrected within a second if later polls answered "playing". So either:

- (a) the NV-GS17 keeps answering TRANSPORT STATE (`01 20 d0 7f`) with "stopped" (`c4 60`?) while
  it plays, after the quick STOP→PLAY, or
- (b) every poll since then fails without a trace. Failed status queries are not logged (only
  transport commands get the warning, `pin_session.c:4225`), and a failed poll keeps the last state.

Also: `p1394_avc_response_matches` lets a TRANSPORT STATE query take any `c1`–`c4` response
(`pinnacle_1394.c:489`), so the one wrong value at 52.582 could have been a stray transport answer.
That would explain one wrong value, not why it stays.

**To find out:** an AV/C trace (debug level; the Windows GUI has no switch for it). With the CLI and
`--debug` on the NV-GS17: reverse search, then STOP and PLAY close together, and watch the answers to
`01 20 d0 7f`.

**Fix (any of these, whatever the trace shows):**

- In the core, count a running DV stream with advancing timecode (`pin_playdir` not dropping,
  signal) as PLAYING for the shown deck state, whatever the last poll said.
- Log failed status polls (once per run of failures).
- In the retry's recovery from an unanswered PLAY, wait until STOP has taken effect before sending
  PLAY, so the deck isn't caught halfway.

**Done (2026-12-19), the logging only:** a failed TRANSPORT STATE poll (`01 20 d0 7f`, refused or not
answered) is logged once per run of failures at WARN ("the deck refused / did not answer the
TRANSPORT STATE poll (…); the deck state shown stays …"), and at INFO with the count when the deck
answers again (`pin_deck_pollfail_note()`, `pin_deck_is_state_query()` in `pin_deck.c`, test in
`tests/engine/test_pin_deck.c`). TIME CODE polls are left out (many camcorders refuse them when
stopped). How the shown deck state is derived is unchanged; that waits for the AV/C trace.
