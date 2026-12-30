#!/bin/sh
# Pinnacle Studio 500-USB open driver
# Copyright (C) 2026 Jonas Cz.
#
# This program is free software: you can redistribute it and/or modify it
# under the terms of the GNU Affero General Public License as published by
# the Free Software Foundation, either version 3 of the License, or (at your
# option) any later version.
#
# This program is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
# FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
# for more details.
#
# You should have received a copy of the GNU Affero General Public License
# along with this program. If not, see <https://www.gnu.org/licenses/>.

# MarvinFpgaTool's image gates without a device: fw-fpga-load checks the image (manifest identity,
# .lint) before it opens the unit, and -d no-such-unit makes sure no real unit is ever touched (an image
# that passes the gates ends at "no device with id or label", exit 2). An image not in the manifest is refused
# with the clear message; --dev-image loads it only with a passing .lint (--force does not help); an
# image listed for another design is refused even with --dev-image; a listed image
# (fpga/dv/out/dv.rbf, when built here) passes as its design.
# Usage: check_fpga_image_gate.sh MARVINFPGATOOL SOURCE_DIR PYTHON3
set -u
tool="$1"; src="$2"; py="$3"
dir="$(mktemp -d)"; trap 'rm -rf "$dir"' EXIT
fail=0
ok() { echo "ok: $1"; }
bad() { echo "FAIL: $1"; fail=1; }

# expect EXIT TEXT -- ARGS: runs the tool, checks the exit code and that the output has TEXT
expect() {
    want="$1"; text="$2"; shift 3
    "$tool" "$@" >"$dir/out" 2>&1
    rc=$?
    if [ "$rc" -ne "$want" ]; then bad "$* -> exit $rc, expected $want"; cat "$dir/out"; return; fi
    if ! grep -qF -- "$text" "$dir/out"; then bad "$* -> no '$text' in:"; cat "$dir/out"; return; fi
    ok "$* -> $rc, '$text'"
}

lint() {   # FILE: a .lint for it (CRC-32 and empty pad lists)
    crc="$("$py" -I -c 'import sys, zlib; print("%08x" % (zlib.crc32(open(sys.argv[1], "rb").read()) & 0xffffffff))' "$1")"
    printf '%s\nallow=\nod=\npullup=\n' "$crc" > "$1.lint"
}

# load ARGS: fw-fpga-load ARGS against a unit that does not exist
nodev="-d no-such-unit"
gone="no device with id or label no-such-unit"

# an unlisted bitstream (a dev build, a stale file)
head -c 78422 /dev/zero | tr '\0' 'x' > "$dir/mine.rbf"
expect 1 "not the acap bitstream this build of MarvinCapture ships" -- fw-fpga-load "$dir/mine.rbf" --design 2 $nodev
expect 1 "Rebuild or reinstall." -- fw-fpga-load "$dir/mine.rbf" --design 2 $nodev
expect 1 "--dev-image loads an unlisted image if its .lint passes" -- fw-fpga-load "$dir/mine.rbf" --design 2 $nodev
expect 1 "not a bitstream this build of MarvinCapture ships" -- fw-fpga-load "$dir/mine.rbf" $nodev
expect 1 "ships no bitstream for design 9" -- fw-fpga-load "$dir/mine.rbf" --design 9 $nodev
# --dev-image needs a passing .lint; --force does not stand in for it
expect 1 "needs a passing .lint" -- fw-fpga-load "$dir/mine.rbf" --design 2 --dev-image $nodev
expect 1 "needs a passing .lint" -- fw-fpga-load "$dir/mine.rbf" --design 2 --dev-image --force $nodev
lint "$dir/mine.rbf"
expect 2 "development image" -- fw-fpga-load "$dir/mine.rbf" --design 2 --dev-image $nodev
expect 2 "$gone" -- fw-fpga-load "$dir/mine.rbf" --design 2 --dev-image $nodev
expect 2 "development image" -- fw-fpga-load "$dir/mine.rbf" --design 9 --dev-image $nodev
# the lint is not a way in by itself
expect 1 "not the acap bitstream" -- fw-fpga-load "$dir/mine.rbf" --design 2 $nodev
# the design from the file name
cp "$dir/mine.rbf" "$dir/aplay_try.rbf"
expect 1 "not the aplay bitstream this build of MarvinCapture ships" -- fw-fpga-load "$dir/aplay_try.rbf" $nodev
# design names in --design (marvin_image_design_by_name); the running-image options are checked before any
# device is opened (--expect-design NAME must name a design)
expect 1 "not the aplay bitstream" -- fw-fpga-load "$dir/mine.rbf" --design aplay $nodev
expect 1 "not the dvout bitstream" -- fw-fpga-load "$dir/mine.rbf" --design dvout $nodev
expect 1 "--expect-design NAME" -- fw-i2c-rd f0 2 00 --expect-design bogus $nodev

# a listed image, when built here
dv="$src/fpga/dv/out/dv.rbf"
rm -f "$dir/out"
[ -f "$dv" ] && [ -f "$dv.lint" ] && "$tool" fw-fpga-load "$dv" $nodev >"$dir/out" 2>&1
if grep -qF "Image identity: dv (design 1)" "$dir/out" 2>/dev/null; then
    expect 2 "Image identity: dv (design 1)" -- fw-fpga-load "$dv" $nodev
    expect 1 "it is the dv image dv (design 1), not design 2" -- fw-fpga-load "$dv" --design 2 $nodev
    expect 1 "it is the dv image" -- fw-fpga-load "$dv" --design 2 --dev-image $nodev
    expect 1 "it is the dv image" -- fw-fpga-load "$dv" --design 3 $nodev
else
    echo "skip: $dv not built here, or not the one in the manifest (python3 -I scripts/images-manifest.py)"
fi
exit "$fail"
