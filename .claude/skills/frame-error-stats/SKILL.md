---
name: frame-error-stats
description: How the core counts frames with errors (DV STA/audio/missing blocks, HDV TS/GOP damage) and where the counters live in the status struct; traps when changing the classification. Read before touching dv_error.c, hdv_error.c or the frames_error / clip_* status fields.
---

# Frame error stats

Code: `src/engine/dv_error.[ch]` (stateless, per DV frame) and
`src/engine/hdv_error.[ch]` (stateful per HDV picture). Called from
`dv_on_unit()` in `marvin_session.c` via `count_frame()`; the counters reset in
`reset_frame_counters()` (capture start, input switch) and the clip counters in
`open_sink_for_scene()` (every new file). Fields: `marvin_api.h` (appended after
`duration_remaining_s`), mirrored in `Interop/NativeStructs.cs`.

Two kinds: `frames_error_video` / `frames_error_audio` (+ `clip_`, `window_`), shown in the tooltip; a frame with both
is in both, and whatever is not sound (VAUX, subcode, PAT / PMT, HDV data lost in transit) counts as video,
so every error frame has a kind (`video_error || audio_error` == `frame_error`; table in docs/usage.md). A frame is
counted when the retry engine lets it go; `retry_release()` analyses a mended DV frame anew.

Per drum head (DV, tooltip): `head_blocks` / `head_bad` (+ `clip_`), `[video, audio][head A, head B]`, blocks not
frames: even DIF sequences head A, odd ones head B. Missing blocks are in neither (lost in transit, not by a head).

Traps (all learned the hard way):

- DIF block layout per sequence of 150: 0 header, 1-2 subcode, 3-5 VAUX, then 9
  groups of 16 = 1 audio + 15 video. DBN of video is `group*15 + k-1`. The
  byte-1 low 3 bits are always 1s, so a zero-padded sequence is detected by that
  even for block 0 of sequence 0. STA is the HIGH nibble of byte 3 of a video
  block (the low nibble is QNO, not an error).
- All-zero audio blocks are normal (silence, unused second channel pair of
  32 kHz/4-channel recordings: 34-40 of 45 blocks in a camera's recording), so
  `dv_error.c` does not judge them. Muted sound (DV and HDV) is `marvin_mute.[ch]`: silence of 20 ms to 5 s with sound on
  both sides, not at a recording's start (the recording clock jumps). It is known only when the sound is back:
  `count_mutes()` in `unit_commit()` then adds the frames to the error counters (units counted already, so never
  twice), and the retry engine has a detector of its own on what it appends (`rt_mute_feed()`), which holds the silence until then.
- A raw USB dump of a real camera (`fw-stream --raw`) contains real losses: its frames
  can be "with error"; do not assert zero errors on one. The fixtures the suite generates
  (tests/data/README.md: the `.dv` files, `hdv.ts`, and the `dvusb-*.bin` dv image USB dumps
  `make_dvusb` wraps around them) are clean and are asserted to be.
- HDV: one unit = one picture (video PES start to the next). A continuity gap on
  the first packet of a unit is charged to that unit (the loss is between two
  pictures), and it also damages the reference picture before it (it may have lost
  its tail). A decode-time (DTS) gap of more than one frame next to a video loss means a
  whole picture vanished (its PES start lost, its rest joined the unit before); it may
  have been the I, so all references count as damaged until the next intact I. Only
  video-PID damage (CC gap, TEI, bad sync byte on a video packet, PES errors, lost data)
  propagates; a CC gap, TEI or bad sync on audio / PSI makes only that unit an error
  frame. PES_packet_length is 0 for HDV video; only checked if non-zero.
  Continuity tracking must restart after a stream break (`hdv_err_reset`, >1 s
  without data) or every rewind/pause shows a false loss.
- Counted only while a file can get the unit (`counting()`: a file is open, or no capture is
  running at all, the preview totals, "since the last capture or input switch"): not during a
  rewind or before the first file opens. A unit counted at arrival that then misses its file
  is taken out again (`uncount_frame()`): refused by the writer queue (`writer_commit()`,
  decided by the bytes, `unit_is_frame()`, so PAT / PMT never count; it goes to
  `write_dropped`), or an HDV picture dropped by the file gate before the first sequence
  header (from before the capture's start, or a dropped frame after a format change,
  `hdv_gate_lossy`). A DV unit of neither 10 nor 12 sequences is not in `frames`: it is a
  dropped frame (and `frames_damaged`). A DV frame with >= 90 % of its blocks missing is in
  `frames`, `frames_error` and `frames_dropped` (it is written zero-padded).
- Clip counters count at arrival, not at commit, so units held by the split
  lookahead (and by the hold-back FIFO, `marvin_holdback.h`, for a scene cut or a
  format change) are charged to the previous clip.
- A PAL / NTSC change no longer pads NTSC frames to 12 sequences: the reassembler
  sizes each frame by its own DSF bits / sequences 10-11, so a clean mixed tape has
  no error frames (`test_replay_mixed_dv` asserts zero). Units of the other kind
  (DV <-> HDV) are counted at arrival like any unit; those a file never gets (a stray, the
  new kind on a pipe) are taken out of `frames` again in `commit_unit_fi()`.
- The HDV replay (`replay_run_ts()`) hands what precedes the first video PES
  (SDT, PAT, PMT) to the write callback only, like the reassembler's PAT/PMT
  unit: on `dv_on_unit()` it would count as a picture with a PES error.
- HDV into MOV / MKV and the repaired transport stream (`marvin_fmt_hdv_repairs()`) is different: its frames are not "with error" at arrival
  (`dv_on_unit()` counts them with err 0); the file's sink counts them itself
  (`sink_hdvmux.c`: re-encoded frames, frames repeated for lost pictures, frames whose
  audio was replaced by silence; `marvin_sink_status_t.frames_error` / `frames_repeated`).
  The status adds the closed files' counts (`sinkf_error` / `sinkf_repeated`, topped up by
  the closer from the sink's `final_status`) and the open sink's (asked in the snapshot).
  `frames_dropped` there = the repeated frames. `test_hdv_repair` checks the sink's counts,
  `test_replay_hdv_mov` the status.
- DV data lost in transit is told apart by where it fell (`marvin_dvrec.c` assembles frames from
  the dv image's IR records by DIF block ID, `marvin_dvunits.c` turns them into the session's units;
  docs/reference/fpga-dv.md#isochronous-receive): a frame that loses some of its blocks or
  sequences is emitted zero-filled and is an error frame; a frame closes when a block's position
  (Dseq * 150 + index) is not after the last placed one, at a restart and at a DBC break that
  crosses a frame boundary, so two damaged neighbours stay two frames and frames are never merged
  across a loss. The first frame after a (re)start and a partial frame at the end are dropped. A
  frame that never arrived is only counted: the DBC break goes to `on_loss` with the data blocks
  and the whole frames lost, which the session adds to `frames_dropped` / `clip_frames_dropped`
  (not to `frames`). The DBC is 8 bits; `marvin_dvrec` resolves the true count from the DIF position
  before and after the break (exact up to 2.56 s of loss at 625/50, ~4.3 s at 525/60). Records lost
  on USB are reported by `marvin_dvunits_usb_loss()`. An HDV hole has no padding: `dv_on_loss()` sets
  `hdv_loss_pending` and the next picture (the one the hole fell into) gets
  `hdv_err_state_t.lost_data`, so it is damaged and taints like a lost video packet, even when the
  CC check misses it (16 packets of a PID); a stream break (>1 s) clears it.
  `tests/engine/test_marvin_dvrec.c` and `test_marvin_dvunits.c` have the cases, `test_replay_dv_loss`
  and `test_replay_hdv_loss` the status.
- The only shipped views of these counters are the status line / snapshot fields
  of `MarvinCaptureCLI` and the GUI. The unit assembler's own counters (`marvin_dvunits_stats_t`:
  `format_switches`, `hdv_pid_switches`, `usb_losses`, dropped partial frames / pictures) are
  checked by the unit tests, not in the status. Check a change with the replay tests and, for the
live behaviour, a `MarvinCaptureCLI --debug` capture.
