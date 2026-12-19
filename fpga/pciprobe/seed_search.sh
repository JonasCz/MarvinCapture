#!/bin/sh
# Tries fitter seeds for pciprobe in parallel on the Linux build host and prints, per seed, the pads the
# lint's bitstream gate would reject (as fpga/pinmon/seed_search.sh). Put a clean seed into pciprobe.qsf
# (SEED) and run build.sh, which runs the full lint.
# Runs as one job of scripts/fpga-remote.sh: every Quartus process takes a host slot (one per core,
# the rest queue), and the classifier (solve_coded.py + dbx.json, shipped with the job) runs on the host.
#   fpga/pciprobe/seed_search.sh SEED...       e.g. fpga/pciprobe/seed_search.sh 1 2 3 4 5 6
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
seeds="$*"
[ -n "$seeds" ] || { echo "usage: $0 SEED..."; exit 2; }
. "$here/pads.sh"
# the drive + slew assignments of the image (scripts/re/drive-table.txt; DRIVE=<variant> for an A/B entry)
drv="${DRIVE:-pciprobe}"
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/seed_search.drive.qsf"
"$repo/scripts/fpga-remote.sh" run pciprobe_seedsearch "$here" "
for s in $seeds; do
 (
  d=\$W/pciprobe_seed\$s; mkdir -p \$d && cd \$d
  cp \$H/pciprobe.v \$H/pciprobe.sdc \$H/pciprobe.qsf \$H/pciprobe.qpf .
  for f in pci_core pci_master pci_arb pci_target i2c_slave regs_common; do cp \$H/../common/\$f.v .; done
  cat \$H/out/seed_search.drive.qsf >> pciprobe.qsf
  sed -i '/-name SEED /d' pciprobe.qsf; echo \"set_global_assignment -name SEED \$s\" >> pciprobe.qsf
  \"\$Q\"/quartus_map pciprobe > map.log 2>&1 && \"\$Q\"/quartus_fit pciprobe > fit.log 2>&1 && \"\$Q\"/quartus_asm pciprobe > asm.log 2>&1 || { echo \"seed \$s: build failed\"; exit; }
  f=output_files/pciprobe.rbf; [ -f \$f ] || f=pciprobe.rbf
  bad=\$(cd \$R && python3 -I scripts/re/solve_coded.py classify \$DBX \$d/\$f | python3 -c '
import re, sys
allow = set(int(x) for x in \"$PCIPROBE_ALLOW,$PCIPROBE_OD\".split(\",\"))
pull = set(int(x) for x in \"$PCIPROBE_PULLUP\".split(\",\"))
for l in sys.stdin:
    m = re.match(r\"\\s+PIN_(\\d+)\\s+(\\S)\\s\", l)
    if not m or int(m.group(1)) in allow: continue
    p, mode = int(m.group(1)), m.group(2)
    good = mode in (set(\"UIRP\") if p in pull else set(\"UIR\")) and \"NO EXACT\" not in l
    if not good: print(\"PIN_%d(%s)\" % (p, mode), end=\" \")
')
  echo \"seed \$s: bad: \$bad\"
 ) &
done
wait
"
