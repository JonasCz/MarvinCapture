#!/bin/sh
# Runs the acap benches (fpga/sim/tb_acap.v) with iverilog and checks each with check_acap.py.
# Stimulus from the local captures in decode/captures (not in git; benches whose input is missing
# are skipped and reported). Output in fpga/sim/out/acap_*/. IFCLK 48 MHz unless noted. Takes
# ~15-20 minutes for all; `run_acap.sh quick` runs only the generator and the raw bench.
#   fpga/sim/run_acap.sh [quick] [only NAME]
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

# bench NAME "iverilog -P args" "vvp plusargs" "checker args"
bench() {
    n=$1; pargs=$2; vargs=$3; cargs=$4
    if [ -n "$only" ] && [ "$only" != "$n" ]; then return; fi
    d="$here/out/acap_$n"; rm -rf "$d"; mkdir -p "$d"
    # shellcheck disable=SC2086
    if ! (cd "$d" && "$IV" -g2001 -I"$here" $pargs -o tb.vvp "$here/tb_acap.v" "$a"/acap*.v "$c/afifo.v" \
            "$c/ac97_cap.v" "$c/pkt_in.v" "$c/rec_fifo.v" "$c/crc32_8.v" "$c/regs_common.v" "$c/i2c_slave.v" \
            "$c/fx2_model.v" > build.txt 2>&1); then
        cat "$d/build.txt"; result "$n (compile)" 1; return
    fi
    echo "== $n"
    # shellcheck disable=SC2086
    (cd "$d" && "$VVP" -n tb.vvp $vargs > tb.log 2>&1)
    if grep -q "TB PASS" "$d/tb.log" && ! grep -q "ERROR" "$d/tb.log"; then :; else
        grep -E "ERROR|FAIL" "$d/tb.log" | head; result "$n (bench)" 1; return; fi
    # shellcheck disable=SC2086
    if python3 "$here/check_acap.py" "$d" $cargs > "$d/check.txt" 2>&1; then result "$n" 0
    else head -20 "$d/check.txt"; result "$n" 1; fi
    grep -E "^  (lines|fields|lines_dropped|chunks|raw_gaps|audio_blocks|audio_gaps|pkt_drops3|pkt_drops4|flagged_..):" "$d/check.txt" | tr '\n' ' ' | sed 's/^/     /'; echo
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

# 1. generator (PAL), defaults, invalid codec slots
bench gen "" "+mode=02 +run=45000 +inv=500 $AUD" "--gen pal --inv 500 $AUDC"
# 2. raw S-Video bars, both bytes of each pair (27 MB/s)
if [ -f "$U8" ]; then
    [ -f "$S/raw.bin" ] || python3 "$here/gen_acap_stim.py" raw "$U8" 1600000000 1600000 "$S/raw.bin"
    bench raw "" "+stim=$S/raw.bin +mode=01 +run=40000 $AUD" "--stim $S/raw.bin --raw $AUDC"
else summary="$summary
SKIP  raw (no $U8)"; fi
if [ "${1:-}" = "quick" ]; then echo "$summary"; [ $fail -eq 0 ] && echo "SIM PASS" || echo "SIM FAIL"; exit $fail; fi
# 3. raw decimated, 2nd byte, 30 MHz IFCLK
if [ -f "$U8" ]; then
    bench raw_deci30 "-Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300" "+stim=$S/raw.bin +mode=19 +run=25000 $AUD" \
        "--stim $S/raw.bin --raw --deci --keep2 $AUDC"
fi
# 4. BT.656 from real frames with injected faults; one host stall (whole lines dropped, counted)
if [ -f "$AVI" ]; then
    [ -f "$S/bt656.bin" ] || python3 "$here/gen_acap_stim.py" bt656 "$AVI" 40 3 "$S/bt656.bin" --faults
    bench bt656 "" "+stim=$S/bt656.bin +run=100000 +stall_at=70000 +stall=1500 $AUD" \
        "--stim $S/bt656.bin --faults --expect-drops $AUDC"
    # 5. the same at 30 MHz IFCLK (vendor-firmware clock), no stall. (With +seg=1440, one record per
    #    line, the 2 KB FIFO drops every other line: measured 416 of ~834; acap-image.md section 2.1.)
    bench bt656_30 "-Ptb_acap.IFCLK_MHZ=30 -Ptb_acap.HOST_CYC=300" "+stim=$S/bt656.bin +run=75000 $AUD" \
        "--stim $S/bt656.bin --faults $AUDC"
else summary="$summary
SKIP  bt656 (no $AVI)"; fi
# 6. generator NTSC, 360-byte segments, 60-sample audio blocks, restart mid-stream (two sessions)
bench gen_ntsc "" "+mode=06 +seg=360 +nblk=60 +run=40000 +restart=20000 $AUD" "--gen ntsc --seg 360 --nblk 60 $AUDC"

echo "$summary"
if [ $fail -ne 0 ]; then echo "SIM FAIL"; exit 1; fi
echo "SIM PASS"
