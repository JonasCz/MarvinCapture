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

# MarvinFpgaTool's image gates without a device (image-check, and fw-fpga-load's refusals, which
# come before the device is opened): an image not in the manifest is refused with the clear message;
# --dev-image loads it only with a passing .lint (--force does not help); an image listed for another
# design is refused even with --dev-image; a listed image (fpga/dv/out/dv.rbf, when built here)
# passes as its design.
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

# an unlisted bitstream (a dev build, a stale file)
head -c 78422 /dev/zero | tr '\0' 'x' > "$dir/mine.rbf"
expect 1 "not the acap bitstream this build of MarvinCapture ships" -- image-check "$dir/mine.rbf" --design 2
expect 1 "Rebuild or reinstall." -- image-check "$dir/mine.rbf" --design 2
expect 1 "--dev-image loads an unlisted image if its .lint passes" -- image-check "$dir/mine.rbf" --design 2
expect 1 "not a bitstream this build of MarvinCapture ships" -- image-check "$dir/mine.rbf"
expect 1 "ships no bitstream for design 9" -- image-check "$dir/mine.rbf" --design 9
# --dev-image needs a passing .lint; --force does not stand in for it
expect 1 "needs a passing .lint" -- image-check "$dir/mine.rbf" --design 2 --dev-image
expect 1 "needs a passing .lint" -- image-check "$dir/mine.rbf" --design 2 --dev-image --force
lint "$dir/mine.rbf"
expect 0 "OK:" -- image-check "$dir/mine.rbf" --design 2 --dev-image
expect 0 "development image" -- image-check "$dir/mine.rbf" --design 9 --dev-image
# the lint is not a way in by itself
expect 1 "not the acap bitstream" -- image-check "$dir/mine.rbf" --design 2
# fw-fpga-load refuses before opening any device
cp "$dir/mine.rbf" "$dir/aplay_try.rbf"
expect 1 "not the aplay bitstream this build of MarvinCapture ships" -- fw-fpga-load "$dir/aplay_try.rbf"
# design names in --design (pin_image_design_by_name); the running-image options are checked before any
# device is opened (--expect-design NAME must name a design)
expect 1 "not the aplay bitstream" -- image-check "$dir/mine.rbf" --design aplay
expect 1 "not the dvout bitstream" -- image-check "$dir/mine.rbf" --design dvout
expect 1 "--expect-design NAME" -- fw-i2c-rd f0 2 00 --expect-design bogus

# a listed image, when built here
dv="$src/fpga/dv/out/dv.rbf"
if [ -f "$dv" ] && [ -f "$dv.lint" ] && "$tool" image-check "$dv" >"$dir/out" 2>&1; then
    expect 0 "Image identity: dv (design 1)" -- image-check "$dv"
    expect 1 "it is the dv image dv (design 1), not design 2" -- image-check "$dv" --design 2
    expect 1 "it is the dv image" -- image-check "$dv" --design 2 --dev-image
    expect 1 "it is the dv image" -- fw-fpga-load "$dv" --design 3
else
    echo "skip: $dv not built here, or not the one in the manifest (python3 -I scripts/images-manifest.py)"
fi
exit "$fail"
