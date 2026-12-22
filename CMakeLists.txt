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

# Top-level build: the native core (marvin-core), MarvinCaptureCLI and the ctest
# suite. scripts/build.ps1 (Windows, then also the GUI) and scripts/build.sh
# (macOS/Linux) drive this; see docs/building.md.

cmake_minimum_required(VERSION 3.20)
project(pinnacle-oss C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# The static core/engine/sinks libraries are linked into the shared
# marvin-core library, which needs them built as PIC on ELF.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_EXTENSIONS ON)   # gnu11, not c11: strict c11 hides POSIX
                              # declarations (nanosleep, clock_gettime, ...)
                              # on glibc/mingw unless _DEFAULT_SOURCE or
                              # similar is defined; gnu11 defines it for us,
                              # matching the -std=gnu11 the project has always used.

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

add_compile_options(-Wall -Wextra)

# The ctest suite (unit and replay tests, and the test-only executables). Off for a cross
# build whose binaries cannot run on the build machine: scripts/build-android-native.sh.
option(PIN_BUILD_TESTS "Build the ctest suite" ON)

# The software video decoder (decode/ycdecode, Rust nightly through rustup): a library the core
# loads at run time, so it is optional; without it the "Software" decoder choice says it is not
# installed. On x86-64 it is built twice, for x86-64-v3 and x86-64-v2 (src/engine/pin_swdec.c
# picks one by the CPU).
if(ANDROID)
    set(_pin_decoder_default OFF)
else()
    set(_pin_decoder_default ON)
endif()
option(PIN_BUILD_DECODER "Build the software video decoder library (needs rustup with a nightly toolchain)"
    ${_pin_decoder_default})

# The release version: "version" of the top-level VERSION file (JSON; the same file
# is published for the update check, see src/engine/pin_update_net.c).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/VERSION)
file(READ ${CMAKE_SOURCE_DIR}/VERSION _pin_version_json)
string(JSON PIN_APP_VERSION GET "${_pin_version_json}" version)
add_compile_definitions(PIN_APP_VERSION="${PIN_APP_VERSION}")
message(STATUS "MarvinCapture version ${PIN_APP_VERSION}")

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)

find_package(Threads REQUIRED)

# --- pinnacle_core: the hardware layer (device, cfg, 1394, stream, analog,
# DV/HDV reassembly, logging), everything under src/core. Static on purpose:
# it's linked into the shared marvin-core library. ---
file(GLOB PINNACLE_CORE_SRCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/core/*.c)

# --- pinnacle_fs: file access on UTF-8 paths (src/core/pin_fs.c). A library of its own because
# the hardware-free engine modules (pinnacle_engine_pure) use it too and do not link pinnacle_core. ---
list(REMOVE_ITEM PINNACLE_CORE_SRCS ${CMAKE_SOURCE_DIR}/src/core/pin_fs.c)
add_library(pinnacle_fs STATIC src/core/pin_fs.c)
target_include_directories(pinnacle_fs PUBLIC ${CMAKE_SOURCE_DIR}/src/core)
target_compile_features(pinnacle_fs PUBLIC c_std_11)

add_library(pinnacle_core STATIC ${PINNACLE_CORE_SRCS})
target_include_directories(pinnacle_core PUBLIC ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(pinnacle_core PUBLIC pinnacle_fs PkgConfig::LIBUSB Threads::Threads)
# A development build also finds our FPGA images where Quartus writes them (the manifest paths,
# fpga/<image>/out/*.rbf, git-ignored), after firmware/ next to the core library
# (src/core/pinnacle_mode.h). Off for release packages: they carry the images in firmware/.
option(PIN_IMAGES_FROM_SOURCE "Let the core look for FPGA images in the source tree too" ON)
if(PIN_IMAGES_FROM_SOURCE)
    target_compile_definitions(pinnacle_core PUBLIC PIN_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
endif()
if(APPLE OR ANDROID)
    # The sources include <libusb-1.0/libusb.h>; libusb-1.0.pc only adds
    # .../include/libusb-1.0, which on Linux and MSYS2 sits under a default
    # include dir anyway but not on macOS (Homebrew's /opt/homebrew/include)
    # or for Android (third_party/libusb-android-<arch>/include).
    foreach(_dir IN LISTS LIBUSB_INCLUDE_DIRS)
        get_filename_component(_parent "${_dir}" DIRECTORY)
        target_include_directories(pinnacle_core PUBLIC "${_parent}")
    endforeach()
endif()
if(WIN32)
    # MMCSS, for the analog read loop's thread priority; cfgmgr32 for the driver check of the device listing
    target_link_libraries(pinnacle_core PUBLIC avrt powrprof cfgmgr32)
endif()

# --- pinnacle_devtools: hardware code only the developer tool (MarvinFpgaTool) and the tests use, kept
# out of the shipped marvin-core library: the boot-EEPROM dump (ee-dump) and the vendor's C2 EEPROM and
# Intel HEX files (src/devtools). pin_fpkt (the lint check) and pin_pci come from pinnacle_engine_pure
# (defined in src/engine, resolved by name). ---
file(GLOB PINNACLE_DEVTOOLS_SRCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/devtools/*.c)
add_library(pinnacle_devtools STATIC ${PINNACLE_DEVTOOLS_SRCS})
target_include_directories(pinnacle_devtools PUBLIC ${CMAKE_SOURCE_DIR}/src/devtools)
target_link_libraries(pinnacle_devtools PUBLIC pinnacle_core pinnacle_engine_pure)

# --- Hardware-free regression tests. ---
if(PIN_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# --- Session engine (Phase 3+): pinnacle_engine_pure (hardware-free; the
# rest of pinnacle_engine is defined further down, after src/sinks, since it
# needs pinnacle_sinks while tests/sinks (added by src/sinks below) needs
# pinnacle_engine_pure -- see src/engine/CMakeLists.txt's comment). ---
if(EXISTS ${CMAKE_SOURCE_DIR}/src/engine/CMakeLists.txt)
    add_subdirectory(src/engine)
endif()

# --- File-output layer (Phase 6): pin_writer + the pin_sink_t muxers. ---
add_subdirectory(src/sinks)

# --- pinnacle_devsel: device listing and selection (src/engine/pin_devsel.c), shared by marvin-core
# (pin_enumerate, the device table) and MarvinFpgaTool (-d, --list-devices). It needs
# libusb (via pinnacle_core) but not the sinks, so the tools need not link FFmpeg for it. ---
add_library(pinnacle_devsel STATIC src/engine/pin_devsel.c)
target_include_directories(pinnacle_devsel PUBLIC ${CMAKE_SOURCE_DIR}/src/engine)
target_link_libraries(pinnacle_devsel PUBLIC pinnacle_core pinnacle_engine_pure Threads::Threads)
target_compile_features(pinnacle_devsel PUBLIC c_std_11)

# --- pinnacle_engine: pin_session/pin_deck/pin_preview, the rest of the
# session engine (see src/engine/pin_session.[ch] etc). Needs libusb (via
# pinnacle_core), the sinks and the hardware-free engine modules, all of
# which now exist. ---
if(EXISTS ${CMAKE_SOURCE_DIR}/src/engine/pin_session.c)
    add_library(pinnacle_engine STATIC
        src/engine/pin_session.c
        src/engine/pin_closer.c
        src/engine/pin_deck.c
        src/engine/pin_preview.c
        src/engine/pin_playback.c
        src/engine/pin_hdv_audio.c
        src/engine/pin_script_run.c
        src/engine/pin_devices_wait.c
        src/engine/pin_update_net.c
        src/engine/pin_diag.c
        src/engine/pin_swdec.c
        src/engine/pin_dvlink.c
        src/engine/pin_asrc_anacap.c
        src/engine/pin_aplayout.c
        src/engine/pin_aplayout_cli.c
        src/engine/pin_dvplay.c
    )
    target_include_directories(pinnacle_engine PUBLIC ${CMAKE_SOURCE_DIR}/src/engine
        ${CMAKE_SOURCE_DIR}/decode/ycdecode/include)
    target_link_libraries(pinnacle_engine PUBLIC pinnacle_devsel pinnacle_dvout pinnacle_core pinnacle_sinks
        pinnacle_engine_pure Threads::Threads)
    if(WIN32)
        # pin_devices_wait.c: CM_Register_Notification (device hotplug);
        # pin_update_net.c: WinHTTP.
        target_link_libraries(pinnacle_engine PUBLIC cfgmgr32 winhttp)
    else()
        # pin_session.c: dladdr() finds the core library's own directory.
        target_link_libraries(pinnacle_engine PUBLIC ${CMAKE_DL_LIBS})
    endif()
    # This target is only ever linked into the marvin-core DLL, never
    # a consumer of it, so pin_api.h's functions must not be seen as
    # dllimport here (PIN_API => dllexport) -- see src/api/pin_api.h.
    target_compile_definitions(pinnacle_engine PUBLIC PIN_BUILDING_LIBRARY)

    if(PIN_BUILD_TESTS)
        # pin_api.c: the engine calls back into it (pin_strerror)
        add_executable(test_pin_event_queue tests/engine/test_pin_event_queue.c src/api/pin_api.c)
        target_link_libraries(test_pin_event_queue PRIVATE pinnacle_engine)
        add_test(NAME test_pin_event_queue COMMAND test_pin_event_queue)

        add_executable(test_pin_closer tests/engine/test_pin_closer.c src/api/pin_api.c)
        target_link_libraries(test_pin_closer PRIVATE pinnacle_engine pinnacle_sinks)
        add_test(NAME test_pin_closer COMMAND test_pin_closer)

        # diagnostics for a GUI that stops responding: log file, slow / stuck calls, UI heartbeat
        add_executable(test_pin_diag tests/engine/test_pin_diag.c src/api/pin_api.c)
        target_link_libraries(test_pin_diag PRIVATE pinnacle_engine)
        target_include_directories(test_pin_diag PRIVATE ${CMAKE_SOURCE_DIR}/src/api)
        add_test(NAME test_pin_diag COMMAND test_pin_diag)

        # the DV link's stream split without a device: USB packets -> IR record ring (with USB-loss
        # markers) -> the caller's thread; event records -> the tunnel's queue; a full ring (the loss
        # marker and the record together); two links at once on two threads
        add_executable(test_pin_dvlink tests/engine/test_pin_dvlink.c)
        target_link_libraries(test_pin_dvlink PRIVATE pinnacle_engine)
        add_test(NAME test_pin_dvlink COMMAND test_pin_dvlink)
        set_tests_properties(test_pin_dvlink PROPERTIES TIMEOUT 120)   # a corrupt ring loops in take_iso

        # the analog source on acap / araw against a model of the unit (open sequence, run with a
        # synthetic stream through the reader thread and the ring, controls, araw with a fake decoder)
        # pin_api.c: pin_strerror (pin_aplayout -> pin_session, since the loop-through set-up)
        add_executable(test_pin_asrc tests/engine/test_pin_asrc.c src/api/pin_api.c)
        target_link_libraries(test_pin_asrc PRIVATE pinnacle_engine)
        target_include_directories(test_pin_asrc PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine)
        add_test(NAME test_pin_asrc COMMAND test_pin_asrc)
        set_tests_properties(test_pin_asrc PROPERTIES TIMEOUT 120)

        # the analog playout API against a model of an aplay unit (set-up interlocks, OUT chunks, a
        # file, stdin, loop, hold, the colour bars, the encoder settings, a file of another size refused)
        # and MarvinPlayoutAnalog's command line
        add_executable(test_pin_playout tests/engine/test_pin_playout.c src/api/pin_api.c)
        target_link_libraries(test_pin_playout PRIVATE pinnacle_engine)
        add_test(NAME test_pin_playout COMMAND test_pin_playout)
        set_tests_properties(test_pin_playout PROPERTIES TIMEOUT 120)

        # the DV playout API (pin_dvplay_*): options, end states, status line, --play-dv, a stand-in run
        add_executable(test_pin_dvplay tests/engine/test_pin_dvplay.c src/api/pin_api.c)
        target_link_libraries(test_pin_dvplay PRIVATE pinnacle_engine)
        add_test(NAME test_pin_dvplay COMMAND test_pin_dvplay)
        set_tests_properties(test_pin_dvplay PROPERTIES TIMEOUT 60)

        add_executable(test_pin_deck tests/engine/test_pin_deck.c src/api/pin_api.c)
        target_link_libraries(test_pin_deck PRIVATE pinnacle_engine)
        add_test(NAME test_pin_deck COMMAND test_pin_deck)

        # preview frame numbers rise across sessions (a GUI's kept seq never blanks a new one)
        add_executable(test_pin_preview_seq tests/engine/test_pin_preview_seq.c src/api/pin_api.c)
        target_link_libraries(test_pin_preview_seq PRIVATE pinnacle_engine)
        add_test(NAME test_pin_preview_seq COMMAND test_pin_preview_seq)

        # the ready-made texts / enable rules that read a status snapshot or device info (pin_api.c)
        add_executable(test_pin_ui_api tests/engine/test_pin_ui_api.c src/api/pin_api.c)
        target_link_libraries(test_pin_ui_api PRIVATE pinnacle_engine)
        add_test(NAME test_pin_ui_api COMMAND test_pin_ui_api)

        # the preview colour matrix every GUI shader relies on (BT.601 / 709) and pin_fit_rect
        add_executable(test_pin_color_matrix tests/engine/test_pin_color_matrix.c src/api/pin_api.c)
        target_link_libraries(test_pin_color_matrix PRIVATE pinnacle_engine)
        add_test(NAME test_pin_color_matrix COMMAND test_pin_color_matrix)

        # the unit a GUI opens while none is open (--device, the one used last time, the first
        # usable) and the note when it is another one (pin_device_pick_initial)
        add_executable(test_pin_devpick tests/engine/test_pin_devpick.c src/api/pin_api.c)
        target_link_libraries(test_pin_devpick PRIVATE pinnacle_engine)
        add_test(NAME test_pin_devpick COMMAND test_pin_devpick)

        # the calls for Android: pin_usb_model, pin_open("fd:N"), pin_set_app_dirs, format list and
        # warnings per platform, pin_set_cpu_keep_busy (pin_api.c)
        add_executable(test_pin_platform_api tests/engine/test_pin_platform_api.c src/api/pin_api.c)
        target_link_libraries(test_pin_platform_api PRIVATE pinnacle_engine)
        add_test(NAME test_pin_platform_api COMMAND test_pin_platform_api)

        # which models can do an output, -d / --list-devices matching and the device table
        add_executable(test_pin_devsel tests/engine/test_pin_devsel.c)
        target_link_libraries(test_pin_devsel PRIVATE pinnacle_devsel)
        add_test(NAME test_pin_devsel COMMAND test_pin_devsel)
    endif()
endif()

# --- Public API: the marvin-core shared library (pin_api.c, a thin
# wrapper over src/engine) and MarvinCaptureCLI, the command-line front end
# that links nothing but it. ---
if(EXISTS ${CMAKE_SOURCE_DIR}/src/api/pin_api.c)
    add_library(marvin-core SHARED src/api/pin_api.c)
    target_compile_definitions(marvin-core PRIVATE PIN_BUILDING_LIBRARY)
    target_include_directories(marvin-core PUBLIC ${CMAKE_SOURCE_DIR}/src/api)
    target_link_libraries(marvin-core PRIVATE pinnacle_engine pinnacle_engine_pure
        pinnacle_sinks pinnacle_core Threads::Threads)
    if(WIN32)
        # winpthread and libgcc statically linked in where possible, so the
        # only extra runtime DLL the GUI needs to ship is libusb-1.0.dll.
        target_link_options(marvin-core PRIVATE -static-libgcc -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
        # Front-ends load it by this exact name; MinGW would add "lib".
        set_target_properties(marvin-core PROPERTIES PREFIX "")
        # Put libusb-1.0.dll next to the core so the build directory is a
        # complete runtime set a GUI (or MarvinCaptureCLI) can load from.
        find_file(PIN_LIBUSB_DLL libusb-1.0.dll PATHS ENV PATH NO_DEFAULT_PATH)
        if(PIN_LIBUSB_DLL)
            add_custom_command(TARGET marvin-core POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PIN_LIBUSB_DLL} $<TARGET_FILE_DIR:marvin-core>)
        endif()
    else()
        if(ANDROID)
            # -Bsymbolic as below. The NDK has no libgcc to link statically (its runtime is
            # compiler-rt and libunwind, linked in already). --as-needed: FFmpeg's .pc lists
            # libandroid and libmediandk for MediaCodec even when that is not built in, which
            # would leave two unused dependencies. libusb is the static libusb-1.0.a of
            # scripts/build-android-native.sh (no shared one is installed there), so it ends
            # up inside libmarvin-core.so. --exclude-libs: export pin_api.h only, not the
            # static libraries' symbols (FFmpeg, libusb, the core's internals), so nothing
            # else in the app's process can bind to them and --gc-sections can drop what
            # the core does not use.
            target_link_options(marvin-core PRIVATE -Wl,-Bsymbolic -Wl,--as-needed
                -Wl,--exclude-libs,ALL)
        elseif(NOT APPLE)
            # Apple clang has no libgcc and rejects the flag.
            # -Bsymbolic: the static FFmpeg's x86 assembly references its own
            # tables (ff_pw_32 ...) PC-relative, which ld refuses in a shared
            # object while those symbols are preemptible; FFmpeg links its own
            # shared libraries the same way.
            target_link_options(marvin-core PRIVATE -static-libgcc -Wl,-Bsymbolic)
        endif()
        set_target_properties(marvin-core PROPERTIES C_VISIBILITY_PRESET hidden)
    endif()
    if(APPLE)
        # Bundle libusb like libusb-1.0.dll on Windows: copy Homebrew's
        # dylib next to the core and point the core at that copy
        # (@loader_path), so the build directory and dist/ don't need
        # Homebrew at run time. install_name_tool breaks the signature,
        # which arm64 requires, hence the ad-hoc re-signing.
        find_library(PIN_LIBUSB_DYLIB NAMES usb-1.0 HINTS ${LIBUSB_LIBRARY_DIRS} NO_DEFAULT_PATH)
        if(NOT PIN_LIBUSB_DYLIB)
            message(FATAL_ERROR "libusb-1.0 dylib not found in ${LIBUSB_LIBRARY_DIRS}")
        endif()
        # The name the core records for it, e.g.
        # /opt/homebrew/opt/libusb/lib/libusb-1.0.0.dylib
        execute_process(COMMAND otool -D ${PIN_LIBUSB_DYLIB}
            OUTPUT_VARIABLE _pin_libusb_id OUTPUT_STRIP_TRAILING_WHITESPACE)
        string(REGEX REPLACE "^[^\n]*\n" "" _pin_libusb_id "${_pin_libusb_id}")
        get_filename_component(_pin_libusb_name "${_pin_libusb_id}" NAME)
        set(_pin_libusb_copy $<TARGET_FILE_DIR:marvin-core>/${_pin_libusb_name})
        add_custom_command(TARGET marvin-core POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy ${PIN_LIBUSB_DYLIB} ${_pin_libusb_copy}
            COMMAND chmod u+w ${_pin_libusb_copy}
            COMMAND install_name_tool -id @rpath/${_pin_libusb_name} ${_pin_libusb_copy}
            COMMAND install_name_tool -change ${_pin_libusb_id}
                @loader_path/${_pin_libusb_name} $<TARGET_FILE:marvin-core>
            COMMAND codesign --force --sign - ${_pin_libusb_copy}
            COMMAND codesign --force --sign - $<TARGET_FILE:marvin-core>
            VERBATIM)
    endif()

    # Our FPGA images (APP_IMAGES of scripts/app-images.sh, APP_IMAGES_PHONE for Android; file and
    # hash from the manifest src/core/pin_images_manifest.c) go in firmware/ next to the core library,
    # where the core looks for them. The shipped .rbf files are tracked in git (fpga/<design>/out/);
    # a missing or changed one gives a warning here, the packagers refuse it (app-images.sh --verify).
    if(ANDROID)
        set(_pin_images_phone ON)
    else()
        set(_pin_images_phone OFF)
    endif()
    add_custom_command(TARGET marvin-core POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DPIN_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DPIN_IMAGES_DEST=$<TARGET_FILE_DIR:marvin-core>/firmware -DPIN_IMAGES_PHONE=${_pin_images_phone}
            -P ${CMAKE_SOURCE_DIR}/cmake/app_images.cmake
        VERBATIM)

    if(PIN_BUILD_DECODER)
        find_program(PIN_RUSTUP rustup)
        if(NOT PIN_RUSTUP)
            message(WARNING "rustup not found: the software video decoder is not built "
                            "(install rustup and a nightly toolchain, or set PIN_BUILD_DECODER=OFF)")
        else()
            if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
                set(_pin_dec_levels x86-64-v3 x86-64-v2)
            else()
                set(_pin_dec_levels native)
            endif()
            # cargo's own target for MinGW (MSYS2): the GNU ABI, like the rest of the build
            set(_pin_dec_target_args "")
            set(_pin_dec_out_dir release)
            set(_pin_dec_tc nightly)
            if(WIN32 AND MINGW)
                set(_pin_dec_target_args --target x86_64-pc-windows-gnu)
                set(_pin_dec_out_dir x86_64-pc-windows-gnu/release)
                # "nightly" is the host's default flavour (usually -msvc), which may lack the GNU
                # target's std (E0463 "can't find crate for std"): then take the -gnu nightly toolchain
                execute_process(COMMAND ${PIN_RUSTUP} target list --installed --toolchain nightly
                    OUTPUT_VARIABLE _pin_dec_tgts RESULT_VARIABLE _r0 ERROR_QUIET)
                if(NOT _r0 EQUAL 0 OR NOT _pin_dec_tgts MATCHES "x86_64-pc-windows-gnu")
                    execute_process(COMMAND ${PIN_RUSTUP} target list --installed
                            --toolchain nightly-x86_64-pc-windows-gnu
                        OUTPUT_VARIABLE _pin_dec_tgts RESULT_VARIABLE _r0 ERROR_QUIET)
                    if(_r0 EQUAL 0 AND _pin_dec_tgts MATCHES "x86_64-pc-windows-gnu")
                        set(_pin_dec_tc nightly-x86_64-pc-windows-gnu)
                    else()
                        message(WARNING "the nightly toolchain has no x86_64-pc-windows-gnu target: the "
                                        "decoder build will fail (rustup target add x86_64-pc-windows-gnu "
                                        "--toolchain nightly, or set PIN_BUILD_DECODER=OFF)")
                    endif()
                endif()
            endif()
            # nightly's own cargo and rustc: `rustup run nightly cargo` can pick up another cargo
            # (Homebrew's) from PATH, which then builds with that one's stable rustc
            execute_process(COMMAND ${PIN_RUSTUP} which cargo --toolchain ${_pin_dec_tc}
                OUTPUT_VARIABLE _pin_dec_cargo OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _r1 ERROR_QUIET)
            execute_process(COMMAND ${PIN_RUSTUP} which rustc --toolchain ${_pin_dec_tc}
                OUTPUT_VARIABLE _pin_dec_rustc OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _r2 ERROR_QUIET)
            if(_r1 EQUAL 0 AND _r2 EQUAL 0)
                set(_pin_dec_cargo_cmd ${_pin_dec_cargo})
                set(_pin_dec_rustc_env RUSTC=${_pin_dec_rustc})
            else()
                set(_pin_dec_cargo_cmd ${PIN_RUSTUP} run ${_pin_dec_tc} cargo)
                set(_pin_dec_rustc_env "")
            endif()
            # Rust names a Windows cdylib without the "lib" MinGW's CMake prefix has (marvindecode.dll),
            # and pin_swdec_file_name / build.ps1 look for marvindecode-<level>.dll: no prefix on Windows
            if(WIN32)
                set(_pin_dec_prefix "")
            else()
                set(_pin_dec_prefix ${CMAKE_SHARED_LIBRARY_PREFIX})
            endif()
            set(_pin_dec_built ${_pin_dec_prefix}marvindecode${CMAKE_SHARED_LIBRARY_SUFFIX})
            file(GLOB_RECURSE _pin_dec_sources CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/decode/ycdecode/src/*.rs)
            set(_pin_dec_outputs "")
            set(_pin_dec_bins "")
            foreach(_lvl IN LISTS _pin_dec_levels)
                if(_lvl STREQUAL "native")
                    set(_name ${_pin_dec_prefix}marvindecode${CMAKE_SHARED_LIBRARY_SUFFIX})
                    set(_rflags "")
                else()
                    set(_name ${_pin_dec_prefix}marvindecode-${_lvl}${CMAKE_SHARED_LIBRARY_SUFFIX})
                    set(_rflags "-C target-cpu=${_lvl}")
                endif()
                set(_tdir ${CMAKE_BINARY_DIR}/ycdecode-${_lvl})
                set(_out ${CMAKE_BINARY_DIR}/decoder/${_name})
                # the last level (x86-64-v2, or native) also builds ycdec, the offline decoder for
                # raw samples (MarvinCaptureCLI --write-raw-samples): a developer tool, next to
                # MarvinFpgaTool in the build folder, not in dist
                list(GET _pin_dec_levels -1 _pin_dec_last)
                set(_bin_args "")
                set(_bin_cmd "")
                set(_bin_out "")
                if(_lvl STREQUAL _pin_dec_last)
                    set(_bin_args --bin ycdec)
                    set(_bin_out ${CMAKE_BINARY_DIR}/ycdec${CMAKE_EXECUTABLE_SUFFIX})
                    set(_bin_cmd COMMAND ${CMAKE_COMMAND} -E copy
                        ${_tdir}/${_pin_dec_out_dir}/ycdec${CMAKE_EXECUTABLE_SUFFIX} ${_bin_out})
                endif()
                add_custom_command(OUTPUT ${_out} ${_bin_out}
                    COMMAND ${CMAKE_COMMAND} -E env "RUSTFLAGS=${_rflags}" CARGO_TARGET_DIR=${_tdir} ${_pin_dec_rustc_env}
                        ${_pin_dec_cargo_cmd} build --release --lib ${_bin_args} ${_pin_dec_target_args}
                    COMMAND ${CMAKE_COMMAND} -E copy ${_tdir}/${_pin_dec_out_dir}/${_pin_dec_built} ${_out}
                    ${_bin_cmd}
                    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/decode/ycdecode
                    DEPENDS ${_pin_dec_sources} ${CMAKE_SOURCE_DIR}/decode/ycdecode/Cargo.toml
                    COMMENT "Building the software video decoder (${_lvl})"
                    VERBATIM)
                list(APPEND _pin_dec_outputs ${_out})
                list(APPEND _pin_dec_bins ${_bin_out})
            endforeach()
            add_custom_target(marvindecode ALL DEPENDS ${_pin_dec_outputs} ${_pin_dec_bins})
            # next to the core library, where pin_session_swdec() looks
            add_custom_command(TARGET marvindecode POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_pin_dec_outputs} $<TARGET_FILE_DIR:marvin-core>
                VERBATIM)
            add_dependencies(marvindecode marvin-core)
        endif()
    endif()

    add_executable(MarvinCaptureCLI src/cli/marvin_capture_cli.c)
    target_link_libraries(MarvinCaptureCLI PRIVATE marvin-core)
    if(WIN32)
        # CommandLineToArgvW: the arguments as UTF-8, whatever the ANSI code page
        target_link_libraries(MarvinCaptureCLI PRIVATE shell32)
    endif()
    if(ANDROID)
        # 16 KB pages (Android 15+ devices may use them; Google Play requires it): the NDK
        # links this way by default since r28, kept explicit so an older NDK cannot quietly
        # produce 4 KB-aligned segments.
        target_link_options(marvin-core PRIVATE -Wl,-z,max-page-size=16384)
        target_link_options(MarvinCaptureCLI PRIVATE -Wl,-z,max-page-size=16384)
    endif()
    if(NOT WIN32)
        # Find the core library next to the executable (build tree and
        # build/<os>-<arch>/dist alike), not via an absolute build path.
        if(APPLE)
            set(_pin_cli_rpath "@loader_path")
        else()
            set(_pin_cli_rpath "$ORIGIN")
        endif()
        if(ANDROID)
            # CMake's Android platform switches rpaths off ("Android ignores RPATH"), but
            # its linker honours DT_RUNPATH since API 24: the CLI in Termux finds
            # libmarvin-core.so next to itself.
            set(CMAKE_SHARED_LIBRARY_RUNTIME_C_FLAG "-Wl,-rpath,")
            set(CMAKE_EXECUTABLE_RUNTIME_C_FLAG "-Wl,-rpath,")
            target_link_options(MarvinCaptureCLI PRIVATE -Wl,--enable-new-dtags)
        endif()
        set_target_properties(MarvinCaptureCLI PROPERTIES
            BUILD_WITH_INSTALL_RPATH ON
            INSTALL_RPATH "${_pin_cli_rpath}")
    endif()

    # MarvinPlayoutDV: DV / HDV playout over FireWire as a virtual deck (pin_dvplay_*), a separate
    # program next to MarvinCaptureCLI; links nothing but marvin-core.
    add_executable(MarvinPlayoutDV src/cli/marvin_playout_dv.c)
    target_link_libraries(MarvinPlayoutDV PRIVATE marvin-core)
    if(WIN32)
        target_link_libraries(MarvinPlayoutDV PRIVATE shell32)
    endif()
    if(ANDROID)
        target_link_options(MarvinPlayoutDV PRIVATE -Wl,-z,max-page-size=16384 -Wl,--enable-new-dtags)
    endif()
    if(NOT WIN32)
        set_target_properties(MarvinPlayoutDV PROPERTIES
            BUILD_WITH_INSTALL_RPATH ON
            INSTALL_RPATH "${_pin_cli_rpath}")
    endif()

    # MarvinPlayoutAnalog: analog playout out of S-Video, composite and the audio out on the aplay image
    # (pin_playout_*), a separate program next to MarvinCaptureCLI; links nothing but marvin-core.
    add_executable(MarvinPlayoutAnalog src/cli/marvin_playout_analog.c)
    target_link_libraries(MarvinPlayoutAnalog PRIVATE marvin-core)
    if(WIN32)
        target_link_libraries(MarvinPlayoutAnalog PRIVATE shell32)
    endif()
    if(ANDROID)
        target_link_options(MarvinPlayoutAnalog PRIVATE -Wl,-z,max-page-size=16384 -Wl,--enable-new-dtags)
    endif()
    if(NOT WIN32)
        set_target_properties(MarvinPlayoutAnalog PROPERTIES
            BUILD_WITH_INSTALL_RPATH ON
            INSTALL_RPATH "${_pin_cli_rpath}")
    endif()

    # MarvinFpgaTool: developer tool for our own FPGA images (docs/reference/fpga-tool.md), through our FX2
    # firmware: load with the identity and lint gates, registers, the packet stream, capture / playout
    # tests; ee-dump. Not in the GUIs.
    # pin_deck.c: the AV/C transport commands of fw-dv-capture (needs only the core's p1394_avc)
    # marvin_fpga_dvout.c: fw-dv-out's options; the run is pinnacle_dvout (shared with the app)
    add_executable(MarvinFpgaTool src/cli/marvin_fpga.c src/cli/marvin_fpga_dvout.c src/engine/pin_deck.c)
    target_link_libraries(MarvinFpgaTool PRIVATE pinnacle_devsel pinnacle_dvout pinnacle_playout_pure pinnacle_devtools
        pinnacle_core pinnacle_engine_pure Threads::Threads)
    if(PIN_BUILD_TESTS AND UNIX)
        # the image gates of fw-fpga-load (manifest identity, --dev-image, .lint) without a device
        find_program(PIN_TEST_PYTHON3_TOOL python3)
        if(PIN_TEST_PYTHON3_TOOL)
            add_test(NAME fpga_tool_image_gate
                COMMAND sh ${CMAKE_SOURCE_DIR}/tests/check_fpga_image_gate.sh $<TARGET_FILE:MarvinFpgaTool>
                        ${CMAKE_SOURCE_DIR} ${PIN_TEST_PYTHON3_TOOL})
        endif()
    endif()
    if(WIN32)
        target_link_options(MarvinFpgaTool PRIVATE -static-libgcc -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    endif()
    if(APPLE AND DEFINED _pin_libusb_id AND DEFINED _pin_libusb_name)
        add_custom_command(TARGET MarvinFpgaTool POST_BUILD
            COMMAND install_name_tool -change ${_pin_libusb_id}
                @loader_path/${_pin_libusb_name} $<TARGET_FILE:MarvinFpgaTool>
            COMMAND codesign --force --sign - $<TARGET_FILE:MarvinFpgaTool>
            VERBATIM)
    endif()

    # MarvinUSBtest: developer tool, USB stress test with the usbtest FPGA image (src/engine/pin_usbtest*.h).
    # Built and linked like MarvinFpgaTool; not packaged.
    add_executable(MarvinUSBtest src/cli/marvin_usbtest.c src/engine/pin_usbtest_run.c)
    target_link_libraries(MarvinUSBtest PRIVATE pinnacle_devsel pinnacle_core pinnacle_engine_pure Threads::Threads)
    if(WIN32)
        target_link_libraries(MarvinUSBtest PRIVATE shell32 cfgmgr32)
        target_link_options(MarvinUSBtest PRIVATE -static-libgcc -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    endif()
    if(APPLE AND DEFINED _pin_libusb_id AND DEFINED _pin_libusb_name)
        add_custom_command(TARGET MarvinUSBtest POST_BUILD
            COMMAND install_name_tool -change ${_pin_libusb_id}
                @loader_path/${_pin_libusb_name} $<TARGET_FILE:MarvinUSBtest>
            COMMAND codesign --force --sign - $<TARGET_FILE:MarvinUSBtest>
            VERBATIM)
    endif()

    # The hardware-free playout modules (AV/C responder, CIP packetizer, virtual deck, script; no
    # program yet): kept for DV playout on our dvout image (phase 3). See src/playout/CMakeLists.txt.
    add_subdirectory(src/playout)

    # pinnacle_dvout: DV playout and the virtual deck over the dvout image (src/engine/pin_dvout.c), one
    # implementation for the app (pinnacle_engine: pin_dvplay_*) and MarvinFpgaTool fw-dv-out. Needs
    # libusb (pinnacle_core) and the playout modules, not the sinks.
    add_library(pinnacle_dvout STATIC src/engine/pin_dvout.c)
    target_include_directories(pinnacle_dvout PUBLIC ${CMAKE_SOURCE_DIR}/src/engine)
    target_link_libraries(pinnacle_dvout PUBLIC pinnacle_playout_pure pinnacle_core pinnacle_engine_pure
        Threads::Threads)
    target_compile_features(pinnacle_dvout PUBLIC c_std_11)

    # Hardware-free ctest coverage of the session engine, driven through
    # pin_api.h against the replay (virtual device) source -- see
    # tests/engine_replay/replay_test_util.h.
    if(PIN_BUILD_TESTS AND EXISTS ${CMAKE_SOURCE_DIR}/tests/engine_replay/CMakeLists.txt)
        add_subdirectory(${CMAKE_SOURCE_DIR}/tests/engine_replay ${CMAKE_BINARY_DIR}/tests/engine_replay)
    endif()
endif()


# Our own FX2 firmware: fx2fw/include on the core's include path, the committed image arrays
# (src/core/fx2fw_images, scripts/fx2fw-embed.sh). See the file.
include(${CMAKE_SOURCE_DIR}/cmake/fx2fw_images.cmake)
