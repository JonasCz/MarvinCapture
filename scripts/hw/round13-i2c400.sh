#!/usr/bin/env bash
# Round 13, package F: the FX2 firmware 0.5 runs I2C at 400 kHz (Deluxe: the ID EEPROM read at 100 kHz).
# Run with one MovieBox Deluxe (and later the 500 / 700) attached, our full firmware loaded:
#   scripts/hw/round13-i2c400.sh [-d ID] [N]      N = loops (default 500)
# Pass: I2CTL 01 in fw-probe, 0 errors in all loops, the GUID the same before and after, and (Deluxe)
# the device list shows the GUID unchanged. Reads only; nothing is written to any chip or EEPROM.
set -u
TOOL="${MARVIN_FPGA_TOOL:-build/macos-arm64/dist/MarvinFpgaTool}"
ID=(); [ "${1:-}" = "-d" ] && { ID=(-d "$2"); shift 2; }
N="${1:-500}"
run() { "$TOOL" "${ID[@]}" "$@"; }
fail=0
echo "== fw-load --full (our firmware 0.5), probe"
run fw-load --full --yes || exit 1
probe="$(run fw-probe)"; echo "$probe"
echo "$probe" | grep -q "I2CTL 01 (400 kHz)" || { echo "FAIL: I2CTL is not 01 at start"; fail=1; }
g0="$(run fw-info | grep -i guid)"; echo "GUID before: $g0"
echo "== $N loops: SAA7113 id registers (0x4a 00 / 1f), FPGA registers (0xf0 00..07)"
err=0
for i in $(seq 1 "$N"); do
  run fw-i2c-rd 4a 1 00 >/dev/null 2>&1 || err=$((err+1))     # SAA7113 register 00
  run fw-i2c-rd 4a 1 1f >/dev/null 2>&1 || err=$((err+1))     # SAA7113 status
  run fw-i2c-rd f0 8 00 >/dev/null 2>&1 || err=$((err+1))     # FPGA common registers (needs an image loaded)
done
echo "errors: $err of $((3*N))"
[ "$err" -eq 0 ] || fail=1
echo "== Deluxe only: interleave the GUID read (the ID EEPROM at 100 kHz) with 400 kHz reads"
for i in $(seq 1 50); do
  run fw-i2c-rd a0 8 74 >/dev/null 2>&1 || { echo "EEPROM read failed (expected only on the 500/700: refused)"; break; }
  run fw-i2c-rd 4a 1 00 >/dev/null 2>&1 || { echo "FAIL: 400 kHz read after an EEPROM read"; fail=1; break; }
done
probe2="$(run fw-probe)"; echo "$probe2" | grep -q "I2CTL 01" || { echo "FAIL: I2CTL not back at 01 after EEPROM reads"; fail=1; }
g1="$(run fw-info | grep -i guid)"; echo "GUID after: $g1"
[ "$g0" = "$g1" ] || { echo "FAIL: GUID changed"; fail=1; }
echo "== tunnel timing: dv config ROM read (was 2.7 s at 100 kHz on the Deluxe): time it"
echo "   load dv, then: time $TOOL fw-1394 ...   (see fx2-own-firmware.md section 19)"
[ "$fail" -eq 0 ] && echo "PASS" || echo "FAIL"
exit "$fail"
