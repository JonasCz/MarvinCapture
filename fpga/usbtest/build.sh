#!/bin/sh
# Builds the USB stress test image (design 6, 48 MHz; MarvinUSBtest) with Quartus II 11.0 on the Linux
# build host (scripts/fpga-remote.sh), then runs the safety lint (scripts/re/lint_rbf.py; on PASS it
# writes out/usbtest.rbf.lint). acap's FIFOs and packetizer are taken from fpga/acap as they are.
#   SEED=n fpga/usbtest/build.sh   overrides the fitter seed
#   TAG=_x                         appended to the image name (parallel builds)
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=usbtest
SEED="${SEED:-1}"                          # the shipped image's seed (reproducible builds)
img="$img${TAG:-}"
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf usbtest > "$here/out/$img.drive.qsf"
"$repo/scripts/fpga-remote.sh" run "$img" "$here" "
set -e
d=\$W/usbtest
mkdir -p \$d
cp \$H/*.v \$H/usbtest.qsf \$H/usbtest.sdc \$d/
cp \$H/../acap/acap_pkt.v \$H/../acap/acap_aud.v \$H/../acap/acap_fifo.v \$H/../common/marvin700_pins.qsf \$H/../common/crc32_8.v \$H/../common/i2c_slave.v \$H/../common/regs_common.v \$d/
cd \$d
[ $img = usbtest ] || mv usbtest.qsf $img.qsf
printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
cat \$H/out/$img.drive.qsf >> $img.qsf
sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED $SEED' >> $img.qsf
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
\"\$Q\"/quartus_sta $img --do_report_timing > sta.txt 2>&1 || true
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f \$OUT/
cp build.log \$OUT/$img.build.log
cp sta.txt \$OUT/$img.sta.txt 2>/dev/null || true
cp output_files/*.rpt \$OUT/ 2>/dev/null || cp *.rpt \$OUT/ 2>/dev/null || true
"
ls -l "$here/out/$img.rbf"
rm -f "$here/out/$img.rbf.lint"
"$repo/scripts/fpga-remote.sh" finish "$img" "$here/out" python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 1,2,3,4,5,6,7,144,127,128,130,131,132,133 --od 143 \
    --drive usbtest
