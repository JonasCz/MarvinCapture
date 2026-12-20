#!/usr/bin/env bash
# Regenerates the own-FX2-firmware images the core embeds (src/core/fx2fw_images/), or checks that
# the committed ones are current.
#
#   scripts/fx2fw-embed.sh            build fx2fw/ (make all: 4 images, audited) and copy the four
#                                     generated fx2fw_<board>_<variant>.c/.h into src/core/fx2fw_images/
#   scripts/fx2fw-embed.sh --check    build fx2fw/ and compare with the committed files: exit 1 if they
#                                     differ (commit the regenerated ones), 77 (= ctest "skipped") if
#                                     sdcc 4.6 or the EEPROM dumps in docs/datasheets are missing
#
# Owner's decision (2026-12-18, docs/reference/fx2-firmware.md#decisions item 6): the generated C arrays are
# committed, so the core builds without sdcc (no other compiler targets the 8051); this script is the
# only way they change. sdcc 4.6 is pinned because another version may emit different code.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="${ROOT}/src/core/fx2fw_images"
IMAGES=(marvin56_full marvin56_minimal deluxe_full deluxe_minimal)
CHECK=0
[[ "${1:-}" == "--check" ]] && CHECK=1

if ! command -v sdcc >/dev/null 2>&1 || ! command -v sdas8051 >/dev/null 2>&1; then
    echo "fx2fw-embed: sdcc / sdas8051 not installed" >&2
    [[ "${CHECK}" -eq 1 ]] && exit 77
    exit 2
fi
VER="$(sdcc --version 2>/dev/null | head -1 | sed -n 's/.* \([0-9][0-9]*\.[0-9][0-9]*\)\.[0-9][0-9]* .*/\1/p')"
if [[ "${VER}" != "4.6" ]]; then
    echo "fx2fw-embed: sdcc ${VER:-?} found, the committed images are made with 4.6" >&2
    [[ "${CHECK}" -eq 1 ]] && exit 77
    exit 2
fi

# the descriptors come from the vendor EEPROM dumps in docs/datasheets/ (git-ignored, not redistributable)
for f in ee700.bin ee500.bin; do
    if [[ ! -f "${ROOT}/docs/datasheets/fx2-eeprom/${f}" ]]; then
        echo "fx2fw-embed: docs/datasheets/fx2-eeprom/${f} not found (vendor dump, not in git)" >&2
        [[ "${CHECK}" -eq 1 ]] && exit 77
        exit 2
    fi
done

make -C "${ROOT}/fx2fw" all >/dev/null

rc=0
mkdir -p "${DEST}"
for img in "${IMAGES[@]}"; do
    dir="${img/_/-}"
    for ext in c h; do
        src="${ROOT}/fx2fw/build/${dir}/fx2fw_${img}.${ext}"
        dst="${DEST}/fx2fw_${img}.${ext}"
        [[ -f "${src}" ]] || { echo "fx2fw-embed: ${src} was not built" >&2; exit 2; }
        if [[ "${CHECK}" -eq 1 ]]; then
            if ! cmp -s "${src}" "${dst}"; then
                echo "fx2fw-embed: src/core/fx2fw_images/fx2fw_${img}.${ext} is not what fx2fw/ builds now:" \
                     "run scripts/fx2fw-embed.sh and commit" >&2
                rc=1
            fi
        else
            cp "${src}" "${dst}"
        fi
    done
done
[[ "${CHECK}" -eq 1 && "${rc}" -eq 0 ]] && echo "fx2fw-embed: committed images are current"
[[ "${CHECK}" -eq 0 ]] && echo "fx2fw-embed: wrote ${#IMAGES[@]} images to src/core/fx2fw_images/"
exit "${rc}"
