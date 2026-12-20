#!/usr/bin/env bash
# Hardware round 13: the root cause of the residual LONG lines (handoff-2026-12-18 section 3.2,
# acap-image.md section 14). A/B series on the 500 with a stable source, counting LONG lines and
# acap_diag detections per hour. Owner: "we don't want extra bytes": pass = 0 LONG lines and 0
# detections in the final configuration.
#
# Usage: round13-longline.sh [--dry-run] [--conf FILE] [--out DIR] [--minutes M] [--only STEP]
#   --minutes M   minutes per run (default 10; each step runs REPEAT times, default 3 = 30 min)
#   --only STEP   one step (A0, A1, ..., see below)
# Boxes (scripts/hw/round13-lib.sh): CAPTURE="500:composite 510:svideo ..." records on every capture box
#   at once (common start; per-box logs in OUT/MODEL-SERIAL/), PLAYOUT=deluxe|700|none; with
#   PLAYOUT set the script starts aplay's bars + tone on it (S-Video and composite at once), with
#   PLAYOUT=none the source is yours (keep it running for the whole series). The USB bus check of the
#   library applies (two acap on one bus: refused).
# Env: IMG (fpga/acap/out), REPEAT (3), DRIVE_IMG (the drive-variant images of package A, default $IMG;
#      images not in the manifest are loaded with --dev-image: their .lint must pass), TOOL / CLI /
#      ANACHECK as in the library.
#      R13_DUMP (default 0 here): 1 = the transfer dumps too (--raw, ~1.3 GB a minute per box, for anacheck).
#      R13_AVI (default 0 here): 1 = the capture outputs too (--out: BASE.avi + BASE.wav, ~1.25 GB a minute
#      per box: a 10-min run ~12.5 GB). The steps read only the tool's log (summary: video lines, LONG,
#      detections, RESULT), so neither is needed. The disk check counts whatever is switched on: for one
#      step (REPEAT runs) at the start and for the next run before each run.
#
# Before: the capture boxes plugged into different USB controllers (the library loads our firmware),
# the source on their inputs playing a STABLE signal (the Deluxe's vendor MarvinPlayoutAnalog --bars, or aplay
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
#   A10 acap_diag, no I2C while streaming, run at 100 kHz (A10-100) and at 400 kHz (A10-400): the speed
#       alone (compare A10-100 with A10-400); --only A10 runs both
# The --i2c-speed steps set every capture box back to its default speed after each run (400 kHz,
# the Deluxe too since fw 0.7; DELUXE_I2C_KHZ=100 is the fallback; Deluxe runs are framed by deluxe-ee-guard.sh dumps).
#   B0  acap (shipped, 48 MHz)                       B1 acap_pll (PLL1)
#   B2  acap_fdslow (FD / strobes 24 mA slow, package A)   B3 acap_fd16 (FD / strobes 16 mA)
#   B4  acap_sda24 (SDA 24 mA)                       (B: LONG lines only, the images have no diagnostics)
# Reading the result (acap-image.md section 14.6): A0's "L +1 with a + detection" = stray LLC edges at
# the FPGA; "+-1 without a detection" = lines the SAA7113 made longer. A step that drops the rate to 0
# names the aggressor (A2: FD bus, A6 / A7: codec, A8-A10: I2C, A1: 48 MHz IFCLK); A3-A5 should raise
# it if the FD bus couples, and tell near from far pads. The "windows" line compares SLWR / FD activity
# at the detections with random controls in the same runs.
set -u
. "$(dirname "$0")/round13-lib.sh"
r13_init "$@"
set -- ${R13_ARGS[@]+"${R13_ARGS[@]}"}
minutes=10; only=""
while [ $# -gt 0 ]; do
  case "$1" in
    --minutes) minutes="$2"; shift 2 ;;
    --only) only="$2"; shift 2 ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
DRIVE_IMG="${DRIVE_IMG:-$IMG}"
REPEAT="${REPEAT:-3}"
R13_DUMP="${R13_DUMP:-0}"   # the counts come from the tool's own summary: no transfer dumps by default
R13_AVI="${R13_AVI:-0}"     # nor the AVI / WAV (round 13: a 12.5 GB AVI per 10-min run filled the Linux disk)
secs=$((minutes * 60))
r13_roles
r13_show
r13_check_buses acap
r13_check_disk acap $((secs * REPEAT))
[ -n "$P_ID" ] && r13_playout_setup bars

# step NAME IMAGE [options...]: REPEAT runs on every capture box at once; a line per box and run
step() {
  name="$1"; img="$2"; shift 2
  [ -n "$only" ] && [ "$only" != "$name" ] && [ "$only" != "${name%%-*}" ] && return 0
  trace=(); case "$(basename "$img")" in acap_diag*) trace=(--diag-trace "{BASE}.trace") ;; esac
  novideo=""; case " $* " in *" --video-off "*) novideo=novideo ;; esac   # stubs only: no video lines
  for k in $(seq 1 "$REPEAT"); do
    # before every run too: the outputs of the runs before stay on the disk
    [ "$DRY_RUN" = 1 ] || r13_check_disk acap "$secs"
    r13_capture_all "$name-$k" "$secs" "$img" ${trace[@]+"${trace[@]}"} "$@" || { failed=$((failed + 1)); return 0; }
    [ "$DRY_RUN" = 1 ] && continue
    [ "$R13_SKIPPED" = 1 ] && return 0
    for ((i = 0; i < NCAP; i++)); do
      log="${CAP_DIR[$i]}/$name-$k.log"
      # no summary, or no video lines (but --video-off): the run's "0 LONG" means nothing
      why=""; v="$(r13_video_lines "$log")"
      if [ -z "$v" ]; then why="no capture summary"
      elif [ -z "$novideo" ] && [ "$v" -eq 0 ]; then why="no lines with video"; fi
      if [ -n "$why" ]; then
        failed=$((failed + 1))
        r13_summary "$(printf '%-4s run %s %-22s %-9s %-18s FAILED RUN (%s: %s)' "$name" "$k" "${CAP_KEY[$i]}" \
          "${CAP_INPUT[$i]}" "$(basename "$img")" "$why" "$log")"
        continue
      fi
      longs=$(sed -n 's/.*LONG \([0-9]*\) (\([0-9]*\) used truncated).*/\1/p' "$log" | tail -1)
      dets=$(sed -n 's/.*detections: + \([0-9]*\), - \([0-9]*\) .*/\1 \2/p' "$log" | tail -1)
      lpd=$(sed -n 's/.*+1 [0-9]* (with a + detection \([0-9]*\)).*without a detection \([0-9]*\),.*/\1 \2/p' "$log" | tail -1)
      res=$(sed -n 's/^RESULT: //p' "$log" | tail -1)
      r13_summary "$(printf '%-4s run %s %-22s %-9s %-18s video %-8s LONG %-5s det(+ -) %-9s L+1det/noDet %-9s %s' "$name" "$k" \
        "${CAP_KEY[$i]}" "${CAP_INPUT[$i]}" "$(basename "$img")" "$v" "${longs:-?}" "${dets:-- -}" "${lpd:-- -}" "${res:-?}")"
    done
  done
}

D="$IMG/acap_diag.rbf"
failed=0
r13_summary "round 13 LONG-line series, $minutes min x $REPEAT per step, $NCAP box(es), $(date)"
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
step A10-100 "$D" --i2c-speed 100
step A10-400 "$D" --i2c-speed 400
step B0 "$IMG/acap.rbf"
step B1 "$IMG/acap_pll.rbf"
step B2 "$DRIVE_IMG/acap_fdslow.rbf"
step B3 "$DRIVE_IMG/acap_fd16.rbf"
step B4 "$DRIVE_IMG/acap_sda24.rbf"
[ "$DRY_RUN" = 1 ] || [ "$failed" -eq 0 ] || r13_summary "FAIL: $failed failed run(s) (no capture summary, or no lines with video): see above"
r13_summary "Pass: 0 LONG lines and 0 detections in every run of the chosen configuration, on every box, each
run with video lines > 0 (A2 --video-off: stubs only); rates
per hour = count x 60 / ($minutes x $REPEAT). A0 sets the reference (round 12: ~80 LONG lines per hour).
Compare the boxes too: a rate that differs between models (500 / 510 / 700) or inputs points at the board."
[ "$failed" -eq 0 ] || exit 1
