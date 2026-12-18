#!/bin/sh
# Builds the acap image with Quartus II 11.0 in the OrbStack VM "re" (as fpga/pinmon/build.sh), then
# runs the safety lint on the Mac (scripts/re/lint_rbf.py; on PASS it writes out/<image>.rbf.lint).
#   fpga/acap/build.sh          -> out/acap.rbf     IFCLK 48 MHz (own FX2 firmware), timing at 48 MHz
#   fpga/acap/build.sh 30       -> out/acap30.rbf   the same design timed at 30 MHz, FLUSH for 30 MHz
#   fpga/acap/build.sh gen      -> out/acap_gen.rbf bring-up variant: BT.656 test generator, no raw mode
#   (default: BT.656 + raw + audio, no generator: generator and raw together do not fit the EP1C3)
#   SEED=n fpga/acap/build.sh   overrides the fitter seed (the lint is seed-sensitive)
#   PARAMS="HAS_GEN=0 HAS_RAW=0" fpga/acap/build.sh   top-level parameters (budget variants)
# Each .rbf is 78,422 bytes; reports land in out/<image>.*.rpt, the timing summary in
# out/<image>.sta.summary.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=acap; sdc=acap.sdc; hz=48000000
[ "${1:-}" = "30" ] && { img=acap30; sdc=acap30.sdc; hz=30000000; }
[ "${1:-}" = "gen" ] && { img=acap_gen; PARAMS="HAS_GEN=1 HAS_RAW=0 ${PARAMS:-}"; SEED="${SEED:-5}"; }   # seed 5: lint passes (2026-12-18 evening)
img="$img${TAG:-}"                       # TAG=_x: a separate image name (parallel builds)
orb -m re bash -c "
set -e
Q='$repo/fpga/tools/quartus'
d=/tmp/$img/acap
rm -rf /tmp/$img && mkdir -p \$d
cp '$here'/*.v '$here'/acap.qsf \$d/
cp '$here'/$sdc \$d/acap.sdc
cp '$here'/../common/marvin700_pins.qsf '$here'/../common/afifo.v '$here'/../common/ac97_cap.v '$here'/../common/crc32_8.v '$here'/../common/rec_fifo.v '$here'/../common/pkt_in.v '$here'/../common/i2c_slave.v '$here'/../common/regs_common.v \$d/
cd \$d
[ $img = acap ] || mv acap.qsf $img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
echo 'set_parameter -name IFCLK_HZ $hz' >> $img.qsf
for kv in ${PARAMS:-}; do echo \"set_parameter -name \${kv%%=*} \${kv#*=}\" >> $img.qsf; done
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
\"\$Q\"/quartus_sta $img --do_report_timing > sta.txt 2>&1 || true
mkdir -p '$here'/out
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f '$here'/out/
cp build.log '$here'/out/$img.build.log
cp sta.txt '$here'/out/$img.sta.txt 2>/dev/null || true
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
"
ls -l "$here/out/$img.rbf"
grep -A12 "Fitter Resource Usage Summary\|; Total logic elements" "$here/out/$img.fit.rpt" | grep -E "Total logic elements|Total memory bits|M4K" | head -4 || true
rm -f "$here/out/$img.rbf.lint"
python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61 --od 143
