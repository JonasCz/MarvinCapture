Bad PAL tape, S-Video, line-locked (HPLL closed), 2026-12-16, 700-USB, MarvinRawCapture.
Capture started first, playback pressed a few seconds later. 60 s each, 8 bits, 27 MS/s, Y/C
interleaved, audio with time stamps. No FPGA drops, no sequence gaps.

sv-pal-badtape-locked-agc.*        SAA7113 AGC on. Y = EVEN byte (the .txt's original guess said
                                   odd; corrected). Sync tips driven to 0 (3.6 % of Y at 0),
                                   white up to ~230.
sv-pal-badtape-locked-gain-3db.*   AGC off, fixed -3 dB. Y = EVEN byte. Clean: nothing at 0 or
                                   255; sync tips 12-15, peaks up to ~221 (p99.9 ~180).

Per capture: .u8 video, .wav audio, .txt details, .stamps.csv (wav_frame -> LLC/2 pair),
.clock.csv (once a second: host time, audio, last stamp, SAA7113 status 0x1f).

Decoder status (0x1f, once a second): unlocked (c0) until play, then locked (81 / 91) with one
poll each showing INTL dropped (01 / 11) and, in the -3 dB run, one unlocked poll (d0) right
after play. The 1 s polling misses short dropouts; the samples themselves show them.
Audio/video: exactly 281.25 pairs per audio frame in both (step deviation <= 0.8 pairs), so the
codec's PLL kept up with every LLC change at 1 s resolution of the fit and 2.6 ms per stamp.
