#!/usr/bin/env bash
# Round 13, package E: the analog engine (docs/handoff/analog-engine.md section 7) on real captures,
# with one playout box and several capture boxes at once (scripts/hw/round13-lib.sh: roles, box
# selection, USB bus check, per-box directories, common start, dry run).
#
#   scripts/hw/round13-analog.sh [--dry-run] [--conf FILE] [--out DIR] STEP [SECONDS]
#
# Roles (environment or --conf FILE):  PLAYOUT=deluxe|700[@SEL]   CAPTURE="500:svideo 510:composite"
#   STD=pal|ntsc. SEL = usb:BUS-PORT... or the label serial. Cabling: the playout box's S-Video out to the
#   S-Video capture box, its composite out to the composite one, its audio out to both (a Y cable).
#
# Captures go through MarvinFpgaTool fw-acap-capture --raw (every USB transfer dumped) and are checked
# with anacheck (the app's capture assembly run offline on the dump). Nothing writes any EEPROM; images
# load through the manifest + lint gates.
#
# STEP:
#   devices  the roles resolved to units, their USB buses, the bandwidth check; nothing is loaded
#   first510 first contact with a 510-USB (CAPTURE must name it): see the list below
#   stable   playout bars + tone; acap, then araw (coded), on every capture box at once:
#            pass = 0 LONG, 0 CLK, 0 sync losses, 0 SLIP, 0 packets lost, 0 audio fill, every frame 1920
#            samples (PAL), every field 312 / 313 lines, araw 281.25 pairs per sample
#   vcr      the VCR comparison (handoff-2026-12-18 section 3.3): the same tape section on acap, acap_pll,
#            araw, araw_pll (rewind between runs); per capture box the four runs side by side (anacheck)
#            (the VCR feeds the capture boxes: S-Video to one, composite to the other, if it has both)
#   stop     acap while the source is stopped / restarted / unplugged by hand (STOPS=n, default 2):
#            every slot delivered, 0 audio jumps / fill / packet loss, sync losses = n per box
#   avsync   playout counter + flash every 50 frames + beep in flash frames (aplay 21 = 23) into every
#            capture box: the A/V offset of the chain per box (pass (guess): |offset| < 2 ms, spread <= 2
#            samples; the codecs' DAC + ADC delay ~1 ms (guess))
#   all      devices, stable, avsync (the VCR steps need the owner at the VCR)
#
# Untested on the 510-USB (PID 0223, the 710 without video out), what first510 checks in order:
#   1. our firmware takeover without re-enumeration (as on the 500 / 700; the 510's descriptors were
#      never compared: fw-load refuses on a difference, then stop and report)
#   2. the PID 0223 path in the core and the tool (model table: supported, untested)
#   3. POWER on PA1 (as the 500), IFCLK 48 MHz with PRST# held
#   4. the same FPGA pinout as the 500 (pinmon showed it on 500 / 700 / Deluxe; not on the 510):
#      acap's registers answer (magic 4D, design 2), the SAA7113 at 4a, the codec at the AC-link
#   5. a 10 s acap capture on its input, anacheck clean
#   No vendor-firmware restore without a replug: fx2-restore-vendor refuses the 510 (no EEPROM dump).
#   When all pass it writes OUT/510-SERIAL/first510.ok; every other step (and the other round-13 scripts)
#   refuses to load anything onto that 510 without it (R13_510_OK=1 overrides).
# Every check also needs video: a box with 0 lines with video (araw: 0 records) fails.
set -u
. "$(dirname "$0")/round13-lib.sh"
r13_init "$@"
set -- ${R13_ARGS[@]+"${R13_ARGS[@]}"}
STEP="${1:-}"
SECS="${2:-}"
ACAP="${ACAP:-$IMG/acap.rbf}"
ACAP_PLL="${ACAP_PLL:-$IMG/acap_pll.rbf}"
ARAW="${ARAW:-$IMG/araw.rbf}"
ARAW_PLL="${ARAW_PLL:-$IMG/araw_pll.rbf}"
fail=0

step_devices() {
    r13_roles
    r13_show
    r13_check_buses acap
}

step_first510() {
    r13_roles
    local i k=-1
    for ((i = 0; i < NCAP; i++)); do [ "${CAP_MODEL[$i]}" = 510 ] && k=$i; done
    [ "$k" -ge 0 ] || r13_die "first510: no 510 in CAPTURE (e.g. CAPTURE=\"510:composite\")"
    local id="${CAP_ID[$k]}" d="${CAP_DIR[$k]}"
    r13_log "== first contact, 510 $id (logs in $d)"
    [ "$DRY_RUN" = 1 ] || rm -f "$d/first510.ok"   # written again only when this run passes
    r13_tool "$id" fw-probe 2>&1 | tee "$d/first-probe-vendor.txt"
    r13_tool "$id" fw-load --full --yes 2>&1 | tee "$d/first-load.txt" || { r13_log "FAIL: takeover (see first-load.txt)"; return 1; }
    r13_tool "$id" fw-probe 2>&1 | tee "$d/first-probe-ours.txt"
    [ "$DRY_RUN" = 1 ] || grep -q "Firmware: ours" "$d/first-probe-ours.txt" || { r13_log "FAIL: our firmware does not answer"; return 1; }
    r13_tool "$id" fw-info 2>&1 | tee "$d/first-info.txt"
    r13_tool "$id" fw-power up 2>&1 | tee -a "$d/first-info.txt"
    r13_tool "$id" fw-fpga-load "$ACAP" 2>&1 | tee "$d/first-fpga.txt" || { r13_log "FAIL: acap load"; return 1; }
    r13_tool "$id" fw-i2c-rd f0 8 00 2>&1 | tee "$d/first-regs.txt"      # 4d 02 ...: magic, design 2
    r13_tool "$id" fw-i2c-rd 4a 1 00 2>&1 | tee -a "$d/first-regs.txt"   # SAA7113 version register
    local save="$CAPTURE"
    CAPTURE="510@$id:${CAP_INPUT[$k]}"
    r13_roles
    R13_IN_FIRST510=1
    r13_capture_all first510 10 "$ACAP" || fail=1
    R13_IN_FIRST510=0
    r13_check_all first510 --eq packets_lost=0 --eq audio_jumps=0 --eq spf_bad=0 || fail=1
    CAPTURE="$save"
    # the marker the other steps need before they load anything onto this 510 (r13_gate_510)
    if [ "$fail" -eq 0 ] && [ "$DRY_RUN" != 1 ]; then
        echo "first510 passed $(date)" > "$d/first510.ok"; r13_log "510: first contact passed: $d/first510.ok written"
    elif [ "$fail" -ne 0 ]; then
        rm -f "$d/first510.ok"; r13_log "510: first contact failed: no first510.ok (the other steps refuse this 510)"
    fi
    r13_log "510: replug it to get the vendor firmware back (fx2-restore-vendor has no EEPROM dump for it)"
}

step_stable() {
    local s="${SECS:-300}"
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap "$s"
    r13_playout_setup bars
    r13_capture_all stable-acap "$s" "$ACAP"
    r13_check_all stable-acap --eq long=0 --eq clk=0 --eq sync_losses=0 --eq packets_lost=0 --eq audio_fill=0 \
        --eq spf_bad=0 --eq spf5_bad=0 --eq fields_odd=0 --eq repeated=0 --eq damaged=0 || fail=1
    r13_check_buses araw
    r13_capture_all stable-araw "$s" "$ARAW" --coder on
    r13_check_all stable-araw --eq slips=0 --eq clk=0 --eq raw_long=0 --eq raw_stray=0 --eq phase_changes=0 \
        --eq packets_lost=0 --eq audio_fill=0 --max pairs_per_sample=281.26 || fail=1
}

step_vcr() {
    local s="${SECS:-600}" name img extra
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap $((s * 4))
    for pair in "acap:$ACAP" "acap_pll:$ACAP_PLL" "araw:$ARAW" "araw_pll:$ARAW_PLL"; do
        name="${pair%%:*}"; img="${pair#*:}"
        [ "$DRY_RUN" = 1 ] || read -r -p "Rewind the tape to the marked start, press PLAY, then Enter for $name: " _
        extra=(); [ "${name#araw}" != "$name" ] && extra=(--coder on)
        r13_capture_all "vcr-$name" "$s" "$img" ${extra[@]+"${extra[@]}"} || fail=1
    done
    local i
    for ((i = 0; i < NCAP; i++)); do
        local d="${CAP_DIR[$i]}" v
        if [ "$DRY_RUN" != 1 ]; then
            for name in acap acap_pll araw araw_pll; do   # a run without video would compare as clean
                v="$(r13_video_lines "$d/vcr-$name.log")"
                [ -n "$v" ] && [ "$v" -gt 0 ] || { r13_summary "${CAP_KEY[$i]} vcr-$name: NO VIDEO (video lines ${v:-?})"; fail=1; }
            done
        fi
        r13_log "== VCR comparison, ${CAP_KEY[$i]} (${CAP_INPUT[$i]})"
        if [ "$DRY_RUN" = 1 ]; then echo "DRY-RUN: $ANACHECK --std $STD --minutes $d/vcr-{acap,acap_pll,araw,araw_pll}.raw"; continue; fi
        "$ANACHECK" --std "$STD" --minutes "$d/vcr-acap.raw" "$d/vcr-acap_pll.raw" "$d/vcr-araw.raw" "$d/vcr-araw_pll.raw" \
            | tee "$d/vcr-compare.txt"
    done
    r13_log "Compare per hour: LONG (acap) / SLIP (araw), CLK (lock drops, _pll), sync losses, frames with a"
    r13_log "sample count other than 1920, fields not 312/313. Ship the clocking with fewer of each."
}

step_stop() {
    local s="${SECS:-120}"
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap "$s"
    r13_log "During the capture: STOP the source for ~5 s, PLAY again; pull the video cable for ~5 s, plug"
    r13_log "it back; pass the number of interruptions as STOPS=n (default 2)."
    r13_capture_all stop "$s" "$ACAP"
    r13_check_all stop --eq sync_losses="${STOPS:-2}" --eq audio_jumps=0 --eq audio_fill=0 --eq packets_lost=0 || fail=1
}

step_avsync() {
    local s="${SECS:-60}"
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap "$s"
    r13_playout_setup flash
    r13_capture_all avsync "$s" "$ACAP"
    r13_check_all avsync --avsync || fail=1
}

case "$STEP" in
    devices) step_devices ;;
    first510) step_first510 || fail=1 ;;
    stable) step_stable ;;
    vcr) step_vcr ;;
    stop) step_stop ;;
    avsync) step_avsync ;;
    all) step_devices; step_stable; step_avsync ;;
    *) sed -n '/^#   scripts/,/^set -u/p' "$0" | sed 's/^# \{0,1\}//' | grep -v '^set -u'; exit 2 ;;
esac
[ "$fail" -eq 0 ] && r13_summary "PASS ($STEP)" || r13_summary "FAIL ($STEP)"
exit "$fail"
