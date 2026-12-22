#!/bin/sh
# Runs the dv image benches (fpga/dv) with iverilog and the Python stream checker, as run.sh does
# for the other images. Exit status non-zero on any failure. Output files go to fpga/sim/out/dv/.
#   fpga/sim/run_dv.sh            all dv benches
#   fpga/sim/run_dv.sh quick      only the default variants (tb_dv default, tb_dv_ir ir)
#   fpga/sim/run_dv.sh only TAG   one variant (each has its own output directory: several can run at once)
set -u
here="$(cd "$(dirname "$0")" && pwd)"
c="$here/../common"
d="$here/../dv"
IV="${IVERILOG:-iverilog}"
VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
mkdir -p "$here/out/dv"
cd "$here/out/dv" || exit 2
fail=0
summary=""
only=""
[ "${1:-}" = "only" ] && only="${2:?variant}"

result() {   # name, status
    if [ "$2" -eq 0 ]; then summary="$summary
PASS  $1"; else summary="$summary
FAIL  $1"; fail=1; fi
}

check() {    # name, command...
    name=$1; shift
    if "$@" > "$name.txt" 2>&1; then result "$name" 0; else tail -20 "$name.txt"; result "$name" 1; fi
    tail -1 "$name.txt" | sed 's/^/      /'
}

# tb_dv variant: tag, extra iverilog arguments
dv_bench() {
    tag=$1; shift
    [ -n "$only" ] && [ "$only" != "$tag" ] && return
    rm -rf "$tag"; mkdir -p "$tag"
    if ! "$IV" -g2001 -I"$here" "$@" -o "$tag/tb_dv.vvp" "$here/tb_dv.v" "$here/pci_model.v" \
            "$d/dv.v" "$d/dv_core.v" "$d/dv_ir.v" "$d/dv_trace.v" "$c/pci_core.v" "$c/pci_master.v" "$c/pci_arb.v" \
            "$c/pci_target.v" "$c/i2c_slave.v" "$c/regs_common.v" "$c/rec_fifo.v" "$c/rec_fifo5k.v" "$c/pkt_in.v" \
            "$c/crc32_8.v" "$c/testsrc.v" "$c/fx2_model.v" > "$tag/build.txt" 2>&1; then
        cat "$tag/build.txt"; result "tb_dv $tag (compile)" 1; return
    fi
    (cd "$tag" && "$VVP" -n tb_dv.vvp > tb_dv.log 2>&1)
    if grep -q "TB PASS" "$tag/tb_dv.log" && ! grep -q "ERROR" "$tag/tb_dv.log"; then result "tb_dv $tag" 0
    else grep -E "ERROR|FAIL" "$tag/tb_dv.log" | head -20; result "tb_dv $tag" 1; fi
    grep -E "^  " "$tag/tb_dv.log" | sed 's/^/   /'
    # every committed test record (variant full; the others send none) in CRC-checked packets, design id 1;
    # replies, events and notices: the bench itself (ev_drain.vh)
    check "check_stream_$tag" python3 "$here/check_stream.py" "$tag/dv_packets.txt" "$tag/dv_producer.txt" 0x1 0:1,1:7
}

# tb_dv_ir variant (phase 2, the IR path): tag, extra iverilog arguments
ir_bench() {
    tag=$1; shift
    [ -n "$only" ] && [ "$only" != "$tag" ] && return
    rm -rf "$tag"; mkdir -p "$tag"
    if ! "$IV" -g2001 -I"$here" "$@" -o "$tag/tb.vvp" "$here/tb_dv_ir.v" "$here/pci_model.v" \
            "$d/dv.v" "$d/dv_core.v" "$d/dv_ir.v" "$d/dv_trace.v" "$c/pci_core.v" "$c/pci_master.v" "$c/pci_arb.v" \
            "$c/pci_target.v" "$c/i2c_slave.v" "$c/regs_common.v" "$c/rec_fifo.v" "$c/rec_fifo5k.v" "$c/pkt_in.v" \
            "$c/crc32_8.v" "$c/testsrc.v" "$c/fx2_model.v" > "$tag/build.txt" 2>&1; then
        cat "$tag/build.txt"; result "tb_dv_ir $tag (compile)" 1; return
    fi
    (cd "$tag" && "$VVP" -n tb.vvp > tb_dv_ir.log 2>&1)
    if grep -q "TB PASS" "$tag/tb_dv_ir.log" && ! grep -q "ERROR" "$tag/tb_dv_ir.log"; then result "tb_dv_ir $tag" 0
    else grep -E "ERROR|FAIL" "$tag/tb_dv_ir.log" | head -20; result "tb_dv_ir $tag" 1; fi
    grep -E "^  " "$tag/tb_dv_ir.log" | sed 's/^/   /'
    check "check_stream_$tag" python3 "$here/check_stream.py" "$tag/dv_packets.txt" "$tag/dv_producer.txt" 0x1 0:1
    check "check_dv_ir_$tag" python3 -I "$here/check_dv_ir.py" "$tag/dv_packets.txt" "$tag/ir_sent.txt"
}

if [ -z "$only" ] || [ "$only" = fifo5k ]; then
    echo "== the 5 KB record FIFO against a model"
    "$IV" -g2001 -o fifo5k.vvp "$here/tb_rec_fifo5k.v" "$c/rec_fifo5k.v" && "$VVP" -n fifo5k.vvp > fifo5k.txt 2>&1
    cat fifo5k.txt; grep -q "TB PASS" fifo5k.txt; result "tb_rec_fifo5k" $?
fi
echo "== dv image (tb_dv: fpga/dv over I2C, FW3226 model, FX2 model, contention checker)"
dv_bench default
echo "== dv image, IR path (tb_dv_ir: FW3226 IR DMA model, DV/HDV source, stalls, desync)"
ir_bench ir
if [ "${1:-}" != "quick" ]; then
    echo "== dv image at IFCLK 48 MHz (logic only: the FW3226's PCI clock is rated 33 MHz)"
    dv_bench mhz48 -Ptb_dv.HALF=10.417
    echo "== dv image with the trace and the test source (build.sh dbg options)"
    dv_bench full -Ptb_dv.HAS_TRACE=1 -Ptb_dv.HAS_TEST=1
    echo "== dv image, fast DEVSEL# / no wait state and slow / 3 wait states at the model"
    dv_bench fast -Ptb_dv.DEVSEL_CLK=1 -Ptb_dv.TW=0
    dv_bench slow -Ptb_dv.DEVSEL_CLK=3 -Ptb_dv.TW=3
    echo "== dv image built without the ZLP (pkt_in ZLP = 0: PKTEND constant 0), host reads 512 B"
    dv_bench nozlp -Ptb_dv.ZLP=0 -Ptb_dv.XFER=1
    echo "== IR path: descriptor re-read per packet; slow target / IRDY# waits at the model; fast source (stress)"
    ir_bench ir_refetch -Ptb_dv_ir.REFETCH=1
    ir_bench ir_slow -Ptb_dv_ir.DEVSEL_CLK=3 -Ptb_dv_ir.TW=3
fi

echo "$summary"
if [ $fail -ne 0 ]; then echo "SIM FAIL"; exit 1; fi
echo "SIM PASS"
