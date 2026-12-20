#!/usr/bin/env bash
# Round 13, package F + DX: the FX2 firmware 0.7 runs I2C at 400 kHz on every board from the start, the
# MovieBox Deluxe too (docs/reference/fx2-firmware.md#i2c-speed), and no longer drops to 100 kHz for its ID EEPROM read.
# Run with one unit attached (a MovieBox Deluxe, a 500 or a 700), our full firmware loaded by this script:
#   scripts/hw/round13-i2c400.sh [-d ID] [N]      N = loops (default 500)
#
# MovieBox Deluxe: its ID EEPROM (ST M24C01-W at 0xa0: 400 kHz at VCC 2.5-5.5 V; it holds the C2 VID/PID
# header and the GUID) sits on the same bus. Owner's measurement 2026-12-19: VCC 3.3 V, 2.7 kOhm pull-ups
# (VIH 0.7 VCC = 2.31 V < 3.3 V high; rise time under 300 ns up to ~130 pF). All 128 EEPROM bytes are
# dumped (MarvinFpgaTool ee-dump: two reads compared, header + GUID checked) before the loops, after the
# 400 kHz loops and at the end, each compared byte for byte with the first (or DELUXE_EE_REF=FILE, a known
# dump of this unit). A difference stops the script at once (exit 5; deluxe-ee-guard.sh). Then the same
# loops once more at 100 kHz as the comparison (the fallback [USB] deluxe_i2c_khz=100).
#
# Pass: 0 errors in all loops; I2CTL 01 (400 kHz) at start and during the 400 kHz part; (Deluxe) every
# EEPROM dump equal to the baseline, and the bus back at 400 kHz at the end. Reads only; nothing is
# written to any chip or EEPROM (the firmware refuses every I2C write to 0xa0-0xaf; the EEPROM read
# sends one address byte, never a data byte).
set -u
TOOL="${MARVIN_FPGA_TOOL:-build/macos-arm64/dist/MarvinFpgaTool}"
OUT="${ROUND13_OUT:-build/hw-tests-round13}/i2c400"
ID=(); [ "${1:-}" = "-d" ] && { ID=(-d "$2"); shift 2; }
N="${1:-500}"
run() { "$TOOL" ${ID[@]+"${ID[@]}"} "$@"; }
mkdir -p "$OUT"
fail=0
# shellcheck source=deluxe-ee-guard.sh
. "$(dirname "${BASH_SOURCE[0]}")/deluxe-ee-guard.sh"
DEE_TOOL="$TOOL"; DEE_DIR="$OUT/deluxe-ee"
ee_guard() { dee_guard "$1" ${ID[@]+"${ID[@]}"}; [ $? -eq 2 ] && { echo "FAIL: no EEPROM dump ($1)"; fail=1; }; return 0; }

loops() {   # KHZ: SAA7113 id registers (0x4a 00 / 1f), FPGA registers (0xf0 00..07), N times
  local err=0 i
  echo "== $N loops at $1 kHz: SAA7113 (0x4a 00 / 1f), FPGA (0xf0 00..07)"
  for i in $(seq 1 "$N"); do
    run fw-i2c-rd 4a 1 00 >/dev/null 2>&1 || err=$((err+1))     # SAA7113 register 00
    run fw-i2c-rd 4a 1 1f >/dev/null 2>&1 || err=$((err+1))     # SAA7113 status
    run fw-i2c-rd f0 8 00 >/dev/null 2>&1 || err=$((err+1))     # FPGA common registers (needs an image loaded)
  done
  echo "errors at $1 kHz: $err of $((3*N))"
  [ "$err" -eq 0 ] || fail=1
}

echo "== fw-load --full (our firmware 0.7), probe"
run fw-load --full --yes || exit 1
probe="$(run fw-probe)"; echo "$probe"
deluxe=0; echo "$probe" | grep -q "board Deluxe" && deluxe=1
echo "$probe" | grep -q "firmware 0\.7," || { echo "FAIL: the probe does not show firmware 0.7"; fail=1; }
echo "$probe" | grep -q "I2CTL 01 (400 kHz)" || { echo "FAIL: I2CTL is not 01 at start (fw 0.7 starts at 400 kHz on every board)"; fail=1; }

if [ "$deluxe" = 1 ]; then
  echo "== Deluxe: the ID EEPROM, all 128 bytes at 400 kHz (baseline)"
  ee_guard before
fi

loops 400
run fw-probe | grep -q "I2CTL 01" || { echo "FAIL: I2CTL not 01 after the 400 kHz loops"; fail=1; }

if [ "$deluxe" = 1 ]; then
  ee_guard after-400k-loops
  echo "== Deluxe: 50 GUID reads (fw 0.7: at 400 kHz, no switch) interleaved with SAA7113 reads"
  for i in $(seq 1 50); do
    run fw-i2c-rd a0 c 74 >/dev/null 2>&1 || { echo "FAIL: EEPROM GUID read"; fail=1; break; }
    run fw-i2c-rd 4a 1 00 >/dev/null 2>&1 || { echo "FAIL: 400 kHz read after an EEPROM read"; fail=1; break; }
  done
  run fw-probe | grep -q "I2CTL 01" || { echo "FAIL: I2CTL not 01 after the EEPROM reads (the firmware must not touch it)"; fail=1; }
  ee_guard after-guid-reads
  echo "== Deluxe: the same loops at 100 kHz (the fallback [USB] deluxe_i2c_khz=100), as a comparison"
  run fw-i2c-speed 100 >/dev/null || { echo "FAIL: fw-i2c-speed 100"; fail=1; }
  loops 100
  run fw-i2c-speed 400 >/dev/null || { echo "FAIL: fw-i2c-speed 400 at the end"; fail=1; }
  ee_guard end
else
  echo "== 500/700: no ID EEPROM at 0xa0 (the boot EEPROM 24LC64 is 400 kHz rated and never addressed)"
fi
echo "== tunnel timing: dv config ROM read (was 2.7 s at 100 kHz on the Deluxe, 1.3 s on the 500): time it"
echo "   load dv, then: time $TOOL fw-1394 ...   (see docs/reference/fx2-firmware.md#i2c-speed)"
[ "$fail" -eq 0 ] && echo "PASS (400 kHz)" || echo "FAIL"
exit "$fail"
