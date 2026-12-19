#!/bin/sh
# Builds the dv image with Quartus II 11.0 on the Linux build host (scripts/fpga-remote.sh) (as fpga/pciprobe/build.sh), then
# runs the safety lint on the Mac (scripts/re/lint_rbf.py, both gates + --tristate; on PASS it writes
# out/<image>.rbf.lint).
#   fpga/dv/build.sh          -> out/dv.rbf      (no trace, no test source: 8+ M4K free for phase 2)
#   fpga/dv/build.sh dbg      -> out/dv_dbg.rbf  (HAS_TRACE = 1: the PCI trace for bring-up, if it fits)
#   IFCLK = 30 MHz: it is the FW3226's PCI clock (33 MHz max), so the dv mode never runs at 48 MHz.
#   MHZ=48 fpga/dv/build.sh   timing margin check only (out/dv_48.rbf, period 20.833, FLUSH 48000)
#   SEED=n fpga/dv/build.sh   overrides the fitter seed of dv.qsf for this build
#   IMG=name fpga/dv/build.sh  writes out/<name>.rbf (and reports) instead of out/dv.rbf
#   DRIVE=dv_pci16 fpga/dv/build.sh  an A/B drive variant from scripts/re/drive-table.txt
#                             (out/dv_pci16.rbf; must descend from the image built)
# Drive + slew: the image's entry of scripts/re/drive-table.txt (appended to the .qsf as
# out/<img>.drive.qsf; lint --drive): PCI 24 mA fast, FD + FIFO strobes 24 mA slow (30 MHz), SDA 4 mA slow.
# The allow-list is the image's whole set of driven pads (pads.sh, dv-image.md "Safety"); do not widen it.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=dv
[ "${1:-}" = "dbg" ] && img=dv_dbg
[ "${MHZ:-30}" = "48" ] && img=${img}_48
base=$img
if [ -n "${DRIVE:-}" ]; then
    python3 -I "$repo/scripts/re/drive_table.py" descends "$DRIVE" "$img" || {
        echo "DRIVE=$DRIVE is not a drive-table variant of $img"; exit 2; }
    img=$DRIVE
fi
drv=$img                                   # the image's entry in the drive table
case $drv in dv_pci16) SEED="${SEED:-3}" ;; esac   # lint-clean seed of the A/B variant (rev 5: 3; 5 does not route) (dv.qsf: dv's own)
[ -n "${IMG:-}" ] && img=$IMG              # another output name (e.g. IMG=dv_p2: a phase-2 trial next to dv.rbf)
img="$img${TAG:-}"                         # TAG=_x: a separate image name (parallel builds, seed searches)
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/$img.drive.qsf"
"$repo/scripts/fpga-remote.sh" run "$img" "$here" "
set -e
d=\$W/dv
mkdir -p \$d
cp \$H/dv.v \$H/dv_core.v \$H/dv_ir.v \$H/dv_trace.v \$H/dv.sdc \$d/
cp \$H/dv.qsf \$d/$img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > \$d/$img.qpf
for f in pci_core pci_master pci_arb pci_target i2c_slave regs_common rec_fifo pkt_in crc32_8 testsrc; do cp \$H/../common/\$f.v \$d/; done
cd \$d
cat \$H/out/$img.drive.qsf >> $img.qsf
case $base in dv_dbg*) echo 'set_parameter -name HAS_TRACE 1' >> $img.qsf;; esac
case $base in *_48) sed -i 's/-period 33.333/-period 20.833/' dv.sdc; echo 'set_parameter -name FLUSH 48000' >> $img.qsf;; esac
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
. "$here/pads.sh"
"$repo/scripts/fpga-remote.sh" finish "$img" "$here/out" python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow "$DV_ALLOW" --od "$DV_OD" \
    --pullup "$DV_PULLUP" --tristate "$DV_TRISTATE" --drive "$drv"
