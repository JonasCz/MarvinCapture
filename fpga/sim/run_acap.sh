#!/bin/bash
# Runs the acap / araw benches (fpga/sim/tb_acap.v) with iverilog and checks each with check_acap.py.
#
#   fpga/sim/run_acap.sh [-j N] [GROUP...]        groups: quick lines stall coder raw diag aclink (default: all)
#   fpga/sim/run_acap.sh [-j N] only NAME...      single benches
#   fpga/sim/run_acap.sh list [GROUP...]          their names
#   fpga/sim/run_acap.sh stim                     only makes the stimulus files (to copy them to another machine)
#
# -j N runs N benches side by side (each is its own process; log in fpga/sim/out/acap_NAME/run.log). With
# -j 5 on the 6-core Linux host all of them take about 30 minutes: 3-5 per group, `stall` the rest (34-60 ms stalls).
#
# Stimulus files are made once into $ACAP_STIM (default $TMPDIR/acap_stim; no spaces in the path) from the
# local captures in decode/captures (not in git), else from what the composite capture gives (gen_acap_stim.py
# rawsv: S-Video pairs made of composite). A bench whose stimulus cannot be made is SKIPPED, not failed.
# IFCLK is 48 MHz, `+direct` benches use the direct audio route, all others the CPU route.
#
# The coded payloads are decoded and proven bit-exact by the Python reference (acap_codec.py). If the
# host tool is there (tests/engine/acap_packets.c; ACAP_HOST=FILE, or built in ACAP_HOST_BUILD, default
# build/wip-acap-host; ACAP_HOST=none: do without), the host's own parser must accept every bench's packets.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
c="$here/../common"
a="$here/../acap"
root="$here/../.."
cap="$root/decode/captures"
IV="${IVERILOG:-iverilog}"; VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
S="${ACAP_STIM:-${TMPDIR:-/tmp}/acap_stim}"; S="${S%/}"; mkdir -p "$S" "$here/out"
HB="${ACAP_HOST_BUILD:-$root/build/wip-acap-host}"
HOST="${ACAP_HOST:-$HB/src/engine/acap_packets}"

J=1; LIST=0; only=""; groups=""
[ "${1:-}" = -j ] && { J=$2; shift 2; }
case "${1:-}" in
list) LIST=1; shift; groups="$*" ;;
only) shift; only=" $* " ;;
stim) groups=stim ;;
*) groups="$*" ;;
esac
[ -n "$groups" ] || groups="quick lines stall coder raw diag aclink"

# ---------------------------------------------------------------- stimulus files
gen() { python3 "$here/gen_acap_stim.py" "$@"; }
first() { for f in "$@"; do [ -f "$f" ] && { echo "$f"; return; }; done; }
CMP="$cap/composite-pal-510-8660"
stim() {    # NAME: makes $S/NAME if it can; fails if there is no source
    [ -f "$S/$1" ] && return 0
    local t="$S/.$1.$$" f
    case $1 in
    audio.bin)
        f=$(first "$cap/colorbars-pal-locked/sv-pal-bars-gain-3db.wav" "$CMP/cap.wav"); [ -n "$f" ] || return 1
        gen wav "$f" 1000000 20000 "$t" ;;
    bt656.bin)      # tape frames, video from 2.3 ms on; bt656s.bin the first 100 lines; bt656f.bin with injected faults
        f=$(first "$CMP/hw.avi"); [ -n "$f" ] || return 1
        gen bt656 "$f" 550 4 "$t" --start 300 ;;
    bt656s.bin)
        f=$(first "$CMP/hw.avi"); [ -n "$f" ] || return 1
        gen bt656 "$f" 550 1 "$t" --start 300 --lines 100 ;;
    bt656f.bin)
        f=$(first "$CMP/hw.avi"); [ -n "$f" ] || return 1
        gen bt656 "$f" 40 2 "$t" --faults --start 610 ;;
    noise.bin) gen bt656syn noise 2 "$t" --start 300 ;;
    mix.bin)   gen bt656syn mix 2 "$t" --start 300 ;;
    raw.bin)        # S-Video pairs
        f=$(first "$cap/colorbars-pal-locked/sv-pal-bars-gain-3db.u8")
        if [ -n "$f" ]; then gen raw "$f" 1600000000 3200000 "$t"
        elif [ -f "$CMP/cap.u8" ]; then gen rawsv "$CMP/cap.u8" 300000000 1600000 "$t"
        else return 1; fi ;;
    vhs.bin)
        f=$(first "$cap/marvin-rawcap-vhs-test/vhs.u8"); [ -n "$f" ] || return 1
        gen raw "$f" 800000000 1600000 "$t" ;;
    ntsc.bin)
        f=$(first "$cap/marvin-rawcap-vhs-test/sv-ntsc-tape-locked-gain-3db.u8"); [ -n "$f" ] || return 1
        gen raw "$f" 800000000 1600000 "$t" ;;
    comp.bin)
        if [ -f "$CMP/cap.u8" ]; then gen rawdup "$CMP/cap.u8" 300000000 800000 "$t"
        else return 1; fi ;;
    worst.bin) gen worst 2000000 "$t" ;;
    *) return 1 ;;
    esac && mv "$t" "$S/$1" && { [ ! -f "$t.faults" ] || mv "$t.faults" "$S/$1.faults"; }
}

# ---------------------------------------------------------------- one bench
fail=0; summary=""
result() { summary="$summary
$2  $1"; [ "$2" != FAIL ] || fail=1; }
AUDIO=1                  # 0: the codec model sends a counter (needs no file)

# bench NAME STIM|gen|genntsc "iverilog -P args" "vvp plusargs" "check_acap args" [diag|aclink "args"] [slips "TEXT"]
#   STIM: a stimulus file (above); gen: the image's own generator. check_acap args "-": not run
#   diag / aclink: check_acapdiag.py / check_aclink.py, too; slips: check_acap.py must fail with TEXT
bench() {
    local n=$1 st=$2 pargs=$3 vargs=$4 cargs=$5 kind=${6:-} kargs=${7:-} d="$here/out/acap_$1"
    if [ $LIST = 1 ]; then echo "$n"; return; fi
    [ -z "$only" ] || case "$only" in *" $n "*) ;; *) return ;; esac
    case $st in
    gen) vargs="$vargs +mode=02"; cargs="--gen pal $cargs" ;;
    genntsc) vargs="$vargs +mode=06 +lpairs=858"; cargs="--gen ntsc --lpairs 858 $cargs" ;;
    *) stim "$st" || { result "$n (no source for $st)" SKIP; return; }
       vargs="$vargs +stim=$S/$st"; cargs="--stim $S/$st $cargs"; [ "$kind" != diag ] || kargs="--stim $S/$st $kargs" ;;
    esac
    case "$vargs" in *+direct*) pargs="$pargs -Ptb_acap.DIRECT=1"; cargs="$cargs --direct"; [ "$kind" != diag ] || kargs="$kargs --direct" ;; esac
    case "$pargs" in *DIAG=1*) cargs="$cargs --diag-image" ;; esac
    if [ $AUDIO = 1 ] && stim audio.bin; then vargs="$vargs +audio=$S/audio.bin"; cargs="$cargs --audio $S/audio.bin"; fi
    rm -rf "$d"; mkdir -p "$d"
    echo "== $n"
    # shellcheck disable=SC2086
    (cd "$d" && "$IV" -g2001 -I"$here" -DACAP_SIM $pargs -o tb.vvp "$here/tb_acap.v" "$here/acap_cpu_model.v" \
        "$here/acap_pll_model.v" "$a"/acap*.v "$c/afifo.v" "$c/ac97_cap.v" "$c/ac97_fe.v" "$c/crc32_8.v" \
        "$c/regs_common.v" "$c/i2c_slave.v" "$c/fx2_model.v" > build.txt 2>&1) || {
        cat "$d/build.txt"; result "$n (compile)" FAIL; return; }
    # shellcheck disable=SC2086
    (cd "$d" && "$VVP" -n tb.vvp $vargs > tb.log 2>&1)
    grep -E "AC-link:|audio:|CDC FIFO" "$d/tb.log" | sed 's/^ */     /'
    if ! grep -q "TB PASS" "$d/tb.log" || grep -q "ERROR" "$d/tb.log"; then
        grep -E "ERROR|FAIL" "$d/tb.log" | head; result "$n (bench)" FAIL; return; fi
    # shellcheck disable=SC2086
    case $kind in
    diag)
        python3 "$here/check_acapdiag.py" "$d" $kargs > "$d/check_diag.txt" 2>&1 || {
            head -20 "$d/check_diag.txt"; result "$n (diag)" FAIL; return; }
        grep -E "^  (faults|faults_detected|records|det_records|pos_off_min|pos_off_max|SLWR duty|trace:)" \
            "$d/check_diag.txt" | tr '\n' ' ' | sed 's/^/     /'; echo ;;
    aclink)
        python3 "$here/check_aclink.py" "$d" $kargs > "$d/check_aclink.txt" 2>&1 || {
            head -20 "$d/check_aclink.txt"; result "$n (aclink)" FAIL; return; } ;;
    esac
    case "$cargs" in *" -"|*" - "*) result "$n" PASS; return ;; esac
    # shellcheck disable=SC2086
    if python3 "$here/check_acap.py" "$d" $cargs > "$d/check.txt" 2>&1; then
        [ "$kind" != slips ] || { result "$n (no \"$kargs\", which was expected)" FAIL; return; }
    elif [ "$kind" = slips ] && grep -q "$kargs" "$d/check.txt"; then
        result "$n (\"$kargs\": as expected)" PASS; return
    else head -20 "$d/check.txt"; result "$n" FAIL; return; fi
    grep -E "^  (coded ratio|records|lines|stubs|synth|vdrop|records_dropped|raw_records|audio_packets|samples_lost|audio_gaps|pkt_drops|coded|uncoded|coded_2d|flagged_..):" \
        "$d/check.txt" | tr '\n' ' ' | sed 's/^/     /'; echo
    host_check "$n" "$d" "$cargs" "$kind" || return
    result "$n" PASS
}

# the host's parser on the same packets
host_check() {
    [ "$HOST" != none ] && [ -x "$HOST" ] || return 0
    local o=""
    case "$3" in *--raw*) o="--design 4" ;; esac
    [ "$4" != diag ] || o="--diag"
    case "$3" in *"--rawp 864"*) o="$o --raw-pairs 864" ;; esac
    case "$3" in *"--line 701"*) o="$o --line-len 701" ;; *"--line 2047"*) o="$o --line-len 2047" ;; esac
    case "$3" in *"--raw "*"--lpairs 858"*) o="$o --line-pairs 858" ;; *"--gen ntsc"*) o="$o --ntsc" ;; esac
    # shellcheck disable=SC2086
    "$HOST" $o "$2/packets.txt" > "$2/host.txt" 2>&1 && grep -q "^parse errors: 0" "$2/host.txt" && return 0
    tail -5 "$2/host.txt"; result "$1 (host parser)" FAIL; return 1
}

# ---------------------------------------------------------------- the images
# acap: tb defaults (design 2, BT.656 + generator + coder A); araw: $RAW / $R
RAW="-Ptb_acap.DESIGN=4 -Ptb_acap.HAS_656=0 -Ptb_acap.HAS_RAW=1 -Ptb_acap.HAS_GEN=0"
R="--raw --design 4"
PLL="-Ptb_acap.LLC_PLL=1"
DIAG="-Ptb_acap.DIAG=1 -Ptb_acap.HAS_GEN=0"
ON="--expect-coded 1"

quick() {
    bench gen gen "" "+run=26000 +inv=500" "--inv 500"
    bench raw_short raw.bin "$RAW" "+mode=01 +run=6000" "$R"
}

lines() {   # acap without a stall: no VDROP, no lost sample, coder A bit-exact
    # real frames with injected faults (short, long line, missing EAV, protection errors)
    bench bt656 bt656f.bin "" "+run=28000" "--faults"
    # coder A: tape frames (both routes), the largest lines, extremes
    bench coder_a_vhs bt656.bin "" "+run=22000" ""
    bench coder_a_vhs_direct bt656.bin "" "+run=10000 +direct" ""
    bench coder_a_noise noise.bin "" "+run=12000" ""
    bench coder_a_noise_direct noise.bin "" "+run=12000 +direct" ""
    bench coder_a_mix mix.bin "" "+run=20000" ""
    # other line lengths: every line LONG (truncated) or SHORT (padded; the padding is coded, too)
    bench coder_a_line700 bt656.bin "" "+run=8000 +line=701" "--line 701"
    bench coder_a_line2047 bt656.bin "" "+run=8000 +line=2047" "--line 2047"
    # the source stops after 6.4 ms: synthetic lines, audio goes on
    bench bt656_synth bt656s.bin "" "+run=20000" "--synth"
    # LLC glitches: acap_pll rides over them, the direct clock gives LONG lines
    bench bt656_glitch bt656.bin "$PLL" "+run=15000 +llc_glitch=15000 +llc_miss=120000" ""
    bench bt656_glitch_direct bt656.bin "" "+run=12000 +llc_glitch=15000" "" slips "line flags 02, expected 00"
    # generator NTSC (858 pairs per line), streams off and on again (two sessions)
    bench gen_ntsc genntsc "" "+run=16000 +restart=8000" ""
    bench restart_direct bt656.bin "" "+run=12000 +restart=6000 +direct" ""
}

stall() {   # host stalls: which samples survive (CPU route: ring 116 packets = 36.25 ms + FPGA 2.5 ms; direct ~11 ms)
    V="--expect-vdrop"; L="--expect-aloss"
    bench stall05 bt656.bin "" "+stall_at=4000 +stall=500 +run=10000" ""
    # ends in the middle of a line; the one after it runs across the field start at 20 ms
    bench stall3 bt656.bin "" "+stall_at=4000 +stall=3017 +run=12000" "$V"
    bench stall10 bt656.bin "" "+stall_at=14000 +stall=10043 +run=28000" "$V"
    bench stall34 bt656.bin "" "+stall_at=3000 +stall=34000 +run=45000" "$V"
    bench stall36 bt656.bin "" "+stall_at=3000 +stall=36000 +run=47000" "$V"
    bench stall60 bt656.bin "" "+stall_at=3000 +stall=60000 +run=70000" "$V $L"
    # many short ones: cut lines in all places
    bench stall_many bt656.bin "" "+stall_at=2000 +stall=1130 +stall_n=12 +stall_gap=770 +run=27000" "$V"
    # direct route
    bench stall05_direct bt656.bin "" "+direct +stall_at=4000 +stall=500 +run=10000" ""
    bench stall3_direct bt656.bin "" "+direct +stall_at=4000 +stall=3017 +run=12000" "$V"
    bench stall10_direct bt656.bin "" "+direct +stall_at=14000 +stall=10043 +run=28000" "$V"
    bench stall36_direct bt656.bin "" "+direct +stall_at=3000 +stall=36000 +run=43000" "$V $L"
    bench stall60_direct bt656.bin "" "+direct +stall_at=3000 +stall=60000 +run=68000" "$V $L"
    bench stall_many_direct bt656.bin "" "+direct +stall_at=2000 +stall=1130 +stall_n=12 +stall_gap=770 +run=27000" "$V"
    # the FX2's CPU: busy for 2 ms (no loss), for 6 ms (a gap, no video lost), stopped in the handshake
    bench cpu_busy2 bt656.bin "" "+cpu_busy_at=4000 +cpu_busy=2000 +run=12000" ""
    bench cpu_busy6 bt656.bin "" "+cpu_busy_at=4000 +cpu_busy=6000 +run=16000" "$L"
    bench cpu_hang bt656.bin "" "+cpu_hang=9 +cpu_hang_us=1500 +run=10000" ""
    # a cut at every place around a record's end, where the coder still drains when the next record opens
    # (review 2026-12-22: old bytes counted into the next record of araw)
    bench cut_sweep bt656.bin "" "+cut_sweep=2 +run=26000" "$V"
    bench cut_sweep_sv raw.bin "$RAW" "+mode=01 +coder=0b +cut_sweep=1 +run=22000" "$R $ON $V"
    bench cut_sweep_sv864 raw.bin "$RAW" "+mode=01 +rawp4=216 +coder=0b +cut_sweep=2 +run=22000" "$R --rawp 864 $ON $V"
    bench cut_sweep_worst worst.bin "$RAW -Ptb_acap.SLIP_GUARD=0" "+mode=01 +coder=0b +cut_sweep=1 +run=22000" "$R $ON $V"
    bench cut_sweep_comp comp.bin "$RAW" "+mode=19 +coder=03 +cut_sweep=1 +run=22000" "$R --deci --keep2 $ON $V"
    bench cut_sweep_comp864 comp.bin "$RAW" "+mode=19 +rawp4=216 +coder=03 +cut_sweep=2 +run=22000" "$R --deci --keep2 --rawp 864 $ON $V"
    # araw: the cut record breaks MED's reference; S-Video coded, uncoded (27 MB/s), composite
    bench raw_stall3 raw.bin "$RAW" "+mode=01 +coder=0b +stall_at=4000 +stall=3017 +run=12000" "$R $ON $V"
    bench raw_stall_many raw.bin "$RAW" "+mode=01 +coder=0b +stall_at=2000 +stall=930 +stall_n=12 +stall_gap=970 +run=28000" "$R $ON $V"
    bench raw_stall3_uncoded raw.bin "$RAW" "+mode=01 +stall_at=4000 +stall=3017 +run=12000" "$R $V"
    bench raw_stall34 raw.bin "$RAW" "+mode=01 +coder=0b +stall_at=3000 +stall=34000 +run=45000" "$R $ON $V"
    bench raw_stall10_direct raw.bin "$RAW" "+direct +mode=01 +coder=0b +stall_at=4000 +stall=10043 +run=20000" "$R $ON $V"
    bench comp_stall_many comp.bin "$RAW" "+mode=19 +coder=03 +stall_at=2000 +stall=1330 +stall_n=10 +stall_gap=970 +run=28000" "$R --deci --keep2 $ON $V"
}

coder() {   # araw's coder: every record is decoded and proven bit-exact (acap_codec.py)
    # (raw.bin starts so that Y is the 2nd byte of each pair in the image: 2a b3 = 1)
    bench coder_sv raw.bin "$RAW" "+mode=01 +run=10000 +coder=0b" "$R $ON"
    bench coder_sv_direct raw.bin "$RAW" "+mode=01 +run=10000 +coder=0b +direct" "$R $ON"
    bench coder_sv1d raw.bin "$RAW" "+mode=01 +run=6000 +coder=0a" "$R $ON"
    bench coder_esc raw.bin "$RAW" "+mode=01 +run=3000 +coder=01" "$R $ON --force-raw"
    # Y and C on the wrong lanes (lossless, just larger), the NTSC chroma set, 858-pair lines
    bench coder_swap raw.bin "$RAW" "+mode=01 +run=6000 +coder=03" "$R $ON"
    bench coder_ntscset raw.bin "$RAW" "+mode=01 +run=6000 +coder=0f +lpairs=858" "$R --lpairs 858 $ON"
    # the host's start: coder off, then (Y / C phase known) register 2a written mid-stream
    bench coder_late raw.bin "$RAW" "+mode=01 +run=6000 +coder=0b +coder_at=2000" "$R $ON --expect-uncoded 50"
    bench coder_vhs vhs.bin "$RAW" "+mode=01 +run=8000 +coder=03" "$R $ON"
    bench coder_ntsc ntsc.bin "$RAW" "+mode=01 +lpairs=858 +run=8000 +coder=07" "$R --lpairs 858 $ON"
    # composite, decimated: one lane, MED; the host's default 432-pair records (the reference is two
    # records back), 864-pair records (= whole lines), LEFT with 2a b2 / b3 set (one lane ignores both)
    bench coder_comp comp.bin "$RAW" "+mode=19 +run=10000 +coder=03" "$R --deci --keep2 $ON"
    bench coder_comp864 comp.bin "$RAW" "+mode=19 +rawp4=216 +run=8000 +coder=03" "$R --deci --keep2 --rawp 864 $ON"
    bench coder_comp1d comp.bin "$RAW" "+mode=09 +run=8000 +coder=0e" "$R --deci $ON"
    bench coder_comp_late comp.bin "$RAW" "+mode=19 +run=8000 +coder=03 +coder_at=2000" "$R --deci --keep2 $ON --expect-uncoded 50"
    # stress data (it has runs that look like sync tips in the wrong lane: no slip guard)
    bench coder_worst worst.bin "$RAW -Ptb_acap.SLIP_GUARD=0" "+mode=01 +run=20000 +coder=03" "$R $ON"
}

raw() {     # araw uncoded, LLC faults, the codec reset
    bench raw raw.bin "$RAW" "+mode=01 +run=20000" "$R"
    bench raw_direct raw.bin "$RAW" "+mode=01 +run=10000 +direct" "$R"
    bench raw_deci raw.bin "$RAW" "+mode=19 +run=12000" "$R --deci --keep2"
    # the codec RESET# pulse lands while SYNC is high. With the AC-link gate (register 20 b6 closed during
    # the reset, the host's sequence) BIT_CLK starts; without it the codec model enters its test mode (no
    # BIT_CLK: the hardware symptom), then recovers by a clean reset
    bench codec_reset raw.bin "$RAW" "+mode=01 +run=6000 +codec_reset=1" "$R"
    bench codec_reset_ungated raw.bin "$RAW" "+mode=01 +run=6000 +codec_reset=2" "$R"
    # LLC glitches at the FPGA pin (an extra edge every 20000 periods, a missing one every 150000: the 500's
    # fault before the drive fix, docs/reference/fpga-acap.md#yc-order); araw_pll: every record is exact; the
    # direct clock without the slip guard must slip; the default araw (direct clock + slip guard) undoes each
    # slip within a few records (SLIP flag)
    bench raw_glitch raw.bin "$RAW $PLL" "+mode=01 +run=6000 +llc_glitch=20000 +llc_miss=150000" "$R"
    bench raw_glitch_direct raw.bin "$RAW -Ptb_acap.SLIP_GUARD=0" "+mode=01 +run=3000 +llc_glitch=20000" "$R" slips "differs from the stimulus"
    bench raw_slipguard raw.bin "$RAW" "+mode=01 +run=6000 +llc_glitch=20000" "$R --slip-guard"
    # araw_pll: LLC stops for 300 us (SAA7113 reset): PLL unlocked, LLC side held, restart with CLK (line
    # flag b7); for 2 ms (longer than the record TIMEOUT)
    bench raw_llcstop raw.bin "$RAW $PLL" "+mode=01 +run=6000 +llc_stop_at=2000 +llc_stop=300" "$R --llc-stop"
    bench raw_llcstop_long raw.bin "$RAW $PLL" "+mode=01 +run=7000 +llc_stop_at=2000 +llc_stop=2000 +coder=0b" "$R --llc-stop $ON"
}

diag() {    # acap_diag (DIAG = 1)
    # LLC faults at the pin (direct clock, as on the 500): an extra edge every 15000 periods, a missing
    # one every 52500 (never within 3750 periods of an extra one): every fault detected once, with its
    # sign, L / S per record exact, the trace frozen at the first one with N stepping by one
    bench diag_glitch bt656.bin "$DIAG" "+run=25000 +llc_glitch=15000 +llc_miss=52500" "-" diag "--expect-det 40"
    # no fault, LLC 300 ppm off with 0.8 ns jitter: no detection at all, every L the stimulus', the records
    # exact (check_acap with the trailer stripped)
    bench diag_clean bt656.bin "$DIAG" "+run=25000 +llc_ppm=300 +llc_jit=800 +llc_seed=3" "--llc-ppm 300" diag ""
    bench diag_clean_neg bt656.bin "$DIAG" "+run=15000 +llc_ppm=-2100 +llc_jit=1500 +llc_seed=5" "--llc-ppm -2100" diag ""
    # the FD injector on (all bits every idle cycle; every 2nd cycle): the stream and the audio the CPU
    # reads off FD are byte-exact, FD edges in the windows, still no detection; a manual trace trigger
    bench diag_inject bt656.bin "$DIAG" "+run=15000 +inject=01 +trig_man=8000" "" diag "--inject 01 --trig-man"
    bench diag_inject2 bt656.bin "$DIAG" "+run=10000 +inject=03" "" diag "--inject 03"
    # a large step: the detector's edge counter alone jumps by K (a burst seen only by it): |D| = K B >= 128
    # must be detected, D8 saturated, dN - L = K in that record, L nominal (the data path saw nothing)
    bench diag_jump bt656.bin "$DIAG" "+run=15000 +llc_jump=15000 +jump_k=9" "" diag "--expect-det 20"
    # trailers of cut records, direct route
    bench diag_stall bt656.bin "$DIAG" "+run=12000 +stall_at=4000 +stall=3017" "--expect-vdrop"
    bench diag_direct bt656.bin "$DIAG" "+run=8000 +direct" "" diag ""
}

aclink() {  # the AC-link receiver (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk): runts at bits 10 / 30 / 60 / 85 /
    # 150 in turn change no sample; 8 ns runts are always seen (register 3f), 3 ns ones sometimes
    AUDIO=0
    X="+runt_every=40 +runt_w=6000 +bclk_jit=1500"
    bench aclink_runt gen "" "+run=20000 +runt_every=25 +runt_w=8000" "" aclink "--expect-glitch"
    bench aclink_runt3 gen "" "+run=20000 +runt_every=25 +runt_w=3000" "" aclink ""
    # BIT_CLK duty at the EMP202's limits (high 36 / 45 ns) with 1.5 ns jitter, slow / fast pads (tco):
    # bit-exact audio and no codec setup / hold violation (the bench's ERROR SETUP / HOLD)
    bench aclink48_hi36 gen "" "+run=8000 +bclk_hi=36000 +tco=13000 $X" "" aclink ""
    bench aclink48_hi45 gen "" "+run=8000 +bclk_hi=45000 +tco=13000 $X" "" aclink ""
    bench aclink48_tco6 gen "" "+run=8000 +bclk_hi=45000 +tco=6000 $X" "" aclink ""
    bench aclink48_tco18 gen "" "+run=8000 +bclk_hi=36000 +tco=18000 $X" "" aclink ""
    # the sampler's edge cases: runts in the last samples before a real edge (an acceptance one sample
    # early), dips 0-20 ns after it (one sample late), at the duty / pad corners where the codec's setup /
    # hold is tightest; the codec's SDATA_IN tco at 0 and 15 ns
    bench aclink48_sweep_hi45 gen "" "+run=10000 +bclk_hi=45000 +bclk_jit=750 +tco=6000 +runt_every=13 +runt_sweep=1 +runt_w=4000" "" aclink ""
    bench aclink48_dip_hi36 gen "" "+run=10000 +bclk_hi=36000 +bclk_jit=750 +tco=13000 +dip_every=13 +runt_w=4000" "" aclink ""
    bench aclink48_sdi0 gen "" "+run=6000 +sdi_tco=0 +runt_every=13 +runt_sweep=1 +runt_w=4000" "" aclink ""
    bench aclink48_sdi15 gen "" "+run=6000 +sdi_tco=15000 +bclk_jit=750 +dip_every=13 +runt_w=4000" "" aclink ""
    # the codec RESET# pulse while SYNC is high (as in `raw`, on the generator: no capture files needed)
    bench aclink_codec_reset gen "" "+run=6000 +codec_reset=1" ""
    bench aclink_codec_reset_ungated gen "" "+run=6000 +codec_reset=2" ""
    # BIT_CLK floating high while the codec is in reset: no rise, status 30 b2 (BIT_CLK running) stays 0
    bench aclink_codec_reset_hi gen "" "+run=6000 +codec_reset=1 +bclk_stop_hi=1" ""
    AUDIO=1
}

host_note() { [ "$HOST" != none ] && [ -x "$HOST" ] || echo "NOTE  the host's parser (acap_packets) was not run: $HOST"; }

if [ "$groups" = stim ]; then
    for f in audio bt656 bt656s bt656f noise mix raw vhs ntsc comp worst; do stim $f.bin || echo "no source for $f.bin"; done
    ls -l "$S"; exit 0
fi
if [ "$J" -gt 1 ]; then
    if [ -n "$only" ]; then names=$only; else
        # shellcheck disable=SC2086
        names=$(bash "$here/run_acap.sh" list $groups) || exit 1; fi
    for f in audio bt656 bt656s bt656f noise mix raw vhs ntsc comp worst; do stim $f.bin; done
    mkdir -p "$here/out/log"
    # shellcheck disable=SC2086
    printf '%s\n' $names | xargs -P "$J" -I{} bash -c \
        'l="$0/out/log/{}.log"; bash "$0/run_acap.sh" only {} > "$l" 2>&1; tail -n 2 "$l" | head -n 1' "$here"
    for n in $names; do tail -n 2 "$here/out/log/$n.log" | head -n 1; done > "$here/out/summary.txt"
    echo "PASS $(grep -c '^PASS' "$here/out/summary.txt"), SKIP $(grep -c '^SKIP' "$here/out/summary.txt"), FAIL $(grep -vc '^PASS\|^SKIP' "$here/out/summary.txt") (logs: fpga/sim/out/log)"
    grep '^SKIP' "$here/out/summary.txt"
    host_note
    grep -v '^PASS' "$here/out/summary.txt" | grep -v '^SKIP' && { echo "SIM FAIL"; exit 1; }
    echo "SIM PASS"; exit 0
fi
if [ -n "$only" ]; then groups="quick lines stall coder raw diag aclink"; fi
for g in $groups; do
    case $g in quick|lines|stall|coder|raw|diag|aclink) $g ;; *) echo "unknown group $g" >&2; exit 2 ;; esac
done
[ $LIST = 1 ] && exit 0
echo "$summary"
[ -n "$only" ] || host_note
if [ $fail -ne 0 ]; then echo "SIM FAIL"; exit 1; fi
echo "SIM PASS"
