A VCR's still picture recorded onto another VHS tape, played on a Sony SLV-E730 (510-USB, composite, PAL),
2027-01-02. The hardware decoder's picture stood still, the software decoder's slid and jumped.

  MarvinCaptureCLI -d <serial> -i composite --decoder software --write-raw-samples cap1 --brightness 110 --capture sw1.avi --wait captured=5
  MarvinCaptureCLI -d <serial> -i composite --decoder hardware --capture hw1.avi --wait captured=5

cap1.pal.cvbs.u8 (5.9 s, 1 run), sw1.avi (the decoder before the fix), hw1.avi.

What the raw samples show: every field has 314 lines (628 a frame; the standard: 312 / 313), very steadily.
The vertical sync is one block of 2.9 lines at sync level without serrations, put in by the VCR: in one
field from the start of a line, in the other 0.86 lines into one. Noise and the tape's own half-line pulses follow it.

Result, cap1 decoded offline (vertical position of 134 frames against the median):
  before: about 100 moves in each field, up to 14 field lines; 125 vertical syncs not believed
  after:  0 moves; 2 not believed (at the start); no torn top rows (hw1.avi: 4 of 114 frames)
Cause and fix: decode/ycdecode/README.md "Field and frame timing".
