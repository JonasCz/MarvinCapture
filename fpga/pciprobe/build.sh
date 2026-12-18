#!/bin/sh
# Builds the PCI bring-up image with Quartus II 11.0 in the OrbStack VM "re" (as fpga/pinmon/build.sh),
# then runs the safety lint on the Mac (scripts/re/lint_rbf.py; on PASS it writes out/pciprobe.rbf.lint).
#   fpga/pciprobe/build.sh            -> out/pciprobe.rbf (78,422 bytes), reports out/pciprobe.*.rpt
#   SEED=n fpga/pciprobe/build.sh     overrides the fitter seed of pciprobe.qsf for this build
# The allow-list below is the image's whole set of driven pads (README.md, "Safety"); do not widen it.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=pciprobe
orb -m re bash -c "
set -e
Q='$repo/fpga/tools/quartus'
d=/tmp/$img/$img
rm -rf /tmp/$img && mkdir -p \$d
cp '$here'/pciprobe.v '$here'/pciprobe.sdc '$here'/pciprobe.qsf '$here'/pciprobe.qpf \$d/
for f in pci_core pci_master pci_arb pci_target i2c_slave regs_common; do cp '$here'/../common/\$f.v \$d/; done
cd \$d
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
mkdir -p '$here'/out
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f '$here'/out/
cp build.log '$here'/out/$img.build.log
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
"
ls -l "$here/out/$img.rbf"
rm -f "$here/out/$img.rbf.lint"
. "$here/pads.sh"
python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow "$PCIPROBE_ALLOW" --od "$PCIPROBE_OD" \
    --pullup "$PCIPROBE_PULLUP" --tristate "$PCIPROBE_TRISTATE"
