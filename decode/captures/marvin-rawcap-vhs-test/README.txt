MarvinRawCapture test, 2026-12-15: 3rd-generation VHS copy on S-Video, Pinnacle 700-USB, rawcap FPGA design

vhs.u8        raw capture, 30 s: SAA7113 ADC bypass (VIPB=1), 27 MS/s u8, Y and C interleaved
              (Y = odd byte), line-locked: 1728 bytes per line (864 per channel). SAA7113 AGC on.
vhs.wav       audio, 48 kHz stereo s16 (nothing connected)
vhs.txt       capture details written by MarvinRawCapture
vhs_y.u8      luma only: odd bytes of vhs.u8 from 1.5 s (tape start), 13.5 MS/s u8

vhs_y.tbc(.json/.log)      cvbs-decode --pal -f 13.5 (default per-field auto sync: flickers)
vhs_y_fix.tbc(.json/.log)  cvbs-decode with fixed levels: python ../../tools/cvbs_fixed.py 60 0 --pal -f 13.5 --no_auto_sync
marvin-rawcap-vhs-luma.mp4               tbc-video-export --luma-only --h264 of vhs_y.tbc
marvin-rawcap-vhs-luma-fixedlevels.mp4   the same of vhs_y_fix.tbc

decode/tools/cvbs_fixed.py (removed 2026-12-20, in git history): cvbs-decode launcher with fixed black level / gain (run with the vhs-decode venv's python).
60 / 0 are this capture's blanking / sync-tip codes in vhs_y.u8.

Earlier captures, DVD player with the QR-code test disc (not the VHS), same day, SAA7113 AGC on:
dvd-sv1.u8 (.wav/.txt)   S-Video, 10 s, 8 bits, 27 MS/s Y/C interleaved, Y = odd byte
dvd-sv1_y.u8             its luma: 13.5 MS/s u8, 864 samples per line
dvd-sv6.u8 (.wav/.txt)   S-Video, 2 s, 6 bits rounded (--bits 6 --round), stored shifted to 8 bits (v << 2)
dvd-sv6_y.u8             its luma

2026-12-16: clock / audio-sync captures (MarvinRawCapture with --free-run and audio time stamps),
SAA7113 AGC on, 8 bits, both bytes of each pair, 27 MS/s:
comp-freerun.*      composite PAL, 60 s, --free-run (SAA7113 0x08 HPLL = 1, LLC from the decoder's crystal)
comp-locked.*       composite PAL, 60 s, line-locked (as before)
sv-tape-freerun.*   S-Video, the VHS tape, 45 s, --free-run; play pressed after the start
                    (audio starts ~12 s in). Y = odd byte.
Per capture: .u8 video, .wav audio, .txt details,
  .stamps.csv  wav_frame, video_pair: every audio packet (125 frames), the LLC/2 pair counter at
               that WAV frame (video byte = pair x 2). Maps audio onto video exactly.
  .clock.csv   once a second: host time, USB bytes, audio frames, last stamp and its host arrival
               time, SAA7113 status (0x1f): both clocks against the host clock.
Composite: both bytes of each pair are identical (the ADC runs at LLC/2), so the 13.5 MS/s
signal is every other byte (either phase).
Result: exactly 281.25 pairs per audio frame (+-0.0000 ppm) in all three, locked and free-running:
the codec's clock is derived from LLC. LLC vs host clock: free-run +47 ppm, locked to the composite
source -7 ppm (rough, USB arrival times).
sv-ntsc-tape-freerun.*  S-Video, an NTSC tape (already playing), 45 s, --std ntsc --free-run
                    (SAA7113 0x08 = 6c). Nominal 858 samples per line per channel (1716 bytes);
                    with the PLL open the lines drift through that grid. Y = odd byte.
                    Also exactly 281.25 pairs per audio frame.
sv-ntsc-tape-freerun-gain-3db.*  NTSC tape, S-Video, 45 s, --free-run, AGC off, fixed -3 dB (the
                    minimum). Y = odd byte. 5.75 % of Y samples sit at 0: with the PLL open the
                    clamp (back porch pulse) is mistimed, the DC level wanders and sync tips clip.
                    No fixed gain avoids that in free-run.
sv-ntsc-tape-locked-gain-3db.*   the same, line-locked. Y = EVEN byte in this one (the pair phase
                    is set at stream start). Clean: no Y sample at 0 or 255; sync tips ~14-17,
                    peaks ~208.

Known issues (docs/reference/fpga-acap.md#free-run-and-the-clamp):
- Y/C order is set at each stream start (Y odd in some files, even in others; see each .txt).
  To be fixed so files always have the same order.
- Free-run clamp: the SAA7113's clamp pulse comes from its own PLL, so with HPLL open the DC level
  wanders and sync tips clip. The FPGA cannot time the clamp; ideas are in docs/reference/fpga-acap.md#raw-saa7113-samples.
