#!/usr/bin/env bash
# Round 13, package F: the FX2 firmware 0.6 runs I2C at 400 kHz on the 500/700 from the start; the Deluxe
# starts at 100 kHz (I2C_START_400K 0) and reads its ID EEPROM at 100 kHz (fx2-own-firmware.md section 20).
# Run with one unit attached (a MovieBox Deluxe, a 500 or a 700), our full firmware loaded by this script:
#   scripts/hw/round13-i2c400.sh [-d ID] [N]      N = loops (default 500)
#
# MovieBox Deluxe (review B1, 2026-12-19): its ID EEPROM (ST M24C01-W at 0xa0: VCC 2.5-5.5 V, 400 kHz,
# VIH 0.7 VCC, WC pin 7; it holds the C0 VID/PID header and the GUID; handoff-2026-12-18.md section 7.4)
# sits on the same bus. Until the owner has measured its VCC, WC and the bus pull-ups, nothing on the Deluxe runs
# faster than 100 kHz: right after the load the bus is set to 100 kHz, all 128 EEPROM bytes are dumped
# at 100 kHz, and the 400 kHz part runs only with DELUXE_400K_OK=1 (set it only after that
# measurement). Without it the same loops run at 100 kHz (a baseline). The EEPROM is dumped again at
# the end and compared byte for byte (the GUID alone is not enough: a stray write could hit any byte).
#
# Pass: 0 errors in all loops; (400 kHz part) I2CTL 01 while it runs; (Deluxe) the 128 EEPROM bytes the
# same before and after, and the bus back at 100 kHz at the end. Reads only; nothing is written to any
# chip or EEPROM (the firmware refuses every EEPROM write and 0xa0-0xaf writes).
set -u
TOOL="${MARVIN_FPGA_TOOL:-build/macos-arm64/dist/MarvinFpgaTool}"
OUT="${ROUND13_OUT:-build/hw-tests-round13}/i2c400"
ID=(); [ "${1:-}" = "-d" ] && { ID=(-d "$2"); shift 2; }
N="${1:-500}"
run() { "$TOOL" "${ID[@]}" "$@"; }
mkdir -p "$OUT"
fail=0

ee_dump() {   # file: the 128 ID-EEPROM bytes, 16 per read (the firmware's limit), at 100 kHz
  : > "$1"
  for sub in 00 10 20 30 40 50 60 70; do
    line="$(run fw-i2c-rd a0 10 "$sub")" || { echo "FAIL: EEPROM read at $sub"; return 1; }
    echo "$sub: ${line#I2C a0:}" >> "$1"
  done
  return 0
}

echo "== fw-load --full (our firmware 0.6), probe"
run fw-load --full --yes || exit 1
probe="$(run fw-probe)"; echo "$probe"
deluxe=0; echo "$probe" | grep -q "board Deluxe" && deluxe=1
echo "$probe" | grep -q "firmware 0\.6," || { echo "FAIL: the probe does not show firmware 0.6"; fail=1; }
if [ "$deluxe" = 1 ]; then   # fw 0.6: the Deluxe keeps the inherited 100 kHz
  echo "$probe" | grep -q "I2CTL 00" || { echo "FAIL: Deluxe I2CTL is not 00 at start (fw 0.6 starts it at 100 kHz)"; fail=1; }
else
  echo "$probe" | grep -q "I2CTL 01 (400 kHz)" || { echo "FAIL: I2CTL is not 01 at start (fw 0.6 starts at 400 kHz)"; fail=1; }
fi

khz=400
if [ "$deluxe" = 1 ]; then
  # first thing on the bus: 100 kHz (no I2C transfer has run since the load)
  run fw-i2c-speed 100 || { echo "FAIL: fw-i2c-speed 100"; exit 1; }
  run fw-probe | grep -q "I2CTL 00" || { echo "FAIL: I2CTL not 00 after fw-i2c-speed 100: stopping"; exit 1; }
  echo "== Deluxe: the ID EEPROM, all 128 bytes at 100 kHz -> $OUT/ee-before.txt"
  ee_dump "$OUT/ee-before.txt" || exit 1
  cat "$OUT/ee-before.txt"
  if [ "${DELUXE_400K_OK:-0}" = 1 ]; then
    echo "== Deluxe: DELUXE_400K_OK=1 (the owner measured VCC and the pull-ups): 400 kHz"
    run fw-i2c-speed 400 || { echo "FAIL: fw-i2c-speed 400"; fail=1; }
  else
    khz=100
    echo "== Deluxe: 400 kHz NOT run (needs DELUXE_400K_OK=1 after the owner's VCC / pull-up measurement);"
    echo "   the loops below run at 100 kHz as a baseline"
  fi
fi
if [ "$khz" = 400 ]; then
  run fw-probe | grep -q "I2CTL 01" || { echo "FAIL: I2CTL not 01 for the 400 kHz part"; fail=1; }
fi

echo "== $N loops at $khz kHz: SAA7113 id registers (0x4a 00 / 1f), FPGA registers (0xf0 00..07)"
err=0
for i in $(seq 1 "$N"); do
  run fw-i2c-rd 4a 1 00 >/dev/null 2>&1 || err=$((err+1))     # SAA7113 register 00
  run fw-i2c-rd 4a 1 1f >/dev/null 2>&1 || err=$((err+1))     # SAA7113 status
  run fw-i2c-rd f0 8 00 >/dev/null 2>&1 || err=$((err+1))     # FPGA common registers (needs an image loaded)
done
echo "errors: $err of $((3*N))"
[ "$err" -eq 0 ] || fail=1

if [ "$deluxe" = 1 ]; then
  echo "== Deluxe: 50 GUID reads (the firmware reads the EEPROM at 100 kHz) interleaved with $khz kHz reads"
  for i in $(seq 1 50); do
    run fw-i2c-rd a0 8 74 >/dev/null 2>&1 || { echo "FAIL: EEPROM read"; fail=1; break; }
    run fw-i2c-rd 4a 1 00 >/dev/null 2>&1 || { echo "FAIL: $khz kHz read after an EEPROM read"; fail=1; break; }
  done
  want="01"; [ "$khz" = 100 ] && want="00"
  run fw-probe | grep -q "I2CTL $want" || { echo "FAIL: I2CTL not back at $want after the EEPROM reads"; fail=1; }
  # back to 100 kHz, then the whole EEPROM again
  run fw-i2c-speed 100 >/dev/null || { echo "FAIL: fw-i2c-speed 100 at the end"; fail=1; }
  echo "== Deluxe: the ID EEPROM again (100 kHz) -> $OUT/ee-after.txt"
  ee_dump "$OUT/ee-after.txt" || fail=1
  if cmp -s "$OUT/ee-before.txt" "$OUT/ee-after.txt"; then
    echo "   ok: all 128 EEPROM bytes unchanged"
  else
    echo "FAIL: THE ID EEPROM CHANGED (diff below): stop all I2C tests on this unit and tell the owner"
    diff "$OUT/ee-before.txt" "$OUT/ee-after.txt"
    fail=1
  fi
else
  echo "== 500/700: no ID EEPROM at 0xa0 (the boot EEPROM 24LC64 is 400 kHz rated and never addressed)"
fi
echo "== tunnel timing: dv config ROM read (was 2.7 s at 100 kHz on the Deluxe, 1.3 s on the 500): time it"
echo "   load dv, then: time $TOOL fw-1394 ...   (see fx2-own-firmware.md section 19)"
[ "$fail" -eq 0 ] && echo "PASS ($khz kHz)" || echo "FAIL"
exit "$fail"
