#!/bin/sh
# Runs the acap benches (fpga/sim/tb_acap.v) with iverilog and checks each with check_acap.py.
# Stimulus from the local captures in decode/captures (not in git; benches whose input is missing
# are skipped and reported). Output in fpga/sim/out/acap_*/. IFCLK 48 MHz unless noted. Takes
# ~15-20 minutes for all; `run_acap.sh quick` runs only the generator and the raw bench,
# `run_acap.sh diag` only the acap_diag benches (DIAG = 1: check_acapdiag.py, plus check_acap.py
# when no LLC fault is injected), `run_acap.sh coder` only the line-coder benches (coder_*: the records are decoded by the host
# parser, acap_packets (tests/engine/acap_packets.c), which also re-encodes every coded record with the reference
# encoder and requires the FPGA's bytes exactly; compare_ctrace.py checks the coder's per-sample
# x / p / k / z against the reference; check_acap.py then checks the decoded payloads against the
# stimulus as for uncoded records). The host tool is built in build/wip-acap-host (ACAP_HOST_BUILD=dir:
# another) if missing.
# `run_acap.sh aclink` only the AC-link benches (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk: runts on BIT_CLK at the FPGA
# pin, BIT_CLK duty / jitter, the codec's setup / hold; check_aclink.py, plus check_acap.py where the
# audio must stay bit-exact).
#   fpga/sim/run_acap.sh [quick|coder|diag|aclink] [only NAME]
set -u
here="$(cd "$(dirname "$0")" && pwd)"
c="$here/../common"
a="$here/../acap"
cap="$here/../../decode/captures"
IV="${IVERILOG:-iverilog}"; VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
mkdir -p "$here/out"
fail=0; summary=""
result() { if [ "$2" -eq 0 ]; then summary="$summary
PASS  $1"; else summary="$summary
FAIL  $1"; fail=1; fi; }

only=""
[ "${1:-}" = "only" ] && only="${2:-}"
[ "${2:-}" = "only" ] && only="${3:-}"
root="$here/../.."
HB="${ACAP_HOST_BUILD:-$root/build/wip-acap-host}"     # the host tool's build dir (parallel agents: their own)
HOST="${ACAP_HOST:-$HB/src/engine/acap_packets}"
host_ok=""
need_host() {
    [ -n "$host_ok" ] && return 0
    if [ ! -d "$HB" ]; then
        cmake -S "$root" -B "$HB" -G Ninja -DPIN_BUILD_DECODER=OFF -DPIN_BUILD_TESTS=ON \
            > /dev/null 2>&1 || return 1
    fi
    cmake --build "$HB" --target acap_packets > /dev/null 2>&1 || return 1
    [ -x "$HOST" ] && host_ok=1
}

# bench NAME "iverilog -P args" "vvp plusargs" "checker args" ["host args" (coded records)]
bench() {
    n=$1; pargs=$2; vargs=$3; cargs=$4; hargs=${5-none}
    if [ -n "$only" ] && [ "$only" != "$n" ]; then return; fi
    d="$here/out/acap_$n"; rm -rf "$d"; mkdir -p "$d"
    # shellcheck disable=SC2086
    if ! (cd "$d" && "$IV" -g2001 -I"$here" -DACAP_SIM $pargs -o tb.vvp "$here/tb_acap.v" "$here/acap_pll_model.v" "$a"/acap*.v "$c/afifo.v" \
            "$c/ac97_cap.v" "$c/ac97_fe.v" "$c/pkt_in.v" "$c/rec_fifo.v" "$c/crc32_8.v" "$c/regs_common.v" "$c/i2c_slave.v" \
            "$c/fx2_model.v" > build.txt 2>&1); then
        cat "$d/build.txt"; result "$n (compile)" 1; return
    fi
    echo "== $n"
    # shellcheck disable=SC2086
    (cd "$d" && "$VVP" -n tb.vvp $vargs > tb.log 2>&1)
    if grep -q "TB PASS" "$d/tb.log" && ! grep -q "ERROR" "$d/tb.log"; then :; else
        grep -E "ERROR|FAIL" "$d/tb.log" | head; result "$n (bench)" 1; return; fi
    if [ "$hargs" != "none" ]; then
        if ! need_host; then result "$n (host tool build)" 1; return; fi
        # shellcheck disable=SC2086
        if ! "$HOST" $hargs --raw-out "$d/decoded.txt" --trace-out "$d/rtrace.txt" "$d/packets.txt" > "$d/host.txt" 2>&1; then
            grep -E "coded|MISMATCH|^coded record" "$d/host.txt" | head; result "$n (host decode / bit-exact)" 1; return; fi
        if ! python3 "$here/compare_ctrace.py" "$d/ctrace.txt" "$d/rtrace.txt" > "$d/ctrace_cmp.txt" 2>&1; then
            head -5 "$d/ctrace_cmp.txt"; result "$n (coder trace)" 1; return; fi
        grep "coded raw records" "$d/host.txt" | sed 's/^ */     /'
        cargs="$cargs --decoded decoded.txt"
    fi
    # shellcheck disable=SC2086
    if python3 "$here/check_acap.py" "$d" $cargs > "$d/check.txt" 2>&1; then result "$n" 0
    else head -20 "$d/check.txt"; result "$n" 1; fi
    grep -E "^  (records|lines|stubs|synth|vdrop|records_dropped|raw_records|samples|samples_lost|pkt_drops|flagged_..):" "$d/check.txt" | tr '\n' ' ' | sed 's/^/     /'; echo
}

# acap_diag bench: NAME "iverilog -P args" "vvp plusargs" "check_acapdiag args" ["check_acap args": also
# run the full record check (only without LLC faults: with them the lines are LONG / SHORT by design)]
DIAGP="-Ptb_acap.DIAG=1 -Ptb_acap.HAS_GEN=0"
dbench() {
    n=$1; pargs=$2; vargs=$3; dargs=$4; cargs=${5-none}
    if [ -n "$only" ] && [ "$only" != "$n" ]; then return; fi
    d="$here/out/acap_$n"; rm -rf "$d"; mkdir -p "$d"
    # shellcheck disable=SC2086
    if ! (cd "$d" && "$IV" -g2001 -I"$here" -DACAP_SIM $DIAGP $pargs -o tb.vvp "$here/tb_acap.v" "$here/acap_pll_model.v" "$a"/acap*.v \
            "$c/afifo.v" "$c/ac97_cap.v" "$c/ac97_fe.v" "$c/pkt_in.v" "$c/rec_fifo.v" "$c/crc32_8.v" "$c/regs_common.v" "$c/i2c_slave.v" \
            "$c/fx2_model.v" > build.txt 2>&1); then
        cat "$d/build.txt"; result "$n (compile)" 1; return
    fi
    echo "== $n"
    # shellcheck disable=SC2086
    (cd "$d" && "$VVP" -n tb.vvp $vargs > tb.log 2>&1)
    if grep -q "TB PASS" "$d/tb.log" && ! grep -q "ERROR" "$d/tb.log"; then :; else
        grep -E "ERROR|FAIL" "$d/tb.log" | head; result "$n (bench)" 1; return; fi
    # shellcheck disable=SC2086
    if ! (cd "$here" && python3 "$here/check_acapdiag.py" "$d" $dargs > "$d/check_diag.txt" 2>&1); then
        head -20 "$d/check_diag.txt"; result "$n (diag)" 1; return; fi
    grep -E "^  (faults|faults_detected|records|det_records|pos_off_min|pos_off_max|SLWR duty|trace:)" "$d/check_diag.txt" \
        | tr '\n' ' ' | sed 's/^/     /'; echo
    # the host side on the same packets: pin_acap strips the trailers, pin_acapdiag counts the same detections
    if need_host; then
        "$HOST" --diag "$d/packets.txt" > "$d/host_diag.txt" 2>&1
        hd=$(sed -n 's/^diag records \([0-9]*\), + detections \([0-9]*\), - detections \([0-9]*\)/\1 \2 \3/p' "$d/host_diag.txt")
        cd_=$(sed -n 's/^  records: //p' "$d/check_diag.txt")
        if ! grep -q "^parse errors: 0" "$d/host_diag.txt" || [ "${hd%% *}" != "$cd_" ]; then
            tail -3 "$d/host_diag.txt"; result "$n (host parser: records ${hd%% *} vs $cd_)" 1; return; fi
        echo "     host: diag records, + / - detections: $hd"
    fi
    if [ "$cargs" != "none" ]; then
        # shellcheck disable=SC2086
        if ! python3 "$here/check_acap.py" "$d" $cargs > "$d/check.txt" 2>&1; then
            head -20 "$d/check.txt"; result "$n (records)" 1; return; fi
    fi
    result "$n" 0
}
diag_benches() {
    [ -f "$AVI" ] || { summary="$summary
SKIP  diag (no $AVI)"; return; }
    [ -f "$S/bt656_1.bin" ] || python3 "$here/gen_acap_stim.py" bt656 "$AVI" 40 1 "$S/bt656_1.bin"
    B1="+stim=$S/bt656_1.bin $AUD"
    # LLC faults at the pin (direct clock, as on the 500): an extra edge every 15000 periods, a missing
    # one every 52500 (never within 3750 periods of an extra one): every fault detected once, with its
    # sign, L / S per record exact, the trace frozen at the first one with N stepping by one
    dbench diag_glitch "" "$B1 +run=25000 +llc_glitch=15000 +llc_miss=52500" "--stim $S/bt656_1.bin --expect-det 40"
    # no fault, LLC 300 ppm off with 0.8 ns jitter: no detection at all, every L the stimulus', the records
    # exact (check_acap with the trailer stripped)
    dbench diag_clean "" "$B1 +run=25000 +llc_ppm=300 +llc_jit=800 +llc_seed=3" "--stim $S/bt656_1.bin" "--stim $S/bt656_1.bin $AUDC"
    dbench diag_clean_neg "" "$B1 +run=15000 +llc_ppm=-2100 +llc_jit=1500 +llc_seed=5" "--stim $S/bt656_1.bin" "--stim $S/bt656_1.bin $AUDC"
    # the FD injector on (all bits every idle cycle; every 2nd cycle): the stream is byte-exact, FD edges
    # in the windows, still no detection; a manual trace trigger
    dbench diag_inject "" "$B1 +run=15000 +inject=01 +trig_man=8000" "--stim $S/bt656_1.bin --inject 01 --trig-man" "--stim $S/bt656_1.bin $AUDC"
    dbench diag_inject2 "" "$B1 +run=10000 +inject=03" "--stim $S/bt656_1.bin --inject 03" "--stim $S/bt656_1.bin $AUDC"
    # a large step (review 2026-12-19): the detector's edge counter alone jumps by K (a burst seen only by
    # it, or a partially clocked counter): |D| = K B >= 128 must be detected (the old comparison missed
    # it), D8 saturated, dN - L = K in that record, L nominal (the data path saw nothing)
    dbench diag_jump "" "$B1 +run=15000 +llc_jump=15000 +jump_k=9" "--stim $S/bt656_1.bin --expect-det 20" "--stim $S/bt656_1.bin $AUDC"
    dbench diag30_jump "-Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300" "$B1 +run=15000 +llc_jump=15000 +jump_k=13 +dthresh=8" \
        "--stim $S/bt656_1.bin --ifclk 30 --expect-det 20" "--stim $S/bt656_1.bin $AUDC"
    # 30 MHz IFCLK (acap_diag30: blocks of 10 cycles), faults
    dbench diag30_glitch "-Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300" "$B1 +run=25000 +llc_glitch=15000 +llc_miss=52500 +dthresh=8" \
        "--stim $S/bt656_1.bin --ifclk 30 --expect-det 40"
}

# stimulus files: a path without spaces (they travel in vvp plusargs and word-split checker args)
S="${ACAP_STIM:-${TMPDIR:-/tmp}/acap_stim}"; S="${S%/}"; mkdir -p "$S"
AVI="$cap/marvincapture-GUI-tests/analog-hardware-decoder-0001.avi"
U8="$cap/colorbars-pal-locked/sv-pal-bars-gain-3db.u8"
WAV="$cap/colorbars-pal-locked/sv-pal-bars-gain-3db.wav"
if [ -f "$WAV" ]; then
    [ -f "$S/audio.bin" ] || python3 "$here/gen_acap_stim.py" wav "$WAV" 3000000 20000 "$S/audio.bin"
    AUD="+audio=$S/audio.bin"; AUDC="--audio $S/audio.bin"
else AUD=""; AUDC=""; echo "note: no WAV, codec model sends a counter"; fi

# AC-link bench: NAME "iverilog -P args" "vvp plusargs" "check_acap args" | none, "check_aclink args"
abench() {
    n=$1; pargs=$2; vargs=$3; cargs=$4; largs=$5
    if [ -n "$only" ] && [ "$only" != "$n" ]; then return; fi
    d="$here/out/acap_$n"; rm -rf "$d"; mkdir -p "$d"
    # shellcheck disable=SC2086
    if ! (cd "$d" && "$IV" -g2001 -I"$here" -DACAP_SIM $pargs -o tb.vvp "$here/tb_acap.v" "$here/acap_pll_model.v" "$a"/acap*.v \
            "$c/afifo.v" "$c/ac97_cap.v" "$c/ac97_fe.v" "$c/pkt_in.v" "$c/rec_fifo.v" "$c/crc32_8.v" "$c/regs_common.v" \
            "$c/i2c_slave.v" "$c/fx2_model.v" > build.txt 2>&1); then
        cat "$d/build.txt"; result "$n (compile)" 1; return
    fi
    echo "== $n"
    # shellcheck disable=SC2086
    (cd "$d" && "$VVP" -n tb.vvp $vargs > tb.log 2>&1)
    grep "AC-link:" "$d/tb.log" | sed 's/^ */     /'
    if grep -q "TB PASS" "$d/tb.log" && ! grep -q "ERROR" "$d/tb.log"; then :; else
        grep -E "ERROR|FAIL" "$d/tb.log" | head; result "$n (bench)" 1; return; fi
    # shellcheck disable=SC2086
    if ! (cd "$here" && python3 "$here/check_aclink.py" "$d" $largs > "$d/check_aclink.txt" 2>&1); then
        head -20 "$d/check_aclink.txt"; result "$n (aclink)" 1; return; fi
    grep -E "^  (samples|runts)" "$d/check_aclink.txt" | sed 's/^ */     /'
    if [ "$cargs" != "none" ]; then
        # shellcheck disable=SC2086
        if ! python3 "$here/check_acap.py" "$d" $cargs > "$d/check.txt" 2>&1; then
            head -20 "$d/check.txt"; result "$n (records)" 1; return; fi
    fi
    result "$n" 0
}
aclink_benches() {
    G30="-Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300"
    ACD="-Ptb_acap.ACDIAG=1"
    # the shipped receiver (BIT_CLK sampled on IFCLK, glitch filter): runts at bits 10 / 30 / 60 / 85 /
    # 150 in turn change no sample (check_acap: bit-exact, counter audio); 8 ns runts are always seen
    # (register 3f), 3 ns ones sometimes; 48 and 30 MHz
    abench aclink_runt "" "+mode=02 +run=20000 +runt_every=25 +runt_w=8000" "--gen pal" "--expect-glitch"
    abench aclink_runt3 "" "+mode=02 +run=20000 +runt_every=25 +runt_w=3000" "--gen pal" ""
    abench aclink30_runt "$G30" "+mode=02 +run=20000 +runt_every=25 +runt_w=12000" "--gen pal" "--expect-glitch --ifclk 30"
    abench aclink30_runt3 "$G30" "+mode=02 +run=20000 +runt_every=25 +runt_w=3000" "--gen pal" "--ifclk 30"
    # BIT_CLK duty at the EMP202's limits (high 36 / 45 ns) with 1.5 ns jitter, slow / fast pads (tco):
    # bit-exact audio and no codec setup / hold violation (the bench's ERROR SETUP / HOLD)
    for m in 48 30; do
        gp=""; ca=""; [ $m = 30 ] && { gp="$G30"; ca="--ifclk 30"; }
        abench "aclink${m}_hi36" "$gp" "+mode=02 +run=8000 +bclk_hi=36000 +bclk_jit=1500 +tco=13000 +runt_every=40 +runt_w=6000" "--gen pal" "$ca"
        abench "aclink${m}_hi45" "$gp" "+mode=02 +run=8000 +bclk_hi=45000 +bclk_jit=1500 +tco=13000 +runt_every=40 +runt_w=6000" "--gen pal" "$ca"
        abench "aclink${m}_tco6" "$gp" "+mode=02 +run=8000 +bclk_hi=45000 +bclk_jit=1500 +tco=6000 +runt_every=40 +runt_w=6000" "--gen pal" "$ca"
        abench "aclink${m}_tco18" "$gp" "+mode=02 +run=8000 +bclk_hi=36000 +bclk_jit=1500 +tco=18000 +runt_every=40 +runt_w=6000" "--gen pal" "$ca"
    done
    # the sampler's edge cases (Fable review 2026-12-19): runts in the last samples before a real edge
    # (an acceptance one sample early), dips 0-20 ns after it (one sample late), at the duty / pad
    # corners where the codec's setup / hold is tightest; the codec's SDATA_IN tco at 0 and 15 ns
    for m in 48 30; do
        gp=""; ca=""; [ $m = 30 ] && { gp="$G30"; ca="--ifclk 30"; }
        abench "aclink${m}_sweep_hi45" "$gp" "+mode=02 +run=10000 +bclk_hi=45000 +bclk_jit=750 +tco=6000 +runt_every=13 +runt_sweep=1 +runt_w=4000" "--gen pal" "$ca"
        abench "aclink${m}_dip_hi36" "$gp" "+mode=02 +run=10000 +bclk_hi=36000 +bclk_jit=750 +tco=13000 +dip_every=13 +runt_w=4000" "--gen pal" "$ca"
        abench "aclink${m}_sdi0" "$gp" "+mode=02 +run=6000 +sdi_tco=0 +runt_every=13 +runt_sweep=1 +runt_w=4000" "--gen pal" "$ca"
        abench "aclink${m}_sdi15" "$gp" "+mode=02 +run=6000 +sdi_tco=15000 +bclk_jit=750 +dip_every=13 +runt_w=4000" "--gen pal" "$ca"
    done
    # the codec RESET# pulse while SYNC is high (as 2b, on the generator: no capture files needed), 48 and
    # 30 MHz: gated, BIT_CLK starts; ungated, the codec model's test mode is reproduced, then recovered
    bench aclink_codec_reset "" "+mode=02 +run=6000 +codec_reset=1" "--gen pal"
    bench aclink_codec_reset_ungated "" "+mode=02 +run=6000 +codec_reset=2" "--gen pal"
    bench aclink30_codec_reset "$G30" "+mode=02 +run=6000 +codec_reset=1" "--gen pal"
    # BIT_CLK floating high while the codec is in reset: no rise, status 30 b2 (BIT_CLK running) stays 0
    bench aclink_codec_reset_hi "" "+mode=02 +run=6000 +codec_reset=1 +bclk_stop_hi=1" "--gen pal"
    # acap_acd (ACDIAG = 1): the old BIT_CLK-clocked receiver slips at each runt as on the 500 (section
    # 16.1), and its trailer shows the short frame (-3.9 IFCLK per runt) with 256 filtered BIT_CLK rises
    # minus the frame's shortening; five runts per frame (bits 10 / 30 / 60 / 85 / 150), one at bit 10
    # (NR + INV), one at 150 (the next frame short, both samples exact); clean without runts
    # (check_acap with the trailer stripped)
    abench acd_runt "$ACD" "+mode=02 +run=20000 +runt_every=25 +runt_w=3000" none "--old"
    abench acd_runt10 "$ACD" "+mode=02 +run=10000 +runt_every=25 +runt_bits=10 +runt_w=3000" none "--old"
    abench acd_runt150 "$ACD" "+mode=02 +run=10000 +runt_every=25 +runt_bits=150 +runt_w=3000" none "--old"
    abench acd_clean "$ACD" "+mode=02 +run=20000 +bclk_jit=750" "--gen pal" "--old"
}

if [ "${1:-}" = "aclink" ]; then
    aclink_benches
    echo "$summary"; [ $fail -eq 0 ] && echo "SIM PASS" || echo "SIM FAIL"; exit $fail
fi
if [ "${1:-}" = "diag" ]; then
    diag_benches
    echo "$summary"; [ $fail -eq 0 ] && echo "SIM PASS" || echo "SIM FAIL"; exit $fail
fi
# Two images from one source: acap (tb defaults: design 2, BT.656 + generator) and araw ($RAW:
# design 4, raw mode + line coder with MED + LS4). Every bench runs the image it belongs to.
RAW="-Ptb_acap.DESIGN=4 -Ptb_acap.HAS_656=0 -Ptb_acap.HAS_RAW=1 -Ptb_acap.HAS_GEN=0"
RAWC="--design 4"

# 1. acap: generator (PAL), defaults, invalid codec slots
bench gen "" "+mode=02 +run=45000 +inv=500 $AUD" "--gen pal --inv 500 $AUDC"
# 2. araw: raw S-Video bars, both bytes of each pair (27 MB/s), 432-pair records, coder off
if [ -f "$U8" ]; then
    [ -f "$S/raw.bin" ] || python3 "$here/gen_acap_stim.py" raw "$U8" 1600000000 1600000 "$S/raw.bin"
    bench raw "$RAW" "+stim=$S/raw.bin +mode=01 +run=40000 $AUD" "--stim $S/raw.bin --raw $RAWC $AUDC"
else summary="$summary
SKIP  raw (no $U8)"; fi
# 2b. araw: the codec RESET# pulse lands while SYNC is high. With the AC-link gate (register 20 b6
# closed during the reset, the host's sequence) BIT_CLK starts; without it (the old sequence) the
# codec model enters its test mode (no BIT_CLK: the hardware symptom), then recovers by a clean reset
if [ -f "$U8" ]; then
    bench codec_reset "$RAW" "+stim=$S/raw.bin +mode=01 +run=6000 +codec_reset=1 $AUD" "--stim $S/raw.bin --raw $RAWC $AUDC"
    bench codec_reset_ungated "$RAW" "+stim=$S/raw.bin +mode=01 +run=6000 +codec_reset=2 $AUD" "--stim $S/raw.bin --raw $RAWC $AUDC"
fi
# 2c. araw: LLC glitches at the FPGA pin (an extra edge every 20000 periods, a missing one every
# 150000: the 500's fault before round 11's drive fix, docs/reference/fpga-acap.md#yc-order); araw_pll
# (LLC_PLL=1): every record is byte-exact (no slip). raw_glitch_direct: the direct clock (the default
# since round 11) without the slip guard must slip (the check must fail); raw_slipguard: the default
# araw (direct clock + slip guard), glitch edges only: each slip is undone within a few records (SLIP
# flag) and the records match again at the same offset
PLL="-Ptb_acap.LLC_PLL=1"
if [ -f "$U8" ]; then
    bench raw_glitch "$RAW $PLL" "+stim=$S/raw.bin +mode=01 +run=6000 +llc_glitch=20000 +llc_miss=150000 $AUD" \
        "--stim $S/raw.bin --raw $RAWC $AUDC"
    if [ -z "$only" ] || [ "$only" = raw_glitch_direct ]; then
        d="$here/out/acap_raw_glitch_direct"; summary0="$summary"; fail0=$fail
        bench raw_glitch_direct "$RAW -Ptb_acap.LLC_PLL=0 -Ptb_acap.SLIP_GUARD=0" "+stim=$S/raw.bin +mode=01 +run=3000 +llc_glitch=20000 $AUD" \
            "--stim $S/raw.bin --raw $RAWC $AUDC" > /dev/null
        summary="$summary0"; fail=$fail0
        if grep -q "differs from the stimulus" "$d/check.txt" 2>/dev/null; then
            echo "== raw_glitch_direct: slips as expected ($(grep -c "differs from the stimulus" "$d/check.txt") records differ)"
            result "raw_glitch_direct (direct LLC slips: expected)" 0
        else result "raw_glitch_direct (direct LLC did not slip)" 1; fi
    fi
    bench raw_slipguard "$RAW" "+stim=$S/raw.bin +mode=01 +run=6000 +llc_glitch=20000 $AUD" \
        "--stim $S/raw.bin --raw $RAWC --slip-guard $AUDC"
    # araw_pll: LLC stops for 300 us (SAA7113 reset): PLL unlocked, LLC side held, restart with CLK (line flag b7)
    bench raw_llcstop "$RAW $PLL" "+stim=$S/raw.bin +mode=01 +run=6000 +llc_stop_at=2000 +llc_stop=300 $AUD" \
        "--stim $S/raw.bin --raw $RAWC --llc-stop $AUDC"
    # ... for 2 ms (longer than the record TIMEOUT)
    bench raw_llcstop_long "$RAW $PLL" "+stim=$S/raw.bin +mode=01 +run=7000 +llc_stop_at=2000 +llc_stop=2000 $AUD" \
        "--stim $S/raw.bin --raw $RAWC --llc-stop $AUDC"
fi
if [ "${1:-}" = "quick" ]; then echo "$summary"; [ $fail -eq 0 ] && echo "SIM PASS" || echo "SIM FAIL"; exit $fail; fi

# ---- line coder (araw, register 2a). Y is the 1st byte of each record pair for the PAL captures
# at this bench's stream start (raw_offset odd: b3 = 0); the coder has MED on Y (level 3) and LS4.
coder_benches() {
    V="$cap/marvin-rawcap-vhs-test"
    if [ -f "$U8" ]; then
        bench coder_bars "$RAW" "+stim=$S/raw.bin +mode=01 +run=6000 +coder=03 +ctrace $AUD" \
            "--stim $S/raw.bin --raw $RAWC --expect-coded 150 $AUDC" "--design 4"
        # level 2: LEFT on Y (1-D)
        bench coder_bars1d "$RAW" "+stim=$S/raw.bin +mode=01 +run=6000 +coder=02 +ctrace $AUD" \
            "--stim $S/raw.bin --raw $RAWC --expect-coded 150 $AUDC" "--design 4"
        bench coder_esc "$RAW" "+stim=$S/raw.bin +mode=01 +run=3000 +coder=01 +ctrace $AUD" \
            "--stim $S/raw.bin --raw $RAWC --expect-coded 80 $AUDC" "--design 4"
        # the host's start: coder off, then (Y / C phase known) register 2a written mid-stream. One
        # I2C write fewer before the start: Y is the 2nd byte here (pin_acap finds phase 1): 2a = 0b
        bench coder_late "$RAW" "+stim=$S/raw.bin +mode=01 +run=6000 +coder=0b +coder_at=2000 +ctrace $AUD" \
            "--stim $S/raw.bin --raw $RAWC --expect-coded 100 $AUDC" "--design 4"
        # a 3 ms host stall: VDROP stubs, coding restarts 1-D after the gap
        bench coder_stall "$RAW" "+stim=$S/raw.bin +mode=01 +run=12000 +stall_at=5000 +stall=3000 +coder=03 +ctrace $AUD" \
            "--stim $S/raw.bin --raw $RAWC --expect-coded 200 --expect-vdrop $AUDC" "--design 4"
    fi
    if [ -f "$V/vhs.u8" ]; then
        [ -f "$S/vhs.bin" ] || python3 "$here/gen_acap_stim.py" raw "$V/vhs.u8" 800000000 1600000 "$S/vhs.bin"
        bench coder_vhs "$RAW" "+stim=$S/vhs.bin +mode=01 +run=8000 +coder=03 +ctrace $AUD" \
            "--stim $S/vhs.bin --raw $RAWC --expect-coded 200 $AUDC" "--design 4"
        bench coder_vhs1d "$RAW" "+stim=$S/vhs.bin +mode=01 +run=8000 +coder=02 +ctrace $AUD" \
            "--stim $S/vhs.bin --raw $RAWC --expect-coded 200 $AUDC" "--design 4"
    fi
    if [ -f "$V/sv-ntsc-tape-locked-gain-3db.u8" ]; then
        [ -f "$S/ntsc.bin" ] || python3 "$here/gen_acap_stim.py" raw "$V/sv-ntsc-tape-locked-gain-3db.u8" 800000000 1600000 "$S/ntsc.bin"
        # NTSC: Y the 1st byte here (the +lpairs write shifts the start: raw_offset even), NTSC chroma set (b2), 858-pair lines
        bench coder_ntsc "$RAW" "+stim=$S/ntsc.bin +mode=01 +lpairs=858 +run=8000 +coder=07 +ctrace $AUD" \
            "--stim $S/ntsc.bin --raw $RAWC --expect-coded 200 $AUDC" "--design 4 --line-pairs 858"
    fi
    if [ -f "$V/comp-locked.u8" ]; then
        [ -f "$S/comp.bin" ] || python3 "$here/gen_acap_stim.py" raw "$V/comp-locked.u8" 800000000 1600000 "$S/comp.bin"
        # composite, decimated: one lane (CODER_DECI = 1, in araw since 2026-12-19, docs/reference/fpga-acap.md#composite-coding),
        # MED; the host's default 432-pair records (half a line: the reference is two records back) ...
        bench coder_comp "$RAW" "+stim=$S/comp.bin +mode=19 +run=8000 +coder=03 +ctrace $AUD" \
            "--stim $S/comp.bin --raw $RAWC --deci --keep2 --expect-coded 220 $AUDC" "--design 4"
        # ... 864-pair records = whole lines (the reference is the previous record)
        bench coder_comp864 "$RAW" "+stim=$S/comp.bin +mode=19 +rawp4=216 +run=8000 +coder=03 +ctrace $AUD" \
            "--stim $S/comp.bin --raw $RAWC --deci --keep2 --rawp 864 --expect-coded 120 $AUDC" "--design 4 --raw-pairs 864"
        # LEFT (level 2), 1st byte kept; 2a b2 / b3 set (NTSC chroma set, lane bit): one lane ignores both
        bench coder_comp1d "$RAW" "+stim=$S/comp.bin +mode=09 +run=8000 +coder=0e +ctrace $AUD" \
            "--stim $S/comp.bin --raw $RAWC --deci --expect-coded 220 $AUDC" "--design 4"
        # the coder switched on mid-stream (the host's start), escape-only first records do not exist here
        bench coder_comp_late "$RAW" "+stim=$S/comp.bin +mode=19 +run=8000 +coder=03 +coder_at=2000 +ctrace $AUD" \
            "--stim $S/comp.bin --raw $RAWC --deci --keep2 --expect-coded 150 $AUDC" "--design 4"
    fi
    # round-13 araw composite from the hardware (Deluxe -> 500 composite, araw decimated): NO PICTURE, a flat
    # level 56-83 with no sync tips (dead composite input, docs/reference/fpga-acap.md#hardware-results): a coder bench, not bars
    C13="$root/build/hw-tests-round13-2026-12-19/r13/500-61702907/run1/stable-araw.u8"
    if [ -f "$C13" ]; then
        [ -f "$S/comp13.bin" ] || python3 "$here/gen_acap_stim.py" rawdup "$C13" 400000000 800000 "$S/comp13.bin"
        bench coder_comp13 "$RAW" "+stim=$S/comp13.bin +mode=09 +run=8000 +coder=03 +ctrace $AUD" \
            "--stim $S/comp13.bin --raw $RAWC --deci --expect-coded 220 $AUDC" "--design 4"
    fi
    # synthetic pictures (decode/codec/codec_bench -w) and coder stress data (gen_acap_stim.py worst)
    CB="$root/build/wip-codec/codec_bench"
    if [ ! -f "$S/synth.bin" ] && [ -x "$CB" ]; then "$CB" -w "$S/synth.bin" 2 1; fi
    if [ -f "$S/synth.bin" ]; then
        bench coder_synth "$RAW" "+stim=$S/synth.bin +mode=01 +run=8000 +coder=03 +ctrace $AUD" \
            "--stim $S/synth.bin --raw $RAWC --expect-coded 200 $AUDC" "--design 4"
    fi
    [ -f "$S/worst.bin" ] || python3 "$here/gen_acap_stim.py" worst 2000000 "$S/worst.bin"
    bench coder_worst "$RAW" "+stim=$S/worst.bin +mode=01 +run=10000 +coder=03 +ctrace $AUD" \
        "--stim $S/worst.bin --raw $RAWC --expect-coded 250 $AUDC" "--design 4"
}
if [ "${1:-}" = "coder" ]; then
    coder_benches
    echo "$summary"; [ $fail -eq 0 ] && echo "SIM PASS" || echo "SIM FAIL"; exit $fail
fi
# 3. araw: raw decimated, 2nd byte, 30 MHz IFCLK
if [ -f "$U8" ]; then
    bench raw_deci30 "$RAW -Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300" "+stim=$S/raw.bin +mode=19 +run=25000 $AUD" \
        "--stim $S/raw.bin --raw --deci --keep2 $RAWC $AUDC"
fi
# 4. acap: BT.656 from real frames with injected faults; one host stall (video dropped, audio stubs go on)
if [ -f "$AVI" ]; then
    [ -f "$S/bt656.bin" ] || python3 "$here/gen_acap_stim.py" bt656 "$AVI" 40 3 "$S/bt656.bin" --faults
    bench bt656 "" "+stim=$S/bt656.bin +run=100000 +stall_at=70000 +stall=3000 $AUD" \
        "--stim $S/bt656.bin --faults --expect-vdrop $AUDC"
    # 5. one frame at 30 MHz IFCLK, then the source stops (VPO 0x80): synthetic lines, audio goes on
    [ -f "$S/bt656_1.bin" ] || python3 "$here/gen_acap_stim.py" bt656 "$AVI" 40 1 "$S/bt656_1.bin"
    bench bt656_30_synth "-Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300" "+stim=$S/bt656_1.bin +run=50000 $AUD" \
        "--stim $S/bt656_1.bin --synth $AUDC"
    # acap_pll: BT.656 with LLC glitches through PLL1: no LONG lines (the direct clock: LONG lines, see below)
    bench bt656_glitch "$PLL" "+stim=$S/bt656_1.bin +run=25000 +llc_glitch=15000 +llc_miss=120000 $AUD" \
        "--stim $S/bt656_1.bin $AUDC"
    if [ -z "$only" ] || [ "$only" = bt656_glitch_direct ]; then
        d="$here/out/acap_bt656_glitch_direct"; summary0="$summary"; fail0=$fail
        bench bt656_glitch_direct "" "+stim=$S/bt656_1.bin +run=25000 +llc_glitch=15000 $AUD" \
            "--stim $S/bt656_1.bin $AUDC" > /dev/null
        summary="$summary0"; fail=$fail0
        if grep -q "line flags 02, expected 00" "$d/check.txt" 2>/dev/null; then
            echo "== bt656_glitch_direct: LONG lines as expected"
            result "bt656_glitch_direct (direct LLC gives LONG lines: expected)" 0
        else result "bt656_glitch_direct (direct LLC gave no LONG line)" 1; fi
    fi
else summary="$summary
SKIP  bt656 (no $AVI)"; fi
# 6. acap: generator NTSC (858 pairs per line), restart mid-stream (two sessions)
bench gen_ntsc "" "+mode=06 +lpairs=858 +run=40000 +restart=20000 $AUD" "--gen ntsc --lpairs 858 $AUDC"
# 7. araw: the line coder
coder_benches
# 8. acap_diag
diag_benches
# 9. the AC-link (runts, duty, codec timing) and acap_acd
aclink_benches

echo "$summary"
if [ $fail -ne 0 ]; then echo "SIM FAIL"; exit 1; fi
echo "SIM PASS"
