#!/bin/sh
# Builds the dvout image (design id 5, phase 3 playout) with Quartus II 11.0 in the OrbStack VM "re"
# (FEX launcher fpga/tools/quartus, as fpga/dv/build.sh), then runs the safety lint on the Mac
# (scripts/re/lint_rbf.py, both gates + --tristate on the PCI pads; on PASS it writes out/<image>.rbf.lint).
#   fpga/dvout/build.sh            -> out/dvout.rbf (IFCLK 30 MHz: the FW3226's PCI clock)
#   SEED=n fpga/dvout/build.sh     overrides the fitter seed of dvout.qsf for this build
#   IMG=name fpga/dvout/build.sh   writes out/<name>.rbf (and reports) instead of out/dvout.rbf;
#                                  the VM work dir is /tmp/<name>, so parallel builds need distinct names
#   TAG=_x                         appended to the image name (parallel builds, seed searches)
#   DRIVE=name fpga/dvout/build.sh an A/B drive variant from scripts/re/drive-table.txt (must descend
#                                  from dvout; out/<name>.rbf)
# Drive + slew: the image's entry of scripts/re/drive-table.txt (dvout : dv; appended to the .qsf as
# out/<img>.drive.qsf; lint --drive): PCI 24 mA fast, FIFO strobes 24 mA slow (30 MHz), SDA 4 mA slow.
# Shared sources are copied from fpga/dv (dv_trace.v) and fpga/common (unchanged); dvout_core / dvout_pci_core /
# dvout_pci_target are this image's own copies of dv_core / pci_core / pci_target; the allow-list is
# pads.sh (dv's minus FD); do not widen it.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=dvout
if [ -n "${DRIVE:-}" ]; then
    python3 -I "$repo/scripts/re/drive_table.py" descends "$DRIVE" "$img" || {
        echo "DRIVE=$DRIVE is not a drive-table variant of $img"; exit 2; }
    img=$DRIVE
fi
drv=$img                                   # the image's entry in the drive table
[ -n "${IMG:-}" ] && img=$IMG
img="$img${TAG:-}"
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/$img.drive.qsf"
orb -m re bash -c "
set -e
Q='$repo/fpga/tools/quartus'
d=/tmp/$img/dvout
rm -rf /tmp/$img && mkdir -p \$d
cp '$here'/dvout.v '$here'/dvout_it.v '$here'/dvout_core.v '$here'/dvout_pci_core.v '$here'/dvout_pci_target.v '$here'/dvout.sdc \$d/
cp '$here'/../dv/dv_trace.v \$d/
cp '$here'/dvout.qsf \$d/$img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > \$d/$img.qpf
for f in pci_master pci_arb i2c_slave regs_common rec_fifo pkt_in crc32_8 testsrc fx2_out_rd rec_out; do cp '$here'/../common/\$f.v \$d/; done
cd \$d
cat '$here'/out/$img.drive.qsf >> $img.qsf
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
python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow "$DVOUT_ALLOW" --od "$DVOUT_OD" \
    --pullup "$DVOUT_PULLUP" --tristate "$DVOUT_TRISTATE" --drive "$drv"
