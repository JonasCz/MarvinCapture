Composite PAL, raw ADC samples (araw image), 60 s, 2026-12-20, Studio 510-USB serial ...82338660 (usb:1-8).

  MarvinFpgaTool -d usb:1-8 fw-acap-capture fpga/acap/out/araw.rbf --input composite --std pal --secs 60 --out cap

cap.u8       raw samples (rawcap format), composite decimated: one byte per sample, 13.5 MHz, line-locked
cap.wav      line-in audio, 48 kHz stereo
cap.txt      the tool's capture description
capture.log  the tool's full output and summary

hw.avi           the same input through the hardware decoder (SAA7113, acap image), 60 s, taken right after
hw-capture.log   (20:29-20:30, not the same stretch as cap.u8):
  MarvinCaptureCLI -d 82338660 -i composite --decoder hardware --capture hw.avi --wait wallclock=00:01:00
  1520 frames, 63 with errors, 1 dropped (too few good lines), 502 without vertical sync (~0:02-0:20:
  no signal / snow, unlocked 3 times), locked from ~0:20 on.

cap.u8: fixed gain -3 dB (default). RESULT OK: 1901627 records, 0 lost, 0 VDROP, 0 line flags, SAA7113 locked at
start and end (1f = 91 / 93, 50 Hz), PLL1 clean, samples 0..203, audio 2920899 frames with no fill.

sw.avi / sw-capture.log  30 s through the software decoder (araw), 20:33, before the fix: 677 of 750 frames "no
  sync", picture steady but at a random vertical offset:
  MarvinCaptureCLI --debug -d 82338660 -i composite --decoder software --capture sw.avi --wait wallclock=00:00:30
cap2.u8 / .wav / .txt / capture2.log  20 s raw samples of the same deck (20:35), the stretch that shows it.

Why the software decoder had no vertical sync (2026-12-20): the tape has a non-standard vertical sync (on
the tape itself: vhs-decode needs --fallback_vsync for its RF). No equalizing pulses before it; the broad pulses are one solid block at sync level, ~5460 samples (6.3
lines) without serrations, starting a third of a line into the field's first line; then two equalizing pulses
(~30 samples, half a line apart) and the hsyncs. The decoder looked only for serrated broad pulses (low over a
half line, high in its last 4.7 us) and never saw one, so the field counter coasted at 312/313 lines from where
it started: steady (the line lock is good, ~300/312 lines hit) but at an arbitrary vertical offset, and every
field flagged unlocked. The SAA7113 locks because its vertical detector integrates the long low stretch.
Fix (decode/ycdecode/src/decoder.rs): a half line low throughout also counts as broad; `vsync_pulses` takes a
2-9 line block when there are no broad pulses, the field from the equalizing pulses after it against the
hsync (without them from where on its line the block starts), line 0 the last line start before the block (on
the hsync's grid): vhs-decode's fallback vsync anchor, and where the SAA7113 puts it (the head switch band
starts at row ~564 in both). vhs-decode's --relaxed_line0 (line 0 where the last field predicts it) is the
field flywheel ycdecode always has. cap2.u8: 501 frames, 1 unlocked (was all). cap.u8: 461 unlocked,
all in 14-32 s, which has no sync at all; 0-14 s is the deck's blue screen with a standard sync, unchanged.
Test: tests/sync.rs unserrated_vertical_sync_block_locks_in_place.
