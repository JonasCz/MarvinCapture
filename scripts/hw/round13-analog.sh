#!/usr/bin/env bash
# Round 13, package E: the analog engine (docs/handoff/analog-engine.md) on real captures.
# Captures with MarvinFpgaTool fw-acap-capture --raw (every USB transfer dumped) and checks them with
# anacheck (the app's capture assembly, pin_anacap, run offline on the dump). Nothing is written to
# any EEPROM; the images are loaded through the manifest + lint gates as usual.
#
#   scripts/hw/round13-analog.sh [-d ID] STEP [SECONDS]
#
# STEP:
#   stable   acap, then araw, on a stable source (the Deluxe's aplay bars, or a DVD player):
#            pass = 0 LONG, 0 CLK, 0 sync losses, 0 SLIP, 0 packets lost, 0 audio fill, every frame
#            1920 samples (PAL), every field 312 / 313 lines, araw 281.25 pairs per sample
#   vcr      the VCR comparison (handoff-2026-12-18 section 3.3): the same tape section on acap,
#            acap_pll, araw, araw_pll (rewind between runs: the owner plays the same section);
#            prints the four side by side (LONG / lock drops / Y/C slips / samples per frame per hour)
#   stop     acap during VCR stop / play / unplug of the cable (do it by hand during the capture):
#            pass = every slot delivered (anacheck: slots = stream time x 25), 0 audio jumps, 0 audio
#            fill (no transport loss), sync losses = the number of stops, black (no-video) slots > 0
#   avsync   the Deluxe's aplay plays its own flash + beep (register 21 = 0x23: frame counter + flash
#            every 50 frames, beep during flash frames) into the 500's acap: the A/V offset of the chain
#            (pass: |offset| < 2 ms (guess: codec DAC + ADC delay ~1 ms); spread <= 2 samples)
# Environment: MARVIN_FPGA_TOOL (tool), ANACHECK (anacheck), OUT (output dir), STD (pal / ntsc),
# INPUT (composite / svideo), ACAP / ACAP_PLL / ARAW / ARAW_PLL (images).
set -u
TOOL="${MARVIN_FPGA_TOOL:-build/macos-arm64/dist/MarvinFpgaTool}"
ANACHECK="${ANACHECK:-build/macos-arm64/core/tests/anacheck}"
OUT="${OUT:-build/hw-tests-round13-analog}"
STD="${STD:-pal}"
INPUT="${INPUT:-composite}"
ACAP="${ACAP:-fpga/acap/out/acap.rbf}"
ACAP_PLL="${ACAP_PLL:-fpga/acap/out/acap_pll.rbf}"
ARAW="${ARAW:-fpga/acap/out/araw.rbf}"
ARAW_PLL="${ARAW_PLL:-fpga/acap/out/araw_pll.rbf}"
ID=(); [ "${1:-}" = "-d" ] && { ID=(-d "$2"); shift 2; }
STEP="${1:-}"
SECS="${2:-}"
mkdir -p "$OUT"
run() { "$TOOL" "${ID[@]}" "$@"; }

# capture IMAGE NAME SECS [extra args]: BASE.raw (the transfer dump) + the tool's own outputs + log
capture() {
    local img="$1" name="$2" secs="$3"; shift 3
    echo "== $name: $img, $secs s ($INPUT, $STD)"
    run fw-acap-capture "$img" --input "$INPUT" --std "$STD" --secs "$secs" \
        --out "$OUT/$name" --raw "$OUT/$name.raw" "$@" 2>&1 | tee "$OUT/$name.log"
}

check() {   # check NAME... [-- anacheck options]
    local files=() opts=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do files+=("$OUT/$1.raw"); shift; done
    [ "${1:-}" = "--" ] && { shift; opts=("$@"); }
    "$ANACHECK" --std "$STD" --minutes "${opts[@]}" "${files[@]}" | tee -a "$OUT/anacheck-$STEP.txt"
}

fail=0
case "$STEP" in
stable)
    S="${SECS:-300}"
    capture "$ACAP" acap-stable "$S"
    check acap-stable -- --eq long=0 --eq clk=0 --eq sync_losses=0 --eq packets_lost=0 --eq audio_fill=0 \
        --eq spf_bad=0 --eq spf5_bad=0 --eq fields_odd=0 --eq repeated=0 --eq damaged=0 || fail=1
    capture "$ARAW" araw-stable "$S" --coder on
    check araw-stable -- --eq slips=0 --eq clk=0 --eq raw_long=0 --eq raw_stray=0 --eq phase_changes=0 \
        --eq packets_lost=0 --eq audio_fill=0 --max pairs_per_sample=281.26 || fail=1
    ;;
vcr)
    S="${SECS:-600}"
    for pair in "acap:$ACAP" "acap_pll:$ACAP_PLL" "araw:$ARAW" "araw_pll:$ARAW_PLL"; do
        name="${pair%%:*}"; img="${pair#*:}"
        read -r -p "Rewind the tape to the marked start, press PLAY, then Enter for $name: " _
        extra=(); [ "${name#araw}" != "$name" ] && extra=(--coder on)
        capture "$img" "vcr-$name" "$S" "${extra[@]}"
    done
    check vcr-acap vcr-acap_pll vcr-araw vcr-araw_pll
    echo "Compare per hour: LONG (acap) / SLIP (araw), CLK (lock drops, _pll), sync losses, frames with"
    echo "a sample count other than 1920, fields not 312/313. Ship the clocking with fewer of each."
    ;;
stop)
    S="${SECS:-120}"
    echo "During the capture: STOP the VCR for ~5 s, PLAY again; pull the video cable for ~5 s, plug it back;"
    echo "count the interruptions and pass the count as STOPS=n (default 2)."
    capture "$ACAP" acap-stop "$S"
    check acap-stop -- --eq sync_losses="${STOPS:-2}" --eq audio_jumps=0 --eq audio_fill=0 --eq packets_lost=0 || fail=1
    grep -E "slots with no video|frame slots delivered|stream time" "$OUT/anacheck-$STEP.txt"
    ;;
avsync)
    S="${SECS:-60}"
    echo "On the Deluxe (aplay, aplay-image.md section 6 / 9 set-up): 21 = 23 (counter + flash, beep in"
    echo "flash frames), 20 = 12 (PIXOE + AC-link on; whether the internal sources need RUN: (guess) no, as in round 2). Its outputs"
    echo "go to this unit's inputs (video + audio L/R)."
    capture "$ACAP" acap-avsync "$S"
    check acap-avsync -- --avsync
    ;;
*)
    sed -n '/^#   scripts/,/^# Environment/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac
[ "$fail" -eq 0 ] && echo "PASS ($STEP)" || echo "FAIL ($STEP)"
exit "$fail"
