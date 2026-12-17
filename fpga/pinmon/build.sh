#!/bin/sh
# Builds pinmon.rbf with Quartus II 11.0 in the OrbStack VM "re" (as fpga/rawcap/build.sh), then runs
# the safety lint on the Mac (scripts/re/lint_rbf.py; writes out/pinmon.rbf.lint on PASS).
# Output: fpga/pinmon/out/pinmon.rbf (78,422 bytes) + reports.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
orb -m re bash -c "
set -e
Q=\$HOME/altera/11.0/quartus/bin
rm -rf /tmp/pinmon && mkdir -p /tmp/pinmon/pinmon
cp '$here'/pinmon.v '$here'/pinmon_pads.vh '$here'/pinmon.sdc '$here'/pinmon.qsf '$here'/pinmon_pads.qsf '$here'/pinmon_routes.rcf '$here'/pinmon.qpf /tmp/pinmon/pinmon/
cp '$here'/../common/crc32_8.v '$here'/../common/rec_fifo.v '$here'/../common/pkt_in.v '$here'/../common/i2c_slave.v '$here'/../common/regs_common.v '$here'/../common/testsrc.v /tmp/pinmon/pinmon/
cd /tmp/pinmon/pinmon
\$Q/quartus_map pinmon > build.log 2>&1 || { tail -40 build.log; exit 1; }
\$Q/quartus_fit pinmon >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\$Q/quartus_asm pinmon >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\$Q/quartus_sta pinmon >> build.log 2>&1 || true
mkdir -p '$here'/out
cp output_files/pinmon.rbf build.log '$here'/out/ 2>/dev/null || cp pinmon.rbf build.log '$here'/out/
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
"
ls -l "$here/out/pinmon.rbf"
rm -f "$here/out/pinmon.rbf.lint"
python3 "$repo/scripts/re/lint_rbf.py" "$here/out/pinmon.rbf" 1,2,3,4,5,6,7,144,127,128,130,131,132,143
