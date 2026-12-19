#!/usr/bin/env bash
# Round 13, package A: the per-bus drive + slew table (docs/handoff/crosstalk-audit.md section 8) on
# hardware. Every image is built and linted (fpga/*/build.sh, `DRIVE=<variant>` for the A/B images);
# the A/B images are not in the manifest, so they load with --dev-image (their .lint must pass).
# Our full firmware is loaded on each box by the library when it does not run yet.
#
# Usage: round13-drive.sh [--dry-run] [--conf FILE] [--out DIR] TEST [ARGS]
#   lines [SECS] [ROUNDS]     LONG lines vs FD drive on every capture box at once (stable source;
#                             DIAG=1: the acap_diag* builds of the same A/B)          default 300 s x 6
#   sda [N]                   I2C with SDA 4 mA slow vs 24 mA fast, per capture box      default 2000 loops
#   aplay [SECS] [STARTS]     aplay VPO 4 mA slow vs 24 mA fast: the playout box sends, every capture
#                             box records it (composite or S-Video as its input says)  default 60 s x 10
#   dv [SECS] [ROUNDS]        dv PCI 24 mA vs 16 mA: DV_RX runs dv, DV_TX sends DV over FireWire   60 s x 3
#
# Boxes (scripts/hw/round13-lib.sh, same variables as round13-longline.sh / round13-analog.sh):
#   PLAYOUT="deluxe"                       the box sending video (aplay image); none = your own source
#   CAPTURE="500:svideo 510:composite"     model[@SELECTOR]:INPUT ...; SELECTOR = USB id (usb:BUS-PORT...)
#                                          or the label serial; needed when a model occurs twice
#   DV_RX="500" DV_TX="deluxe"             the dv test's two boxes, FireWire cable between them;
#                                          DV_TX=none = a camera / deck of yours; DV_TX_CMD = shell command
#                                          that starts the sender for each run (background), else start it by hand
#   STD, OUT, TOOL, CLI, ANACHECK, R13_CONF, R13_FORCE_BUS: see the library header.
# lines: the playout box (PLAYOUT) shows aplay's bars on S-Video and composite at once; PLAYOUT=none and
#   the source is yours. sda: only the capture boxes are used (one at a time), no source needed.
#
# Output goes to OUT/MODEL-SERIAL/ per box (one file per run) and a summary to OUT/summary.txt.
# Pass criteria are printed per test (and in crosstalk-audit.md 8.5). Nothing writes an EEPROM; sda's I2C
# writes go to the SAA7113 register 0a (brightness) only (read first, restored at the end); the player
# set-up writes the SAA7113 / ADV7179 / codec / FPGA registers (round13-lib.sh r13_playout_config).
# A run without a capture summary, RESULT OK or video lines (> 0) fails the test.
set -u
. "$(dirname "$0")/round13-lib.sh"
r13_init "$@"
set -- ${R13_ARGS[@]+"${R13_ARGS[@]}"}
test="${1:-}"; shift || true
ts() { date +%H%M%S; }
ACAP="$R13_HERE/fpga/acap/out"
APL="$R13_HERE/fpga/aplay/out"
DVI="$R13_HERE/fpga/dv/out"

case "$test" in
lines)
  # Handoff 2026-12-18 section 3.2: a LONG line = an extra byte clocked in from a stray LLC edge. Same
  # stable source for all images, codec running. Interleaved rounds (A B C D A B C D ...) so a source
  # drift hits every image alike. All capture boxes record at once (own USB bus each: library check).
  SECS="${1:-300}"; ROUNDS="${2:-6}"
  R13_DUMP="${R13_DUMP:-0}"   # the counts come from the tool's own summary
  if [ "${DIAG:-0}" = 1 ]; then
    # package B's step detector counts stray LLC edges directly (read them in the same per-run logs)
    IMGS=("$ACAP/acap_diag.rbf" "$ACAP/acap_diag_fdslow.rbf" "$ACAP/acap_diag_fd16.rbf" "$ACAP/acap_diag30.rbf")
  else
    IMGS=("$ACAP/acap.rbf" "$ACAP/acap_fdslow.rbf" "$ACAP/acap_fd16.rbf" "$ACAP/acap30.rbf")
  fi
  r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap $((SECS * ROUNDS * ${#IMGS[@]}))
  [ -n "$P_ID" ] && r13_playout_setup bars
  res="$OUT/lines-results.txt"; : > "$res"; failed=0
  for r in $(seq 1 "$ROUNDS"); do
    for img in "${IMGS[@]}"; do
      n=$(basename "$img" .rbf)
      r13_capture_all "lines-$n-r$r" "$SECS" "$img" || exit 1
      [ "$DRY_RUN" = 1 ] && continue
      [ "$R13_SKIPPED" = 1 ] && continue
      for ((i = 0; i < NCAP; i++)); do
        f="${CAP_DIR[$i]}/lines-$n-r$r.log"
        l=$(grep -o "lines with video): SHORT [0-9]*, LONG [0-9]*" "$f" 2>/dev/null | head -1)
        s=$(echo "$l" | sed -n 's/.*SHORT \([0-9]*\).*/\1/p'); lg=$(echo "$l" | sed -n 's/.*LONG \([0-9]*\).*/\1/p')
        # a run without a summary, RESULT OK or video lines is a failed run: not in the rate
        why=$(r13_run_valid "$f") && [ -n "$lg" ] || { why="${why:-no line-flag summary}"; failed=$((failed + 1)); }
        if [ -z "$why" ]; then
          echo "${CAP_KEY[$i]} $n $lg ${s:-0} 1" >> "$res"
          r13_log "round $r ${CAP_KEY[$i]} $n: video lines $(r13_video_lines "$f"), SHORT ${s:-0}, LONG $lg ($f)"
        else
          echo "${CAP_KEY[$i]} $n 0 0 0" >> "$res"
          r13_summary "round $r ${CAP_KEY[$i]} $n: FAILED RUN ($why), left out of the rate ($f)"
        fi
      done
    done
  done
  if [ "$DRY_RUN" != 1 ]; then
    r13_summary "== LONG lines per hour (SECS $SECS x ROUNDS $ROUNDS per image and box; valid runs only)"
    awk -v t="$SECS" '{ k = $1 " " $2; if ($5) { L[k] += $3; S[k] += $4; R[k]++ } else B[k]++; A[k] = 1 }
      END { for (k in A) { h = R[k] * t / 3600; printf "%-28s LONG %d (%s / h), SHORT %d, valid runs %d, failed runs %d\n", k, L[k], h ? sprintf("%.1f", L[k] / h) : "-", S[k], R[k], B[k] } }' \
      "$res" | sort | while read -r line; do r13_summary "$line"; done
    if [ "$failed" -gt 0 ]; then r13_summary "FAIL (lines): $failed failed run(s)"; exit 1; fi
  fi
  echo "Pass: every run valid (RESULT OK: no loss, no malformed record; video lines > 0) on every box; acap"
  echo "(default) 0 LONG per hour is the goal. A failed run fails the test and is left out of the rate."
  echo "An FD variant replaces the default only if its LONG rate is clearly lower AND it streams clean."
  echo "acap30 vs acap separates the 48 MHz IFCLK (handoff 3.2 (b)) from the FD drive."
  ;;
sda)
  # crosstalk-audit 6.3: SDA 143 at 4 mA slow (new default) vs 24 mA fast (the old setting, acap_sda24),
  # per capture box, one box at a time (the I2C loop is the load).
  N="${1:-2000}"
  [ "$DRY_RUN" = 1 ] && N=1
  r13_roles; r13_show
  for ((b = 0; b < NCAP; b++)); do
    id="${CAP_ID[$b]}"
    for img in "$ACAP/acap.rbf" "$ACAP/acap_sda24.rbf"; do
      n=$(basename "$img" .rbf)
      r13_load "$id" "${CAP_MODEL[$b]}" "$img" "${CAP_DIR[$b]}/sda-$n-load.txt" || exit 1
      orig=$(r13_tool_out "$id" fw-i2c-rd 4a 1 0a | grep -oE '\b[0-9a-f]{2}\b' | tail -1)
      if [ "$DRY_RUN" != 1 ] && [ -z "$orig" ]; then echo "${CAP_KEY[$b]} $n: cannot read SAA7113 0a"; exit 1; fi
      err=0; mis=0; adv=0
      for i in $(seq 1 "$N"); do
        v=$(printf '%02x' $(( (i * 37) & 255 )))
        r13_tool_out "$id" fw-i2c-wr 4a 0a "$v" >/dev/null 2>&1 || err=$((err+1))
        got=$(r13_tool_out "$id" fw-i2c-rd 4a 1 0a 2>/dev/null | grep -oE '\b[0-9a-f]{2}\b' | tail -1)
        [ "$DRY_RUN" = 1 ] || [ "$got" = "$v" ] || mis=$((mis+1))
        r13_tool_out "$id" fw-i2c-rd 54 1 00 >/dev/null 2>&1 || adv=$((adv+1))   # ADV7179 (counted apart: a box without one NAKs)
        r13_tool_out "$id" fw-i2c-rd f0 8 00 --alt 3 --pa3-low >/dev/null 2>&1 || err=$((err+1))   # FPGA common registers
      done
      r13_tool_out "$id" fw-i2c-wr 4a 0a "${orig:-00}" >/dev/null 2>&1
      r13_summary "${CAP_KEY[$b]} $n: $N loops, I2C errors $err, read-back mismatches $mis, ADV7179 read failures $adv (SAA7113 0a restored to ${orig:-?})"
    done
  done
  echo "Pass: 0 errors and 0 mismatches with acap (SDA 4 mA slow), on every box. acap_sda24 is the reference."
  ;;
aplay)
  # crosstalk-audit 6.1: VPO 47-53,55 at 4 mA slow (aplay, new default) vs 24 mA fast (aplay_vpo24).
  # Playout box (PLAYOUT: 700 or Deluxe) video out -> every capture box's input (CAPTURE).
  SECS="${1:-60}"; STARTS="${2:-10}"; LEAD="${PLAYER_LEAD:-40}"   # LEAD: the player runs this much longer
  R13_DUMP="${R13_DUMP:-0}"                                       # (the capture boxes load acap first)
  r13_roles; r13_show; r13_check_buses acap
  [ -n "$P_ID" ] || { echo "aplay needs a playout box (PLAYOUT=deluxe|700)"; exit 2; }
  failed=0
  for img in "$APL/aplay.rbf" "$APL/aplay_vpo24.rbf"; do
    n=$(basename "$img" .rbf); f="$P_DIR/aplay-$n-$(ts)"
    r13_load "$P_ID" "$P_MODEL" "$img" "$f-load.txt" || exit 1
    r13_playout_config host || exit 1   # SAA CE, VPO off, ADV7179 (S-Video + composite), codec, PIXOE
    r13_tool_log "$f-play.txt" "$P_ID" fw-aplay-out --fill lines --ctrl 12 --secs $((SECS + LEAD)) --alt 2 --pa3-low &
    pp=$!; sleep 3
    r13_capture_all "aplay-$n" "$SECS" "$ACAP/acap.rbf" || { wait $pp; exit 1; }
    prc=0; wait $pp || prc=$?
    r13_summary "$n: player ($P_KEY) rc $prc ($( [ "$DRY_RUN" = 1 ] || grep -m1 RESULT "$f-play.txt" ))"
    if [ "$DRY_RUN" != 1 ] && [ "$R13_SKIPPED" != 1 ]; then
      [ "$prc" -eq 0 ] || failed=$((failed + 1))
      for ((i = 0; i < NCAP; i++)); do
        lf="${CAP_DIR[$i]}/aplay-$n.log"
        why=$(r13_run_valid "$lf") || failed=$((failed + 1))
        r13_summary "$n: capture ${CAP_KEY[$i]} ${CAP_INPUT[$i]}: video lines $(r13_video_lines "$lf"), $(grep -m1 -o 'lines with video): SHORT [0-9]*, LONG [0-9]*' "$lf") $(grep -m1 RESULT "$lf")${why:+ FAILED RUN ($why)}"
      done
    fi
    ok=0
    for s in $(seq 1 "$STARTS"); do      # codec starts: each run starts the AC-link and the codec again
      r13_tool_log "$f-start$s.txt" "$P_ID" fw-aplay-out --fill lines --ctrl 12 --secs 5 --alt 2 --pa3-low && ok=$((ok+1))
    done
    r13_summary "$n: $ok of $STARTS short runs RESULT OK"
    [ "$DRY_RUN" = 1 ] || [ "$ok" -eq "$STARTS" ] || failed=$((failed + 1))
  done
  [ "$failed" -gt 0 ] && r13_summary "aplay: $failed failed run(s) (player exit not 0, a capture box without RESULT OK / video lines, or a codec start not OK)"
  echo "Pass: aplay (4 mA slow) RESULT OK on the player; every capture box RESULT OK with video lines > 0 and"
  echo "0 SHORT / LONG; no horizontal tears on a monitor on S-Video and composite (no frames are saved; with"
  echo "R13_DUMP=1, anacheck --avi FILE BOX/aplay-*.raw writes one capture as AVI); all codec starts OK; no"
  echo "worse than aplay_vpo24. Run once per player model: PLAYOUT=700, then PLAYOUT=deluxe (the 500 / 510"
  echo "have no video out)."
  [ "$failed" -eq 0 ] || exit 1
  ;;
dv)
  # crosstalk-audit 6.2: PCI 24 mA fast (dv, vendor setting) vs 16 mA fast (dv_pci16, Altera's EP1C3 PCI
  # setting). DV_TX sends DV on the FireWire cable to DV_RX (the vendor MarvinPlayoutDV on the Deluxe, or
  # a camera / deck): start it before each run (DV_TX_CMD does it for you).
  SECS="${1:-60}"; ROUNDS="${2:-3}"
  r13_dv_roles
  [ -n "${DV_TX_CMD:-}" ] || echo "note: no DV_TX_CMD: the sender ($DVT_MODEL) must be playing DV for each run; the script waits 10 s before each capture"
  for r in $(seq 1 "$ROUNDS"); do
    for img in "$DVI/dv.rbf" "$DVI/dv_pci16.rbf"; do
      n=$(basename "$img" .rbf); f="$DVR_DIR/dv-$n-r$r-$(ts).txt"
      r13_load "$DVR_ID" "$DVR_MODEL" "$img" "$DVR_DIR/dv-$n-r$r-load.txt" || exit 1
      txp=""
      if [ -n "${DV_TX_CMD:-}" ]; then
        if [ "$DRY_RUN" = 1 ]; then echo "DRY-RUN: $DV_TX_CMD &"; else bash -c "$DV_TX_CMD" > "$DVR_DIR/dv-$n-r$r-tx.txt" 2>&1 & txp=$!; fi
      fi
      [ "$DRY_RUN" = 1 ] || [ -n "$txp" ] || sleep 10
      r13_tool_log "$f" "$DVR_ID" fw-dv-capture --secs "$SECS" --out "$DVR_DIR/dv-$n-r$r"; rc=$?
      printf 'fw-1394 up\nfw-1394 rom other\nfw-1394 reset\nfw-1394 rom other\nfw-1394 reset\nfw-1394 rom other\n' > "$DVR_DIR/dv-rom.txt"
      r13_tool_log "$f.rom" "$DVR_ID" fw-script "$DVR_DIR/dv-rom.txt"; rc2=$?
      [ -n "$txp" ] && { kill "$txp" 2>/dev/null; wait "$txp" 2>/dev/null; }
      if [ "$DRY_RUN" = 1 ]; then continue; fi
      r13_summary "$DVR_KEY $n round $r: capture rc $rc ($(grep -m1 RESULT "$f")), rom/reset script rc $rc2; $(grep -m1 -i 'frames' "$f")"
    done
  done
  echo "Pass: dv_pci16 as clean as dv: RESULT OK, 0 DBC breaks / USB loss, no fault notice (kind 2) or target"
  echo "abort in either; config ROM reads identical. Then decide 24 vs 16 mA (crosstalk-audit 8.4)."
  ;;
*)
  sed -n 2,30p "$0"; exit 2 ;;
esac
