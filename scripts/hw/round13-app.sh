#!/usr/bin/env bash
# Round 13, package D: the app's own path (our FX2 firmware + our images, no vendor fallback) on
# hardware. docs/handoff/app-integration.md section 7 has the steps, the pass criteria and what to
# record. Run from the repo root of a build of this branch, the images built (fpga/<image>/out) and
# the manifest regenerated (python3 -I scripts/images-manifest.py --check passes).
#
#   scripts/hw/round13-app.sh [-d ID] STEP
#
# STEP:
#   open      the open path on a unit fresh from a replug (vendor firmware; the Deluxe: blank)
#   reopen    the same again with our firmware already running (nothing loaded)
#   where     deck state, timecode and camera name over the tunnel (needs a camera / deck on FireWire)
#   modes     the deck's PLAY / WIND modes (SPECIFIC INQUIRY: moves nothing)
#   capture   60 s DV (or HDV) capture with PLAY / STOP: frames, errors, dropped (needs a tape)
#   rewcap    "rewind & capture": REW, PLAY, capture until 2 min or the tape end, STOP
#   retry     a capture with --retry 2 over a tape with a known bad spot
#   hdv       60 s HDV capture (HDV camcorder / deck)
#   unplugfw  a capture during which the FireWire cable is pulled (by hand, when told)
#   analog    the analog inputs are refused with the reason (no hardware needed)
#   all       open, reopen, where, modes, capture, analog
#
# Reads and plays tape; writes files under ./round13-app/. Never writes any EEPROM (the core refuses
# it; the firmware has no such command). The deck is stopped at the end of every capture step.
#
# MovieBox Deluxe (review B1): the app sets its I2C bus to 100 kHz right after our firmware answers
# (pinnacle_bringup_i2c_khz), because its ID EEPROM shares the bus and the owner has not yet measured
# its VCC and the pull-ups. Every step checks the bring-up line "bringup: I2C ... kHz" in its log: a
# Deluxe at 400 kHz stops the script unless DELUXE_400K_OK=1 (set only after that measurement, and
# after the core's policy was changed to match).
set -u
CLI="${MARVIN_CLI:-build/macos-arm64/dist/MarvinCaptureCLI}"
OUT="${ROUND13_OUT:-round13-app}"
ID=(); [ "${1:-}" = "-d" ] && { ID=(-d "$2"); shift 2; }
STEP="${1:-all}"
mkdir -p "$OUT"
fail=0
run() {   # name, args...: runs the CLI with --debug, keeps the log, prints the exit code
  local name="$1"; shift
  echo "== $name: $CLI ${ID[*]} --debug --log $OUT/$name.log $*"
  "$CLI" "${ID[@]}" --debug --log "$OUT/$name.log" "$@"
  local rc=$?
  echo "== $name: exit $rc"
  i2c_guard "$name"
  return $rc
}
i2c_guard() {  # log: a Deluxe must run its bus at 100 kHz unless DELUXE_400K_OK=1
  local log="$OUT/$1.log"
  [ -f "$log" ] || return 0
  if grep -q "bringup: I2C 400 kHz.*Deluxe" "$log" && [ "${DELUXE_400K_OK:-0}" != 1 ]; then
    echo "   STOP: the Deluxe ran its I2C bus at 400 kHz (bringup line in $log) without DELUXE_400K_OK=1."
    echo "   Its ID EEPROM is on that bus: do not go on before the owner's VCC / pull-up measurement."
    exit 4
  fi
  grep -q "bringup: I2C 100 kHz.*Deluxe" "$log" && echo "   ok: Deluxe I2C at 100 kHz"
  return 0
}
need() {  # log, pattern, what
  if grep -q -- "$2" "$OUT/$1.log"; then echo "   ok: $3"; else echo "   FAIL: $3 (no \"$2\" in $OUT/$1.log)"; fail=1; fi
}
none() {  # log, pattern, what
  if grep -q -- "$2" "$OUT/$1.log"; then echo "   FAIL: $3 (\"$2\" in $OUT/$1.log)"; fail=1; else echo "   ok: $3"; fi
}

step_open() {
  echo "Replug the unit now (500 / 700: the vendor firmware comes back; Deluxe: it boots blank), then press Enter."
  read -r _
  "$CLI" --list-devices | tee "$OUT/devices-before.txt"
  run open -i dv --where || fail=1
  need open "bringup: our FX2 firmware .* loaded" "our firmware loaded"
  need open "bringup: dv runs" "the dv image runs (design id read back)"
  need open "bringup: I2C [14]00 kHz" "the bus speed set and read back before any I2C transfer"
  need open "dvlink: link up" "FireWire link up over the tunnel"
  none open "did not come back" "the unit came back (Deluxe)"
  none open "Device initialisation failed" "no bring-up error"
  # 500/700: no re-enumeration; the Deluxe: re-enumerated
  grep -E "no re-enumeration|re-enumerated" "$OUT/open.log" | head -2
  "$CLI" --list-devices | tee "$OUT/devices-after.txt"
  echo "   check by eye: the serial (label digits) is the same before and after"
}

step_reopen() {
  run reopen -i dv --where || fail=1
  need reopen "already runs" "our firmware found running (nothing loaded: its image id is this build's)"
  need reopen "bringup: dv runs" "the dv image loaded again"
}

step_where() {
  run where -i dv --where || fail=1
  need where "dvlink: source node" "the source found (name from its config ROM)"
  need where "connected on its oPCR" "our connection on the source's oPCR[0]"
}

step_modes() {
  run modes -i dv --list-play-modes || fail=1
  need modes "IMPLEMENTED" "SPECIFIC INQUIRY answered over the tunnel (async AV/C)"
}

capture_check() {  # log name
  none "$1" "USB stream failed" "no USB stream failure"
  none "$1" "dvlink: the DV image's PCI layer went off" "the image's layer stayed on"
  none "$1" "event records lost on USB" "no stream-2 (event) loss"
  grep -E "IR restarted|resync|frames .* dropped|with errors" "$OUT/$1.log" | tail -5
}

step_capture() {
  rm -f "$OUT/cap60.dv" "$OUT/cap60.m2t"
  run capture -i dv --play --capture "$OUT/cap60" --wait-any captured=00:01:00,nosignal=00:00:20 --stop || fail=1
  capture_check capture
  ls -l "$OUT"/cap60.* 2>/dev/null
  echo "   pass: exit 0; ~1500 PAL / ~1800 NTSC frames; 0 dropped; errors only where the tape has damage"
  echo "   (compare: the same section with MarvinFpgaTool fw-dv-capture --play, byte for byte where both are clean)"
}

step_rewcap() {
  run rewcap -i dv --rew --wait --play --capture "$OUT/rewcap" --wait-any tape-end,nosignal=00:00:30,captured=00:02:00 --stop || fail=1
  capture_check rewcap
  need rewcap "the tape is rewound" "BOT detected after REW (transport state over the tunnel)"
}

step_retry() {
  run retry -i dv --retry-attempts 2 --play --capture "$OUT/retry" --wait-any captured=00:02:00,tape-end --stop || fail=1
  capture_check retry
  grep -E "retry" "$OUT/retry.log" | tail -8
}

step_hdv() {
  run hdv -i dv --play --capture "$OUT/hdv60" --format hdv-ts --wait-any captured=00:01:00,nosignal=00:00:20 --stop || fail=1
  capture_check hdv
}

step_unplugfw() {
  echo "Start: a capture runs; pull the FireWire cable when the log shows frames (about 10 s), then plug it back."
  run unplugfw -i dv --play --capture "$OUT/unplug" --wait-any captured=00:00:40,nosignal=00:00:30 --stop
  need unplugfw "FireWire connection to the camera was interrupted\|looking for the camera again" "the bus change was seen"
  echo "   pass: the capture ended with the 'interrupted' reason, the file plays up to the cut, no crash"
}

step_analog() {
  run analog -i svideo --wait wallclock=00:00:01
  rc=$?
  [ "$rc" -ne 0 ] && echo "   ok: refused (exit $rc)" || { echo "   FAIL: analog input accepted"; fail=1; }
  need analog "not available in this version" "the reason is printed"
}

case "$STEP" in
  open) step_open ;; reopen) step_reopen ;; where) step_where ;; modes) step_modes ;;
  capture) step_capture ;; rewcap) step_rewcap ;; retry) step_retry ;; hdv) step_hdv ;;
  unplugfw) step_unplugfw ;; analog) step_analog ;;
  all) step_open; step_reopen; step_where; step_modes; step_capture; step_analog ;;
  *) sed -n 2,26p "$0"; exit 2 ;;
esac
[ "$fail" -eq 0 ] && echo "PASS ($STEP)" || echo "FAIL ($STEP)"
exit "$fail"
