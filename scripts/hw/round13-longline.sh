#!/usr/bin/env bash
# Hardware round 13: the root cause of the residual LONG lines (handoff-2026-12-18 section 3.2,
# acap-image.md section 14). A/B series on the 500 with a stable source, counting LONG lines and
# acap_diag detections per hour. Owner: "we don't want extra bytes": pass = 0 LONG lines and 0
# detections in the final configuration.
#
# Usage: round13-longline.sh [--dry-run] [--minutes M] [--only STEP] OUTDIR
#   --minutes M   minutes per run (default 10; each step runs REPEAT times, default 3 = 30 min)
#   --only STEP   one step (A0, A1, ..., see below)
# Env: TOOL (MarvinFpgaTool, default build/release/MarvinFpgaTool), IMG (fpga/acap/out), REPEAT (3),
#      INPUT (composite), DRIVE_IMG (the drive-variant images of package A, default $IMG; images not in
#      the manifest are loaded with --dev-image: their .lint must pass).
#
# Before: the 500 with our firmware (`MarvinFpgaTool fw-load --full --yes`), the source on its
# composite input playing a STABLE signal (the Deluxe's vendor MarvinPlayoutAnalog --bars, or aplay
# bars; then the round-6 real clip with --loop), nothing else loading the Mac (OrbStack idle: round 12
# had a USB hiccup under load). Keep the cables and the source unchanged for the whole series.
#
# Steps (each: REPEAT runs of M minutes with fw-acap-capture, the codec running unless noted):
#   A0  acap_diag, 48 MHz, baseline (no I2C while streaming)        the reference rate
#   A1  acap_diag30 (IFCLK 30 MHz)                                  48 MHz IFCLK as the cause?
#   A2  acap_diag --video-off (stubs only: FD / SLWR nearly idle)   FD bus as the cause?
#   A3  acap_diag --diag-inject 0 (all FD bits toggle every idle cycle: FD as the strongest aggressor)
#   A4  acap_diag --diag-inject 2 (only FD0, pad 7: nearest LLC / IFCLK)
#   A5  acap_diag --diag-inject 3 (only FD7, pad 144: farthest)
#   A6  acap_diag --aclink-off (SYNC / SDATA_OUT held low: no AC-link edges)
#   A7  acap_diag --codec-hold (codec in reset: BIT_CLK stopped, no codec activity at all)
#   A8  acap_diag --i2c-speed 100 --i2c-load 25 (I2C traffic ~50 % of the time at 100 kHz)
#   A9  acap_diag --i2c-speed 400 --i2c-load 25 (the same at 400 kHz: faster SDA / SCL edges)
#   A10 acap_diag --i2c-speed 400 (no I2C while streaming: compare with A0 = the firmware's default speed)
#   B0  acap (shipped, 48 MHz)                       B1 acap_pll (PLL1)
#   B2  acap_fdslow (FD / strobes 24 mA slow, package A)   B3 acap_fd16 (FD / strobes 16 mA)
#   B4  acap_sda24 (SDA 24 mA)                       (B: LONG lines only, the images have no diagnostics)
# Reading the result (acap-image.md section 14.6): A0's "L +1 with a + detection" = stray LLC edges at
# the FPGA; "+-1 without a detection" = lines the SAA7113 made longer. A step that drops the rate to 0
# names the aggressor (A2: FD bus, A6 / A7: codec, A8-A10: I2C, A1: 48 MHz IFCLK); A3-A5 should raise
# it if the FD bus couples, and tell near from far pads. The "windows" line compares SLWR / FD activity
# at the detections with random controls in the same runs.
set -u
dry=0; minutes=10; only=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) dry=1; shift ;;
    --minutes) minutes="$2"; shift 2 ;;
    --only) only="$2"; shift 2 ;;
    -*) echo "unknown option $1" >&2; exit 2 ;;
    *) break ;;
  esac
done
out="${1:-}"
[ -n "$out" ] || { echo "usage: $0 [--dry-run] [--minutes M] [--only STEP] OUTDIR" >&2; exit 2; }
here="$(cd "$(dirname "$0")/../.." && pwd)"
TOOL="${TOOL:-$here/build/release/MarvinFpgaTool}"
IMG="${IMG:-$here/fpga/acap/out}"
DRIVE_IMG="${DRIVE_IMG:-$IMG}"
REPEAT="${REPEAT:-3}"
INPUT="${INPUT:-composite}"
secs=$((minutes * 60))
mkdir -p "$out"
summary="$out/summary.txt"

run() { if [ "$dry" = 1 ]; then printf 'DRY-RUN:'; printf ' %q' "$@"; echo; else "$@"; fi; }

# step NAME IMAGE [options...]: REPEAT captures, each log in OUTDIR/NAME-k.txt
step() {
  name="$1"; img="$2"; shift 2
  [ -n "$only" ] && [ "$only" != "$name" ] && return 0
  if [ "$dry" = 0 ] && [ ! -f "$img" ]; then
    echo "$name: SKIP (no $img)" | tee -a "$summary"; return 0
  fi
  dev=""
  case "$(basename "$img")" in acap.rbf|acap30.rbf|acap_pll.rbf) ;; *) dev="--dev-image" ;; esac
  for k in $(seq 1 "$REPEAT"); do
    log="$out/$name-$k.txt"
    echo "== $name run $k: $(basename "$img") $* ($minutes min)"
    if [ "$dry" = 1 ]; then
      run "$TOOL" fw-acap-capture "$img" $dev --input "$INPUT" --secs "$secs" "$@"
    else
      "$TOOL" fw-acap-capture "$img" $dev --input "$INPUT" --secs "$secs" --diag-trace "$out/$name-$k.trace" "$@" \
        > "$log" 2>&1 || true
      # images without the diagnostics refuse --diag-trace: run again without it
      if grep -q "need the acap_diag image" "$log"; then
        "$TOOL" fw-acap-capture "$img" $dev --input "$INPUT" --secs "$secs" "$@" > "$log" 2>&1 || true
      fi
      longs=$(sed -n 's/.*LONG \([0-9]*\) (\([0-9]*\) used truncated).*/\1/p' "$log" | tail -1)
      dets=$(sed -n 's/.*detections: + \([0-9]*\), - \([0-9]*\) .*/\1 \2/p' "$log" | tail -1)
      lpd=$(sed -n 's/.*+1 [0-9]* (with a + detection \([0-9]*\)).*without a detection \([0-9]*\),.*/\1 \2/p' "$log" | tail -1)
      res=$(sed -n 's/^RESULT: //p' "$log" | tail -1)
      printf '%-4s run %s  %-18s LONG %-5s det(+ -) %-9s L+1det/noDet %-9s %s\n' "$name" "$k" \
        "$(basename "$img")" "${longs:-?}" "${dets:-- -}" "${lpd:-- -}" "${res:-?}" | tee -a "$summary"
    fi
  done
}

D="$IMG/acap_diag.rbf"
echo "round 13 LONG-line series, $minutes min x $REPEAT per step, $(date)" | tee -a "$summary"
step A0 "$D"
step A1 "$IMG/acap_diag30.rbf"
step A2 "$D" --video-off
step A3 "$D" --diag-inject 0
step A4 "$D" --diag-inject 2
step A5 "$D" --diag-inject 3
step A6 "$D" --aclink-off
step A7 "$D" --codec-hold
step A8 "$D" --i2c-speed 100 --i2c-load 25
step A9 "$D" --i2c-speed 400 --i2c-load 25
step A10 "$D" --i2c-speed 400
step B0 "$IMG/acap.rbf"
step B1 "$IMG/acap_pll.rbf"
step B2 "$DRIVE_IMG/acap_fdslow.rbf"
step B3 "$DRIVE_IMG/acap_fd16.rbf"
step B4 "$DRIVE_IMG/acap_sda24.rbf"
echo "Pass: 0 LONG lines and 0 detections in every run of the chosen configuration; rates per hour =" \
     "count x 60 / ($minutes x $REPEAT). A0 sets the reference (round 12: ~80 LONG lines per hour)." | tee -a "$summary"
