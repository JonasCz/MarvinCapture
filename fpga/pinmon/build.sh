#!/bin/sh
# Builds the pin monitor with Quartus II 11.0 in the OrbStack VM "re" (as fpga/rawcap/build.sh), then
# runs the safety lint on the Mac (scripts/re/lint_rbf.py; on PASS it writes out/<image>.rbf.lint).
#   fpga/pinmon/build.sh        -> out/pinmon.rbf     (all monitored pads plain inputs)
#   fpga/pinmon/build.sh pu     -> out/pinmon_pu.rbf  (the same with weak pull-ups on the 43 PCI pads,
#                                  pinmon_pullups.qsf, to tell floating PCI lines from pulled-up ones)
#   fpga/pinmon/build.sh swap   -> out/pinmon_swap.rbf (diagnostic: FIFOADR0 on 131 and FIFOADR1 on 130,
#                                  the other way round from fpga-own-design.md; see README)
#   fpga/pinmon/build.sh dbg    -> out/pinmon_dbg.rbf  (the normal design under its own name, for the
#                                  FIFOADR experiments with register 2c)
#   SEED=n fpga/pinmon/build.sh [pu|swap]  overrides the fitter seed of pinmon.qsf for this build.
# Each .rbf is 78,422 bytes; the Quartus reports land next to it as out/<image>.*.rpt.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=pinmon
[ "${1:-}" = "pu" ] && img=pinmon_pu
[ "${1:-}" = "swap" ] && img=pinmon_swap
[ "${1:-}" = "dbg" ] && img=pinmon_dbg
orb -m re bash -c "
set -e
Q=\$HOME/altera/11.0/quartus/bin
d=/tmp/$img/pinmon
rm -rf /tmp/$img && mkdir -p \$d
cp '$here'/pinmon.v '$here'/pinmon_pads.vh '$here'/pinmon.sdc '$here'/pinmon.qsf '$here'/pinmon_pads.qsf '$here'/pinmon_routes.rcf \$d/
cp '$here'/../common/crc32_8.v '$here'/../common/rec_fifo.v '$here'/../common/pkt_in.v '$here'/../common/i2c_slave.v '$here'/../common/regs_common.v '$here'/../common/testsrc.v \$d/
cd \$d
# the revision is named after the image (outputs $img.rbf, $img.fit.rpt, ...); top level stays pinmon
mv pinmon.qsf $img.qsf.tmp && mv $img.qsf.tmp $img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
if [ $img = pinmon_pu ]; then cp '$here'/pinmon_pullups.qsf .; echo 'source pinmon_pullups.qsf' >> $img.qsf; fi
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
if [ $img = pinmon_swap ]; then
  sed -i 's/^set_location_assignment PIN_130 -to fifoadr\[0\]/set_location_assignment PIN_131 -to fifoadr[0]/; s/^set_location_assignment PIN_131 -to fifoadr\[1\]/set_location_assignment PIN_130 -to fifoadr[1]/' $img.qsf
  grep -q 'PIN_131 -to fifoadr\[0\]' $img.qsf && grep -q 'PIN_130 -to fifoadr\[1\]' $img.qsf || { echo 'swap failed'; exit 1; }
fi
\$Q/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\$Q/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\$Q/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\$Q/quartus_sta $img >> build.log 2>&1 || true
mkdir -p '$here'/out
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f '$here'/out/
cp build.log '$here'/out/$img.build.log
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
"
ls -l "$here/out/$img.rbf"
rm -f "$here/out/$img.rbf.lint"
PCI=67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,96,97,98,99,100,103,104,105,106,107,108,110,111,112,113,114,119,120,121,122,123,125,126
if [ $img = pinmon_pu ]; then
    python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132 --od 143 --pullup $PCI
else
    python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132 --od 143
fi
