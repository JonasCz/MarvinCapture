#!/usr/bin/env bash
# Round 13, package A: the per-bus drive + slew table (docs/handoff/crosstalk-audit.md section 8) on
# hardware. Every image is built and linted (fpga/*/build.sh, `DRIVE=<variant>` for the A/B images);
# the A/B images are not in the manifest, so they load with --dev-image (their .lint must pass).
# Our full firmware must run on each box first (`MarvinFpgaTool fw-load --full --yes`).
#
#   scripts/hw/round13-drive.sh [-d ID] lines [SECS] [ROUNDS]     LONG lines vs FD drive (500, stable source;
#                                                                  DIAG=1: the acap_diag* builds of the same A/B)
#   scripts/hw/round13-drive.sh [-d ID] sda [N]                    I2C with SDA 4 mA slow vs 24 mA fast
#   scripts/hw/round13-drive.sh -p ID -c ID aplay [SECS] [STARTS]  aplay VPO 4 mA slow vs 24 mA fast
#   scripts/hw/round13-drive.sh [-d ID] dv [SECS] [ROUNDS]         dv PCI 24 mA vs 16 mA (DV source on FireWire)
#
# Raw output goes to build/hw-tests-round13-drive/ (one file per run); the summary lines are printed.
# Pass criteria are printed per test (and in crosstalk-audit.md 8.5). Nothing writes an EEPROM; the I2C
# writes go to the SAA7113 brightness register only (read first, restored at the end).
set -u
TOOL="${MARVIN_FPGA_TOOL:-build/macos-arm64/dist/MarvinFpgaTool}"
OUT="${OUT:-build/hw-tests-round13-drive}"
ID=""; PID=""; CID=""
while [ $# -gt 0 ]; do
  case "$1" in
    -d) ID="-d $2"; shift 2 ;;
    -p) PID="-d $2"; shift 2 ;;
    -c) CID="-d $2"; shift 2 ;;
    *) break ;;
  esac
done
test="${1:-}"; shift || true
mkdir -p "$OUT"
run() { "$TOOL" $ID "$@"; }
ts() { date +%H%M%S; }

# load DEV IMG: DEV is "" or "-d ID" (unquoted on purpose); power cycle (a clean FPGA, the IFCLK of the
# image), then fw-fpga-load; unlisted A/B images with --dev-image. bash 3.2 (macOS) compatible.
load() {
  local dev=$1 img=$2 dv=""
  case "$(basename "$img" .rbf)" in
    acap|acap30|araw|araw30|acap_pll|araw_pll|aplay|aplay30|dv|pinmon|pinmon_pu|pciprobe) ;;   # the manifest's
                                     # list today; if the lead adds acap_diag*, --dev-image is still accepted
    *) dv=--dev-image ;;
  esac
  "$TOOL" $dev fw-power cycle >/dev/null || { echo "fw-power cycle failed"; return 1; }
  "$TOOL" $dev fw-fpga-load "$img" $dv > "$OUT/load-$(basename "$img" .rbf)-$(ts).txt" 2>&1 \
    || { echo "load $img failed (see $OUT)"; return 1; }
}

case "$test" in
lines)
  # Handoff 2026-12-18 section 3.2: a LONG line = an extra byte clocked in from a stray LLC edge. Same
  # stable source for all images (the Deluxe's analog out playing a loop, or a DVD player), codec running.
  # Interleaved rounds (A B C D A B C D ...) so a source drift hits every image alike.
  SECS="${1:-300}"; ROUNDS="${2:-6}"
  # DIAG=1: the diagnostics builds instead (package B's step detector counts stray LLC edges directly;
  # read them with B's round-13 procedure / fw-acap-capture's diag output in the same raw files)
  if [ "${DIAG:-0}" = 1 ]; then
    IMGS=(fpga/acap/out/acap_diag.rbf fpga/acap/out/acap_diag_fdslow.rbf fpga/acap/out/acap_diag_fd16.rbf fpga/acap/out/acap_diag30.rbf)
  else
    IMGS=(fpga/acap/out/acap.rbf fpga/acap/out/acap_fdslow.rbf fpga/acap/out/acap_fd16.rbf fpga/acap/out/acap30.rbf)
  fi
  LONG=(); SHORT=(); RUNS=(); BAD=()
  for r in $(seq 1 "$ROUNDS"); do
    for k in "${!IMGS[@]}"; do
      img=${IMGS[$k]}; n=$(basename "$img" .rbf); f="$OUT/lines-$n-r$r-$(ts).txt"
      load "$ID" "$img" || exit 1
      run fw-acap-capture --input composite --secs "$SECS" > "$f" 2>&1
      rc=$?
      l=$(grep -o "lines with video): SHORT [0-9]*, LONG [0-9]*" "$f" | head -1)
      s=$(echo "$l" | sed -n 's/.*SHORT \([0-9]*\).*/\1/p'); lg=$(echo "$l" | sed -n 's/.*LONG \([0-9]*\).*/\1/p')
      LONG[$k]=$(( ${LONG[$k]:-0} + ${lg:-0} )); SHORT[$k]=$(( ${SHORT[$k]:-0} + ${s:-0} ))
      RUNS[$k]=$(( ${RUNS[$k]:-0} + 1 )); [ $rc -eq 0 ] || BAD[$k]=$(( ${BAD[$k]:-0} + 1 ))
      echo "round $r $n: rc $rc, SHORT ${s:-?}, LONG ${lg:-?} ($f)"
    done
  done
  echo "== LONG lines per hour (SECS $SECS x ROUNDS $ROUNDS per image)"
  for k in "${!IMGS[@]}"; do
    n=$(basename "${IMGS[$k]}" .rbf)
    awk -v n="$n" -v l="${LONG[$k]:-0}" -v s="${SHORT[$k]:-0}" -v r="${RUNS[$k]:-0}" -v b="${BAD[$k]:-0}" -v t="$SECS" \
      'BEGIN { h = r * t / 3600; printf "%-12s LONG %d (%.1f / h), SHORT %d, runs %d, runs not OK %d\n", n, l, h ? l / h : 0, s, r, b }'
  done
  echo "Pass: every run RESULT OK (no loss, no malformed record); acap (default) 0 LONG per hour is the goal."
  echo "An FD variant replaces the default only if its LONG rate is clearly lower AND it streams clean."
  echo "acap30 vs acap separates the 48 MHz IFCLK (handoff 3.2 (b)) from the FD drive."
  ;;
sda)
  # crosstalk-audit 6.3: SDA 143 at 4 mA slow (new default) vs 24 mA fast (the old setting, acap_sda24).
  N="${1:-2000}"
  for img in fpga/acap/out/acap.rbf fpga/acap/out/acap_sda24.rbf; do
    n=$(basename "$img" .rbf); load "$ID" "$img" || exit 1
    orig=$(run fw-i2c-rd 4a 1 0a 2>/dev/null | grep -oE '\b[0-9a-f]{2}\b' | tail -1)
    [ -n "$orig" ] || { echo "$n: cannot read SAA7113 0a"; exit 1; }
    err=0; mis=0; adv=0
    for i in $(seq 1 "$N"); do
      v=$(printf '%02x' $(( (i * 37) & 255 )))
      run fw-i2c-wr 4a 0a "$v" >/dev/null 2>&1 || err=$((err+1))
      got=$(run fw-i2c-rd 4a 1 0a 2>/dev/null | grep -oE '\b[0-9a-f]{2}\b' | tail -1)
      [ "$got" = "$v" ] || mis=$((mis+1))
      run fw-i2c-rd 54 1 00 >/dev/null 2>&1 || adv=$((adv+1))   # ADV7179 (counted apart: a box without one NAKs)
      run fw-i2c-rd f0 8 00 --alt 3 --pa3-low >/dev/null 2>&1 || err=$((err+1))   # FPGA common registers
    done
    run fw-i2c-wr 4a 0a "$orig" >/dev/null 2>&1
    echo "$n: $N loops, I2C errors $err, read-back mismatches $mis, ADV7179 read failures $adv (SAA7113 0a restored to $orig)"
  done
  echo "Pass: 0 errors and 0 mismatches with acap (SDA 4 mA slow). acap_sda24 is the reference."
  ;;
aplay)
  # crosstalk-audit 6.1: VPO 47-53,55 at 4 mA slow (aplay, new default) vs 24 mA fast (aplay_vpo24).
  # Player box (-p, 700 or Deluxe) composite out -> capture box (-c, the 500) composite in.
  [ -n "$PID" ] && [ -n "$CID" ] || { echo "aplay needs -p PLAYER_ID -c CAPTURE_ID"; exit 2; }
  SECS="${1:-60}"; STARTS="${2:-10}"
  load "$CID" fpga/acap/out/acap.rbf || exit 1
  for img in fpga/aplay/out/aplay.rbf fpga/aplay/out/aplay_vpo24.rbf; do
    n=$(basename "$img" .rbf); load "$PID" "$img" || exit 1
    f="$OUT/aplay-$n-$(ts)"
    "$TOOL" $PID fw-aplay-out --fill lines --ctrl 12 --secs "$SECS" --alt 2 --pa3-low > "$f-play.txt" 2>&1 &
    pp=$!; sleep 3
    "$TOOL" $CID fw-acap-capture --input composite --secs $((SECS - 8)) > "$f-cap.txt" 2>&1
    wait $pp; prc=$?
    echo "$n: player rc $prc ($(grep -m1 RESULT "$f-play.txt")), capture: $(grep -m1 -o 'lines with video): SHORT [0-9]*, LONG [0-9]*' "$f-cap.txt") $(grep -m1 RESULT "$f-cap.txt")"
    ok=0
    for s in $(seq 1 "$STARTS"); do      # codec starts: each run starts the AC-link and the codec again
      "$TOOL" $PID fw-aplay-out --fill lines --ctrl 12 --secs 5 --alt 2 --pa3-low > "$f-start$s.txt" 2>&1 && ok=$((ok+1))
    done
    echo "$n: $ok of $STARTS short runs RESULT OK"
  done
  echo "Pass: aplay (4 mA slow) RESULT OK on the player, 0 SHORT / LONG on the capture box, picture as sent"
  echo "(check $OUT/*-cap.txt and a saved frame by eye: no horizontal tears), all codec starts OK; no worse than"
  echo "aplay_vpo24. Run on every model as the player (700, Deluxe; the 500 too if it is the player)."
  ;;
dv)
  # crosstalk-audit 6.2: PCI 24 mA fast (dv, vendor setting) vs 16 mA fast (dv_pci16, Altera's EP1C3 PCI
  # setting). Source: the other box playing DV (vendor MarvinPlayoutDV on the Deluxe) on the FireWire cable.
  SECS="${1:-60}"; ROUNDS="${2:-3}"
  for r in $(seq 1 "$ROUNDS"); do
    for img in fpga/dv/out/dv.rbf fpga/dv/out/dv_pci16.rbf; do
      n=$(basename "$img" .rbf); f="$OUT/dv-$n-r$r-$(ts).txt"
      load "$ID" "$img" || exit 1
      run fw-dv-capture --secs "$SECS" --out "$OUT/dv-$n-r$r" > "$f" 2>&1; rc=$?
      printf 'fw-1394 up\nfw-1394 rom other\nfw-1394 reset\nfw-1394 rom other\nfw-1394 reset\nfw-1394 rom other\n' > "$OUT/dv-rom.txt"
      run fw-script "$OUT/dv-rom.txt" > "$f.rom" 2>&1; rc2=$?
      echo "$n round $r: capture rc $rc ($(grep -m1 RESULT "$f")), rom/reset script rc $rc2; $(grep -m1 -i 'frames' "$f")"
    done
  done
  echo "Pass: dv_pci16 as clean as dv: RESULT OK, 0 DBC breaks / USB loss, no fault notice (kind 2) or target"
  echo "abort in either; config ROM reads identical. Then decide 24 vs 16 mA (crosstalk-audit 8.4)."
  ;;
*)
  sed -n 2,15p "$0"; exit 2 ;;
esac
