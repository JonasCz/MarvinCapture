#!/usr/bin/env bash
# The aplay video line coding (docs/handoff/aplay-image.md 3.5) on hardware: A/B on the same image.
# The playout box (PLAYOUT, 700 or Deluxe, the shipped aplay.rbf) sends fw-aplay-out's generated
# picture + tone with the video lines uncoded (A: --raw-video) and coded (B); the capture box (CAPTURE,
# one box) records each with acap (--yuv). Then aplay_ab_compare.py compares B with A against A's own
# noise floor, and the player's summaries give the bytes sent (USB bandwidth before / after), the
# FPGA's packet count and framing error (RESULT OK). Optional third step (APP=1): the app's playout
# path (tests/hw/aplay_playcheck: pin_playout_* with the A/V sync clip, and FILE=PATH a file) while
# the capture box records.
#
# Usage: PLAYOUT=700 CAPTURE=500:svideo tests/hw/aplay-vcode-ab.sh [--out DIR] [SECS]   (default 12 s)
#   STD=pal|ntsc, TOOL, PLAYCHECK (default build/<os>/core/aplay_playcheck), APP=1, FILE=...
# Nothing writes an EEPROM. Captures (~0.8 MB a frame) are deleted after the comparison unless KEEP=1.
set -u
. "$(dirname "$0")/../../scripts/hw/round13-lib.sh"
r13_init "$@"
set -- ${R13_ARGS[@]+"${R13_ARGS[@]}"}
SECS="${1:-12}"; LEAD="${PLAYER_LEAD:-25}"
ACAP="$R13_HERE/fpga/acap/out/acap.rbf"
r13_roles; r13_show; r13_check_buses acap
[ -n "$P_ID" ] || { echo "needs a playout box (PLAYOUT=700|deluxe)"; exit 2; }
[ "$NCAP" -eq 1 ] || { echo "needs exactly one capture box (CAPTURE=500:svideo)"; exit 2; }
R13_DUMP=0   # no transfer dumps: the --yuv frames are compared (deleted afterwards)
ntsc=""; [ "$STD" = ntsc ] && ntsc=--ntsc
failed=0
r13_playout_load || exit 1
for m in raw coded; do
    f="$P_DIR/vcode-$m"
    flag=(); [ "$m" = raw ] && flag=(--raw-video)
    r13_playout_config host || exit 1
    r13_tool_log "$f-play.txt" "$P_ID" fw-aplay-out --fill lines --ctrl 12 ${flag[@]+"${flag[@]}"} \
        --secs $((SECS + LEAD)) --alt 2 --pa3-low &
    pp=$!; sleep 3
    r13_capture_all "vcode-$m" "$SECS" "$ACAP" --yuv || { wait $pp; exit 1; }
    prc=0; wait $pp || prc=$?
    [ "$DRY_RUN" = 1 ] && continue
    r13_summary "$m: player rc $prc: $(grep -m1 '^Host:' "$f-play.txt")"
    r13_summary "$m: $(grep -m1 '^Video:' "$f-play.txt")"
    r13_summary "$m: $(grep -m1 '^FPGA:' "$f-play.txt") $(grep -m1 RESULT "$f-play.txt")"
    lf="${CAP_DIR[0]}/vcode-$m.log"
    why=$(r13_run_valid "$lf") || failed=$((failed + 1))
    r13_summary "$m: capture ${CAP_KEY[0]} ${CAP_INPUT[0]}: video lines $(r13_video_lines "$lf") $(grep -m1 RESULT "$lf")${why:+ FAILED RUN ($why)}"
    [ "$prc" -eq 0 ] || failed=$((failed + 1))
done
if [ "$DRY_RUN" != 1 ]; then
    A="${CAP_DIR[0]}/vcode-raw.yuv"; B="${CAP_DIR[0]}/vcode-coded.yuv"
    python3 -I "$R13_HERE/tests/hw/aplay_ab_compare.py" "$A" "$B" $ntsc > "$OUT/vcode-compare.txt" 2>&1 || failed=$((failed + 1))
    while read -r l; do r13_summary "compare: $l"; done < "$OUT/vcode-compare.txt"
    [ "${KEEP:-0}" = 1 ] || rm -f "$A" "$B" "${CAP_DIR[0]}"/vcode-*.avi "${CAP_DIR[0]}"/vcode-*.wav
fi
if [ "${APP:-0}" = 1 ]; then
    PC="${PLAYCHECK:-$R13_HERE/build/linux-x86_64/core/aplay_playcheck}"
    for src in clip ${FILE:+file}; do
        args=(--secs $((SECS + LEAD))); [ "$src" = file ] && args=(--file "$FILE")
        [ "$STD" = ntsc ] && [ "$src" = clip ] && args+=(--ntsc)
        if [ "$DRY_RUN" = 1 ]; then echo "DRY-RUN: $PC -d $P_ID ${args[*]}"; continue; fi
        "$PC" -d "$P_ID" "${args[@]}" > "$P_DIR/vcode-app-$src.txt" 2>&1 &
        pp=$!; sleep 8
        r13_capture_all "vcode-app-$src" "$SECS" "$ACAP" || { wait $pp; exit 1; }
        prc=0; wait $pp || prc=$?
        r13_summary "app $src: rc $prc: $(grep -E '^(PASS|FAIL)' "$P_DIR/vcode-app-$src.txt")"
        lf="${CAP_DIR[0]}/vcode-app-$src.log"
        r13_summary "app $src: capture video lines $(r13_video_lines "$lf") $(grep -m1 RESULT "$lf")"
        [ "${KEEP:-0}" = 1 ] || rm -f "${CAP_DIR[0]}"/vcode-app-*.avi "${CAP_DIR[0]}"/vcode-app-*.wav
        [ "$prc" -eq 0 ] || failed=$((failed + 1))
    done
fi
echo "Pass: both player runs RESULT OK (FPGA read every packet, no framing error); the coded run sends fewer"
echo "bytes; the capture of B within the noise floor of A (compare RESULT OK); app runs PASS (no underrun"
echo "while playing). Look at the picture on a monitor too (no torn or garbage lines)."
[ "$failed" -eq 0 ] || exit 1
