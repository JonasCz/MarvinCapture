Composite PAL, QR test DVD (white margin, frame number), 2026-12-20 21:03-21:05, Studio 510-USB serial
...82338660 (usb:1-8). Three 30 s captures, one after the other (different stretches of the disc), to debug
the software decoder's flicker and brightness variation against the hardware decoder. How: the skill
.claude/skills/software-decoder-debug; analysis scripts decode/tools/flicker/.

hw.avi / hw-capture.log    hardware decoder (SAA7113, acap image), 749 frames, 0 errors, 0 dropped:
  MarvinCaptureCLI -d 82338660 -i composite --decoder hardware --capture hw.avi --wait wallclock=00:00:30
sw.avi / sw-capture.log    software decoder (araw image, marvindecode, before the fix below), brightness 110 to
  match the hardware's level; 747 frames, 0 errors, 0 dropped:
  MarvinCaptureCLI -d 82338660 -i composite --decoder software --brightness 110 --capture sw.avi --wait wallclock=00:00:30
cap.u8 / cap.wav / cap.txt / raw-capture.log    raw samples (composite, one byte per sample, 13.5 MHz, line-locked):
  MarvinFpgaTool -d usb:1-8 fw-acap-capture fpga/acap/out/araw.rbf --input composite --std pal --secs 30 --out cap
  RESULT OK: 938588 records, 0 lost, 0 VDROP, 0 line flags, SAA7113 locked at start and end (1f = 91),
  PLL1 clean, samples 3..191, audio 1441672 frames with no fill.
sw-ycdec-old.y4m / sw-ycdec-new.y4m    cap.u8 through ycdec before / after the fix (ycdec cap.u8 --composite -o ...).

Static white margin (flicker.py), per field:
                       bg Y   frame std  frame-to-frame |d| median/p99  field1-field2  field-to-field |d| median
  hw.avi              232.3     0.51          0.41 / 1.64                 +0.21           0.49
  sw.avi (live, old)  229.5     0.60          0.37 / 1.97                 +3.64           3.65
  ycdec old (cap.u8)  247.4     0.55          0.37 / 2.22                 +4.00
  ycdec new (cap.u8)  246.1     0.36          0.24 / 1.10                 +2.38
  0.5-12.5 Hz power of the frame level, new against old on cap.u8: 0.37x.

Cause (rawlevels.py on cap.u8): sync tips ~19.5, blanking ~59 codes (sync ~40, ky ~2.4 Y a code).
- The blanking DC falls ~3-4 codes over the first ~100 lines of each field (63.3 -> 59.7 in one field type,
  61.9 -> 59.1 in the other) and moves with the picture. The decoder's clamp was its 0.02/line blanking
  average: ~50 lines behind, ~6 Y off in the upper half, differently per field.
- The gain came from the same fast average's sync amplitude: its noise (+-0.3 codes second to second,
  +-0.75 %) and the fields' different tips (~0.4 code) moved the white by ~2 Y frame to frame and per field.
- In the raw signal the white minus blanking itself differs by ~1 code between the field types: the ~2.4 Y
  field offset that is left is the source's.
Fix (decode/ycdecode/src/decoder.rs): gain from a sync amplitude averaged over ~4000 lines (1/n start);
the black clamp per line from the porch after the burst (107..119 after 0H; a DVD player's picture starts
at ~124), alpha 0.1, steps limited to 5 % of the sync.
A live software capture with the fixed DLL (21:22) got no signal: the DVD had stopped (the hardware decoder
said no signal too); not repeated.
