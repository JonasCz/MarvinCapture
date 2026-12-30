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
# synthetic DV and HDV files from the ffmpeg command-line tool, and dv image USB dumps
# (src/engine/marvin_dvsynth.h) that make_dvusb wraps around them. The fixture-setup test marvin_test_data writes
# them into <build>/tests/data (make_fixtures.cmake, tests/data/README.md); every test that
# reads them has FIXTURES_REQUIRED marvin_test_data and gets their paths from MARVIN_TEST_DATA.
# Without ffmpeg those tests print SKIP and pass, except when the environment variable CI
# is set: then they fail. -DMARVIN_TEST_FFMPEG=OFF configures as if there were no ffmpeg.
add_executable(make_dvusb make_dvusb.c)
target_link_libraries(make_dvusb PRIVATE marvin_engine_pure)

find_program(MARVIN_TEST_FFMPEG ffmpeg DOC "ffmpeg command-line tool that makes the test fixtures")
if(MARVIN_TEST_FFMPEG)
    message(STATUS "Test fixtures: made with ${MARVIN_TEST_FFMPEG}")
    set(_marvin_test_ffmpeg "${MARVIN_TEST_FFMPEG}")
else()
    message(WARNING "ffmpeg (the command-line tool) not found: the tests that need generated "
                    "DV/HDV fixtures will skip, or fail when the environment variable CI is set. "
                    "Install ffmpeg (docs/building.md) and configure again.")
    set(_marvin_test_ffmpeg "")
endif()
set(MARVIN_TEST_DATA "${CMAKE_BINARY_DIR}/tests/data")
set(MARVIN_TEST_DATA "${MARVIN_TEST_DATA}" PARENT_SCOPE)
add_test(NAME marvin_test_data
    COMMAND "${CMAKE_COMMAND}" "-DFFMPEG=${_marvin_test_ffmpeg}" "-DMAKE_DVUSB=$<TARGET_FILE:make_dvusb>"
            "-DOUT=${MARVIN_TEST_DATA}" -P "${CMAKE_CURRENT_SOURCE_DIR}/make_fixtures.cmake")
set_tests_properties(marvin_test_data PROPERTIES FIXTURES_SETUP marvin_test_data TIMEOUT 120)

# The SAA7113 register values the analog options give (marvin_hw_saa7113_reg).
add_executable(test_saa7113_regs test_saa7113_regs.c)
target_link_libraries(test_saa7113_regs PRIVATE marvin_hw_core)
add_test(NAME test_saa7113_regs COMMAND test_saa7113_regs)

# marvin_hw_lock: hardware-free (see tests/test_lock.c), but it does spawn a
# real child process (fork on POSIX, CreateProcess on Windows) to exercise
# cross-process BUSY detection and crash cleanup, so give it more headroom
# than a default ctest timeout before calling it hung.
add_executable(test_lock test_lock.c)
target_link_libraries(test_lock PRIVATE marvin_hw_core)
add_test(NAME marvin_hw_lock COMMAND test_lock)
set_tests_properties(marvin_hw_lock PROPERTIES TIMEOUT 60)

# marvin_cond.h: the monotonic timed wait never times out early; 0 / negative is immediate.
add_executable(test_marvin_cond test_marvin_cond.c)
target_link_libraries(test_marvin_cond PRIVATE marvin_hw_core)
add_test(NAME marvin_cond COMMAND test_marvin_cond)
set_tests_properties(marvin_cond PROPERTIES TIMEOUT 60)

# marvin_foldlog: repeated log lines as one.
add_executable(test_foldlog test_foldlog.c)
target_link_libraries(test_foldlog PRIVATE marvin_hw_core)
add_test(NAME marvin_foldlog COMMAND test_foldlog)

# marvin_hw_fx2ram: FX2 RAM loader over 0xA0 (C2 / Intel HEX parsing on the real EEPROM dumps,
# the CPUCS rules, a fake FX2 for the hold / write / read / release sequence).
add_executable(test_fx2ram test_fx2ram.c)
target_link_libraries(test_fx2ram PRIVATE marvin_devtools)
target_compile_definitions(test_fx2ram PRIVATE FX2RAM_EEPROM_DIR="${CMAKE_SOURCE_DIR}/docs/datasheets/fx2-eeprom")
add_test(NAME marvin_hw_fx2ram COMMAND test_fx2ram)
set_tests_properties(marvin_hw_fx2ram PROPERTIES SKIP_RETURN_CODE 77)   # no docs/datasheets (git-ignored)

# The boot-EEPROM dump (MarvinFpgaTool ee-dump, marvin_hw_bootee.[ch]): op-80 rules, the cfg guard
# around both EEPROMs, a dump against a fake vendor firmware backed by ee700.bin / ee500.bin, the check.
add_executable(test_bootee test_bootee.c)
target_link_libraries(test_bootee PRIVATE marvin_devtools)
target_compile_definitions(test_bootee PRIVATE FX2RAM_EEPROM_DIR="${CMAKE_SOURCE_DIR}/docs/datasheets/fx2-eeprom")
add_test(NAME marvin_hw_bootee COMMAND test_bootee)
set_tests_properties(marvin_hw_bootee PROPERTIES SKIP_RETURN_CODE 77)   # no docs/datasheets (git-ignored)

# The host 1394 stack's transport (docs/reference/host-1394.md): the tunnel transport brings an OHCI link up and runs transactions against a
# model of the dv image's PCI layer + FW3226 (link-up, self-IDs, config ROM read, bus reset
# mid-transaction, AR wrap, lost events, the I2C entry protocol), the dvout image (identity, I2C event
# drain, IT context control; docs/reference/fpga-dv.md#the-dvout-image), and marvin_hw_1394 / marvin_hw_cfg
# reply matching.
add_executable(test_p1394_tunnel test_p1394_tunnel.c p1394_ohci_model.c)
target_link_libraries(test_p1394_tunnel PRIVATE marvin_hw_core)
add_test(NAME marvin_hw_1394_tunnel COMMAND test_p1394_tunnel)

# marvin_hw_fx2fw: the host side of our own FX2 firmware (docs/reference/fx2-firmware.md): EP1
# client against a fake device that answers as the firmware does, its refuse decisions taken by the
# firmware's own fx2fw/src/policy.c, built once per board; the host policy mirror against board.h;
# the takeover against a fake FX2 with the real ee700.bin / ee500.bin descriptors (and the embedded
# images); the 1394 tunnel's I2C binding.
foreach(_fx2fw_board 0 1)
    add_executable(test_fx2fw_client_b${_fx2fw_board} test_fx2fw_client.c ${CMAKE_SOURCE_DIR}/fx2fw/src/policy.c)
    target_link_libraries(test_fx2fw_client_b${_fx2fw_board} PRIVATE marvin_devtools)
    target_include_directories(test_fx2fw_client_b${_fx2fw_board} PRIVATE ${CMAKE_SOURCE_DIR}/fx2fw/src)
    target_compile_definitions(test_fx2fw_client_b${_fx2fw_board} PRIVATE BOARD=${_fx2fw_board}
        FX2RAM_EEPROM_DIR="${CMAKE_SOURCE_DIR}/docs/datasheets/fx2-eeprom")
    add_test(NAME marvin_hw_fx2fw_client_b${_fx2fw_board} COMMAND test_fx2fw_client_b${_fx2fw_board})
    set_tests_properties(marvin_hw_fx2fw_client_b${_fx2fw_board} PROPERTIES SKIP_RETURN_CODE 77)   # no docs/datasheets (git-ignored)
endforeach()

# marvin_hw_reselect_alt: the FIFO reset of a stream restart reaches the unit on hosts that drop a
# SET_INTERFACE for the current alt (WinUSB) too, against a fake libusb.
add_executable(test_alt_reselect test_alt_reselect.c)
target_link_libraries(test_alt_reselect PRIVATE marvin_hw_core)
add_test(NAME alt_reselect COMMAND test_alt_reselect)

# The priority of the thread that serves the 1394 bus (marvin_thread_serve_begin / _end).
add_executable(test_thread_serve test_thread_serve.c)
target_link_libraries(test_thread_serve PRIVATE marvin_hw_core)
add_test(NAME thread_serve COMMAND test_thread_serve)

# EP 0x81 shared by the read loop (audio packets) and the EP1 commands: marvin_hw_fpkt.c, marvin_hw_ep1.c and
# marvin_hw_fx2fw.c against a unit behind a fake libusb (its functions defined in the test).
add_executable(test_fpkt_ep1 test_fpkt_ep1.c)
target_link_libraries(test_fpkt_ep1 PRIVATE marvin_hw_core marvin_engine_pure)
add_test(NAME fpkt_ep1_sharing COMMAND test_fpkt_ep1)
set_tests_properties(fpkt_ep1_sharing PROPERTIES TIMEOUT 60)

# The committed own-FX2-firmware images (src/core/fx2fw_images) are what fx2fw/ builds now (sdcc 4.6;
# skipped without it). scripts/fx2fw-embed.sh regenerates them.
if(NOT WIN32)
    add_test(NAME fx2fw_images_current COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/fx2fw-embed.sh --check)
    set_tests_properties(fx2fw_images_current PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()

# Image identity (src/core/marvin_images.h; owner, 2026-12-18: no revisions, the core holds the hash of
# every image it ships and refuses others): SHA-256, the check and its messages, the built-in
# manifest against the embedded FX2 images and the .rbf files when built here; the generator
# (scripts/images-manifest.py) round trip on a scratch tree; and the committed manifest against the
# images present (the shipped .rbf files are tracked; skipped only when none is there).
add_executable(test_marvin_images test_marvin_images.c)
target_link_libraries(test_marvin_images PRIVATE marvin_hw_core)
target_compile_definitions(test_marvin_images PRIVATE MARVIN_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME marvin_images COMMAND test_marvin_images)
# the shipped images (scripts/app-images.sh) are in the tree with their .lint, match the manifest,
# and the two lists match the core's mode table (cmake/app_images.cmake)
add_test(NAME app_images_shipped
    COMMAND ${CMAKE_COMMAND} -DMARVIN_SOURCE_DIR=${CMAKE_SOURCE_DIR} -DMARVIN_IMAGES_CHECK_SOURCE=ON
            -P ${CMAKE_SOURCE_DIR}/cmake/app_images.cmake)
find_program(MARVIN_TEST_PYTHON3 python3)
if(MARVIN_TEST_PYTHON3)
    add_test(NAME images_manifest_generator
        COMMAND ${MARVIN_TEST_PYTHON3} -I ${CMAKE_SOURCE_DIR}/tests/test_images_manifest.py
                ${CMAKE_SOURCE_DIR}/scripts/images-manifest.py)
    add_test(NAME images_manifest_current
        COMMAND ${MARVIN_TEST_PYTHON3} -I ${CMAKE_SOURCE_DIR}/scripts/images-manifest.py --check)
    set_tests_properties(images_manifest_current PROPERTIES SKIP_RETURN_CODE 77)
    # every top-level port of each FPGA design is assigned in its .qsf to its board pin, inside the
    # design's allow set, unused pins reserved as tri-stated inputs (scripts/re/check_pins.py)
    add_test(NAME fpga_pin_assignments
        COMMAND ${MARVIN_TEST_PYTHON3} -I ${CMAKE_SOURCE_DIR}/scripts/re/check_pins.py --root ${CMAKE_SOURCE_DIR})
endif()

# Analog engine tools (decode/analog, docs/reference/analog-engine.md): anacheck (the VCR comparison /
# LONG-line analysis of fw-acap-capture --raw dumps) and anabench (the host's analog capture path at
# the real rate; the phone benchmark). anacheck_synth runs anacheck on synthetic dumps with known
# faults that test_marvin_anacap --write-dump makes (check_anacheck.cmake).
add_executable(anacheck ${CMAKE_SOURCE_DIR}/decode/analog/anacheck.c ${CMAKE_SOURCE_DIR}/src/core/avi_writer.c)
target_include_directories(anacheck PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(anacheck PRIVATE marvin_engine_pure)
add_executable(anabench ${CMAKE_SOURCE_DIR}/decode/analog/anabench.c)
target_include_directories(anabench PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine)
target_link_libraries(anabench PRIVATE marvin_engine_pure)
if(UNIX AND NOT APPLE)
    target_link_libraries(anabench PRIVATE m)
endif()
# u8dump: a rawcap .u8 capture as an araw --raw dump, for the app's replay with the real decoder
add_executable(u8dump ${CMAKE_SOURCE_DIR}/decode/analog/u8dump.c)
target_include_directories(u8dump PRIVATE ${CMAKE_SOURCE_DIR}/tests/engine)
target_link_libraries(u8dump PRIVATE marvin_engine_pure)
add_test(NAME anacheck_synth
    COMMAND "${CMAKE_COMMAND}" -DGEN=$<TARGET_FILE:test_marvin_anacap> -DCHECK=$<TARGET_FILE:anacheck>
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/anacheck-data -P "${CMAKE_CURRENT_SOURCE_DIR}/check_anacheck.cmake")
set_tests_properties(anacheck_synth PROPERTIES TIMEOUT 120)
