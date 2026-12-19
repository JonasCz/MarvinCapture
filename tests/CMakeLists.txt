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

# --- Test fixtures ---------------------------------------------------------------------
# The recordings the replay and sink tests run on are made at test time, not committed:
# synthetic DV and HDV files from the ffmpeg command-line tool, and raw EP 0x88 dumps that
# make_ep88 wraps around two of the DV files. The fixture-setup test pin_test_data writes
# them into <build>/tests/data (make_fixtures.cmake, tests/data/README.md); every test that
# reads them has FIXTURES_REQUIRED pin_test_data and gets their paths from PIN_TEST_DATA.
# Without ffmpeg those tests print SKIP and pass, except when the environment variable CI
# is set: then they fail. -DPIN_TEST_FFMPEG=OFF configures as if there were no ffmpeg.
add_executable(make_ep88 make_ep88.c)

find_program(PIN_TEST_FFMPEG ffmpeg DOC "ffmpeg command-line tool that makes the test fixtures")
if(PIN_TEST_FFMPEG)
    message(STATUS "Test fixtures: made with ${PIN_TEST_FFMPEG}")
    set(_pin_test_ffmpeg "${PIN_TEST_FFMPEG}")
else()
    message(WARNING "ffmpeg (the command-line tool) not found: the tests that need generated "
                    "DV/HDV fixtures will skip, or fail when the environment variable CI is set. "
                    "Install ffmpeg (docs/building.md) and configure again.")
    set(_pin_test_ffmpeg "")
endif()
set(PIN_TEST_DATA "${CMAKE_BINARY_DIR}/tests/data")
set(PIN_TEST_DATA "${PIN_TEST_DATA}" PARENT_SCOPE)
add_test(NAME pin_test_data
    COMMAND "${CMAKE_COMMAND}" "-DFFMPEG=${_pin_test_ffmpeg}" "-DMAKE_EP88=$<TARGET_FILE:make_ep88>"
            "-DOUT=${PIN_TEST_DATA}" -P "${CMAKE_CURRENT_SOURCE_DIR}/make_fixtures.cmake")
set_tests_properties(pin_test_data PROPERTIES FIXTURES_SETUP pin_test_data TIMEOUT 120)

add_executable(replay_reassembler replay_reassembler.c)
target_link_libraries(replay_reassembler PRIVATE pinnacle_core)

# dv_reassembler end to end: each generated EP 0x88 dump, reassembled, must give back the
# .dv file it was made from, byte for byte (check_reassembler.cmake).
foreach(_pair "pal;dv-pal-32k.dv" "ntsc;dv-ntsc.dv")
    list(GET _pair 0 _std)
    list(GET _pair 1 _src)
    add_test(NAME reassembler_ep88_${_std}
        COMMAND "${CMAKE_COMMAND}"
                -DEXE=$<TARGET_FILE:replay_reassembler>
                -DINPUT=${PIN_TEST_DATA}/ep88-${_std}.bin
                -DSOURCE=${PIN_TEST_DATA}/${_src}
                -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/ep88-${_std}.out
                -P "${CMAKE_CURRENT_SOURCE_DIR}/check_reassembler.cmake")
    set_tests_properties(reassembler_ep88_${_std} PROPERTIES FIXTURES_REQUIRED pin_test_data)
endforeach()

# dv_reassembler on tapes that mix formats (PAL / NTSC, DV / HDV, a stray burst, an HDV
# video PID change), from the mixed dumps make_fixtures.cmake makes.
add_executable(test_reassembler_mixed test_reassembler_mixed.c)
target_link_libraries(test_reassembler_mixed PRIVATE pinnacle_core)
add_test(NAME test_reassembler_mixed COMMAND test_reassembler_mixed "${PIN_TEST_DATA}")
set_tests_properties(test_reassembler_mixed PROPERTIES FIXTURES_REQUIRED pin_test_data TIMEOUT 60)

# dv_reassembler on a stream that loses sequences and whole frames in transit (synthetic, no
# fixture files).
add_executable(test_reassembler_loss test_reassembler_loss.c)
target_link_libraries(test_reassembler_loss PRIVATE pinnacle_core)
add_test(NAME test_reassembler_loss COMMAND test_reassembler_loss)
set_tests_properties(test_reassembler_loss PROPERTIES TIMEOUT 60)

# The analog assembler on synthetic packets (includes pinnacle_analog.c for its static functions).
add_executable(test_analog_assembler test_analog_assembler.c)
target_link_libraries(test_analog_assembler PRIVATE pinnacle_core)
add_test(NAME test_analog_assembler COMMAND test_analog_assembler)
set_tests_properties(test_analog_assembler PROPERTIES TIMEOUT 60)

# The SAA7113 register values the analog options give (pinnacle_saa7113_reg).
add_executable(test_saa7113_regs test_saa7113_regs.c)
target_link_libraries(test_saa7113_regs PRIVATE pinnacle_core)
add_test(NAME test_saa7113_regs COMMAND test_saa7113_regs)

# The rawcap packet stream (src/core/rawcap_stream.c): unpacking, headers, gaps.
add_executable(test_rawcap_stream test_rawcap_stream.c)
target_link_libraries(test_rawcap_stream PRIVATE pinnacle_core)
add_test(NAME test_rawcap_stream COMMAND test_rawcap_stream)

add_executable(test_render_regs test_render_regs.c)
target_link_libraries(test_render_regs PRIVATE pinnacle_core)
add_test(NAME test_render_regs COMMAND test_render_regs)

add_executable(test_render_sync test_render_sync.c)
target_link_libraries(test_render_sync PRIVATE pinnacle_core)
add_test(NAME test_render_sync COMMAND test_render_sync)

# pinnacle_lock: hardware-free (see tests/test_lock.c), but it does spawn a
# real child process (fork on POSIX, CreateProcess on Windows) to exercise
# cross-process BUSY detection and crash cleanup, so give it more headroom
# than a default ctest timeout before calling it hung.
add_executable(test_lock test_lock.c)
target_link_libraries(test_lock PRIVATE pinnacle_core)
add_test(NAME pinnacle_lock COMMAND test_lock)
set_tests_properties(pinnacle_lock PROPERTIES TIMEOUT 60)

# pin_cond.h: the monotonic timed wait waits the requested time and wakes on a signal.
add_executable(test_pin_cond test_pin_cond.c)
target_link_libraries(test_pin_cond PRIVATE pinnacle_core)
add_test(NAME pin_cond COMMAND test_pin_cond)
set_tests_properties(pin_cond PROPERTIES TIMEOUT 60)

# pinnacle_1394: EP 0x84 parsing, response matching and the async AT queue (owed write
# responses, AV/C command acks) on synthetic records; pinnacle_cfg reply matching.
add_executable(test_p1394 test_p1394.c)
target_link_libraries(test_p1394 PRIVATE pinnacle_core)
add_test(NAME pinnacle_1394 COMMAND test_p1394)

# pinnacle_winusb: finding libusb's WinUSB handle pair for the driver-side transfer timeout.
add_executable(test_winusb test_winusb.c)
target_link_libraries(test_winusb PRIVATE pinnacle_core)
add_test(NAME pinnacle_winusb COMMAND test_winusb)

add_executable(test_fx2 test_fx2.c)
target_link_libraries(test_fx2 PRIVATE pinnacle_core)
add_test(NAME pinnacle_fx2 COMMAND test_fx2)

# dv_reassembler on streams that lose arbitrary packets, and on header-like video data
# (synthetic, no fixture files).
add_executable(test_reassembler_holes test_reassembler_holes.c)
target_link_libraries(test_reassembler_holes PRIVATE pinnacle_core)
add_test(NAME test_reassembler_holes COMMAND test_reassembler_holes)
set_tests_properties(test_reassembler_holes PROPERTIES TIMEOUT 300)

# dv_reassembler: the blocks of a sequence that lost packets stay in their own slots.
add_executable(test_reassembler_blocks test_reassembler_blocks.c)
target_link_libraries(test_reassembler_blocks PRIVATE pinnacle_core pinnacle_engine_pure)
add_test(NAME test_reassembler_blocks COMMAND test_reassembler_blocks)
set_tests_properties(test_reassembler_blocks PROPERTIES TIMEOUT 300)

# pinnacle_fx2ram: FX2 RAM loader over 0xA0 (C2 / Intel HEX parsing on the real EEPROM dumps,
# the CPUCS rules, a fake FX2 for the hold / write / read / release sequence).
add_executable(test_fx2ram test_fx2ram.c)
target_link_libraries(test_fx2ram PRIVATE pinnacle_core)
target_compile_definitions(test_fx2ram PRIVATE FX2RAM_EEPROM_DIR="${CMAKE_SOURCE_DIR}/docs/datasheets/fx2-eeprom")
add_test(NAME pinnacle_fx2ram COMMAND test_fx2ram)
set_tests_properties(pinnacle_fx2ram PROPERTIES SKIP_RETURN_CODE 77)   # no docs/datasheets (git-ignored)

# The host 1394 stack's transports (docs/handoff/host-1394-transport.md): the vendor transport sends
# exactly the EP 0x02 bytes it sent before the transport split (golden hash against an emulator of
# the vendor image), and the tunnel transport brings an OHCI link up and runs transactions against a
# model of the dv image's PCI layer + FW3226 (link-up, self-IDs, config ROM read, bus reset
# mid-transaction, AR wrap, lost events, the I2C entry protocol).
add_executable(test_p1394_vendor test_p1394_vendor.c p1394_vendor_emu.c)
target_link_libraries(test_p1394_vendor PRIVATE pinnacle_core)
add_test(NAME pinnacle_1394_vendor COMMAND test_p1394_vendor)
add_executable(test_p1394_tunnel test_p1394_tunnel.c p1394_ohci_model.c)
target_link_libraries(test_p1394_tunnel PRIVATE pinnacle_core)
add_test(NAME pinnacle_1394_tunnel COMMAND test_p1394_tunnel)

# pinnacle_fx2fw: the host side of our own FX2 firmware (docs/handoff/fx2-own-firmware.md): EP1
# client against a fake device that answers as the firmware does, its refuse decisions taken by the
# firmware's own fx2fw/src/policy.c, built once per board; the host policy mirror against board.h;
# the takeover against a fake FX2 with the real ee700.bin / ee500.bin descriptors (and the embedded
# images); the 1394 tunnel's I2C binding.
foreach(_fx2fw_board 0 1)
    add_executable(test_fx2fw_client_b${_fx2fw_board} test_fx2fw_client.c ${CMAKE_SOURCE_DIR}/fx2fw/src/policy.c)
    target_link_libraries(test_fx2fw_client_b${_fx2fw_board} PRIVATE pinnacle_core)
    target_include_directories(test_fx2fw_client_b${_fx2fw_board} PRIVATE ${CMAKE_SOURCE_DIR}/fx2fw/src)
    target_compile_definitions(test_fx2fw_client_b${_fx2fw_board} PRIVATE BOARD=${_fx2fw_board}
        FX2RAM_EEPROM_DIR="${CMAKE_SOURCE_DIR}/docs/datasheets/fx2-eeprom")
    add_test(NAME pinnacle_fx2fw_client_b${_fx2fw_board} COMMAND test_fx2fw_client_b${_fx2fw_board})
    set_tests_properties(pinnacle_fx2fw_client_b${_fx2fw_board} PROPERTIES SKIP_RETURN_CODE 77)   # no docs/datasheets (git-ignored)
endforeach()

# The committed own-FX2-firmware images (src/core/fx2fw_images) are what fx2fw/ builds now (sdcc 4.6;
# skipped without it). scripts/fx2fw-embed.sh regenerates them.
if(NOT WIN32)
    add_test(NAME fx2fw_images_current COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/fx2fw-embed.sh --check)
    set_tests_properties(fx2fw_images_current PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()

# Image identity (src/core/pin_images.h; owner, 2026-12-18: no revisions, the core holds the hash of
# every image it ships and refuses others): SHA-256, the check and its messages, the built-in
# manifest against the embedded FX2 images and the .rbf files when built here; the generator
# (scripts/images-manifest.py) round trip on a scratch tree; and the committed manifest against the
# images present (skipped when no .rbf is built here: fpga/*/out is gitignored).
add_executable(test_pin_images test_pin_images.c)
target_link_libraries(test_pin_images PRIVATE pinnacle_core)
target_compile_definitions(test_pin_images PRIVATE PIN_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME pin_images COMMAND test_pin_images)
find_program(PIN_TEST_PYTHON3 python3)
if(PIN_TEST_PYTHON3)
    add_test(NAME images_manifest_generator
        COMMAND ${PIN_TEST_PYTHON3} -I ${CMAKE_SOURCE_DIR}/tests/test_images_manifest.py
                ${CMAKE_SOURCE_DIR}/scripts/images-manifest.py)
    add_test(NAME images_manifest_current
        COMMAND ${PIN_TEST_PYTHON3} -I ${CMAKE_SOURCE_DIR}/scripts/images-manifest.py --check)
    set_tests_properties(images_manifest_current PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Analog engine tools (decode/analog, docs/handoff/analog-engine.md): anacheck (the VCR comparison /
# LONG-line analysis of fw-acap-capture --raw dumps) and anabench (the host's analog capture path at
# the real rate; the phone benchmark). anacheck_synth runs anacheck on synthetic dumps with known
# faults that test_pin_anacap --write-dump makes (check_anacheck.cmake).
add_executable(anacheck ${CMAKE_SOURCE_DIR}/decode/analog/anacheck.c ${CMAKE_SOURCE_DIR}/src/core/avi_writer.c)
target_include_directories(anacheck PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(anacheck PRIVATE pinnacle_engine_pure)
add_executable(anabench ${CMAKE_SOURCE_DIR}/decode/analog/anabench.c)
target_include_directories(anabench PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine)
target_link_libraries(anabench PRIVATE pinnacle_engine_pure)
if(UNIX AND NOT APPLE)
    target_link_libraries(anabench PRIVATE m)
endif()
add_test(NAME anabench_quick COMMAND anabench --quick)
add_test(NAME anacheck_synth
    COMMAND "${CMAKE_COMMAND}" -DGEN=$<TARGET_FILE:test_pin_anacap> -DCHECK=$<TARGET_FILE:anacheck>
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/anacheck-data -P "${CMAKE_CURRENT_SOURCE_DIR}/check_anacheck.cmake")
set_tests_properties(anacheck_synth PROPERTIES TIMEOUT 120)
