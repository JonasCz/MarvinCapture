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

# Hardware-free ctest coverage for the session engine (pin_session/pin_deck/
# pin_preview), driven only through pin_api.h against the replay (virtual
# device) source -- see replay_test_util.h. Pulled in by the top-level
# CMakeLists.txt only once marvin-core exists (needs pinnacle_engine,
# pinnacle_sinks, pinnacle_core already built).

if(NOT TARGET marvin-core)
    message(FATAL_ERROR "tests/engine_replay needs the marvin-core target")
endif()

# The recordings are made at test time by the fixture-setup test pin_test_data
# (tests/CMakeLists.txt, tests/data/README.md) into PIN_TEST_DATA.
set(PIN_TRACE_PAL "${PIN_TEST_DATA}/dvusb-pal.bin")   # PAL DV, dump of the dv image's USB stream (make_dvusb)
set(PIN_HDV_CAPTURE "${PIN_TEST_DATA}/hdv.ts")

# On Windows, marvin-core is a DLL; these test executables live one
# directory below it (tests/engine_replay/), so the loader won't find it on
# the default search path without help. Harmless to also add it as
# LD_LIBRARY_PATH on Linux/macOS, where it's normally unnecessary.
#
# ENVIRONMENT_MODIFICATION (not plain ENVIRONMENT) prepends to whatever the
# variable already is at test-run time instead of replacing it outright --
# necessary here because PATH's own value is itself a ';'-separated list, so
# splicing a full copy of it into ENVIRONMENT's own ';'-separated value list
# corrupts the list (silently drops every property after it).
function(pin_engine_replay_test_env name)
    set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:marvin-core>"
        "LD_LIBRARY_PATH=path_list_prepend:$<TARGET_FILE_DIR:marvin-core>"
        "DYLD_LIBRARY_PATH=path_list_prepend:$<TARGET_FILE_DIR:marvin-core>")
endfunction()

function(pin_engine_replay_test name)
    add_executable(${name} ${name}.c)
    target_link_libraries(${name} PRIVATE marvin-core)
    add_test(NAME ${name} COMMAND ${name} ${ARGN})
    pin_engine_replay_test_env(${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 30)
endfunction()

# 1a: replay capture output is a subset of the .dv the dump was made from.
pin_engine_replay_test(test_replay_dv_baseline
    "${PIN_TEST_DATA}/dv-pal-32k.dv" "${PIN_TRACE_PAL}")

# 1b: dv-avi / dv-mov via replay, checked with libavformat.
add_executable(test_replay_dv_formats test_replay_dv_formats.c)
target_link_libraries(test_replay_dv_formats PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_dv_formats COMMAND test_replay_dv_formats "${PIN_TRACE_PAL}"
    "${PIN_TEST_DATA}/dv-pal.dv")
pin_engine_replay_test_env(test_replay_dv_formats)
set_tests_properties(test_replay_dv_formats PROPERTIES TIMEOUT 30)

# Retry of bad sections: a capture through the retry engine (no deck to wind on a replay, the
# seam PIN_TEST_RETRY_REPLAY) writes the same file and counts as one without it, DV and HDV.
pin_engine_replay_test(test_replay_retry "${PIN_TRACE_PAL}" "${PIN_HDV_CAPTURE}")
set_tests_properties(test_replay_retry PROPERTIES TIMEOUT 120)

# 1e: preview-dump equivalent (720x576, chroma shift 1,1, DAR 4:3 for PAL DV).
pin_engine_replay_test(test_replay_preview "${PIN_TRACE_PAL}")

# 1e': the preview's jitter buffer (present_time on an even grid, lock_due).
pin_engine_replay_test(test_replay_preview_pacing "${PIN_TRACE_PAL}")

# 1f: pin_script_run() against the replay device (the command-line sequencer).
pin_engine_replay_test(test_pin_script_run "${PIN_TRACE_PAL}")
set_tests_properties(test_pin_script_run PROPERTIES TIMEOUT 120)

# 1g: pin_check_output() collision detection and free space, plus the
# replay device's serial == "REPLAY" (task 3).
pin_engine_replay_test(test_pin_check_output "${PIN_TRACE_PAL}")

# Task 3/4: HDV .ts replay and HDV scene split (no spurious cuts).
pin_engine_replay_test(test_replay_hdv "${PIN_HDV_CAPTURE}" "${PIN_TEST_DATA}/hdv-720p.ts")

# HDV scene split: a GOP timecode jump starts a new file at the jump's first picture (PAT,
# PMT, sequence header), a stray GOP does not, no picture lost or doubled; both files decode.
add_executable(test_replay_hdv_split test_replay_hdv_split.c)
target_link_libraries(test_replay_hdv_split PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_hdv_split COMMAND test_replay_hdv_split
    "${PIN_TEST_DATA}/hdv-split-a1.ts" "${PIN_TEST_DATA}/hdv-split-x.ts"
    "${PIN_TEST_DATA}/hdv-split-a2.ts" "${PIN_TEST_DATA}/hdv-split-b.ts")
pin_engine_replay_test_env(test_replay_hdv_split)
set_tests_properties(test_replay_hdv_split PROPERTIES TIMEOUT 60)

# HDV to MOV (sink_hdvmux.c) on a tape where only the camera clock jumps: two numbered files
# without --split (the format always splits), each decoding cleanly from 0 with its audio.
add_executable(test_replay_hdv_mov test_replay_hdv_mov.c)
target_link_libraries(test_replay_hdv_mov PRIVATE marvin-core pinnacle_sinks)
if(UNIX AND NOT APPLE)
    target_link_libraries(test_replay_hdv_mov PRIVATE m)
endif()
add_test(NAME test_replay_hdv_mov COMMAND test_replay_hdv_mov
    "${PIN_TEST_DATA}/hdv-repair-closed.ts" "${PIN_TEST_DATA}/hdv-repair-jump.ts")
pin_engine_replay_test_env(test_replay_hdv_mov)
set_tests_properties(test_replay_hdv_mov PROPERTIES TIMEOUT 60)

# Frames lost in transit (a synthetic dv image USB dump): lost frames dropped, the frames next to
# the holes errors, the first frame of the tape written.
pin_engine_replay_test(test_replay_dv_loss "${PIN_TEST_DATA}/dv-ntsc.dv")
target_link_libraries(test_replay_dv_loss PRIVATE pinnacle_engine_pure)   # pin_dvsynth (dvusb_write.h)

# HDV data lost in transit that the continuity counters miss (16 packets of one PID): the
# picture it fell into is a frame with error, from the DBC.
pin_engine_replay_test(test_replay_hdv_loss "${PIN_HDV_CAPTURE}")
target_link_libraries(test_replay_hdv_loss PRIVATE pinnacle_engine_pure)   # pin_dvsynth (dvusb_write.h)

# Stop while a capture waits for its first frame (no timeout there): ends cleanly, no file.
pin_engine_replay_test(test_replay_stop_waiting "${PIN_TEST_DATA}/dv-ntsc.dv")

# Unplug during a capture (replay fakes the USB NO_DEVICE failure): files finalised,
# stop reason DEVICE_LOST, session in ERROR, a new session opens afterwards.
pin_engine_replay_test(test_replay_unplug "${PIN_TEST_DATA}/dv-ntsc.dv" "${PIN_HDV_CAPTURE}")

# the H.264 / HEVC formats through the engine (FFV1 standing in for a missing encoder)
add_executable(test_replay_hwenc test_replay_hwenc.c)
target_link_libraries(test_replay_hwenc PRIVATE marvin-core pinnacle_sinks)
if(UNIX AND NOT APPLE)
    target_link_libraries(test_replay_hwenc PRIVATE m)
endif()
add_test(NAME test_replay_hwenc COMMAND test_replay_hwenc "${PIN_TEST_DATA}/dv-pal.dv")
pin_engine_replay_test_env(test_replay_hwenc)
set_tests_properties(test_replay_hwenc PROPERTIES TIMEOUT 60)
# a hardware encoder that is slow to open (PIN_HWENC_OPEN_DELAY_MS) holds up neither the capture
# start nor the frames arriving meanwhile, and loses none of them
add_executable(test_replay_hwenc_open test_replay_hwenc_open.c)
target_link_libraries(test_replay_hwenc_open PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_hwenc_open COMMAND test_replay_hwenc_open "${PIN_TEST_DATA}/dv-pal.dv")
pin_engine_replay_test_env(test_replay_hwenc_open)
set_tests_properties(test_replay_hwenc_open PROPERTIES TIMEOUT 60)

# Tapes that mix formats: PAL -> NTSC as raw DV and 48 -> 32 kHz as DV AVI (two files each,
# libavformat reads the AVIs); DV -> HDV -> DV to files (.dv, .m2t, .dv; as DV AVI each file
# with its own kind's aspect and the title) and to a pipe (ends at the change, with the reason);
# HDV -> DV as HDV MKV and DV AVI.
add_executable(test_replay_mixed_dv test_replay_mixed_dv.c)
target_link_libraries(test_replay_mixed_dv PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_mixed_dv COMMAND test_replay_mixed_dv "${PIN_TEST_DATA}")
pin_engine_replay_test_env(test_replay_mixed_dv)
set_tests_properties(test_replay_mixed_dv PROPERTIES TIMEOUT 60)
# DISABLED for now (black+silent = no signal is off, see pin_session.c dv_on_unit_blank_gate):
# # Black picture + no sound is no signal (dv_blank.h): not written. Links pinnacle_engine_pure
# # for dv_blank_check() on the files it wrote.
# add_executable(test_replay_dv_blank test_replay_dv_blank.c)
# target_link_libraries(test_replay_dv_blank PRIVATE marvin-core pinnacle_sinks pinnacle_engine_pure)
# add_test(NAME test_replay_dv_blank COMMAND test_replay_dv_blank "${PIN_TEST_DATA}")
# pin_engine_replay_test_env(test_replay_dv_blank)
# set_tests_properties(test_replay_dv_blank PROPERTIES TIMEOUT 60)
# DV -> HDV -> DV (and HDV -> DV) with per-kind aspect and the title: libavformat reads the files.
add_executable(test_replay_mixed_kind test_replay_mixed_kind.c)
target_link_libraries(test_replay_mixed_kind PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_mixed_kind COMMAND test_replay_mixed_kind "${PIN_TEST_DATA}")
pin_engine_replay_test_env(test_replay_mixed_kind)
set_tests_properties(test_replay_mixed_kind PROPERTIES TIMEOUT 90)

# The numbers the status shows: the estimate before data, a caller's shorter struct, the
# captured length over a PAL -> NTSC tape, byte totals, the ended capture's status.
add_executable(test_replay_status_numbers test_replay_status_numbers.c)
target_link_libraries(test_replay_status_numbers PRIVATE marvin-core)
add_test(NAME test_replay_status_numbers COMMAND test_replay_status_numbers "${PIN_TEST_DATA}")
pin_engine_replay_test_env(test_replay_status_numbers)
set_tests_properties(test_replay_status_numbers PROPERTIES TIMEOUT 60)

# The output drive gets full, fails or is slow (the test seams PIN_TEST_FREE_SPACE,
# PIN_TEST_WRITE_FAIL_AFTER, PIN_TEST_SINK_DELAY_MS, PIN_TEST_WRITER_QUEUE): DISK_FULL,
# WRITE_ERROR, DISK_SLOW, and the file finished (libavformat reads it).
add_executable(test_replay_disk test_replay_disk.c)
target_link_libraries(test_replay_disk PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_disk COMMAND test_replay_disk "${PIN_TEST_DATA}/dv-pal.dv")
pin_engine_replay_test_env(test_replay_disk)
set_tests_properties(test_replay_disk PROPERTIES TIMEOUT 60)

# Commands in a row (none lost, a second start refused), a cut whose file cannot be opened
# (PIN_TEST_OPEN_FAIL), a long non-ASCII name in the stop text, a raw dump ending by itself, and Ctrl-C followed by a failed close (exit 4).
pin_engine_replay_test(test_replay_lifecycle "${PIN_TEST_DATA}/dv-pal.dv" "${PIN_TRACE_PAL}")
set_tests_properties(test_replay_lifecycle PROPERTIES TIMEOUT 90)

# FAT32 (the seam PIN_TEST_FAT32_LIMIT, with PIN_TEST_WRITE_FAIL_AFTER as the drive's refusal):
# DV and HDV go on in a new file before the limit; raw DV, DV AVI and HDV files all finished.
add_executable(test_replay_fat32 test_replay_fat32.c)
target_link_libraries(test_replay_fat32 PRIVATE marvin-core pinnacle_sinks)
add_test(NAME test_replay_fat32 COMMAND test_replay_fat32 "${PIN_TEST_DATA}/dv-pal.dv" "${PIN_HDV_CAPTURE}")
pin_engine_replay_test_env(test_replay_fat32)
set_tests_properties(test_replay_fat32 PROPERTIES TIMEOUT 60)

# Pipe output end to end (check_cli_pipe.cmake): MarvinCaptureCLI --capture - into ffmpeg for DV
# and HDV, a reader that exits early (PIPE_CLOSED, exit 4) and one that cannot keep up
# (PIPE_SLOW, exit 4).
add_test(NAME test_cli_pipe
    COMMAND "${CMAKE_COMMAND}" "-DCLI=$<TARGET_FILE:MarvinCaptureCLI>" "-DFFMPEG=${PIN_TEST_FFMPEG}"
            "-DDATA=${PIN_TEST_DATA}" -P "${PROJECT_SOURCE_DIR}/tests/check_cli_pipe.cmake")
set_tests_properties(test_cli_pipe PROPERTIES TIMEOUT 120)

# SIGTERM, SIGHUP and SIGQUIT stop the CLI and finalise the file (exit 130), also with stderr gone.
if(UNIX)
    add_test(NAME test_cli_signal
        COMMAND sh "${PROJECT_SOURCE_DIR}/tests/check_cli_signal.sh"
                "$<TARGET_FILE:MarvinCaptureCLI>" "${PIN_TEST_DATA}")
    set_tests_properties(test_cli_signal PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED pin_test_data)
endif()

# All of the above replay the generated recordings.
set_tests_properties(test_replay_dv_baseline test_replay_dv_formats test_replay_retry
    test_replay_preview test_replay_preview_pacing test_pin_script_run test_pin_check_output
    test_replay_hdv test_replay_hdv_split test_replay_hdv_mov test_replay_unplug test_replay_hwenc test_replay_hwenc_open
    test_replay_mixed_dv test_replay_status_numbers test_replay_mixed_kind test_replay_dv_loss test_replay_hdv_loss test_replay_stop_waiting test_replay_disk test_replay_fat32 test_cli_pipe test_replay_lifecycle
    PROPERTIES FIXTURES_REQUIRED pin_test_data)

# Playback of the files a capture writes (pin_media_*, pin_player_*), every container.
pin_engine_replay_test(test_pin_player "${PIN_TEST_DATA}")
set_tests_properties(test_pin_player PROPERTIES FIXTURES_REQUIRED pin_test_data TIMEOUT 120)

# The preview colour matrix every GUI shader relies on, and pin_fit_rect.
pin_engine_replay_test(test_pin_color_matrix)

# dv_audio.c's real SMPTE 314M/IEC 61834 deshuffle, validated sample-for-
# sample against FFmpeg's own "dv" demuxer: on the generated NTSC 48 kHz and
# PAL 32 kHz files, and on a camera's recording with 32 kHz 12-bit audio when
# tests/data/dv-ntsc-32k.dv is there (optional: ffmpeg cannot write 12-bit DV
# audio). Links pinnacle_engine_pure directly (for dv_audio_extract()) and
# pinnacle_sinks (for libavformat/libavcodec, already wired up there) rather
# than marvin-core: dv_audio_extract() isn't part of the public pin_api.h
# ABI, so it isn't exported from that DLL on Windows.
if(TARGET pinnacle_sinks AND TARGET pinnacle_engine_pure)
    add_executable(test_dv_audio_vs_libavformat test_dv_audio_vs_libavformat.c)
    target_link_libraries(test_dv_audio_vs_libavformat PRIVATE pinnacle_sinks pinnacle_engine_pure)
    add_test(NAME test_dv_audio_vs_libavformat COMMAND test_dv_audio_vs_libavformat
        "${PIN_TEST_DATA}/dv-ntsc.dv" "${PIN_TEST_DATA}/dv-pal-32k.dv"
        --optional "${PROJECT_SOURCE_DIR}/tests/data/dv-ntsc-32k.dv")
    set_tests_properties(test_dv_audio_vs_libavformat PROPERTIES TIMEOUT 120
        FIXTURES_REQUIRED pin_test_data)
endif()

# Task: pin_devices_wait()/pin_devices_wake() and pin_set_replay_file()
# replacing the old settings-key replay mechanism.
add_executable(test_pin_devices_wait test_pin_devices_wait.c)
target_link_libraries(test_pin_devices_wait PRIVATE marvin-core Threads::Threads)
add_test(NAME test_pin_devices_wait COMMAND test_pin_devices_wait)
pin_engine_replay_test_env(test_pin_devices_wait)
set_tests_properties(test_pin_devices_wait PROPERTIES TIMEOUT 30)

# Analog capture through the session without a unit: a synthetic acap stream (anacap_synth.h) as an
# fw-acap-capture --raw dump on the replay device, composite input, a capture to AVI, the frame and
# analog counters, the concealment API (pin_asrc_anacap.c, docs/reference/core-runtime.md#analog-in-the-app).
add_executable(test_replay_analog test_replay_analog.c)
target_link_libraries(test_replay_analog PRIVATE marvin-core pinnacle_engine_pure)
target_include_directories(test_replay_analog PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine ${CMAKE_SOURCE_DIR}/src/engine)
add_test(NAME test_replay_analog COMMAND test_replay_analog)
pin_engine_replay_test_env(test_replay_analog)
set_tests_properties(test_replay_analog PROPERTIES TIMEOUT 60)

# The decoder choice (acap / araw) reaches the analog source before a capture starts: a script's
# --decoder before its first bring-up, a change while READY shows PREPARING at once and a capture
# waits for it, never a capture with the other decoder (pin_session.c, pin_script_run.c).
add_executable(test_replay_analog_decoder test_replay_analog_decoder.c)
target_link_libraries(test_replay_analog_decoder PRIVATE marvin-core pinnacle_engine_pure)
target_include_directories(test_replay_analog_decoder PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine ${CMAKE_SOURCE_DIR}/src/engine)
add_test(NAME test_replay_analog_decoder COMMAND test_replay_analog_decoder)
pin_engine_replay_test_env(test_replay_analog_decoder)
set_tests_properties(test_replay_analog_decoder PROPERTIES TIMEOUT 120)
