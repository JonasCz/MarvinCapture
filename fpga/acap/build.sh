#!/bin/sh
# Builds the analog capture images with Quartus II 11.0 in the OrbStack VM "re" (as
# fpga/pinmon/build.sh), then runs the safety lint on the Mac (scripts/re/lint_rbf.py; on PASS it
# writes out/<image>.rbf.lint). One source (acap.v), two designs (owner, 2026-12-18):
#   fpga/acap/build.sh          -> out/acap.rbf     design 2: BT.656 + per-line audio + test generator, 48 MHz
#   fpga/acap/build.sh 30       -> out/acap30.rbf   the same timed at 30 MHz, FLUSH for 30 MHz
#   fpga/acap/build.sh raw      -> out/araw.rbf     design 4: raw mode + per-line audio + line coder (MED + LS4), 48 MHz
#   fpga/acap/build.sh raw30    -> out/araw30.rbf   the same timed at 30 MHz (the coder is for 48 MHz)
#   LLC_PLL=1 fpga/acap/build.sh [30|raw|raw30]  -> out/acap_pll.rbf, acap30_pll, araw_pll, araw30_pll:
#                               the LLC domain through PLL1 (rev 4's clock) instead of straight from pin 17
#                               (the default again since round 11; register 3d b3 = 1 in the _pll images)
#   fpga/acap/build.sh diag     -> out/acap_diag.rbf  acap + the LONG-line diagnostics (DIAG=1, no generator;
#                               acap-image.md section 14), 48 MHz; not in the manifest (--dev-image)
#   fpga/acap/build.sh diag30   -> out/acap_diag30.rbf the same at 30 MHz (loaded at 30 MHz by its name)
#   SEED=n fpga/acap/build.sh   overrides the fitter seed (the lint is seed-sensitive)
#   PARAMS="CODER_2D=0" fpga/acap/build.sh raw   top-level parameters (budget variants)
#   DRIVE=acap_fdslow fpga/acap/build.sh  an A/B drive variant from scripts/re/drive-table.txt: builds
#                               out/acap_fdslow.rbf; the variant must descend from the image the
#                               arguments select (acap here; e.g. DRIVE=x fpga/acap/build.sh 30 needs x : acap30)
#   TAG=_x                      appended to the image name (parallel builds); the drive entry stays the image's
# Each .rbf is 78,422 bytes; reports land in out/<image>.*.rpt, the timing summary in
# out/<image>.sta.summary. Output drive + slew come from the drive table (scripts/re/drive-table.txt,
# appended to the .qsf as out/<image>.drive.qsf; the lint's --drive checks them): 48 MHz images FD and
# FIFO strobes 24 mA fast, 30 MHz images 24 mA slow, AC-link 57 / 61 and SDA 143 4 mA slow.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=acap; sdc=acap.sdc; hz=48000000
RAWP="DESIGN=4 HAS_656=0 HAS_RAW=1 HAS_GEN=0"
case "${1:-}" in
30) img=acap30; sdc=acap30.sdc; hz=30000000 ;;
raw) img=araw; PARAMS="$RAWP ${PARAMS:-}" ;;
raw30) img=araw30; sdc=acap30.sdc; hz=30000000; PARAMS="$RAWP ${PARAMS:-}" ;;
diag) img=acap_diag; PARAMS="DIAG=1 HAS_GEN=0 ${PARAMS:-}" ;;
diag30) img=acap_diag30; sdc=acap30.sdc; hz=30000000; PARAMS="DIAG=1 HAS_GEN=0 ${PARAMS:-}" ;;
esac
if [ "${LLC_PLL:-0}" = 1 ]; then img=${img}_pll; PARAMS="LLC_PLL=1 ${PARAMS:-}"; fi
base=$img
if [ -n "${DRIVE:-}" ]; then
    python3 -I "$repo/scripts/re/drive_table.py" descends "$DRIVE" "$img" || {
        echo "DRIVE=$DRIVE is not a drive-table variant of $img"; exit 2; }
    img=$DRIVE
fi
drv=$img                                   # the image's entry in the drive table
# lint-passing seeds (the lint's classifier gate is seed-sensitive: pad 50 (VPO, registered input) or
# 109 (unused) then fail to classify exactly). Searched 2026-12-19 with the drive table
# (crosstalk-audit.md 8) on the HDL with package B's DIAG hooks (896678b): acap 1, acap30 9, araw 1,
# araw30 9, acap_pll 5, araw_pll 1, acap_diag 2, acap_diag30 2 (review-fix HDL, 2026-12-19; 1 and the old 8 fail); A/B variants: acap_fdslow 2
# (3), acap_fd16 2 (3), acap_sda24 1, acap_diag_fdslow 3, acap_diag_fd16 3.
case $img in
acap_fdslow|acap_fd16) SEED="${SEED:-2}" ;;
acap_sda24) SEED="${SEED:-1}" ;;
acap_diag_fdslow) SEED="${SEED:-3}" ;;
acap_diag_fd16) SEED="${SEED:-3}" ;;
esac
case $base in
acap) SEED="${SEED:-1}" ;;
acap30) SEED="${SEED:-9}" ;;
araw) SEED="${SEED:-1}" ;;
araw30) SEED="${SEED:-9}" ;;
acap_pll) SEED="${SEED:-5}" ;;
araw_pll) SEED="${SEED:-1}" ;;
acap_diag) SEED="${SEED:-2}" ;;
acap_diag30) SEED="${SEED:-2}" ;;
*) SEED="${SEED:-1}" ;;
esac
img="$img${TAG:-}"                       # TAG=_x: a separate image name (parallel builds)
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/$img.drive.qsf"
orb -m re bash -c "
set -e
Q='$repo/fpga/tools/quartus'
d=/tmp/$img/acap
rm -rf /tmp/$img && mkdir -p \$d
cp '$here'/*.v '$here'/acap.qsf \$d/
cp '$here'/$sdc \$d/acap.sdc
cp '$here'/../common/marvin700_pins.qsf '$here'/../common/afifo.v '$here'/../common/ac97_cap.v '$here'/../common/crc32_8.v '$here'/../common/rec_fifo.v '$here'/../common/pkt_in.v '$here'/../common/i2c_slave.v '$here'/../common/regs_common.v \$d/
cd \$d
[ $img = acap ] || mv acap.qsf $img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
echo 'set_parameter -name IFCLK_HZ $hz' >> $img.qsf
cat '$here'/out/$img.drive.qsf >> $img.qsf
for kv in ${PARAMS:-}; do echo \"set_parameter -name \${kv%%=*} \${kv#*=}\" >> $img.qsf; done
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
\"\$Q\"/quartus_sta $img --do_report_timing > sta.txt 2>&1 || true
mkdir -p '$here'/out
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f '$here'/out/
cp build.log '$here'/out/$img.build.log
cp sta.txt '$here'/out/$img.sta.txt 2>/dev/null || true
cp output_files/*.rpt '$here'/out/ 2>/dev/null || cp *.rpt '$here'/out/ 2>/dev/null || true
"
ls -l "$here/out/$img.rbf"
grep -A12 "Fitter Resource Usage Summary\|; Total logic elements" "$here/out/$img.fit.rpt" | grep -E "Total logic elements|Total memory bits|M4K" | head -4 || true
rm -f "$here/out/$img.rbf.lint"
python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61 --od 143 \
    --drive "$drv"
