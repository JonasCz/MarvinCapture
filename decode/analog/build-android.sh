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

# decode/analog/build-android.sh -- anabench (and anacheck) as standalone Android executables, with
# the NDK settings of scripts/android-ndk.sh (pinned version; another NDK in ANDROID_NDK_HOME works
# with a warning). No libusb / FFmpeg: the analog engine is plain C.
#
# Usage:
#   decode/analog/build-android.sh [--abi arm64-v8a|x86_64]
# Output: build/android-<abi>/analog/anabench, anacheck. Run on a phone:
#   adb push build/android-arm64-v8a/analog/anabench /data/local/tmp/
#   adb shell /data/local/tmp/anabench                 # synthetic source, 25 frames, 3 s per test
#   adb shell taskset f0 /data/local/tmp/anabench      # big cores only (mask: see /proc/cpuinfo)
#   adb shell taskset 0f /data/local/tmp/anabench      # little cores only

set -euo pipefail
ABI="arm64-v8a"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --abi) ABI="$2"; shift 2 ;;
        -h|--help) sed -n '/^# Usage:/,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "build-android.sh: unknown option $1" >&2; exit 2 ;;
    esac
done

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
# shellcheck source=../../scripts/android-ndk.sh
source "${ROOT}/scripts/android-ndk.sh"
marvin_android_abi "${ABI}"
if ! marvin_find_ndk; then
    # not the pinned NDK: the newest one under the SDK, if any (a benchmark does not need the pin)
    cand="$(ls -d "${ANDROID_HOME:-${HOME}/Library/Android/sdk}"/ndk/* 2>/dev/null | sort -V | tail -1 || true)"
    [[ -n "${cand}" && -f "${cand}/source.properties" ]] || exit 1
    echo "warning: using ${cand} (not the pinned ${MARVIN_NDK_VERSION})" >&2
    MARVIN_NDK="${cand}"
fi
CC="$(marvin_ndk_tool "${MARVIN_ABI_TRIPLE}${MARVIN_ANDROID_API}-clang")"
[[ -x "${CC}" ]] || { echo "${CC} not found" >&2; exit 1; }
OUT="${ROOT}/build/android-${ABI}/analog"
mkdir -p "${OUT}"
ENG="${ROOT}/src/engine"
SRCS=("${ENG}/marvin_anacap.c" "${ENG}/marvin_afit.c" "${ENG}/marvin_rawdec.c" "${ENG}/marvin_anaplay.c" "${ENG}/marvin_acap.c" "${ENG}/marvin_acapline.c" "${ENG}/marvin_ajoin.c" "${ENG}/marvin_acapout.c" "${ENG}/marvin_aplay.c" "${ENG}/marvin_aplay_vcode.c"
      "${ENG}/marvin_codec.c" "${ENG}/marvin_fpkt.c" "${ROOT}/src/core/marvin_fs.c")
CFLAGS=(-std=c11 -O2 -fPIE -I"${ENG}" -I"${ROOT}/src/core" -I"${ROOT}/tests/engine")
"${CC}" "${CFLAGS[@]}" -pie -o "${OUT}/anabench" "${ROOT}/decode/analog/anabench.c" "${SRCS[@]}" -lm
"${CC}" "${CFLAGS[@]}" -pie -o "${OUT}/anacheck" "${ROOT}/decode/analog/anacheck.c" "${ROOT}/src/core/avi_writer.c" \
    "${SRCS[@]}" -lm
"$(marvin_ndk_tool llvm-strip)" "${OUT}/anabench" "${OUT}/anacheck"
echo "built ${OUT}/anabench, ${OUT}/anacheck (NDK ${MARVIN_NDK##*/}, API ${MARVIN_ANDROID_API}, ${ABI})"
file "${OUT}/anabench" 2>/dev/null || true
