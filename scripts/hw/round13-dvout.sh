#!/bin/sh
# Hardware round 13, phase 3: DV/HDV playout + virtual deck with the dvout image (design 5).
# Plan and pass criteria: docs/handoff/phase3-dv-playout.md (section 14). Nothing here has run yet.
#
# PRECONDITION: an independent (Fable) review of the dvout image and its host path has passed
# (phase3-dv-playout.md section 7 checklist: PCI target IT_SRC, FD never driven, the drain, the descriptors).
# The lead regenerates the image manifest (dvout entry: design 5, 30 MHz, PRST# released) and rebuilds the
# tools; until then --dev-image loads fpga/dvout/out/dvout.rbf (its .lint must pass).
#
# Set-up: the 500 (0213, our fw 0.4) transmits with dvout; the MovieBox Deluxe (0206, our fw) captures with
# the dv image (fw-dv-capture, hardware-proven in round 8); one FireWire cable between them. Reference: the
# Deluxe's vendor virtual deck (MarvinPlayoutDV on the vendor firmware) captured by the 500 with dv, as in
# round 8. Run each step only if the previous one passed; stop at the first surprise.
#
# usage: scripts/hw/round13-dvout.sh STEP   (run on the Mac; T, D500, DLX, FILES below)
set -u
T=${T:-build/hw13/MarvinFpgaTool}
D500=${D500:-usb:0-1}            # the 500
DLX=${DLX:-usb:1-1.3}            # the Deluxe
PAL=${PAL:-tests/data/pal60.dv}  # 60 s PAL DV (round 8's pal60.dv)
NTSC=${NTSC:-tests/data/dv-ntsc-32k.dv}
HDV=${HDV:-tests/data/hdv-20s.m2t}
OUT=${OUT:-build/hw-tests-2026-12-19-r13}
IMG="--image fpga/dvout/out/dvout.rbf --dev-image"
mkdir -p "$OUT"
step=${1:-help}

case $step in
1)  # Load and identity (the 500). PASS: 00-03 = 4d 05 01 01, 20-23 = 44 4f 01 00, 60 = 00, 9d = 00,
    #   40-42 = 00 40 3f (layer off, GNT# high), 3b = 00; SLRD / SLOE low (60 b0 = 0).
    $T -d $D500 fw-power cycle
    $T -d $D500 fw-fpga-load fpga/dvout/out/dvout.rbf --design 5 --dev-image
    $T -d $D500 fw-i2c-rd f0 4 00; $T -d $D500 fw-i2c-rd f0 4 20; $T -d $D500 fw-i2c-rd f0 1 60
    $T -d $D500 fw-i2c-rd f0 3 40; $T -d $D500 fw-i2c-rd f0 1 3b; $T -d $D500 fw-i2c-rd f0 3 9d
    ;;
2)  # PCI + link regression over the drain (no streaming): link up, the Deluxe (dv image) reads our ROM.
    # PASS: link_init ok, 2 nodes, GUID published, drain pop count continuous (0 gaps), 0 entry failures,
    #   ROM 38/38 both ways, AV/C UNIT INFO answered by our virtual deck (not a timeout), response latency
    #   printed < 100 ms.
    $T -d $D500 fw-dv-out "$PAL" $IMG --secs 20 > "$OUT/02-500.txt" 2>&1 &
    sleep 5
    $T -d $DLX fw-power cycle; $T -d $DLX fw-fpga-load fpga/dv/out/dv.rbf
    $T -d $DLX fw-1394 rom other > "$OUT/02-dlx-rom.txt" 2>&1
    $T -d $DLX fw-1394 avc other 01 ff 30 ff ff ff ff ff > "$OUT/02-dlx-avc.txt" 2>&1
    wait
    ;;
3)  # IT alone, local broadcast connection, nobody capturing: the context runs, writebacks come.
    # PASS: first data writeback timeStamp == S (cycleMatch honoured: question 2), 71 (bad writebacks) = 0,
    #   7e (odd fetches) = 0, 64 b7 (overrun) = 0, 65: asg - free <= 4 (fetch depth: question 4), underruns 0
    #   while the file plays, framing errors 0, RESULT OK.
    $T -d $D500 fw-dv-out "$PAL" $IMG --channel 63 --play --secs 10 > "$OUT/03-it-alone.txt" 2>&1
    ;;
4)  # DV PAL playout captured by the Deluxe (dv image), script mode on channel 63.
    # PASS: the capture's frames byte-identical to the file's frames (per-frame MD5, as round 8), 0 DBC
    #   breaks, 0 underruns on the 500, ~25.0 frames/s.
    $T -d $D500 fw-dv-out "$PAL" $IMG --channel 63 --play --secs 40 > "$OUT/04-500.txt" 2>&1 &
    sleep 3
    $T -d $DLX fw-dv-capture --channel 63 --secs 30 --out "$OUT/04-cap" > "$OUT/04-dlx.txt" 2>&1
    wait
    ;;
5)  # NTSC, same as 4. PASS: 150/150 frames identical, 29.97 frames/s.
    $T -d $D500 fw-dv-out "$NTSC" $IMG --channel 63 --play --secs 12 > "$OUT/05-500.txt" 2>&1 &
    sleep 3
    $T -d $DLX fw-dv-capture --channel 63 --secs 8 --out "$OUT/05-cap" > "$OUT/05-dlx.txt" 2>&1
    wait
    ;;
6)  # Virtual deck: the 500 serves, the Deluxe finds it (oMPR), connects oPCR[0] (p2p) and drives it with
    # AV/C PLAY / STOP (fw-dv-capture --play). PASS: oPCR connected, PLAY / STOP ACCEPTED, AV/C latency
    #   < 100 ms (printed by fw-dv-out), the frames identical from the tape position, the stream stops on STOP.
    $T -d $D500 fw-dv-out "$PAL" $IMG --secs 60 > "$OUT/06-500.txt" 2>&1 &
    sleep 5
    $T -d $DLX fw-dv-capture --play --secs 20 --out "$OUT/06-cap" > "$OUT/06-dlx.txt" 2>&1
    wait
    ;;
7)  # Forced underruns: the OUT writer pauses 5 / 20 ms once a second.
    # PASS: underruns counted (6c) ~ pause / 125 us each time, debt repaid (70 back to 0 within ~1 s for PAL),
    #   skipped (6e) = underruns, the capture shows NO lost or damaged frame (empty packets only delay data),
    #   DBC continuous (no break), framing 0.
    for ms in 5 20; do
        $T -d $D500 fw-dv-out "$PAL" $IMG --channel 63 --play --secs 20 --stall-ms $ms > "$OUT/07-500-$ms.txt" 2>&1 &
        sleep 3
        $T -d $DLX fw-dv-capture --channel 63 --secs 15 --out "$OUT/07-cap-$ms" > "$OUT/07-dlx-$ms.txt" 2>&1
        wait
    done
    # the same with zero-length underrun packets and without debt repay (question 6)
    $T -d $D500 fw-dv-out "$PAL" $IMG --channel 63 --play --secs 20 --stall-ms 20 --zero-len --no-debt > "$OUT/07-500-zl.txt" 2>&1 &
    sleep 3
    $T -d $DLX fw-dv-capture --channel 63 --secs 15 --out "$OUT/07-cap-zl" > "$OUT/07-dlx-zl.txt" 2>&1
    wait
    ;;
8)  # Bus reset mid-stream: the Deluxe resets the bus (fw-1394 reset) while capturing.
    # PASS: the 500's stream recovers (or the deck stops and restarts per the plug rules), no layer fault,
    #   no IT context dead, the capture resumes.
    $T -d $D500 fw-dv-out "$PAL" $IMG --secs 40 > "$OUT/08-500.txt" 2>&1 &
    sleep 5
    $T -d $DLX fw-dv-capture --play --secs 25 --out "$OUT/08-cap" > "$OUT/08-dlx.txt" 2>&1 &
    sleep 10; $T -d $DLX fw-1394 reset
    wait
    ;;
9)  # HDV (if a file exists). PASS: TS packets with sync 0x47, continuity counters continuous, the decoded
    #   pictures equal the file's (as the vendor-path test of 2026-11-20).
    $T -d $D500 fw-dv-out "$HDV" $IMG --channel 63 --play --secs 25 > "$OUT/09-500.txt" 2>&1 &
    sleep 3
    $T -d $DLX fw-dv-capture --channel 63 --secs 20 --out "$OUT/09-cap" > "$OUT/09-dlx.txt" 2>&1
    wait
    ;;
10) # Reference (only to compare numbers): the Deluxe's vendor virtual deck captured by the 500 with dv,
    # exactly round 8's step 5 (playout.md, phase2-dv-capture.md 13.1).
    echo "on the Deluxe (vendor firmware): MarvinPlayoutDV -d $DLX $PAL ; on the 500: fw-dv-capture --play"
    ;;
11) # Later, with the owner: a DV camcorder in VTR / DV-in mode as the receiver (record from our stream),
    # and a camcorder or a PC (dvgrab / Windows MSDV) as the controller of the virtual deck.
    echo "manual: camcorder DV-in: fw-dv-out FILE --channel 63 --play; controller: fw-dv-out FILE (serve)"
    ;;
*)  sed -n '2,20p' "$0"; echo "steps 1-11"; exit 1 ;;
esac
