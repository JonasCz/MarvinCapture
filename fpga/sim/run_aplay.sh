#!/bin/sh
# Simulates the aplay image (fpga/aplay, docs/reference/fpga-aplay.md) with iverilog and checks the logs
# with check_aplay.py. Output in fpga/sim/out/aplay/<run>/. Exit status non-zero on any failure.
#   fpga/sim/run_aplay.sh          all runs (host playout scenario PAL with the status-IN path and chunks of
#                                  2 packets, the same without status IN and 1-packet chunks, the same with every
#                                  line raw (video coding off), NTSC bars, PAL luma ramp). The host runs code the
#                                  video lines (1-D / 2-D / raw fallback, pin_aplay_vcode) unless named _raw;
#                                  host_ntsc: the host scenario on the NTSC raster; host_pal_30mhz: at aplay30's
#                                  30 MHz IFCLK (every line coded or raw costs more cycles there).
#   fpga/sim/run_aplay.sh quick    the host playout scenario only
set -u
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
c="$here/../common"
a="$here/../aplay"
IV="${IVERILOG:-iverilog}"
VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
out="$here/out/aplay"
mkdir -p "$out"
fail=0
summary=""
result() { if [ "$2" -eq 0 ]; then summary="$summary
PASS  $1"; else summary="$summary
FAIL  $1"; fail=1; fi; }

# stream generator built from the host writer
if ! cc -std=c11 -O2 -Wall -Wextra -I"$repo/src/engine" -o "$out/aplay_gen" "$here/aplay_gen.c" \
        "$repo/src/engine/pin_aplay.c" "$repo/src/engine/pin_aplay_vcode.c" > "$out/gen.build.txt" 2>&1; then
    cat "$out/gen.build.txt"; echo "SIM FAIL"; exit 1
fi


run() {   # name, mode, chunk, frames, status-IN path built (1/0), video coding (1/0), IFCLK MHz
    name=$1; mode=$2; chunk=$3; nf=$4; si=${5:-1}; vc=${6:-1}; mhz=${7:-48}
    d="$out/$name"; rm -rf "$d"; mkdir -p "$d"
    nt=0; [ "$mode" -eq 3 ] && nt=1
    if [ "$mode" -eq 0 ] || [ "$mode" -eq 3 ]; then "$out/aplay_gen" "$d" "$chunk" "$vc" "$nt" > "$d/gen.txt" 2>&1 || { cat "$d/gen.txt"; result "$name (gen)" 1; return; }; fi
    dsi=""; [ "$si" -eq 1 ] && dsi="-DAPLAY_STATUS_IN=1"
    if ! (cd "$d" && "$IV" -g2005 -DAPLAY_SIM=1 $dsi -I"$here" -o tb.vvp -Ptb_aplay.MODE="$mode" -Ptb_aplay.CHUNK="$chunk" \
            -Ptb_aplay.NFRAMES="$nf" -Ptb_aplay.SI="$si" -Ptb_aplay.MHZ="$mhz" "$here/tb_aplay.v" "$here/aplay_fx2_model.v" "$a/aplay.v" "$a/aplay_dec.v" "$a/aplay_video.v" \
            "$a/aplay_audio.v" "$a/aplay_afifo.v" "$c/fx2_out_rd.v" "$c/fx2_bus_arb.v" "$c/rec_out.v" "$c/pkt_in.v" \
            "$c/rec_fifo.v" "$c/crc32_8.v" "$c/regs_common.v" "$c/i2c_slave.v") > "$d/build.txt" 2>&1; then
        cat "$d/build.txt"; result "$name (compile)" 1; return
    fi
    (cd "$d" && "$VVP" -n tb.vvp > tb.log 2>&1)
    if grep -q "TB PASS" "$d/tb.log" && ! grep -q "ERROR" "$d/tb.log"; then result "$name bench" 0
    else grep -E "ERROR|FAIL" "$d/tb.log" | head -20; result "$name bench" 1; fi
    if python3 "$here/check_aplay.py" "$d" "$mode" "$si" > "$d/check.txt" 2>&1; then result "$name check_aplay" 0
    else tail -20 "$d/check.txt"; result "$name check_aplay" 1; fi
    tail -3 "$d/check.txt" | sed 's/^/      /'
    [ -f "$d/gen.txt" ] && sed 's/^/      /' "$d/gen.txt"
}

# the line decoder alone against the C model (many lines, random input gaps, cut / padded records)
dec_run() {   # name, lines, seed, gap %
    d="$out/$1"; rm -rf "$d"; mkdir -p "$d"
    "$out/aplay_dec_gen" "$d" "$2" "$3" > "$d/gen.txt" 2>&1 || { cat "$d/gen.txt"; result "$1 (gen)" 1; return; }
    if ! (cd "$d" && "$IV" -g2005 -o tb.vvp -Ptb_aplay_dec.GAP="$4" "$here/tb_aplay_dec.v" "$a/aplay_dec.v") > "$d/build.txt" 2>&1; then
        cat "$d/build.txt"; result "$1 (compile)" 1; return
    fi
    (cd "$d" && "$VVP" -n tb.vvp > tb.log 2>&1)
    if grep -q "TB PASS" "$d/tb.log" && ! grep -q "ERROR" "$d/tb.log"; then result "$1 decoder bench" 0
    else grep -E "ERROR|FAIL" "$d/tb.log" | head -20; result "$1 decoder bench" 1; fi
    sed 's/^/      /' "$d/gen.txt"; grep "^records" "$d/tb.log" | sed 's/^/      /'
}
if ! cc -std=c11 -O2 -Wall -Wextra -I"$repo/src/engine" -o "$out/aplay_dec_gen" "$here/aplay_dec_gen.c" \
        "$repo/src/engine/pin_aplay_vcode.c" > "$out/decgen.build.txt" 2>&1; then
    cat "$out/decgen.build.txt"; echo "SIM FAIL"; exit 1
fi
dec_run dec_gap30 600 1 30
if [ "${1:-}" != "quick" ]; then
    dec_run dec_gap0 600 2 0
    dec_run dec_gap80 300 3 80
fi

run host_pal 0 2 4
if [ "${1:-}" != "quick" ]; then
    run host_pal_noin 0 1 4 0
    run host_pal_raw 0 1 4 0 0
    run host_ntsc 3 1 4 0
    run host_pal_30mhz 0 1 4 0 1 30
    run bars_ntsc 1 1 2 0
    run ramp_pal 2 1 2 0
fi
echo "$summary"
if [ $fail -ne 0 ]; then echo "SIM FAIL"; exit 1; fi
echo "SIM PASS"
