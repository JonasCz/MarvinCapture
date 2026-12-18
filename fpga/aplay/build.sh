#!/bin/sh
# Builds aplay.rbf with Quartus II 11.0 in the OrbStack VM "re" (as fpga/pinmon/build.sh), runs a
# fast-model timing analysis (out/aplay_fast.sta.rpt), one at IFCLK 30 MHz (out/aplay30.sta.rpt) and then the safety lint on the
# Mac (scripts/re/lint_rbf.py; on PASS it writes out/aplay.rbf.lint).
#   fpga/aplay/build.sh            -> out/aplay.rbf     (no status-IN path: FD is never driven)
#   fpga/aplay/build.sh si         -> out/aplay_si.rbf  (STATUS_IN = 1: status records on an IN FIFO,
#                                     fx2_bus_arb; needs a firmware layout with an IN endpoint)
#   SEED=n fpga/aplay/build.sh [si]  overrides the fitter seed of aplay.qsf for this build
# Driven pads (docs/handoff/aplay-image.md section 2): FX2 1-7, 144, 127, 128, 130-133; AC-link 57, 61;
# SDA 143 (open drain); NEW: the pixel bus 47-53, 55 (output enable = reg 20 b1, powers up off).
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=aplay
[ "${1:-}" = "si" ] && img=aplay_si
orb -m re bash -c "
set -e
Q='$repo/fpga/tools/quartus'
rm -rf /tmp/$img && mkdir -p /tmp/$img/aplay /tmp/$img/common
cp '$here'/aplay.v '$here'/aplay_video.v '$here'/aplay_audio.v '$here'/aplay_afifo.v '$here'/aplay.sdc '$here'/aplay.qsf '$here'/aplay.qpf /tmp/$img/aplay/
for f in fx2_out_rd fx2_bus_arb rec_out pkt_in rec_fifo crc32_8 regs_common i2c_slave; do cp '$here'/../common/\$f.v /tmp/$img/aplay/; done
cp '$here'/../common/marvin700_pins.qsf /tmp/$img/common/
cd /tmp/$img/aplay
if [ $img != aplay ]; then
    mv aplay.qsf $img.qsf; printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
    echo 'set_global_assignment -name VERILOG_MACRO "APLAY_STATUS_IN=1"' >> $img.qsf
    echo 'set_global_assignment -name CYCLONE_OPTIMIZATION_TECHNIQUE AREA' >> $img.qsf
    printf 'set_output_delay -clock ifclk -max 9.2 [get_ports {fd[*]}]\nset_output_delay -clock ifclk -min 0 [get_ports {fd[*]}]\n' >> aplay.sdc
fi
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
mkdir -p '$here'/out
cp \$f '$here'/out/
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
sed 's/-name ifclk -period 20.833/-name ifclk -period 33.333/' aplay.sdc > aplay30.sdc
cp \$(ls output_files/$img.sta.rpt $img.sta.rpt 2>/dev/null | head -1) '$here'/out/$img.sta.rpt
\"\$Q\"/quartus_sta $img --model=fast > staf.log 2>&1 || true
r=output_files/$img.sta.rpt; [ -f \$r ] || r=$img.sta.rpt
cp \$r '$here'/out/${img}_fast.sta.rpt
\"\$Q\"/quartus_sta $img --sdc=aplay30.sdc > sta30.log 2>&1 || true
cp \$r '$here'/out/${img}30.sta.rpt
cp build.log '$here'/out/$img.build.log
"
ls -l "$here/out/$img.rbf"
rm -f "$here/out/$img.rbf.lint"
ALLOW=1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61,47,48,49,50,51,52,53,55
if [ $img = aplay ]; then
    # FD is an input here: not in the allow list, so the lint proves it is never driven
    python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 127,128,130,131,132,133,57,61,47,48,49,50,51,52,53,55 \
        --od 143 --tristate 47,48,49,50,51,52,53,55
else
    python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow "$ALLOW" --od 143 \
        --tristate 1,2,3,4,5,6,7,144,47,48,49,50,51,52,53,55
fi
