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

# Hardware-free ctest coverage for the session engine (marvin_session/marvin_deck/
# marvin_preview), driven only through marvin_api.h against the replay (virtual
# device) source -- see replay_test_util.h. Pulled in by the top-level
# CMakeLists.txt only once marvin-core exists (needs marvin_engine,
# marvin_sinks, marvin_hw_core already built).

if(NOT TARGET marvin-core)
    message(FATAL_ERROR "tests/engine_replay needs the marvin-core target")
endif()

# The recordings are made at test time by the fixture-setup test marvin_test_data
# (tests/CMakeLists.txt, tests/data/README.md) into MARVIN_TEST_DATA.
set(MARVIN_TRACE_PAL "${MARVIN_TEST_DATA}/dvusb-pal.bin")   # PAL DV, dump of the dv image's USB stream (make_dvusb)
set(MARVIN_HDV_CAPTURE "${MARVIN_TEST_DATA}/hdv.ts")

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
function(marvin_engine_replay_test_env name)
    set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:marvin-core>"
        "LD_LIBRARY_PATH=path_list_prepend:$<TARGET_FILE_DIR:marvin-core>"
        "DYLD_LIBRARY_PATH=path_list_prepend:$<TARGET_FILE_DIR:marvin-core>")
endfunction()

function(marvin_engine_replay_test name)
    add_executable(${name} ${name}.c)
    target_link_libraries(${name} PRIVATE marvin-core)
    add_test(NAME ${name} COMMAND ${name} ${ARGN})
    marvin_engine_replay_test_env(${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 30)
endfunction()

# 1a: replay capture output is a subset of the .dv the dump was made from.
marvin_engine_replay_test(test_replay_dv_baseline
    "${MARVIN_TEST_DATA}/dv-pal-32k.dv" "${MARVIN_TRACE_PAL}")

# Retry of bad sections: a capture through the retry engine (no deck to wind on a replay, the
# seam MARVIN_TEST_RETRY_REPLAY) writes the same file and counts as one without it, DV and HDV.
marvin_engine_replay_test(test_replay_retry "${MARVIN_TRACE_PAL}" "${MARVIN_HDV_CAPTURE}")
set_tests_properties(test_replay_retry PROPERTIES TIMEOUT 120)

# DV played at half speed (slow_play): every frame once, the video unchanged.
marvin_engine_replay_test(test_replay_slow "${MARVIN_TEST_DATA}/dv-pal.dv")
set_tests_properties(test_replay_slow PROPERTIES TIMEOUT 120)

# 1e: the preview's jitter buffer (present_time on an even grid, lock_due) and the preview picture's
# geometry (720x576, chroma shift 1,1, DAR 4:3 for PAL DV).
marvin_engine_replay_test(test_replay_preview_pacing "${MARVIN_TRACE_PAL}")

# 1f: marvin_script_run() against the replay device (the command-line sequencer).
marvin_engine_replay_test(test_marvin_script_run "${MARVIN_TRACE_PAL}")
set_tests_properties(test_marvin_script_run PROPERTIES TIMEOUT 120)

# HDV scene split and format: a GOP timecode jump starts a new file at the jump's first picture (PAT,
# PMT, sequence header), a stray GOP does not, no picture lost or doubled; both files decode.
add_executable(test_replay_hdv_split test_replay_hdv_split.c)
target_link_libraries(test_replay_hdv_split PRIVATE marvin-core marvin_sinks)
add_test(NAME test_replay_hdv_split COMMAND test_replay_hdv_split
    "${MARVIN_TEST_DATA}/hdv-split-a1.ts" "${MARVIN_TEST_DATA}/hdv-split-x.ts"
    "${MARVIN_TEST_DATA}/hdv-split-a2.ts" "${MARVIN_TEST_DATA}/hdv-split-b.ts" "${MARVIN_TEST_DATA}/hdv-720p.ts")
marvin_engine_replay_test_env(test_replay_hdv_split)
set_tests_properties(test_replay_hdv_split PROPERTIES TIMEOUT 60)

# HDV to MOV (sink_hdvmux.c) on a tape where only the camera clock jumps: two numbered files
# without --split (the format always splits), each decoding cleanly from 0 with its audio.
add_executable(test_replay_hdv_mov test_replay_hdv_mov.c)
target_link_libraries(test_replay_hdv_mov PRIVATE marvin-core marvin_sinks)
if(UNIX AND NOT APPLE)
    target_link_libraries(test_replay_hdv_mov PRIVATE m)
endif()
add_test(NAME test_replay_hdv_mov COMMAND test_replay_hdv_mov
    "${MARVIN_TEST_DATA}/hdv-repair-closed.ts" "${MARVIN_TEST_DATA}/hdv-repair-jump.ts")
marvin_engine_replay_test_env(test_replay_hdv_mov)
set_tests_properties(test_replay_hdv_mov PROPERTIES TIMEOUT 60)

# AUX-V: timecode, recording date and rec start of a tape as the Canon HV10 makes it; the repaired
# transport stream equals the raw one where nothing is damaged.
add_executable(test_replay_hdv_auxv test_replay_hdv_auxv.c)
target_link_libraries(test_replay_hdv_auxv PRIVATE marvin-core marvin_sinks)
add_test(NAME test_replay_hdv_auxv COMMAND test_replay_hdv_auxv "${MARVIN_TEST_DATA}/hdv-repair.ts")
marvin_engine_replay_test_env(test_replay_hdv_auxv)
set_tests_properties(test_replay_hdv_auxv PROPERTIES TIMEOUT 60)

# Frames lost in transit (a synthetic dv image USB dump): lost frames dropped, the frames next to
# the holes errors, the first frame of the tape written.
marvin_engine_replay_test(test_replay_dv_loss "${MARVIN_TEST_DATA}/dv-ntsc.dv")
target_link_libraries(test_replay_dv_loss PRIVATE marvin_engine_pure)   # marvin_dvsynth (dvusb_write.h)

# DV scene split: a timecode jump and a recording date/time jump (timecode running on) each start a
# new file at their first frame, a stray timecode and an NTSC drop-frame minute boundary do not, a
# short tail stays in the last file; no frame lost or doubled (the frames' packs are rewritten here).
marvin_engine_replay_test(test_replay_dv_scene "${MARVIN_TEST_DATA}/dv-pal.dv" "${MARVIN_TEST_DATA}/dv-ntsc.dv")
target_link_libraries(test_replay_dv_scene PRIVATE marvin_engine_pure)   # marvin_dvsynth, dv_subcode
set_tests_properties(test_replay_dv_scene PROPERTIES FIXTURES_REQUIRED marvin_test_data)

# HDV data lost in transit that the continuity counters miss (16 packets of one PID): the
# picture it fell into is a frame with error, from the DBC.
marvin_engine_replay_test(test_replay_hdv_loss "${MARVIN_HDV_CAPTURE}")
target_link_libraries(test_replay_hdv_loss PRIVATE marvin_engine_pure)   # marvin_dvsynth (dvusb_write.h)

# Muted sound (marvin_mute.h) in DV and HDV counts as audio errors.
marvin_engine_replay_test(test_replay_mute "${MARVIN_TEST_DATA}/dv-pal.dv" "${MARVIN_TEST_DATA}/hdv-repair.ts")
set_tests_properties(test_replay_mute PROPERTIES FIXTURES_REQUIRED marvin_test_data)

# Unplug during a capture (replay fakes the USB NO_DEVICE failure): files finalised,
# stop reason DEVICE_LOST, session in ERROR, a new session opens afterwards.
marvin_engine_replay_test(test_replay_unplug "${MARVIN_TEST_DATA}/dv-ntsc.dv" "${MARVIN_HDV_CAPTURE}")

# the H.264 / HEVC formats through the engine (FFV1 standing in for a missing encoder)
add_executable(test_replay_hwenc test_replay_hwenc.c)
target_link_libraries(test_replay_hwenc PRIVATE marvin-core marvin_sinks)
if(UNIX AND NOT APPLE)
    target_link_libraries(test_replay_hwenc PRIVATE m)
endif()
add_test(NAME test_replay_hwenc COMMAND test_replay_hwenc "${MARVIN_TEST_DATA}/dv-pal.dv")
marvin_engine_replay_test_env(test_replay_hwenc)
set_tests_properties(test_replay_hwenc PROPERTIES TIMEOUT 60)

# DV AVI / DV MOV through libavformat (title, no-audio refusal).
# Tapes that mix formats: PAL -> NTSC as raw DV and 48 -> 32 kHz as DV AVI (two files each,
# libavformat reads the AVIs); DV -> HDV -> DV to files (.dv, .m2t, .dv; as DV AVI each file
# with its own kind's aspect and the title) and to a pipe (ends at the change, with the reason);
# HDV -> DV as HDV MKV and DV AVI.
add_executable(test_replay_mixed_dv test_replay_mixed_dv.c)
target_link_libraries(test_replay_mixed_dv PRIVATE marvin-core marvin_sinks)
add_test(NAME test_replay_mixed_dv COMMAND test_replay_mixed_dv "${MARVIN_TEST_DATA}")
marvin_engine_replay_test_env(test_replay_mixed_dv)
set_tests_properties(test_replay_mixed_dv PROPERTIES TIMEOUT 60)
# DV -> HDV -> DV (and HDV -> DV) with per-kind aspect and the title: libavformat reads the files.
add_executable(test_replay_mixed_kind test_replay_mixed_kind.c)
target_link_libraries(test_replay_mixed_kind PRIVATE marvin-core marvin_sinks)
add_test(NAME test_replay_mixed_kind COMMAND test_replay_mixed_kind "${MARVIN_TEST_DATA}")
marvin_engine_replay_test_env(test_replay_mixed_kind)
set_tests_properties(test_replay_mixed_kind PROPERTIES TIMEOUT 90)

# The numbers the status shows: the estimate before data, a caller's shorter struct, the
# captured length over a PAL -> NTSC tape, byte totals, the ended capture's status.
add_executable(test_replay_status_numbers test_replay_status_numbers.c)
target_link_libraries(test_replay_status_numbers PRIVATE marvin-core)
add_test(NAME test_replay_status_numbers COMMAND test_replay_status_numbers "${MARVIN_TEST_DATA}")
marvin_engine_replay_test_env(test_replay_status_numbers)
set_tests_properties(test_replay_status_numbers PROPERTIES TIMEOUT 60)

# The output drive gets full, fails or is slow (the test seams MARVIN_TEST_FREE_SPACE,
# MARVIN_TEST_WRITE_FAIL_AFTER, MARVIN_TEST_SINK_DELAY_MS, MARVIN_TEST_WRITER_QUEUE): DISK_FULL,
# WRITE_ERROR, DISK_SLOW, and the file finished (libavformat reads it).
add_executable(test_replay_disk test_replay_disk.c)
target_link_libraries(test_replay_disk PRIVATE marvin-core marvin_sinks)
add_test(NAME test_replay_disk COMMAND test_replay_disk "${MARVIN_TEST_DATA}/dv-pal.dv")
marvin_engine_replay_test_env(test_replay_disk)
set_tests_properties(test_replay_disk PROPERTIES TIMEOUT 60)

# Commands in a row (none lost, a second start refused), a stop while waiting for the first frame,
# marvin_check_output() (replay serial, collision), a cut whose file cannot be opened
# (MARVIN_TEST_OPEN_FAIL), a long non-ASCII name in the stop text, a raw dump ending by itself, and Ctrl-C followed by a failed close (exit 4).
marvin_engine_replay_test(test_replay_lifecycle "${MARVIN_TEST_DATA}/dv-pal.dv" "${MARVIN_TRACE_PAL}")
set_tests_properties(test_replay_lifecycle PROPERTIES TIMEOUT 90)

# FAT32 (the seam MARVIN_TEST_FAT32_LIMIT, with MARVIN_TEST_WRITE_FAIL_AFTER as the drive's refusal):
# DV and HDV go on in a new file before the limit; raw DV, DV AVI and HDV files all finished.
add_executable(test_replay_fat32 test_replay_fat32.c)
target_link_libraries(test_replay_fat32 PRIVATE marvin-core marvin_sinks)
add_test(NAME test_replay_fat32 COMMAND test_replay_fat32 "${MARVIN_TEST_DATA}/dv-pal.dv" "${MARVIN_HDV_CAPTURE}")
marvin_engine_replay_test_env(test_replay_fat32)
set_tests_properties(test_replay_fat32 PROPERTIES TIMEOUT 60)

# Pipe output end to end (check_cli_pipe.cmake): MarvinCaptureCLI --capture - into ffmpeg for DV
# and HDV, a reader that exits early (PIPE_CLOSED, exit 4) and one that cannot keep up
# (PIPE_SLOW, exit 4).
add_test(NAME test_cli_pipe
    COMMAND "${CMAKE_COMMAND}" "-DCLI=$<TARGET_FILE:MarvinCaptureCLI>" "-DFFMPEG=${MARVIN_TEST_FFMPEG}"
            "-DDATA=${MARVIN_TEST_DATA}" -P "${PROJECT_SOURCE_DIR}/tests/check_cli_pipe.cmake")
set_tests_properties(test_cli_pipe PROPERTIES TIMEOUT 120)

# SIGTERM, SIGHUP and SIGQUIT stop the CLI and finalise the file (exit 130), also with stderr gone.
if(UNIX)
    add_test(NAME test_cli_signal
        COMMAND sh "${PROJECT_SOURCE_DIR}/tests/check_cli_signal.sh"
                "$<TARGET_FILE:MarvinCaptureCLI>" "${MARVIN_TEST_DATA}")
    set_tests_properties(test_cli_signal PROPERTIES TIMEOUT 90 FIXTURES_REQUIRED marvin_test_data)
endif()

# All of the above replay the generated recordings.
set_tests_properties(test_replay_dv_baseline test_replay_retry test_replay_slow
    test_replay_preview_pacing test_marvin_script_run
    test_replay_hdv_split test_replay_hdv_mov test_replay_hdv_auxv test_replay_unplug test_replay_hwenc
    test_replay_mixed_dv test_replay_status_numbers test_replay_mixed_kind test_replay_dv_loss test_replay_hdv_loss test_replay_disk test_replay_fat32 test_cli_pipe test_replay_lifecycle
    PROPERTIES FIXTURES_REQUIRED marvin_test_data)

# Playback of the files a capture writes (marvin_media_*, marvin_player_*), every container.
marvin_engine_replay_test(test_marvin_player "${MARVIN_TEST_DATA}")
set_tests_properties(test_marvin_player PROPERTIES FIXTURES_REQUIRED marvin_test_data TIMEOUT 120)

# dv_audio.c's real SMPTE 314M/IEC 61834 deshuffle, validated sample-for-
# sample against FFmpeg's own "dv" demuxer: on the generated NTSC 48 kHz and
# PAL 32 kHz files, and on a camera's recording with 32 kHz 12-bit audio when
# tests/data/dv-ntsc-32k.dv is there (optional: ffmpeg cannot write 12-bit DV
# audio). Links marvin_engine_pure directly (for dv_audio_extract()) and
# marvin_sinks (for libavformat/libavcodec, already wired up there) rather
# than marvin-core: dv_audio_extract() isn't part of the public marvin_api.h
# ABI, so it isn't exported from that DLL on Windows.
if(TARGET marvin_sinks AND TARGET marvin_engine_pure)
    add_executable(test_dv_audio_vs_libavformat test_dv_audio_vs_libavformat.c)
    target_link_libraries(test_dv_audio_vs_libavformat PRIVATE marvin_sinks marvin_engine_pure)
    add_test(NAME test_dv_audio_vs_libavformat COMMAND test_dv_audio_vs_libavformat
        "${MARVIN_TEST_DATA}/dv-ntsc.dv" "${MARVIN_TEST_DATA}/dv-pal-32k.dv"
        --optional "${PROJECT_SOURCE_DIR}/tests/data/dv-ntsc-32k.dv")
    set_tests_properties(test_dv_audio_vs_libavformat PROPERTIES TIMEOUT 120
        FIXTURES_REQUIRED marvin_test_data)
endif()

# Task: marvin_devices_wait()/marvin_devices_wake() and marvin_set_replay_file()
# replacing the old settings-key replay mechanism.
add_executable(test_marvin_devices_wait test_marvin_devices_wait.c)
target_link_libraries(test_marvin_devices_wait PRIVATE marvin-core Threads::Threads)
add_test(NAME test_marvin_devices_wait COMMAND test_marvin_devices_wait)
marvin_engine_replay_test_env(test_marvin_devices_wait)
set_tests_properties(test_marvin_devices_wait PROPERTIES TIMEOUT 30)

# Analog capture through the session without a unit: a synthetic acap stream (anacap_synth.h) as an
# fw-acap-capture --raw dump on the replay device, composite input, a capture to AVI, the frame and
# analog counters, the concealment API (marvin_asrc_anacap.c, docs/reference/core-runtime.md#analog-in-the-app).
add_executable(test_replay_analog test_replay_analog.c)
target_link_libraries(test_replay_analog PRIVATE marvin-core marvin_engine_pure)
target_include_directories(test_replay_analog PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine ${CMAKE_SOURCE_DIR}/src/engine)
add_test(NAME test_replay_analog COMMAND test_replay_analog)
marvin_engine_replay_test_env(test_replay_analog)
set_tests_properties(test_replay_analog PROPERTIES TIMEOUT 60)
# the dump is not paced to real time (marvin_asrc_anacap.c, test-only seam)
set_property(TEST test_replay_analog APPEND PROPERTY ENVIRONMENT_MODIFICATION "MARVIN_REPLAY_ANALOG_FAST=set:1")

# The decoder choice (acap / araw) reaches the analog source before a capture starts: a script's
# --decoder before its first bring-up, a change while READY shows PREPARING at once and a capture
# waits for it, never a capture with the other decoder (marvin_session.c, marvin_script_run.c).
add_executable(test_replay_analog_decoder test_replay_analog_decoder.c)
target_link_libraries(test_replay_analog_decoder PRIVATE marvin-core marvin_engine_pure)
target_include_directories(test_replay_analog_decoder PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine ${CMAKE_SOURCE_DIR}/src/engine)
add_test(NAME test_replay_analog_decoder COMMAND test_replay_analog_decoder)
marvin_engine_replay_test_env(test_replay_analog_decoder)
set_tests_properties(test_replay_analog_decoder PROPERTIES TIMEOUT 120)
set_property(TEST test_replay_analog_decoder APPEND PROPERTY ENVIRONMENT_MODIFICATION "MARVIN_REPLAY_ANALOG_FAST=set:1")
