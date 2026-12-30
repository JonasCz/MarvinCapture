#!/bin/bash
# Runs the usbtest benches (fpga/sim/tb_usbtest.v) with iverilog and checks each packet file with the host
# verifier (tests/engine/usbtest_packets.c over src/engine/marvin_usbtest.c).
#
#   fpga/sim/run_usbtest.sh [-j N] [NAME...]        single benches (default: all); list: their names
#
# USBTEST_HOST=FILE uses a built usbtest_packets; else it is built with cc into fpga/sim/out.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
c="$here/../common"
u="$here/../usbtest"
a="$here/../acap"
root="$here/../.."
IV="${IVERILOG:-iverilog}"; VVP="${VVP:-vvp}"
command -v "$IV" >/dev/null 2>&1 || IV=/opt/homebrew/bin/iverilog
command -v "$VVP" >/dev/null 2>&1 || VVP=/opt/homebrew/bin/vvp
J=1
[ "${1:-}" = -j ] && { J=$2; shift 2; }

# name | plusargs | checker options
# rate words: 9 MB/s 12000, 23 MB/s 30667, 28 MB/s 37333 on the wire; record lengths: one per 64 us
benches() {
cat <<'B'
prbs23      |                                                              |
prbs9       | +len=551 +rate_a=12000                                       |
switch28    | +pat=1 +len=1738 +rate_a=37333                               |
count9      | +pat=2 +len=551 +rate_a=12000                                |
zero23      | +pat=3                                                       |
noaudio28   | +aud=0 +len=1738 +rate_a=37333                               |
direct23    | +direct=1                                                    |
direct28    | +direct=1 +len=1738 +rate_a=37333 +aper=199                  |
min16       | +len=16 +rate_a=12000 +run=4000                              |
clamp_lo    | +len=3 +rate_a=12000 +run=3000                               |
max3072     | +len=3072 +rate_a=37333                                      |
clamp_hi    | +len=4000 +rate_a=30667 +run=4000                            |
rate42      | +len=2612 +rate_a=55979 +host=480                          |
flat        | +flat=1 +len=3072 +host=480                                  |
flat_small  | +flat=1 +len=256 +host=480 +run=4000                         |
flat_stall  | +flat=1 +len=1426 +stall_at=2000 +stall=3000 +run=10000      |
burst       | +burst=1 +len=1426 +rate_a=12000 +rate_b=37333 +na=15 +nb=7 +run=12000 |
burst_direct| +burst=1 +direct=1 +len=1426 +rate_a=37333 +rate_b=12000 +na=0 +nb=0 |
stall_cut   | +stall_at=2000 +stall=2000 +stall_n=3 +stall_gap=1500 +run=14000 | --expect-cut
stall_cut28 | +direct=1 +len=1738 +rate_a=37333 +stall_at=2000 +stall=1500 +run=6000 | --expect-cut
stall_max   | +len=3072 +rate_a=37333 +stall_at=2000 +stall=1000 +stall_n=4 +stall_gap=700 +run=10000 | --expect-cut
stall_drop  | +stall_at=2000 +stall=12000 +run=17000                     | --expect-cut --expect-drop
aover_cpu   | +aper=199 +stall_at=2000 +stall=12000 +run=18000            | --expect-cut --expect-drop --expect-audio-loss
aover_direct| +direct=1 +aper=99 +stall_at=2000 +stall=3000 +run=7000 +left=1 | --expect-cut --expect-audio-loss
restart     | +restart=1 +stall_at=2000 +stall=1500 +run=5000              | --any-loss
fast        | +fast=1                                                      |
fast_direct | +direct=1 +fast=1                                            |
flip_flat   | +stall_at=2000 +stall=14000 +flip_at=13000 +run=18000        | --any-loss
peaks       | +stall_at=2000 +stall=2000 +run=6000 +peaks=1                | --any-loss
corrupt_fd  | +corrupt_fd=20580                                            | --expect-crc
corrupt_fifo| +corrupt_fifo=5000                                           | --expect-data
B
}
names() { benches | cut -d'|' -f1 | tr -d ' '; }
[ "${1:-}" = list ] && { names; exit 0; }

mkdir -p "$here/out"
HOST="${USBTEST_HOST:-$here/out/usbtest_packets}"
if [ -z "${USBTEST_HOST:-}" ]; then
    "${CC:-cc}" -O2 -Wall -I "$root/src/engine" -I "$root/src/core" -o "$HOST" "$root/tests/engine/usbtest_packets.c" \
        "$root/src/engine/marvin_usbtest.c" "$root/src/engine/marvin_fpkt.c" "$root/src/engine/marvin_ajoin.c" "$root/src/core/marvin_fs.c" -lm || exit 1
fi
"$IV" -g2005 -Wall -Wno-timescale -I "$here" -o "$here/out/tb_usbtest.vvp" -s tb_usbtest "$here/tb_usbtest.v" \
    "$u/usbtest.v" "$u/usbtest_gen.v" "$a/acap_pkt.v" "$a/acap_aud.v" "$a/acap_fifo.v" "$c/crc32_8.v" \
    "$c/regs_common.v" "$c/i2c_slave.v" "$c/fx2_model.v" "$here/acap_cpu_model.v" || exit 1

one() {   # NAME
    local line args opts d
    line=$(benches | grep "^$1 *|") || { echo "no bench $1"; return 1; }
    args=$(echo "$line" | cut -d'|' -f2); opts=$(echo "$line" | cut -d'|' -f3)
    d="$here/out/usbtest_$1"; mkdir -p "$d"
    (cd "$d" && "$VVP" -n ../tb_usbtest.vvp $args > run.log 2>&1)
    local ok=1
    grep -q '^BENCH OK' "$d/run.log" || ok=0
    grep -q 'ERROR' "$d/run.log" && ok=0
    "$HOST" $opts "$d/packets.txt" > "$d/check.log" 2>&1 || ok=0
    [ $ok = 1 ] && echo "PASS $1" || echo "FAIL $1"
}
sel="${*:-$(names)}"
rc=0
running=0
for n in $sel; do
    one "$n" > "$here/out/usbtest_$n.res" &
    running=$((running + 1))
    [ $running -ge "$J" ] && { wait -n; running=$((running - 1)); }
done
wait
for n in $sel; do
    cat "$here/out/usbtest_$n.res"
    grep -q '^PASS' "$here/out/usbtest_$n.res" || rc=1
done
exit $rc
