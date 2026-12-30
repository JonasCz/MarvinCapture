#!/bin/sh
# Simulates the dvout image (fpga/dvout, phase 3 playout: docs/reference/fpga-dv.md#the-dvout-image) with
# iverilog: tb_dvout against fw3226_model's IT DMA, aplay_fx2_model (EP2/EP6 OUT) and pci_check, with the
# host stream built by dvout_gen from the real host code (pout_cip + marvin_itrec); check_dvout.py checks the
# bus, the drain and the counters. Output in fpga/sim/out/dvout/<run>/. Exit status non-zero on any failure.
#   fpga/sim/run_dvout.sh          all runs
#   fpga/sim/run_dvout.sh quick    pal only
#   fpga/sim/run_dvout.sh only NAME  one run (several can run at once)
set -u
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
c="$here/../common"
o="$here/../dvout"
d0="$here/../dv"
IV="${IVERILOG:-iverilog}"
VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
out="$here/out/dvout"
mkdir -p "$out"
fail=0
summary=""
only=""
[ "${1:-}" = "only" ] && only="${2:?run name}"
result() { if [ "$2" -eq 0 ]; then summary="$summary
PASS  $1"; else summary="$summary
FAIL  $1"; fail=1; fi; }

if ! cc -std=c11 -O2 -Wall -Wextra -I"$repo/src/engine" -I"$repo/src/playout" -I"$repo/src/core" -o "$out/dvout_gen$only" \
        "$here/dvout_gen.c" "$repo/src/engine/marvin_itrec.c" "$repo/src/playout/pout_cip.c" > "$out/gen$only.build.txt" 2>&1; then
    cat "$out/gen$only.build.txt"; echo "SIM FAIL"; exit 1
fi

# name, kind, frames, chunk, ctl, ahead, reset_at, devsel, tw, stall_pkt, stall_us [, blank periods [, bad wb every [, event FIFO full]]]
run() {
    [ -n "$only" ] && [ "$only" != "$1" ] && return
    name=$1; kind=$2; nf=$3; chunk=$4; ctl=$5; ahead=$6; rst=$7; dsel=$8; tw=$9; spk=${10}; sus=${11}; blk=${12:-0}; bad=${13:-0}; evf=${14:-0}
    d="$out/$name"; rm -rf "$d"; mkdir -p "$d"
    "$out/dvout_gen$only" "$d" "$kind" "$nf" "$chunk" "$spk" "$sus" "$blk" > "$d/gen.txt" 2>&1 \
        || { cat "$d/gen.txt"; result "$name (gen)" 1; return; }
    npk=$(grep -c '^P ' "$d/dvout_expect.txt")
    if ! (cd "$d" && "$IV" -g2005 -I"$here" -o tb.vvp -Ptb_dvout.CHUNK="$chunk" -Ptb_dvout.NPK="$npk" -Ptb_dvout.CTL="$ctl" \
            -Ptb_dvout.AHEAD="$ahead" -Ptb_dvout.RESET_AT="$rst" -Ptb_dvout.DEVSEL_CLK="$dsel" -Ptb_dvout.TW="$tw" -Ptb_dvout.BADWB="$bad" -Ptb_dvout.EVFULL="$evf" \
            "$here/tb_dvout.v" "$here/pci_model.v" "$here/aplay_fx2_model.v" "$o/dvout.v" "$o/dvout_it.v" \
            "$d0/dv_core.v" "$c/pci_core.v" "$c/pci_target.v" "$d0/dv_trace.v" "$c/pci_master.v" "$c/pci_arb.v" \
            "$c/i2c_slave.v" "$c/regs_common.v" "$c/rec_fifo.v" "$c/rec_fifo5k.v" "$c/pkt_in.v" "$c/crc32_8.v" "$c/testsrc.v" \
            "$c/fx2_out_rd.v" "$c/rec_out.v") > "$d/build.txt" 2>&1; then
        cat "$d/build.txt"; result "$name (compile)" 1; return
    fi
    (cd "$d" && "$VVP" -n tb.vvp > sim.txt 2>&1)
    if grep -q "TB PASS" "$d/sim.txt" && ! grep -q "ERROR" "$d/sim.txt"; then result "$name (bench)" 0
    else grep "ERROR" "$d/sim.txt" | head -10; tail -5 "$d/sim.txt"; result "$name (bench)" 1; fi
    grep "^  " "$d/sim.txt" | sed 's/^/      /'
    sflag=""; [ "$spk" -ge 0 ] && sflag="--stall"
    if python3 -I "$here/check_dvout.py" "$d" $sflag > "$d/check.txt" 2>&1; then result "$name (check)" 0
    else result "$name (check)" 1; fi
    sed 's/^/      /' "$d/check.txt" | head -12
}

#    name           kind  frames chunk ctl ahead reset devsel tw stall_pkt stall_us
run  pal            pal   1      4     3   2     0     2      1  -1 0
if [ "${1:-}" != "quick" ]; then
run  pal_stall      pal   2      4     3   2     0     2      1  200 2500
run  pal_stall_zl   pal   1      4     5   2     0     2      1  120 1500
run  ntsc_reset     ntsc  1      2     3   4     100   3      3  -1 0
run  hdv            hdv   1      8     3   3     0     1      0  -1 0
# review B1: 2 blank PAL periods (640 empties; the ring holds 341) pre-filled before the start, then data
run  pal_blank      pal   1      4     3   2     0     2      1  -1 0     2
# review S3: every 7th IT status writeback with event 0x1b (not freed, counted in 71)
run  pal_badwb      pal   1      4     3   2     0     2      1  -1 0     0   7
# the host stops reading the event drain for 350 cycles while events keep coming: IT runs on, events are dropped
run  pal_evfull     pal   2      4     3   2     0     2      1  -1 0     0   0   1
fi
echo "$summary"
if [ $fail -eq 0 ]; then echo "SIM PASS"; else echo "SIM FAIL"; exit 1; fi
