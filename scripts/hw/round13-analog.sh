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
#            samples (PAL), every field 312 / 313 lines, araw 281.25 pairs per sample; and the content
#            (a black / silent player fails): acap luma spread (p95 - p5, median frame) >= STABLE_MIN_LUMA
#            (100; bars ~150, black ~2) and chroma >= STABLE_MIN_CHROMA (20; bars ~82); acap and araw:
#            the louder channel >= STABLE_MIN_AUDIO_DB dBFS RMS (-40; the tone ~-21, silence ~-70) in
#            >= STABLE_MIN_AUDIO_PCT % of 10 ms windows (99). araw's picture is not checked (no decoder)
#   vcr      the VCR comparison (handoff-2026-12-18 section 3.3): the same tape section on acap, acap_pll,
#            araw, araw_pll (rewind between runs); per capture box the four runs side by side (anacheck)
#            (the VCR feeds the capture boxes: S-Video to one, composite to the other, if it has both)
#   stop     acap while the source is stopped / restarted / unplugged by hand (STOPS=n, default 2):
#            every slot delivered, 0 audio jumps / fill / packet loss, sync losses = n per box
#   avsync   playout counter + flash every 50 frames + beep in flash frames (aplay 21 = 23) into every
#            capture box: the A/V offset of the chain per box. Pass = flashes within 1 of SECONDS x fps /
#            AV_PERIOD (50, aplay register 34), every flash paired with one beep and no beep left over
#            (av_unpaired_* = 0; at most AV_MAX_EDGE (2) cut by the capture's start / end), |mean offset|
#            <= AV_MAX_OFFSET_MS (2 ms; the codecs' DAC + ADC delay ~1 ms, a guess), spread (max - min)
#            <= AV_MAX_SPREAD samples (2), and at most AV_MAX_SPIKES single-sample clicks in the audio
#            (anacheck audio_spikes; 0: the 2026-12-19 run had 12 full-scale ones in 30 s; a click is a
#            capture fault too) and 0 mid-stream AC-link error records (aclink_errors)
#   aclink   AC-link slips (acap-image.md 16.5): grey + tone VPO on / off, bars on ACLINK_IMG (default
#            acap_acd: .acd evidence files; acap: the fix, clicks from the wav), no dumps unless R13_DUMP=1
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
# pass criteria (environment or --conf): stable content, avsync (see STEP above)
STABLE_MIN_LUMA="${STABLE_MIN_LUMA:-100}"
STABLE_MIN_CHROMA="${STABLE_MIN_CHROMA:-20}"
STABLE_MIN_AUDIO_DB="${STABLE_MIN_AUDIO_DB:--40}"
STABLE_MIN_AUDIO_PCT="${STABLE_MIN_AUDIO_PCT:-99}"
AV_PERIOD="${AV_PERIOD:-50}"
AV_MAX_OFFSET_MS="${AV_MAX_OFFSET_MS:-2}"
AV_MAX_SPREAD="${AV_MAX_SPREAD:-2}"
AV_MAX_EDGE="${AV_MAX_EDGE:-2}"
AV_MAX_SPIKES="${AV_MAX_SPIKES:-0}"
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
    r13_tool "$id" fw-i2c-rd f0 8 00 --expect-design acap 2>&1 | tee "$d/first-regs.txt"   # 4d 02 ...: magic, design 2
    r13_tool "$id" fw-i2c-rd 4a 1 00 2>&1 | tee -a "$d/first-regs.txt"   # SAA7113 version register
    local save="$CAPTURE"
    CAPTURE="510@$id:${CAP_INPUT[$k]}"
    r13_roles
    # a live source (round 13: first510 captured with the player stopped and still passed): bars from the
    # playout box, or the owner's source with PLAYOUT=none
    if [ -n "${P_ID:-}" ]; then r13_playout_setup bars || fail=1; fi
    R13_IN_FIRST510=1
    r13_capture_all first510 10 "$ACAP" || fail=1
    R13_IN_FIRST510=0
    # the tool's own verdict must be OK (since c853937 a capture without an input signal is CHECK)
    if [ "$DRY_RUN" != 1 ] && ! grep -q "^RESULT: OK" "${CAP_DIR[0]}/first510.log"; then
        r13_log "FAIL: first510 capture: $(grep '^RESULT' "${CAP_DIR[0]}/first510.log" | tail -1)"; fail=1
    fi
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
        --eq spf_bad=0 --eq spf5_bad=0 --eq fields_odd=0 --eq repeated=0 --eq damaged=0 \
        --min luma_range="$STABLE_MIN_LUMA" --min chroma="$STABLE_MIN_CHROMA" \
        --min audio_db="$STABLE_MIN_AUDIO_DB" --min audio_active_pct="$STABLE_MIN_AUDIO_PCT" || fail=1
    r13_check_buses araw
    r13_capture_all stable-araw "$s" "$ARAW" --coder on
    r13_check_all stable-araw --eq slips=0 --eq clk=0 --eq raw_long=0 --eq raw_stray=0 --eq phase_changes=0 \
        --eq packets_lost=0 --eq audio_fill=0 --max pairs_per_sample=281.26 \
        --min audio_db="$STABLE_MIN_AUDIO_DB" --min audio_active_pct="$STABLE_MIN_AUDIO_PCT" || fail=1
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

# AC-link bit slips under VPO switching (acap-image.md section 16): the frame-counter field (mid-grey, the
# worst case for VPO) with the 1 kHz tone (every slip a click), acap SECS s; the same with the capture box's
# SAA7113 VPO off (--saa-reg 11=04: no video, the trigger gone); then bars + tone. Judged per run by the
# core's click counter (anacheck audio_spikes = L + R, section 16.4 rule over every received sample, and
# aclink_errors = mid-stream codec-not-ready / invalid records): pass = AV_MAX_SPIKES (0) clicks and 0
# AC-link errors in every run. Before the HDL fix the 500's grey run fails (11-14 per 30-120 s); VPO off and
# bars give 0. (av_spikes counts only rejected beep candidates: under a continuous tone it says 0.)
step_spikes() {
    local s="${SECS:-120}" tag
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap $((s * 3))
    r13_playout_setup grey-tone
    r13_capture_all spikes-grey "$s" "$ACAP"
    r13_capture_all spikes-vpooff "$s" "$ACAP" --saa-reg 11=04
    r13_playout_config bars
    r13_capture_all spikes-bars "$s" "$ACAP"
    r13_log "spikes pass: audio_spikes <= $AV_MAX_SPIKES and aclink_errors = 0 in every run"
    for tag in spikes-grey spikes-vpooff spikes-bars; do
        r13_check_all "$tag" --max audio_spikes="$AV_MAX_SPIKES" --eq aclink_errors=0 || fail=1
    done
}

# AC-link evidence and fix check (acap-image.md section 16.5): grey + tone (the worst case) SECS s with VPO
# on, VPO off (--saa-reg 11=04), then bars, on ACLINK_IMG. The acap_acd image (default) also writes
# DIR/TAG.acd (--acd-out: per sample the IFCLK interval, the sampler's rises and the extra BIT_CLK edges
# it ignored); scripts/hw/aclink-acd.py reads it (short frames, clicks on short frames) or, for any other
# image (ACLINK_IMG=.../acap.rbf: the fix), the wav (clicks; register 3f in the log: edges ignored).
# Transfer dumps only with R13_DUMP=1 (default off here: 3 runs x SECS of ~1.3 GB a minute).
step_aclink() {
    local s="${SECS:-120}" img="${ACLINK_IMG:-$IMG/acap_acd.rbf}" tag i acd=()
    R13_DUMP="${R13_DUMP:-0}"
    case "$(basename "$img")" in acap_acd*) acd=(--acd-out "{BASE}.acd") ;; esac
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap $((s * 3))
    r13_playout_setup grey-tone
    r13_capture_all aclink-grey "$s" "$img" ${acd[@]+"${acd[@]}"}
    r13_capture_all aclink-vpooff "$s" "$img" --saa-reg 11=04 ${acd[@]+"${acd[@]}"}
    r13_playout_config bars
    r13_capture_all aclink-bars "$s" "$img" ${acd[@]+"${acd[@]}"}
    for tag in aclink-grey aclink-vpooff aclink-bars; do
        for ((i = 0; i < NCAP; i++)); do
            local base="${CAP_DIR[$i]}/$tag" f
            f="$base.wav"; [ ${#acd[@]} -gt 0 ] && f="$base.acd"
            [ "$DRY_RUN" = 1 ] && { echo "DRY-RUN: aclink-acd.py $f"; continue; }
            python3 "$(dirname "$0")/aclink-acd.py" "$f" > "$base.aclink" 2>&1
            r13_summary "$(printf '%-24s %-14s %s | %s' "${CAP_KEY[$i]}" "$tag" \
                "$(grep -E '^clicks|^short frames|^clicks on|^extra' "$base.aclink" | tr '\n' ' ')" \
                "$(grep -E 'AC-link: |^Audio: ' "$base.log" | tr '\n' ' ')")"
        done
    done
}

step_avsync() {
    local s="${SECS:-60}"
    r13_roles; r13_show; r13_check_buses acap; r13_check_disk acap "$s"
    r13_playout_setup flash
    r13_capture_all avsync "$s" "$ACAP"
    # expected flashes: SECONDS x fps / period, +-1 (the capture's phase, its start / stop edges)
    local lo hi pmin off
    read -r lo hi < <(awk -v s="$s" -v p="$AV_PERIOD" -v n="$([ "$STD" = ntsc ] && echo 1 || echo 0)" \
        'BEGIN { e = s * (n ? 30000 / 1001 : 25) / p; lo = int(e) - 1; if (lo < 1) lo = 1;
                 hi = int(e) + (e > int(e) ? 2 : 1); print lo, hi }')
    pmin=$((lo - AV_MAX_EDGE)); [ "$pmin" -lt 1 ] && pmin=1
    off="$(awk -v m="$AV_MAX_OFFSET_MS" 'BEGIN { print m * 48 }')"   # samples at 48 kHz
    r13_log "avsync pass: flashes $lo..$hi, pairs >= $pmin, unpaired 0, edge <= $AV_MAX_EDGE, |offset| <= $off samples ($AV_MAX_OFFSET_MS ms), spread <= $AV_MAX_SPREAD, clicks <= $AV_MAX_SPIKES, AC-link errors 0"
    r13_check_all avsync --avsync --min av_flashes="$lo" --max av_flashes="$hi" --min av_pairs="$pmin" \
        --eq av_unpaired_flashes=0 --eq av_unpaired_beeps=0 --max av_edge="$AV_MAX_EDGE" \
        --max av_offset_abs="$off" --max av_spread="$AV_MAX_SPREAD" --max audio_spikes="$AV_MAX_SPIKES" \
        --eq aclink_errors=0 || fail=1
}

case "$STEP" in
    devices) step_devices ;;
    first510) step_first510 || fail=1 ;;
    stable) step_stable ;;
    vcr) step_vcr ;;
    stop) step_stop ;;
    avsync) step_avsync ;;
    spikes) step_spikes ;;
    aclink) step_aclink ;;
    all) step_devices; step_stable; step_avsync ;;
    *) sed -n '/^#   scripts/,/^set -u/p' "$0" | sed 's/^# \{0,1\}//' | grep -v '^set -u'; exit 2 ;;
esac
[ "$fail" -eq 0 ] && r13_summary "PASS ($STEP)" || r13_summary "FAIL ($STEP)"
exit "$fail"
