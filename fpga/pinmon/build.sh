#!/bin/sh
# Builds the pin monitor with Quartus II 11.0 on the Linux build host (scripts/fpga-remote.sh) (as fpga/rawcap/build.sh), then
# runs the safety lint on the Mac (scripts/re/lint_rbf.py; on PASS it writes out/<image>.rbf.lint).
#   fpga/pinmon/build.sh        -> out/pinmon.rbf     (all monitored pads plain inputs)
#   fpga/pinmon/build.sh pu     -> out/pinmon_pu.rbf  (the same with weak pull-ups on the 43 PCI pads,
#                                  pinmon_pullups.qsf, to tell floating PCI lines from pulled-up ones)
#   fpga/pinmon/build.sh dbg    -> out/pinmon_dbg.rbf  (the normal design under its own name, for the
#                                  FIFOADR experiments with register 2c)
#   SEED=n fpga/pinmon/build.sh [pu|dbg]  overrides the fitter seed of pinmon.qsf for this build.
# Each .rbf is 78,422 bytes; the Quartus reports land next to it as out/<image>.*.rpt.
# Drive + slew: the image's entry of scripts/re/drive-table.txt (appended to the .qsf as
# out/<img>.drive.qsf; lint --drive). DRIVE=<variant> builds an A/B drive variant of the table.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=pinmon
[ "${1:-}" = "pu" ] && img=pinmon_pu
[ "${1:-}" = "dbg" ] && img=pinmon_dbg
if [ -n "${DRIVE:-}" ]; then
    python3 -I "$repo/scripts/re/drive_table.py" descends "$DRIVE" "$img" || {
        echo "DRIVE=$DRIVE is not a drive-table variant of $img"; exit 2; }
    img=$DRIVE
fi
drv=$img                                   # the image's entry in the drive table
img="$img${TAG:-}"                         # TAG=_x: a separate image name (parallel builds, seed searches)
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/$img.drive.qsf"
"$repo/scripts/fpga-remote.sh" run "$img" "$here" "
set -e
d=\$W/pinmon
mkdir -p \$d
cp \$H/pinmon.v \$H/pinmon_pads.vh \$H/pinmon.sdc \$H/pinmon.qsf \$H/pinmon_pads.qsf \$H/pinmon_routes.rcf \$d/
cp \$H/../common/crc32_8.v \$H/../common/rec_fifo.v \$H/../common/pkt_in.v \$H/../common/i2c_slave.v \$H/../common/regs_common.v \$H/../common/testsrc.v \$d/
cd \$d
# the revision is named after the image (outputs $img.rbf, $img.fit.rpt, ...); top level stays pinmon
mv pinmon.qsf $img.qsf.tmp && mv $img.qsf.tmp $img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
cat \$H/out/$img.drive.qsf >> $img.qsf
if [ '${1:-}' = pu ]; then cp \$H/pinmon_pullups.qsf .; echo 'source pinmon_pullups.qsf' >> $img.qsf; fi
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f \$OUT/
cp build.log \$OUT/$img.build.log
cp output_files/*.rpt \$OUT/ 2>/dev/null || cp *.rpt \$OUT/ 2>/dev/null || true
"
ls -l "$here/out/$img.rbf"
rm -f "$here/out/$img.rbf.lint"
PCI=67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,96,97,98,99,100,103,104,105,106,107,108,110,111,112,113,114,119,120,121,122,123,125,126
if [ "${1:-}" = pu ]; then
    "$repo/scripts/fpga-remote.sh" finish "$img" "$here/out" python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133 --od 143 --pullup $PCI \
        --drive "$drv"
else
    "$repo/scripts/fpga-remote.sh" finish "$img" "$here/out" python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133 --od 143 \
        --drive "$drv"
fi
