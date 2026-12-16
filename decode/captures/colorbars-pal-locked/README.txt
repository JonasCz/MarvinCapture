Colour bars, PAL VHS, S-Video, line-locked (HPLL closed), 2026-12-16, 700-USB, MarvinRawCapture
-i svideo --gain -3 -t 180 (AGC off, fixed -3 dB). Y = ODD byte. No FPGA video drops; the audio
FIFO overflowed once (see the summary).

sv-pal-bars-gain-3db.*   180 s. Stopped tape until ~55 s, then a worn tape: colour bars (with
                         QR frames) from ~55 s, white / blank ~100-140 s, then a good tape with
                         colour bars from ~145 s.

What it showed (decode/ycdecode): on the worn tape the burst phase is steady in raw sample time
(+-90 deg PAL swing, a slow drift and some tens of degrees of wander over a few lines) but random
in the TBC'd grid, so chroma is demodulated in raw time with the phase taken from every burst and
ramped across the line from the next burst, and only the baseband U/V is time-base corrected.
