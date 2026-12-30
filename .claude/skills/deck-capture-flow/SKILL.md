---
name: deck-capture-flow
description: How the session engine drives the camera/deck during a DV/HDV capture (rewind first, PLAY, stop on no-signal/total-time, retry of bad sections, timecode while winding): the async AV/C state machine and its traps. Read before changing deck or capture behaviour in src/engine/marvin_session.c.
---

# Deck / capture flow (src/engine/marvin_session.c, marvin_deck.c)

Details and the AV/C byte values: `docs/reference/deck-control.md` ("Capture flow in the
session engine"). The traps:

- **Send deck commands only with `deck_send()`.** `marvin_deck_async_t` is one
  shared struct; `dv_tick()` only polls it while `deck_busy` is set and reuses it
  every second for the TRANSPORT STATE poll. A command started on it directly,
  without `deck_busy = 1` is overwritten by the next poll and the command is never
  sent (this was the "rewinds but never plays" and "Stop is not sent" bug).
- **No camera in the loop, so no end-to-end test.** The engine's deck code needs
  a real 1394 link; replay sessions skip `dv_tick()`'s deck part. Unit tests cover
  only the pure parts (`tests/engine/test_marvin_deck.c`). Anything else needs the
  camera: say in the commit/report what was reasoned and not verified, and
  list it under "Capture flow" in `docs/reference/deck-control.md`.
- **ACCEPTED is not done.** A status query right after REW/STOP can report the old
  mode; BOT/stopped is trusted only 3 s after the command was acknowledged
  (`deck_cmd_done_s`). NOT_IMPLEMENTED (08) echoes the command: never map it to a
  deck state.
- **Timers that count "no data"** (`last_data_s`) must be reset when a capture or
  retry winds back (`retry_tick()` keeps resetting it); the minutes spent rewinding are not
  "no signal".
- A stopped deck sends no data, so the stream kind (DV/HDV) stays unknown: PLAY
  must go out before waiting for it, and rewinding must not wait for it.
- State flow with `start_deck` + `rewind_first`: READY -> REWINDING (REW, poll to
  STOPPED, then rest `MARVIN_DECK_REWIND_REST_S`) -> READY (PLAY sent, waiting for the first frame) -> CAPTURING.
- Retry of bad sections (`docs/retry.md`, `marvin_retry*.c`): the state stays CAPTURING; the
  engine asks in `retry_tick()` (dv_tick) for a reverse / forward search (MARVIN_RETRY_ACT_SEARCH /
  SEARCH_FWD, operand `marvin_retry_search_operand()`, sent as bytes with `deck_send_bytes()`),
  REW, FF, PLAY, PLAY_ON, STOP or PAUSE. Forward winds go over good tape between bad places and to the end of
  what is held once the section is done; the stats and the status then say `FORWARDING` (inside the engine the phase
  is `REWINDING` for every wind: ask `marvin_dm_dir(r->way)`). PLAY_ON goes out only in slow play, not after a wind. The session marks them `retry_cmd_inflight`, reports a
  refusal back (`retry_cmd_failed`) and passes TRANSPORT STATE, TIME CODE and the free disk
  space in. What the deck does is learned per way of winding (`marvin_deckmodel.h`,
  `marvin_retry_learned_t`, kept in `s->retry_learned` and, with a retry, per camera in `cameras.ini`: `marvin_camstore.h`). Units go through
  the engine (`retry_routes()`), which hands them to `unit_commit()` later, possibly mended; the
  arrival half of `dv_on_unit()` (preview, monitor, timecode display, error analysis) still runs
  at once. Test the engine in `tests/engine/test_marvin_retry.c` and `test_marvin_retry_decks.c`
  (simulated tape and deck), not on hardware first.
- Stopping: no-signal (`idle_stop_minutes`) and the time limit (`max_duration_minutes`,
  `elapsed_s`, which stands still while a retry winds back and re-reads) end the capture and
  send deck Stop when `start_deck`. Remaining seconds are in the
  status snapshot (`idle_stop_remaining_s`, `duration_remaining_s`).
- **End a capture only with `capture_end(s, reason, detail, deck_node)`** (then
  set the state). It closes the file, sends Stop, and reports the reason
  (`MARVIN_EVT_CAPTURE_ENDED` + `stop_*` status; abnormal reasons per
  `marvin_stop_abnormal()` get the GUI's dialog, normal ones a status-bar line). `finish_file()` lets the retry engine's held units go first (`marvin_retry_flush()`). A file whose close failed (closer) turns the end into
  `MARVIN_STOP_WRITE_ERROR` with the file named in `stop_text`, and `capture_guard()` ends the capture on a
  split's failed close; a failed open mid-capture (`open_failed()`) ends it and stops the deck. `capture_guard()` (disk reserve,
  writer failure) runs from dv_tick / analog_tick / the replay loops;
  `stream_failed()` handles a read loop that returned by itself (unplug).
- A capture with `start_deck` still waiting for its first
  frame gets the no-signal timeout from its PLAY (`waiting_first_frame()`, `idle_since()`).
- Bus reset during a capture ends it (`MARVIN_STOP_CAMERA_LOST`, user's decision:
  a loose cable must not silently lose frames), then the usual re-scan runs.
  The bus watch runs while `capture_active()`.
- Manual stop: `marvin_capture_stop_ex(stop_deck)` (MARVIN_STOP_DECK_AS_STARTED/NO/YES)
  decides about deck Stop independent of `start_deck`; the GUI's two stop buttons
  use NO / YES.
- Timecode while winding comes from the TIME CODE status poll, only when no
  stream timecode is arriving (`hdv_tc_live`). HDV: AUX-V's (`hdv_auxv_find()`; the Canon has it there and
  00:00:00:00 in every GOP header), else a GOP header's that is not always zero; with neither the poll keeps
  running during play and capture and `deck_timecode_wanted()` lets its answer set the displayed timecode.
- Mirroring a new status field: `marvin_api.h` (appended, ABI-compatible) ->
  `Interop/NativeStructs.cs` same order.
- **Watching it on hardware:** `MarvinCaptureCLI --debug` logs every AV/C command
  and response (`AV/C -> 00 20 c3 75`, `AV/C <- ACCEPTED 09 20 c3 75`, ctype name
  first), the 1 Hz TRANSPORT STATE (`01 20 d0 7f`) / TIME CODE (`01 20 51 71 ff ff
  ff ff`) polls and the session state changes (`session: state rewinding`), which is
  what to compare with the flow above. The logging is in `p1394_avc*` (core), so it
  covers sync and async commands alike.
