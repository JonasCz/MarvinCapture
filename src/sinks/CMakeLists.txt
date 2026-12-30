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

# File-output layer: marvin_writer (bounded queue + writer thread) and the
# marvin_sink_t implementations (raw passthrough, analog AVI, analog FFV1/MKV,
# DV/HDV rewrap, analog/DV to H.264/HEVC with the OS's encoder). Links the
# minimal static FFmpeg built by scripts/build-ffmpeg.sh (see
# third_party/README.md).

if(WIN32)
    set(MARVIN_FFMPEG_OS "windows")
elseif(ANDROID)
    set(MARVIN_FFMPEG_OS "android")
elseif(APPLE)
    set(MARVIN_FFMPEG_OS "macos")
else()
    set(MARVIN_FFMPEG_OS "linux")
endif()

set(MARVIN_FFMPEG_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
if(NOT MARVIN_FFMPEG_ARCH)
    set(MARVIN_FFMPEG_ARCH "${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()
if(NOT MARVIN_FFMPEG_ARCH AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    # Some Windows generator/toolchain combinations (seen with MSYS2 UCRT64
    # gcc + Ninja) leave both CMAKE_SYSTEM_PROCESSOR and
    # CMAKE_HOST_SYSTEM_PROCESSOR blank. x86_64 is the only target this
    # project's scripts/build-ffmpeg.sh and CI produce today; override with
    # -DMARVIN_FFMPEG_PREFIX=... for anything else (e.g. arm64 macOS/Windows).
    set(MARVIN_FFMPEG_ARCH "x86_64")
endif()
if(MARVIN_FFMPEG_ARCH MATCHES "^(AMD64|amd64|x86_64)$")
    set(MARVIN_FFMPEG_ARCH "x86_64")
elseif(MARVIN_FFMPEG_ARCH MATCHES "^(aarch64|arm64|ARM64)$")
    set(MARVIN_FFMPEG_ARCH "arm64")
endif()

# The cache entry stays empty unless the user sets it; the default is
# resolved on every configure. Caching the computed default instead went
# wrong on the in-build re-runs Ninja does after a CMakeLists change, where
# the processor variables can come back blank and the cache then held a
# useless path for good.
set(MARVIN_FFMPEG_PREFIX "" CACHE PATH
    "Prefix of the minimal static FFmpeg (empty: third_party/ffmpeg-<os>-<arch> from scripts/build-ffmpeg.sh)")
if(NOT MARVIN_FFMPEG_PREFIX)
    set(MARVIN_FFMPEG_PREFIX "${CMAKE_SOURCE_DIR}/third_party/ffmpeg-${MARVIN_FFMPEG_OS}-${MARVIN_FFMPEG_ARCH}")
endif()

set(_marvin_ffmpeg_pkgconfig "${MARVIN_FFMPEG_PREFIX}/lib/pkgconfig")
if(NOT EXISTS "${_marvin_ffmpeg_pkgconfig}")
    message(FATAL_ERROR
        "src/sinks needs the minimal FFmpeg built by scripts/build-ffmpeg.sh at "
        "${MARVIN_FFMPEG_PREFIX} (looked for ${_marvin_ffmpeg_pkgconfig}). Run "
        "scripts/build-ffmpeg.sh, or set -DMARVIN_FFMPEG_PREFIX=... to an existing build.")
endif()

find_package(PkgConfig REQUIRED)
set(_marvin_saved_pkg_config_path "$ENV{PKG_CONFIG_PATH}")
set(ENV{PKG_CONFIG_PATH} "${_marvin_ffmpeg_pkgconfig}")
# pkg_check_modules() always also computes a "<prefix>_STATIC_*" variant
# from `pkg-config --static`; that's the one this project needs, since this
# FFmpeg build is a static-only install and its .pc files list the extra
# system libs (bcrypt/ole32/user32/atomic on Windows) only under --static.
# There is no separate STATIC keyword to request just that half on the
# FindPkgConfig module shipped with the CMake used here, so MARVIN_FFMPEG_STATIC_*
# is used directly below instead of an IMPORTED_TARGET (which would wire up
# the non-static flags).
pkg_check_modules(MARVIN_FFMPEG REQUIRED libavfilter libavformat libavcodec libavutil)
set(ENV{PKG_CONFIG_PATH} "${_marvin_saved_pkg_config_path}")

add_library(marvin_sinks STATIC
    marvin_writer.c
    marvin_sink_factory.c
    marvin_sink_fault.c
    sink_sar.c
    sink_raw.c
    sink_nut.c
    marvin_stdout.c
    sink_avi.c
    sink_ffv1.c
    sink_rewrap.c
    sink_hdvmux.c
    mov_rap.c
    sink_timecode.c
    sink_tags.c
    hdv_demux.c
    hdv_tsfix.c
    hdv_decode.c
    sink_lazy.c
    sink_avlog.c
    sink_hwenc.c
    marvin_hwenc.c
    hwenc_convert.c
)
target_include_directories(marvin_sinks PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    ${MARVIN_FFMPEG_STATIC_INCLUDE_DIRS})
target_compile_options(marvin_sinks PRIVATE ${MARVIN_FFMPEG_STATIC_CFLAGS_OTHER})
target_link_directories(marvin_sinks PUBLIC ${MARVIN_FFMPEG_STATIC_LIBRARY_DIRS})
target_link_libraries(marvin_sinks PUBLIC marvin_hw_core marvin_engine_pure Threads::Threads
    ${MARVIN_FFMPEG_STATIC_LIBRARIES})
set(_marvin_ffmpeg_ldflags ${MARVIN_FFMPEG_STATIC_LDFLAGS_OTHER})
if(APPLE)
    # macOS: libavutil.pc lists "-framework CoreFoundation -framework ...";
    # as separate list items CMake de-duplicates the repeated "-framework"
    # and the linker then sees bare "CoreVideo" etc. Keep each pair together.
    string(REPLACE "-framework;" "-Wl,-framework," _marvin_ffmpeg_ldflags "${_marvin_ffmpeg_ldflags}")
endif()
target_link_options(marvin_sinks PUBLIC ${_marvin_ffmpeg_ldflags})

if(MARVIN_BUILD_TESTS AND EXISTS ${CMAKE_SOURCE_DIR}/tests/sinks/CMakeLists.txt)
    add_subdirectory(${CMAKE_SOURCE_DIR}/tests/sinks ${CMAKE_BINARY_DIR}/tests/sinks)
endif()
