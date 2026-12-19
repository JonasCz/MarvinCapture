#!/usr/bin/env bash
# Hardware round 13, phase 3: DV/HDV playout + virtual deck with the dvout image (design 5).
# Plan and pass criteria: docs/handoff/phase3-dv-playout.md (section 14). Nothing here has run yet.
#
# PRECONDITION: the independent (Fable) review of the dvout image and its host path passed (done
# 2026-12-19; its findings fixed: phase3 section 16), the manifest regenerated after the last dvout build
# (python3 -I scripts/images-manifest.py --check passes) and the tools rebuilt. Only the hash-pinned
# images load (fw-dv-out without --image: fpga/dvout/out/dvout.rbf as the manifest lists it).
#
# Roles (scripts/hw/round13-lib.sh, model[@SELECTOR], SELECTOR = usb:BUS-PORT or the label serial):
#   DV_TX="500"      the box transmitting with dvout (500 | 510 | 700 | 710)
#   DV_RX="deluxe"   the box capturing with the dv image (fw-dv-capture, hardware-proven in round 8)
# One FireWire cable between them. Run each step only if the previous one passed; the script stops at
# the first failure (set -e: a failed load or a failed run ends it).
#
# usage: scripts/hw/round13-dvout.sh [--dry-run] [--conf FILE] [--out DIR] STEP
#   Env: PAL (tests/data/pal60.dv), NTSC (tests/data/dv-ntsc-32k.dv), HDV (tests/data/hdv-20s.m2t),
#        AVC_N (AV/C commands per A/B run, 40)
set -euo pipefail
. "$(dirname "$0")/round13-lib.sh"
r13_init "$@"
set -- "${R13_ARGS[@]+"${R13_ARGS[@]}"}"
step=${1:-help}
PAL=${PAL:-tests/data/pal60.dv}
NTSC=${NTSC:-tests/data/dv-ntsc-32k.dv}
HDV=${HDV:-tests/data/hdv-20s.m2t}
AVC_N=${AVC_N:-40}
DVOUT_IMG="$R13_HERE/fpga/dvout/out/dvout.rbf"
DV_IMG="$R13_HERE/fpga/dv/out/dv.rbf"

case $step in help|-h|--help) sed -n '2,19p' "$0"; echo "steps: 1 2 2ab 3 4 5 6 7 8 9 10 11"; exit 1 ;; esac

DV_TX="${DV_TX:-500}"; DV_RX="${DV_RX:-deluxe}"
r13_dv_roles
TX="$DVT_ID"; TXM="$DVT_MODEL"; RX="$DVR_ID"; RXM="$DVR_MODEL"
[ -n "$TX" ] || r13_die "DV_TX=none: this script needs the dvout box"
case "$TXM" in 500|510|700|710) ;; *) r13_die "DV_TX on a $TXM (dvout needs a 500 / 510 / 700 / 710)" ;; esac
D="$OUT/dvout"; mkdir -p "$D"

# the dvout box: our firmware + power (r13_firmware); fw-dv-out loads the manifest's dvout itself
tx_ready() { r13_firmware "$TX" "$TXM"; }
# the capture box: our firmware + the shipped dv image (stops the script on a failed load)
rx_load() { r13_load "$RX" "$RXM" "$DV_IMG" "$D/$1-rx-load.txt" || r13_die "dv load on $RXM $RX failed (see $D/$1-rx-load.txt)"; }
# fw-dv-out in the background on the dvout box: dvout_bg LOG ARGS...; dvout_wait checks its exit
dvout_bg() { local log="$1"; shift; r13_tool_log "$log" "$TX" fw-dv-out "$@" & DVOUT_PID=$!; }
# a step that dies (r13_die) must not leave fw-dv-out holding the dvout box for the next step (round 13:
# step 6 failed, its fw-dv-out --secs 60 still ran, steps 7 and 8 then could not open the 700)
# (set -e applies inside the trap: a kill of an fw-dv-out that already ended made every such step exit 1;
# the || true keeps the step's own exit status, round 13 Linux 2ab)
trap '{ [ -n "${DVOUT_PID:-}" ] && kill -INT "$DVOUT_PID" 2>/dev/null; wait 2>/dev/null; } || true' EXIT
# dvout_wait LOG TAG [nodata]: nodata = a serve-only step (no PLAY, no connection), where fw-dv-out's
# "RESULT: NO DATA" (exit FDO_EXIT_NODATA) is the expected end (round 13: step 2 stopped there)
dvout_wait() { local rc=0; wait "$DVOUT_PID" || rc=$?
    if [ "$rc" -ne 0 ]; then
        if [ "${3:-}" = nodata ] && grep -q "RESULT: NO DATA" "$1" 2>/dev/null; then :; else r13_die "fw-dv-out failed (exit $rc, see $1)"; fi
    fi
    r13_summary "$2: fw-dv-out $(grep -o 'RESULT: [A-Z ]*' "$1" 2>/dev/null | tail -1)"; }
capture() { local tag="$1"; shift; r13_tool_log "$D/$tag-rx.txt" "$RX" fw-dv-capture "$@" --out "$D/$tag-cap" \
    || r13_die "fw-dv-capture failed (see $D/$tag-rx.txt)"; }
# per-FCP latency (fw-dv-out logs one line per command: "playout: FCP #n ... write response X ms, FCP
# response 0x.. Y ms"): count, max and mean of Y
avc_lat() { [ -f "$1" ] || { printf "(no %s)" "$1"; return 0; }; awk '/playout: FCP #/ { for (i = 1; i <= NF; i++) if ($i == "ms" && $(i-2) ~ /^0x/) { y = $(i-1); n++; s += y; if (y > m) m = y } }
    END { if (n) printf "%d commands, FCP response max %d ms, mean %.1f ms", n, m, s / n; else printf "no FCP lines" }' "$1"; }
# AV/C commands from the capture box to the virtual deck: UNIT INFO and TRANSPORT STATE, AVC_N in all
avc_burst() { local i; for ((i = 0; i < AVC_N; i += 2)); do
    r13_tool "$RX" fw-1394 avc other 01 ff 30 ff ff ff ff ff >> "$1" 2>&1 || true
    r13_tool "$RX" fw-1394 avc other 01 20 d0 7f >> "$1" 2>&1 || true; done; }

case $step in
1)  # Load and identity on the dvout box. PASS: 00-03 = 4d 05 01 01, 20-23 = 44 4f 01 00, 60 = 00, 9d = 00,
    #   40-42 = 00 40 3f (layer off, GNT# high), 3b = 00; SLRD / SLOE low (60 b0 = 0).
    r13_load "$TX" "$TXM" "$DVOUT_IMG" "$D/01-load.txt" || r13_die "dvout load failed (see $D/01-load.txt)"
    for a in "4 00" "4 20" "1 60" "3 40" "1 3b" "3 9d"; do
        # shellcheck disable=SC2086
        r13_tool "$TX" fw-i2c-rd f0 $a --expect-design dvout | tee -a "$D/01-regs.txt"
    done
    ;;
2)  # PCI + link regression over the drain (no streaming): link up, the capture box (dv image) reads our ROM
    #   and sends AV/C. PASS: link_init ok, 2 nodes, GUID published, drain pop count continuous (0 gaps),
    #   0 entry failures, ROM 38/38 both ways, AV/C UNIT INFO answered by our virtual deck (not a timeout),
    #   every "playout: FCP #" line < 100 ms, "ev" (9d) and "target retries" (3d) in the status stay low.
    tx_ready; rx_load 02
    dvout_bg "$D/02-tx.txt" "$PAL" --secs 25
    sleep 6
    r13_tool_log "$D/02-rx-rom.txt" "$RX" fw-1394 rom other
    r13_tool_log "$D/02-rx-avc.txt" "$RX" fw-1394 avc other 01 ff 30 ff ff ff ff ff
    dvout_wait "$D/02-tx.txt" "step 2" nodata
    r13_summary "step 2: AV/C $(avc_lat "$D/02-tx.txt")"
    ;;
2ab) # FCP latency A/B (review S2, owner: measure first): the tunnel's RAM-write batching off (A) and on
    #   (B, --fcp-batch: up to 5 entries per queue-port I2C write), AVC_N commands each, the deck stopped.
    #   Record: per-command write-response / FCP-response ms (fw-dv-out's "playout: FCP #" lines), the
    #   batch counters at the end. PASS (A): every FCP response < 100 ms. B is kept for the decision only if
    #   it is faster AND shows 0 bad reply records ("reply record ... status") and 0 batch failures.
    tx_ready; rx_load 2ab
    for v in A B; do
        extra=(); [ "$v" = B ] && extra=(--fcp-batch)
        dvout_bg "$D/2ab-$v-tx.txt" "$PAL" --secs $((10 + AVC_N)) "${extra[@]+"${extra[@]}"}"
        sleep 6
        : > "$D/2ab-$v-rx.txt"; avc_burst "$D/2ab-$v-rx.txt"
        dvout_wait "$D/2ab-$v-tx.txt" "step 2ab $v" nodata
        r13_summary "step 2ab $v${extra[*]+ ${extra[*]}}: $(avc_lat "$D/2ab-$v-tx.txt")"
    done
    ;;
3)  # IT alone, local broadcast connection, nobody capturing: the context runs, writebacks come.
    # PASS: first data writeback timeStamp == S (cycleMatch honoured: question 2), 71 (writebacks with an
    #   event other than ack_complete, not freed) = 0, 7e (odd fetches / stray writes) = 0, 64 b7 (overrun)
    #   = 0, 81 (blocks in flight) <= 5 (fetch depth: question 4), underruns 0 while the file plays, framing
    #   0, RESULT OK. "the FW3226 writes no IT status" (question 3) = FAIL: stop, the image needs the
    #   free-on-fetch fallback (owner: wait for this result).
    tx_ready
    dvout_bg "$D/03-tx.txt" "$PAL" --channel 63 --play --secs 10
    dvout_wait "$D/03-tx.txt" "step 3"
    ;;
4|5|9) # Playout captured by the other box (dv image), script mode on channel 63: 4 DV PAL, 5 DV NTSC, 9 HDV.
    # PASS 4: the captured frames byte-identical to the file's (per-frame MD5, as round 8), 0 DBC breaks,
    #   0 underruns on the dvout box, ~25.0 frames/s. 5: 150/150 frames identical, 29.97 frames/s; the
    #   receiver accepts the NTSC SYT with its cycle offset (pout_cip dv_syt). 9: TS packets with sync 0x47,
    #   continuity counters continuous, the decoded pictures equal the file's.
    case $step in 4) f="$PAL"; s=40; c=30 ;; 5) f="$NTSC"; s=12; c=8 ;; *) f="$HDV"; s=25; c=20 ;; esac
    [ "$DRY_RUN" = 1 ] || [ -f "$f" ] || r13_die "no $f"
    tx_ready; rx_load "0$step"
    dvout_bg "$D/0$step-tx.txt" "$f" --channel 63 --play --secs $s
    sleep 4
    capture "0$step" --channel 63 --secs $c
    dvout_wait "$D/0$step-tx.txt" "step $step"
    ;;
6)  # Virtual deck: the dvout box serves, the capture box finds it (oMPR), connects oPCR[0] (p2p) and drives it
    # with AV/C PLAY / STOP (fw-dv-capture --play). PASS: oPCR connected, PLAY / STOP ACCEPTED, every FCP
    #   response < 100 ms, the frames identical from the tape position, the stream stops on STOP; 71 = 0.
    tx_ready; rx_load 06
    dvout_bg "$D/06-tx.txt" "$PAL" --secs 60
    sleep 6
    capture 06 --play --secs 20
    dvout_wait "$D/06-tx.txt" "step 6"
    r13_summary "step 6: AV/C $(avc_lat "$D/06-tx.txt")"
    ;;
7)  # Forced underruns: the OUT writer pauses 5 / 20 ms once a second.
    # PASS: underruns counted (6c) ~ pause / 125 us each time, debt repaid (70 back to 0 within ~1 s for PAL),
    #   skipped (6e) = underruns, the capture shows NO lost or damaged frame (empty packets only delay data),
    #   DBC continuous, framing 0; "ev" / "target retries" in the status: no event FIFO stall.
    tx_ready; rx_load 07
    for ms in 5 20 zl; do
        extra=(--stall-ms "$ms"); [ "$ms" = zl ] && extra=(--stall-ms 20 --zero-len --no-debt)   # question 6
        dvout_bg "$D/07-$ms-tx.txt" "$PAL" --channel 63 --play --secs 20 "${extra[@]}"
        sleep 4
        capture "07-$ms" --channel 63 --secs 15
        dvout_wait "$D/07-$ms-tx.txt" "step 7 $ms"
    done
    ;;
8)  # Bus reset mid-stream, issued by the capturing process itself (--bus-reset-at: a second process opening the
    # capture box would raise PA3 and reset its image). PASS: the dvout stream recovers (or the deck stops
    #   and restarts per the plug rules), no layer fault, no IT context dead, the capture resumes, 71 = 0.
    tx_ready; rx_load 08
    dvout_bg "$D/08-tx.txt" "$PAL" --secs 40
    sleep 6
    capture 08 --play --secs 25 --bus-reset-at 10
    dvout_wait "$D/08-tx.txt" "step 8"
    ;;
10) # Reference (only to compare numbers): a Deluxe's vendor virtual deck captured with dv, as round 8's step 5
    # (playout.md, phase2-dv-capture.md 13.1).
    echo "on the Deluxe (vendor firmware): MarvinPlayoutDV -d DELUXE $PAL ; on the capture box: fw-dv-capture --play"
    ;;
11) # Later, with the owner: a DV camcorder in VTR / DV-in mode as the receiver (record from our stream),
    # and a camcorder or a PC (dvgrab / Windows MSDV) as the controller of the virtual deck.
    echo "manual: camcorder DV-in: fw-dv-out FILE --channel 63 --play; controller: fw-dv-out FILE (serve)"
    ;;
*)  sed -n '2,19p' "$0"; echo "steps: 1 2 2ab 3 4 5 6 7 8 9 10 11"; exit 1 ;;
esac
