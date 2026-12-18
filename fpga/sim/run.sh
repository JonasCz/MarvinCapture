#!/bin/sh
# Runs every testbench of the common HDL, the pin monitor, the PCI layer and the pciprobe image with iverilog (Icarus Verilog 12+:
# brew install icarus-verilog) and the Python checkers. Exit status non-zero on any failure.
# Output files go to fpga/sim/out/. Takes about 2-3 minutes.
#   fpga/sim/run.sh            all benches
#   fpga/sim/run.sh quick      skip the second seed / flag-delay variant of tb_stream and the
#                              fast/slow DEVSEL# variants of tb_pci; skips the image runners (below)
#   fpga/sim/run.sh dv         only the dv image's runner (run_dv.sh, ~6 min); `dv quick` ~1 min
# Image runners: a full run also runs run_<name>.sh of every image listed in RUNNERS (each is its own
# script with its own out/<name>/ and exit status; `quick` as the first argument is passed on).
# To hook one in, add its name to RUNNERS.
set -u
RUNNERS="dv"
here="$(cd "$(dirname "$0")" && pwd)"
c="$here/../common"
p="$here/../pinmon"
IV="${IVERILOG:-iverilog}"
VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
quick=0; only=""
for a in "$@"; do
    case "$a" in
    quick) quick=1 ;;
    *) case " $RUNNERS " in *" $a "*) only="$only $a" ;; *) echo "unknown argument $a (quick, $RUNNERS)" >&2; exit 2 ;; esac ;;
    esac
done
mkdir -p "$here/out"
cd "$here/out" || exit 2
fail=0
summary=""

result() {   # name, status
    if [ "$2" -eq 0 ]; then summary="$summary
PASS  $1"; else summary="$summary
FAIL  $1"; fail=1; fi
}

bench() {    # name, log, then iverilog arguments; passes if the log has "TB PASS" and no ERROR
    name=$1; log=$2; shift 2
    if ! "$IV" -g2001 -I"$here" -I"$p" -o "$name.vvp" "$@" > "$name.build.txt" 2>&1; then
        cat "$name.build.txt"; result "$name (compile)" 1; return 1
    fi
    "$VVP" -n "$name.vvp" > "$log" 2>&1
    if grep -q "TB PASS" "$log" && ! grep -q "ERROR" "$log"; then result "$name" 0
    else grep -E "ERROR|FAIL" "$log" | head -20; result "$name" 1; fi
}

check() {    # name, command...
    name=$1; shift
    if "$@" > "$name.txt" 2>&1; then result "$name" 0; else tail -20 "$name.txt"; result "$name" 1; fi
    tail -1 "$name.txt" | sed 's/^/      /'
}

run_base() {
rm -f ./*.vvp ./*.log ./*.txt     # no stale outputs: a bench that does not build must not be checked
echo "== unit benches"
bench tb_crc tb_crc.log "$here/tb_crc.v" "$c/crc32_8.v"
bench tb_rec_out tb_rec_out.log "$here/tb_rec_out.v" "$c/rec_out.v"
bench tb_regs tb_regs.log "$here/tb_regs.v" "$c/regs_common.v" "$c/i2c_slave.v"

run_stream() {   # tag, extra iverilog args
    tag=$1; shift
    rm -rf "$tag"; mkdir -p "$tag"
    if ! "$IV" -g2001 "$@" -o "$tag/tb_stream.vvp" "$here/tb_stream.v" "$c/pkt_in.v" "$c/rec_fifo.v" \
            "$c/crc32_8.v" "$c/testsrc.v" "$c/fx2_model.v" > "$tag/build.txt" 2>&1; then
        cat "$tag/build.txt"; result "tb_stream $tag (compile)" 1; return
    fi
    (cd "$tag" && "$VVP" -n tb_stream.vvp > tb_stream.log 2>&1)
    if grep -q "TB PASS" "$tag/tb_stream.log" && ! grep -q "ERROR" "$tag/tb_stream.log"; then result "tb_stream $tag" 0
    else grep -E "ERROR|FAIL" "$tag/tb_stream.log" | head -20; result "tb_stream $tag" 1; fi
    grep "payload rate" "$tag/tb_stream.log" | sed 's/^/     /'
    check "check_stream_$tag" python3 "$here/check_stream.py" "$tag/packets.txt" "$tag/producer.txt" 0xe 0:3,1:7
}

echo "== packetizer + FX2 model (tb_stream)"
run_stream dly4
check mutate_check python3 "$here/mutate_check.py" dly4/packets.txt dly4/producer.txt 0xe 0:3,1:7
if [ "$quick" -eq 0 ]; then
    run_stream dly1_seed2 -Ptb_stream.FLAG_DLY=1 -Ptb_stream.SEED=2
fi

echo "== pin monitor image (tb_pinmon)"
bench tb_pinmon tb_pinmon.log "$here/tb_pinmon.v" "$p/pinmon.v" "$c/crc32_8.v" "$c/rec_fifo.v" "$c/pkt_in.v" \
    "$c/i2c_slave.v" "$c/regs_common.v" "$c/testsrc.v" "$c/fx2_model.v"
check check_pinmon python3 "$here/check_pinmon.py" pinmon_packets.txt pinmon_i2c.txt

echo "== PCI layer (tb_pci: tunnel master, arbiter, target, FW3226 model, contention checker)"
pci_bench() {   # name, then extra iverilog arguments (the path may contain spaces: no word splitting)
    n=$1; shift
    bench "$n" "$n.log" "$@" "$here/tb_pci.v" "$here/pci_model.v" "$c/pci_core.v" "$c/pci_master.v" \
        "$c/pci_arb.v" "$c/pci_target.v"
}
pci_bench tb_pci_scramble -Ptb_pci.SCRAMBLE=1
pci_bench tb_pci
if [ "$quick" -eq 0 ]; then
    pci_bench tb_pci_fast -Ptb_pci.DEVSEL_CLK=1 -Ptb_pci.TW=0
    pci_bench tb_pci_slow -Ptb_pci.DEVSEL_CLK=3 -Ptb_pci.TW=3
fi

echo "== PCI bring-up image (tb_pciprobe: fpga/pciprobe over I2C, scrambled AD pads)"
bench tb_pciprobe tb_pciprobe.log "$here/tb_pciprobe.v" "$here/../pciprobe/pciprobe.v" "$here/pci_model.v" \
    "$c/pci_core.v" "$c/pci_master.v" "$c/pci_arb.v" "$c/pci_target.v" "$c/i2c_slave.v" "$c/regs_common.v"

}

run_image() {   # name: run_<name>.sh in its own directory out/<name>/; its summary is shown, one line here
    n=$1
    echo "== image runner $n (run_$n.sh)"
    if [ "$quick" -eq 1 ]; then sh "$here/run_$n.sh" quick; else sh "$here/run_$n.sh"; fi
    result "image $n (run_$n.sh)" $?
}

if [ -z "$only" ]; then
    run_base
    cd "$here/out" || exit 2
    if [ "$quick" -eq 0 ]; then
        for n in $RUNNERS; do run_image "$n"; done
    fi
else
    for n in $only; do run_image "$n"; done
fi

echo "$summary"
if [ $fail -ne 0 ]; then echo "SIM FAIL"; exit 1; fi
echo "SIM PASS"
