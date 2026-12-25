#!/usr/bin/env bash
# Round 13, package D: the app's own path (our FX2 firmware + our images, no vendor fallback) on
# hardware. docs/handoff/open-items.md#app-integration lists what still needs checking on hardware;
# Run from the repo root of a build of this branch, the images built (fpga/<image>/out) and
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
#   analog    analog capture through the app (docs/reference/core-runtime.md#analog-in-the-app): a replayed synthetic dump
#             first (no hardware), then acap on composite and S-Video, then araw (--decoder software,
#             S-Video PAL) for 20 s each from a running source (a VCR / camera / the playout box):
#             frames, concealment counters, sync losses, no USB packet loss. ANALOG_INPUTS="composite
#             svideo" picks the inputs, ANALOG_RAW=0 skips araw (no marvindecode library)
#   guidheld  the GUID check after another writer put a FOREIGN value in PCI config 70/74 since power-up
#   usbab     A/B of the DV USB read size at the same queued time (512 B, 4 KiB = the default, 16 KiB):
#             AV/C round trips with the deck stopped, then a 60 s capture each. Needs an FX2 firmware
#             with ZEROLENIN (FX2FW_FEAT_ZEROLENIN, docs/reference/fx2-firmware.md#i2c-speed): refused without
#   all       open, reopen, where, modes, capture, analog
#
# GUID check (owner 2026-12-19): no power cycle in the normal open. After dv is loaded the core writes
# its GUID into the FW3226 / FW323 (PCI config 70/74, write-once per power-up) and reads it back; only
# on a mismatch: POWER cycle + reload + check again (500/510/700/710), or refused with "replug" (Deluxe).
# The GUID is published in the vendor driver's order (halves swapped vs IEEE): a box that ran the
# vendor driver since power-up holds our value, so `open` there is "ours", 0 power cycles.
# Every dv load logs "bringup: GUID check: want .. held .." and "bringup: GUID check <result>".
#
# Reads and plays tape; writes files under ./round13-app/. Never writes any EEPROM (the core refuses
# it; the firmware has no such command). The deck is stopped at the end of every capture step.
#
# MovieBox Deluxe (fw 0.7, docs/reference/fx2-firmware.md#i2c-speed): the app runs its I2C bus at 400 kHz like every
# box (pinnacle_bringup_i2c_khz; owner's measurement: ID EEPROM ST M24C01-W at 3.3 V, 2.7 kOhm pull-ups).
# Fallback: settings [USB] deluxe_i2c_khz=100 (the log then shows "bringup: I2C 100 kHz ..., settings
# override"). Around every CLI run on a Deluxe, all 128 ID-EEPROM bytes are dumped (MarvinFpgaTool
# ee-dump, read-only, our full firmware must run: skipped with a note before the very first open of a
# blank Deluxe) and compared with the first dump (or DELUXE_EE_REF=FILE): a difference stops the script
# at once (exit 5, deluxe-ee-guard.sh).
set -u
CLI="${MARVIN_CLI:-build/macos-arm64/dist/MarvinCaptureCLI}"
TOOL="${MARVIN_FPGA_TOOL:-build/macos-arm64/dist/MarvinFpgaTool}"
OUT="${ROUND13_OUT:-round13-app}"
ID=(); [ "${1:-}" = "-d" ] && { ID=(-d "$2"); shift 2; }
STEP="${1:-all}"
mkdir -p "$OUT"
fail=0
# shellcheck source=deluxe-ee-guard.sh
. "$(dirname "${BASH_SOURCE[0]}")/deluxe-ee-guard.sh"
DEE_TOOL="$TOOL"; DEE_DIR="$OUT/deluxe-ee"
DELUXE=""
is_deluxe() {   # once: the unit is a MovieBox Deluxe (the tool's "Device:" line)
  if [ -z "$DELUXE" ]; then
    if "$TOOL" ${ID[@]+"${ID[@]}"} fw-probe 2>&1 | grep -q "MovieBox Deluxe"; then DELUXE=1; else DELUXE=0; fi
  fi
  [ "$DELUXE" = 1 ]
}
run() {   # name, args...: runs the CLI with --debug, keeps the log, prints the exit code
  local name="$1"; shift
  is_deluxe && { dee_guard "before-$name" ${ID[@]+"${ID[@]}"} || true; }
  echo "== $name: $CLI ${ID[*]} --debug --log $OUT/$name.log $*"
  "$CLI" ${ID[@]+"${ID[@]}"} --debug --log "$OUT/$name.log" "$@"
  local rc=$?
  echo "== $name: exit $rc"
  i2c_note "$name"
  is_deluxe && { dee_guard "after-$name" ${ID[@]+"${ID[@]}"} || true; }
  return $rc
}
i2c_note() {  # log: the bus speed the bring-up set (400 kHz on every box; a Deluxe 100 kHz only by the setting)
  local log="$OUT/$1.log"
  [ -f "$log" ] || return 0
  grep -o "bringup: I2C [0-9]* kHz.*" "$log" | head -1 | sed 's/^/   /'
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
  need open "bringup: GUID check ours (dv, 0 power cycle" "GUID check: ours at the first check, no power cycle"
  none open "Resetting the FPGA (power cycle)" "no power cycle in the normal open"
  none open "did not answer within" "the FireWire chip answered PCI config 00 after PRST# (readiness wait)"
  grep -E "bringup: GUID check|FireWire chip answered after" "$OUT/open.log" | head -4
  echo "   record: 'the FireWire chip answered after N ms' (absent = at the first read; review S1)"
  # 500/700: no re-enumeration; the Deluxe: re-enumerated
  grep -E "no re-enumeration|re-enumerated" "$OUT/open.log" | head -2
  "$CLI" --list-devices | tee "$OUT/devices-after.txt"
  echo "   check by eye: the serial (label digits) is the same before and after"
}

step_reopen() {
  run reopen -i dv --where || fail=1
  need reopen "already runs" "our firmware found running (nothing loaded: its image id is this build's)"
  need reopen "bringup: dv runs" "the dv image loaded again"
  need reopen "bringup: GUID check ours (dv, 0 power cycle" "GUID check: ours held already (same power-up)"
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

step_guidheld() {
  echo "Set-up: since its last power-up the unit's FW3226 / FW323 must hold a FOREIGN GUID in PCI config 70/74"
  echo "  (not the vendor driver's value: that is ours and passes without a power cycle; that case is the"
  echo "  plain 'open' step run after a vendor-driver power-up)."
  echo "  Way 1: MarvinFpgaTool fw-fpga-load dv + 'pci cfgwr 70 12345678' and 'cfgwr 74 9abcdef0' (guess, untested)."
  echo "  Way 2 (Deluxe): plug it in with the vendor firmware and a vendor driver that publishes the shared"
  echo "         constant GUID ffff0101 0909a4a4, then move the USB cable here WITHOUT cutting its power."
  echo "Press Enter when done."
  read -r _
  run guidheld -i dv --where
  grep -E "bringup: GUID check|FireWire chip" "$OUT/guidheld.log" | head -6
  if grep -q "MovieBox Deluxe" "$OUT/guidheld.log"; then
    need guidheld "GUID check another GUID held: replug" "Deluxe: refused with replug (no POWER op)"
    need guidheld "plug it in again" "the reason tells the user to replug"
  else
    need guidheld "GUID check: want .* (another value)" "the held value seen at the first check"
    need guidheld "GUID check ours after a power cycle (dv, 1 power cycle" "one POWER cycle + reload, then ours"
    need guidheld "dvlink: link up" "the link came up with our GUID"
  fi
  echo "   pass: as above; a remote node (the other box: fw-1394 rom NODE) reads our GUID in the bus info block"
}

# The DV read size, A/B (owner 2026-12-19): the core's table asks 4 KiB x ~226 per endpoint (~500 ms of
# DV over both endpoints, pinnacle_mode_usbq). The images never send a short data packet (they pad a
# packet after 1 ms); a read larger than 512 B is ended early only by the dv image's zero-length packet
# after idle, which the FX2 sends only with ZEROLENIN. Without it such a read LOSES data at idle, so the
# core clamps DV reads to 512 B ("dvlink: DV reads ... -> 512 B") and this step refuses to run (the
# log line "dvlink: FX2 firmware ZEROLENIN: yes" of the first run decides).
# Each run uses its own settings file ([USB] dv_transfer_bytes, dv_queued_ms) through HOME (macOS) /
# XDG_CONFIG_HOME (Linux), so the user's settings are not touched.
step_usbab() {
  # Per size: (1) AV/C round trips with no DV flowing (SPECIFIC INQUIRY of the play modes: the deck is
  # stopped, so only event records move; the dv image ends each USB read with a zero-length packet
  # 0.55-1.1 ms after the stream goes idle, docs/reference/fpga-dv.md#zero-length-packet-after-idle), then (2) a 60 s capture with PLAY.
  # The core's default is 4 KiB; 512 B is the fallback setting; 16 KiB the upper end.
  local size
  for size in 512 4096 16384; do
    local h="$OUT/usbab-home-$size"
    mkdir -p "$h/Library/Application Support/PinnacleOSS" "$h/xdg/pinnacle-oss"
    printf '[USB]\ndv_transfer_bytes=%s\ndv_queued_ms=500\n' "$size" \
      | tee "$h/Library/Application Support/PinnacleOSS/settings.ini" > "$h/xdg/pinnacle-oss/settings.ini"
    rm -f "$OUT/usbab-$size".* "$OUT/usbab-idle-$size".*
    echo "== usbab $size B, deck stopped: AV/C round trips with no DV flowing"
    HOME="$h" XDG_CONFIG_HOME="$h/xdg" run "usbab-idle-$size" -i dv --list-play-modes || fail=1
    need "usbab-idle-$size" "USB queue for dv: .* x $size B" "the policy took $size B (settings override)"
    if ! grep -q "dvlink: FX2 firmware ZEROLENIN: yes" "$OUT/usbab-idle-$size.log"; then
      echo "   STOP: the running FX2 firmware does not advertise ZEROLENIN (no 'dvlink: FX2 firmware ZEROLENIN: yes'"
      echo "   in $OUT/usbab-idle-$size.log): DV reads stay 512 B, the A/B needs the firmware rebuild"
      echo "   (docs/reference/fx2-firmware.md#i2c-speed PENDING 2)."
      fail=1
      return 0
    fi
    need "usbab-idle-$size" "dvlink: USB reads [0-9]* x $size B" "the link read $size B (not clamped)"
    avc_rtt "usbab-idle-$size"
    echo "== usbab $size B: rewind the tape to the same start point, then press Enter"
    read -r _
    HOME="$h" XDG_CONFIG_HOME="$h/xdg" run "usbab-$size" -i dv --play --capture "$OUT/usbab-$size" \
      --wait-any captured=00:01:00,nosignal=00:00:20 --stop || fail=1
    need "usbab-$size" "USB queue for dv: .* x $size B" "the policy took $size B (settings override)"
    capture_check "usbab-$size"
    avc_rtt "usbab-$size"
    grep -E "dvlink: USB reads|p1394: AV/C in the last|FCP write response" "$OUT/usbab-$size.log" | tail -3
  done
  echo "   record per size: AV/C round trip max (idle and capture), FCP write response max ms, frames, dropped,"
  echo "   'longest with none queued' (both endpoints), reads ended early by a zero-length packet (dvlink"
  echo "   summary), CPU of the process (Activity Monitor / top -pid) while capturing."
  echo "   Pass: every size clean; 4 KiB / 16 KiB idle AV/C round trips within ~5 ms of the 512 B ones (the"
  echo "   ZLP adds at most ~2.1 ms: 1 ms pad + 0.55-1.1 ms idle); no AV/C timeout; the capture's frames and"
  echo "   drops equal to 512 B's; zero-length reads only at idle / before PLAY / at the end, none while DV or"
  echo "   HDV flows at rate (a trickle stream below ~0.9 MB/s may get them between padded packets: fine,"
  echo "   docs/reference/fpga-dv.md#zero-length-packet-after-idle)."
}

avc_rtt() {  # log: the AV/C round trips (p1394: "x59 31/47/94 ms" per kind of response, a line a minute) and their maximum
  local log="$OUT/$1.log" n max
  local times
  times=$( { grep "p1394: AV/C in the last" "$log" | sed 's/; our write responses.*//' | grep -oE "x[0-9]+ [0-9]+/[0-9]+/[0-9]+ ms"
             grep "p1394: AV/C response" "$log" | sed 's/.* in \([0-9]*\) ms.*/x1 0\/0\/\1 ms/'; } 2>/dev/null )
  n=$(echo "$times" | sed 's/^x\([0-9]*\) .*/\1/' | awk '{ s += $1 } END { print s + 0 }')
  max=$(echo "$times" | sed 's/.*\/\([0-9]*\) ms/\1/' | sort -n | tail -1)
  if [ "${n:-0}" -gt 0 ]; then echo "   AV/C round trips: $n, max ${max} ms"
  else echo "   FAIL: no AV/C response in $log"; fail=1; fi
  grep -q "no response" "$log" && { echo "   FAIL: an AV/C command timed out ($log)"; fail=1; }
  return 0
}

analog_check() {  # log name: the analog source's summary lines
  need "$1" "analog: .* image (design" "the analog image answered (identity)"
  need "$1" "analog: register 30 = .*: codec ready" "the codec is ready (audio)"
  none "$1" "the stream stopped" "the stream did not stall"
  none "$1" "host ring overflowed" "the host kept up (no transfers dropped)"
  grep -E "analog: (acap|araw) (PAL|NTSC): slots|analog: USB reads|coder register 2a" "$OUT/$1.log" | tail -4
}

step_analog() {
  # 0. no hardware: the CLI on a replayed analog dump (a real fw-acap-capture --raw dump when
  #    ANALOG_DUMP is set, e.g. one from round13-analog.sh; else skipped)
  if [ -n "${ANALOG_DUMP:-}" ]; then
    rm -f "$OUT/analog-replay.avi"
    "$CLI" -d "$ANALOG_DUMP" --debug --log "$OUT/analog-replay.log" -i composite --format avi \
      --capture "$OUT/analog-replay" --wait captured=00:00:05 || fail=1
    need analog-replay "analog: acap image .*replay" "the dump replays through the analog source"
    grep -E "analog: acap (PAL|NTSC): slots" "$OUT/analog-replay.log" | tail -1
  fi
  # 1. the unit: acap on each input, then araw (S-Video PAL); a source must be playing on the input
  local inp
  for inp in ${ANALOG_INPUTS:-composite svideo}; do
    echo "== analog acap $inp: start the source on the $inp input, then press Enter"
    read -r _
    rm -f "$OUT/analog-acap-$inp.avi"
    run "analog-acap-$inp" -i "$inp" --decoder hardware --format avi --capture "$OUT/analog-acap-$inp" \
      --wait captured=00:00:20 || fail=1
    need "analog-acap-$inp" "bringup: .*acap" "the acap image loaded"
    analog_check "analog-acap-$inp"
    ls -l "$OUT/analog-acap-$inp.avi" 2>/dev/null
  done
  if [ "${ANALOG_RAW:-1}" = 1 ]; then
    echo "== analog araw: S-Video, PAL source playing, then press Enter"
    read -r _
    rm -f "$OUT/analog-araw.avi"
    run analog-araw -i svideo --std pal --decoder software --format avi --capture "$OUT/analog-araw" \
      --wait captured=00:00:20 || fail=1
    need analog-araw "bringup: .*araw" "the araw image loaded"
    none analog-araw "software decoder chosen, but" "araw was used (not the acap fallback)"
    analog_check analog-araw
  fi
  echo "   pass: exit 0; ~500 PAL / ~600 NTSC frames in 20 s; slots good ~= slots (repeated / patched only"
  echo "   where the tape has damage); sync losses 0 on a steady source; packets lost 0; audio filled 0;"
  echo "   araw: the coder went on (register 2a), decoder frames ~= slots. Look at the AVIs: picture and"
  echo "   sound in sync (the playout box's flash-and-beep clip: round13-analog.sh avsync)."
}

case "$STEP" in
  open) step_open ;; reopen) step_reopen ;; where) step_where ;; modes) step_modes ;;
  capture) step_capture ;; rewcap) step_rewcap ;; retry) step_retry ;; hdv) step_hdv ;;
  unplugfw) step_unplugfw ;; analog) step_analog ;; guidheld) step_guidheld ;; usbab) step_usbab ;;
  all) step_open; step_reopen; step_where; step_modes; step_capture; step_analog ;;
  *) sed -n 2,33p "$0"; exit 2 ;;
esac
[ "$fail" -eq 0 ] && echo "PASS ($STEP)" || echo "FAIL ($STEP)"
exit "$fail"
