#!/bin/sh
# Builds rawcap.rbf with Quartus II 11.0 on the Linux build host (scripts/fpga-remote.sh) (fpga-pinout-re.md section 12).
# The project is copied to a job folder on the host (Quartus dislikes spaces in paths); the .rbf and the
# reports come back here. Output: fpga/rawcap/out/rawcap.rbf (78,422 bytes).
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=rawcap
"$repo/scripts/fpga-remote.sh" run "$img" "$here" "
set -e
mkdir -p \$W/rawcap \$W/common
cp \$H/rawcap.v \$H/rawcap.sdc \$H/rawcap.qsf \$H/rawcap.qpf \$W/rawcap/
cp \$H/../common/marvin700_pins.qsf \$W/common/
cd \$W/rawcap
\"\$Q\"/quartus_map rawcap > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit rawcap >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm rawcap >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta rawcap >> build.log 2>&1 || true
cp output_files/rawcap.rbf build.log \$OUT/ 2>/dev/null || cp rawcap.rbf build.log \$OUT/
cp output_files/*.rpt \$OUT/ 2>/dev/null || cp *.rpt \$OUT/ 2>/dev/null || true
"
ls -l "$here/out/rawcap.rbf"
"$repo/scripts/fpga-remote.sh" finish "$img" "$here/out"
