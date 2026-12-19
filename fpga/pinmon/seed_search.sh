#!/bin/sh
# Tries fitter seeds for the pin monitor in parallel on the Linux build host and prints, per seed, the
# pads that the lint's bitstream gate would reject (README.md, "Lint"). Put a clean seed into pinmon.qsf
# (SEED) and run build.sh (and build.sh pu), which run the full lint.
# Runs as one job of scripts/fpga-remote.sh: every Quartus process takes a host slot (one per core,
# the rest queue), and the classifier (solve_coded.py + dbx.json, shipped with the job) runs on the host.
#   fpga/pinmon/seed_search.sh [pu] SEED...       e.g. fpga/pinmon/seed_search.sh 1 2 3 4 5 6
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
variant=""
[ "${1:-}" = "pu" ] && { variant=pu; shift; }
seeds="$*"
[ -n "$seeds" ] || { echo "usage: $0 [pu] SEED..."; exit 2; }
# the drive + slew assignments of the image (scripts/re/drive-table.txt; DRIVE=<variant> for an A/B entry)
drv="${DRIVE:-pinmon}"
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/seed_search.drive.qsf"
"$repo/scripts/fpga-remote.sh" run pinmon_seedsearch "$here" "
for s in $seeds; do
 (
  d=\$W/pinmon_seed$variant\$s; mkdir -p \$d && cd \$d
  cp \$H/pinmon.v \$H/pinmon_pads.vh \$H/pinmon.sdc \$H/pinmon.qsf \$H/pinmon_pads.qsf \$H/pinmon_routes.rcf \$H/pinmon.qpf .
  for f in crc32_8 rec_fifo pkt_in i2c_slave regs_common testsrc; do cp \$H/../common/\$f.v .; done
  [ '$variant' = pu ] && { cp \$H/pinmon_pullups.qsf .; echo 'source pinmon_pullups.qsf' >> pinmon.qsf; }
  cat \$H/out/seed_search.drive.qsf >> pinmon.qsf
  sed -i '/-name SEED /d' pinmon.qsf; echo \"set_global_assignment -name SEED \$s\" >> pinmon.qsf
  \"\$Q\"/quartus_map pinmon > map.log 2>&1 && \"\$Q\"/quartus_fit pinmon > fit.log 2>&1 && \"\$Q\"/quartus_asm pinmon > asm.log 2>&1 || { echo \"seed \$s: build failed\"; exit; }
  f=output_files/pinmon.rbf; [ -f \$f ] || f=pinmon.rbf
  bad=\$(cd \$R && python3 -I scripts/re/solve_coded.py classify \$DBX \$d/\$f | python3 -c '
import re, sys
allow = {1,2,3,4,5,6,7,144,127,128,130,131,132,133,143}
pull = set(range(67,80)) | {82,83,84,85,91,94,96,97,98,99,100} | set(range(103,115)) - {109} | {119,120,121,122,123,125,126}
ok = set(\"UIP\") if \"$variant\" == \"pu\" else set(\"UI\")
for l in sys.stdin:
    m = re.match(r\"\\s+PIN_(\\d+)\\s+(\\S)\\s\", l)
    if not m or int(m.group(1)) in allow: continue
    p, mode = int(m.group(1)), m.group(2)
    good = mode in (ok if p in pull else set(\"UI\")) and \"NO EXACT\" not in l
    if not good: print(\"PIN_%d(%s)\" % (p, mode), end=\" \")
')
  echo \"seed \$s: bad: \$bad\"
 ) &
done
wait
"
