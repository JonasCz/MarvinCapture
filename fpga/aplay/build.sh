#!/bin/sh
# Builds aplay.rbf with Quartus II 11.0 on the Linux build host
# (scripts/fpga-remote.sh), runs the slow- and fast-model timing analyses (out/<img>.sta.rpt,
# out/<img>_fast.sta.rpt) and then the safety lint on the Mac (scripts/re/lint_rbf.py; on PASS it
# writes out/<img>.rbf.lint).
#   fpga/aplay/build.sh            -> out/aplay.rbf     IFCLK 48 MHz, SLRD from the PLL (SLRD_PS in aplay.v)
#   fpga/aplay/build.sh si         -> out/aplay_si.rbf  + STATUS_IN = 1 (status records on an IN FIFO,
#                                     fx2_bus_arb; needs a firmware layout with an IN endpoint)
#   fpga/aplay/build.sh 30         -> out/aplay30.rbf   IFCLK 30 MHz fallback: no PLL (it does not lock
#                                     below ~35 MHz input), SLRD straight from its register
#   PS=19350 fpga/aplay/build.sh   -> out/aplay_ps19350.rbf  SLRD PLL phase sweep (slrd_sweep.sh)
#   SEED=n fpga/aplay/build.sh [si|30]  overrides the fitter seed of aplay.qsf for this build
#   DRIVE=aplay_vpo24 fpga/aplay/build.sh  an A/B drive variant from scripts/re/drive-table.txt
#                                     (out/aplay_vpo24.rbf; must descend from the image built)
# Driven pads (docs/handoff/aplay-image.md section 2): FX2 1-7, 144, 127, 128, 130-133; AC-link 57, 61;
# SDA 143 (open drain); NEW: the pixel bus 47-53, 55 (output enable = reg 20 b1, powers up off).
# Drive + slew: the image's entry of scripts/re/drive-table.txt (appended to the .qsf as
# out/<img>.drive.qsf; lint --drive): FIFO strobes 24 mA fast (slow in aplay30), VPO, AC-link and SDA
# 4 mA slow.
set -e
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
img=aplay
[ "${1:-}" = "si" ] && img=aplay_si
[ "${1:-}" = "30" ] && img=aplay30
if [ -n "${DRIVE:-}" ]; then
    python3 -I "$repo/scripts/re/drive_table.py" descends "$DRIVE" "$img" || {
        echo "DRIVE=$DRIVE is not a drive-table variant of $img"; exit 2; }
    img=$DRIVE
fi
drv=$img                                   # the image's entry in the drive table
[ -n "${PS:-}" ] && img=${img}_ps$PS
img="$img${TAG:-}"                         # TAG=_x: a separate image name (parallel builds, seed searches)
mkdir -p "$here/out"
python3 -I "$repo/scripts/re/drive_table.py" qsf "$drv" > "$here/out/$img.drive.qsf"
"$repo/scripts/fpga-remote.sh" run "$img" "$here" "
set -e
mkdir -p \$W/aplay \$W/common
cp \$H/aplay.v \$H/aplay_dec.v \$H/aplay_video.v \$H/aplay_audio.v \$H/aplay_afifo.v \$H/aplay.sdc \$H/aplay.qsf \$H/aplay.qpf \$W/aplay/
for f in fx2_out_rd fx2_bus_arb rec_out pkt_in rec_fifo crc32_8 regs_common i2c_slave; do cp \$H/../common/\$f.v \$W/aplay/; done
cp \$H/../common/marvin700_pins.qsf \$W/common/
cd \$W/aplay
if [ -n '${PS:-}' ]; then sed -i 's/SLRD_PS   = \"[0-9]*\"/SLRD_PS   = \"${PS:-}\"/' aplay.v; grep -q 'SLRD_PS   = \"${PS:-}\"' aplay.v; fi
if [ $img != aplay ]; then
    mv aplay.qsf $img.qsf; printf 'QUARTUS_VERSION = \"11.0\"\nPROJECT_REVISION = \"$img\"\n' > $img.qpf
fi
if [ '${1:-}' = 30 ]; then
    echo 'set_global_assignment -name VERILOG_MACRO "APLAY_NO_PLL=1"' >> $img.qsf
    sed -i -e 's/-name ifclk -period 20.833/-name ifclk -period 33.333/' -e 's/ u_pll|pll|clk\[0\]//' -e '/u_pll/d' -e '/derive_pll_clocks/d' aplay.sdc
fi
if [ '${1:-}' = si ]; then
    echo 'set_global_assignment -name VERILOG_MACRO "APLAY_STATUS_IN=1"' >> $img.qsf
    echo 'set_global_assignment -name CYCLONE_OPTIMIZATION_TECHNIQUE AREA' >> $img.qsf
    printf 'set_output_delay -clock ifclk -max 9.2 [get_ports {fd[*]}]\nset_output_delay -clock ifclk -min 0 [get_ports {fd[*]}]\n' >> aplay.sdc
fi
cat \$H/out/$img.drive.qsf >> $img.qsf
if [ -n '${SEED:-}' ]; then sed -i '/-name SEED /d' $img.qsf; echo 'set_global_assignment -name SEED ${SEED:-}' >> $img.qsf; fi
\"\$Q\"/quartus_map $img > build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_fit $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_asm $img >> build.log 2>&1 || { tail -40 build.log; exit 1; }
\"\$Q\"/quartus_sta $img >> build.log 2>&1 || true
f=output_files/$img.rbf; [ -f \$f ] || f=$img.rbf
cp \$f \$OUT/
cp output_files/*.rpt \$OUT/ 2>/dev/null || cp *.rpt \$OUT/ 2>/dev/null || true
cp \$(ls output_files/$img.sta.rpt $img.sta.rpt 2>/dev/null | head -1) \$OUT/$img.sta.rpt
\"\$Q\"/quartus_sta $img --model=fast > staf.log 2>&1 || true
r=output_files/$img.sta.rpt; [ -f \$r ] || r=$img.sta.rpt
cp \$r \$OUT/${img}_fast.sta.rpt
cp build.log \$OUT/$img.build.log
"
ls -l "$here/out/$img.rbf"
rm -f "$here/out/$img.rbf.lint"
ALLOW=1,2,3,4,5,6,7,144,127,128,130,131,132,133,57,61,47,48,49,50,51,52,53,55
if [ "${1:-}" != si ]; then
    # FD is an input here: not in the allow list, so the lint proves it is never driven
    "$repo/scripts/fpga-remote.sh" finish "$img" "$here/out" python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow 127,128,130,131,132,133,57,61,47,48,49,50,51,52,53,55 \
        --od 143 --tristate 47,48,49,50,51,52,53,55 --drive "$drv"
else
    "$repo/scripts/fpga-remote.sh" finish "$img" "$here/out" python3 "$repo/scripts/re/lint_rbf.py" "$here/out/$img.rbf" --allow "$ALLOW" --od 143 \
        --tristate 1,2,3,4,5,6,7,144,47,48,49,50,51,52,53,55 --drive "$drv"
fi
