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
# The list of names is APP_IMAGES below. The path of each comes from the hash manifest
# src/core/pin_images_manifest.c (its `{ "name", PIN_IMAGE_FPGA, ..., "fpga/.../x.rbf", ...`
# entries). The .rbf files are Quartus outputs and not in git: a name that is not in the manifest
# or not built gives a warning on stderr, never an error.
#
#   scripts/app-images.sh              the source-tree path of each image in the manifest, one per line
#   scripts/app-images.sh --abs        the same, absolute
#   scripts/app-images.sh --built      only the images that are built (absolute paths)
#   scripts/app-images.sh --copy-to D  copy the built images into D (created), print what was copied
#
# MARVIN_APP_IMAGES="a b c" overrides the list (for a test build). scripts/build.ps1 and
# scripts/package-windows.ps1 have the same parse in PowerShell: keep them in step.

set -u

# dvout is reserved (DV playout, phase 3): not in the manifest yet, so it gives a warning.
APP_IMAGES="dv acap araw aplay dvout"
if [ -n "${MARVIN_APP_IMAGES:-}" ]; then
    APP_IMAGES="$MARVIN_APP_IMAGES"
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MANIFEST="$ROOT/src/core/pin_images_manifest.c"

mode=list
dest=
case "${1:-}" in
    "") ;;
    --abs) mode=abs ;;
    --built) mode=built ;;
    --copy-to)
        mode=copy
        dest="${2:-}"
        if [ -z "$dest" ]; then
            echo "app-images.sh: --copy-to needs a directory" >&2
            exit 2
        fi
        ;;
    -h|--help)
        sed -n '18,31p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
    *)
        echo "app-images.sh: unknown option $1 (see --help)" >&2
        exit 2
        ;;
esac

if [ ! -f "$MANIFEST" ]; then
    echo "app-images.sh: warning: $MANIFEST not found, no FPGA images" >&2
    exit 0
fi

# "name path" for every FPGA entry of the manifest
entries="$(sed -n 's/^[[:space:]]*{[[:space:]]*"\([^"]*\)",[[:space:]]*PIN_IMAGE_FPGA,[^"]*"\([^"]*\)".*/\1 \2/p' "$MANIFEST")"

if [ "$mode" = copy ]; then
    mkdir -p "$dest" || exit 1
fi

for name in $APP_IMAGES; do
    path="$(printf '%s\n' "$entries" | awk -v n="$name" '$1 == n { print $2; exit }')"
    if [ -z "$path" ]; then
        echo "app-images.sh: warning: image '$name' is not in the manifest (not shipped)" >&2
        continue
    fi
    case "$mode" in
        list)
            echo "$path"
            ;;
        abs)
            echo "$ROOT/$path"
            ;;
        built|copy)
            if [ ! -f "$ROOT/$path" ]; then
                echo "app-images.sh: warning: image '$name' is not built ($path; fpga/<image>/build.sh builds it)" >&2
                continue
            fi
            if [ "$mode" = built ]; then
                echo "$ROOT/$path"
            else
                cp "$ROOT/$path" "$dest/" || exit 1
                echo "$dest/$(basename "$path")"
            fi
            ;;
    esac
done
exit 0
