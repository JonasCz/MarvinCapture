#!/usr/bin/env bash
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

# The FPGA images the app ships: our own images, found next to the core library in firmware/.
#
# The names are APP_IMAGES (every platform) and APP_IMAGES_PHONE (Android: the modes a phone offers;
# araw, the raw samples for the software decoder, is not one) below; they must match the core's mode
# table (src/core/marvin_hw_mode.c), which ctest app_images_shipped checks. The path and SHA-256 of
# each come from the hash manifest src/core/marvin_images_manifest.c. The shipped .rbf files (and their
# .rbf.lint) are tracked in git at their build path fpga/<design>/out/; fpga/<design>/build.sh
# rebuilds them (byte-identical when nothing changed), then python3 -I scripts/images-manifest.py.
#
#   scripts/app-images.sh [--phone]              the source-tree path of each image, one per line
#   scripts/app-images.sh [--phone] --abs        the same, absolute
#   scripts/app-images.sh [--phone] --copy-to D  copy them into D (emptied first; a missing image or
#                                                one that differs from the manifest: a warning)
#   scripts/app-images.sh [--phone] --verify D   for packagers: exit 1 unless D holds exactly these
#                                                images, each byte-identical to the manifest's
#
# --copy-to and --verify run cmake/app_images.cmake (cmake -P), the one implementation that the
# build (CMakeLists.txt) and the Windows scripts use too.

set -u

APP_IMAGES="dv dvout acap araw aplay"
APP_IMAGES_PHONE="dv dvout acap aplay"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MANIFEST="$ROOT/src/core/marvin_images_manifest.c"

phone=0
if [ "${1:-}" = --phone ]; then
    phone=1
    shift
fi
mode=list
dir=
case "${1:-}" in
    "") ;;
    --abs) mode=abs ;;
    --copy-to|--verify)
        mode="${1#--}"
        dir="${2:-}"
        if [ -z "$dir" ]; then
            echo "app-images.sh: $1 needs a directory" >&2
            exit 2
        fi
        ;;
    -h|--help)
        sed -n '18,36p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
    *)
        echo "app-images.sh: unknown option $1 (see --help)" >&2
        exit 2
        ;;
esac

if [ "$mode" = copy-to ] || [ "$mode" = verify ]; then
    command -v cmake >/dev/null 2>&1 || { echo "app-images.sh: cmake not found" >&2; exit 1; }
    case "$dir" in /*) ;; *) dir="$(pwd)/$dir" ;; esac
    if [ "$mode" = copy-to ]; then
        var=MARVIN_IMAGES_DEST
    else
        var=MARVIN_IMAGES_VERIFY
    fi
    exec cmake -DMARVIN_SOURCE_DIR="$ROOT" -D"$var=$dir" -DMARVIN_IMAGES_PHONE="$phone" -P "$ROOT/cmake/app_images.cmake"
fi

names="$APP_IMAGES"
[ "$phone" = 1 ] && names="$APP_IMAGES_PHONE"
for name in $names; do
    path="$(sed -n "s/^[[:space:]]*{[[:space:]]*\"$name\",[[:space:]]*MARVIN_IMAGE_FPGA,[^\"]*\"\([^\"]*\)\".*/\1/p" "$MANIFEST" | head -n 1)"
    if [ -z "$path" ]; then
        echo "app-images.sh: warning: image '$name' is not in the manifest" >&2
        continue
    fi
    if [ "$mode" = abs ]; then
        echo "$ROOT/$path"
    else
        echo "$path"
    fi
done
exit 0
