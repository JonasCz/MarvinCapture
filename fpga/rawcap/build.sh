#!/bin/sh
# Builds rawcap.rbf with Quartus II 11.0 in the OrbStack VM "re" (fpga-pinout-re.md section 12).
# The project is copied to a VM-local folder (Quartus dislikes spaces in paths); the .rbf and the
# reports come back here. Output: fpga/rawcap/out/rawcap.rbf (78,422 bytes).
set -e
here="$(cd "$(dirname "$0")" && pwd)"
orb -m re bash -c "
set -e
Q='$here/../tools/quartus'
rm -rf /tmp/rawcap && mkdir -p /tmp/rawcap/rawcap /tmp/rawcap/common
cp '$here'/rawcap.v '$here'/rawcap.sdc '$here'/rawcap.qsf '$here'/rawcap.qpf /tmp/rawcap/rawcap/
cp '$here'/../common/marvin700_pins.qsf /tmp/rawcap/common/
cd /tmp/rawcap/rawcap
\"\$Q\"/quartus_map rawcap > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit rawcap >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm rawcap >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta rawcap >> build.log 2>&1 || true
mkdir -p '$here'/out
cp output_files/rawcap.rbf build.log '$here'/out/ 2>/dev/null || cp rawcap.rbf build.log '$here'/out/
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
"
ls -l "$here/out/rawcap.rbf"
