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

# The hardware-free playout modules: the AV/C target and virtual deck, the IEC 61883 packetizer,
# the CSR/config ROM, the tape, the script and the format switch policy (docs/reference/playout.md), the
# tunnel link's target side (pout_tun_link) and the two-thread runner (pout_runner: the session on a
# producer thread, the link served on the other). MarvinFpgaTool fw-dv-out (phase 3, dvout image)
# builds on these modules.
#
#   marvin_playout_pure  every pout_*.c: no libusb, unit-tested
#   tests/playout/test_*.c one ctest test each

file(GLOB _pout_pure CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/pout_*.c)
if(NOT _pout_pure)
    return()
endif()

add_library(marvin_playout_pure STATIC ${_pout_pure})
target_include_directories(marvin_playout_pure PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# marvin_hw_core for marvin_log, the config ROM builder (marvin_hw_1394) and the DV/HDV parsers of
# pout_tape; none of these files call libusb.
# Threads: pout_runner.
target_link_libraries(marvin_playout_pure PUBLIC marvin_engine_pure marvin_hw_core Threads::Threads)
target_compile_features(marvin_playout_pure PUBLIC c_std_11)
if(WIN32)
    # pout_runner: timeBeginPeriod (a 1 ms pump gap needs a 1 ms timer)
    target_link_libraries(marvin_playout_pure PUBLIC winmm)
endif()

if(MARVIN_BUILD_TESTS)
    file(GLOB _pout_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/playout/test_*.c)
    foreach(_src IN LISTS _pout_tests)
        get_filename_component(_name ${_src} NAME_WE)
        add_executable(${_name} ${_src})
        target_link_libraries(${_name} PRIVATE marvin_playout_pure marvin_hw_core marvin_engine_pure)
        if(UNIX AND NOT APPLE)
            target_link_libraries(${_name} PRIVATE m)
        endif()
        # Generated DV/HDV fixtures (tests/data/README.md): the test finds them in
        # MARVIN_TEST_DATA and skips (exit 77) when they are missing.
        add_test(NAME ${_name} COMMAND ${_name})
        set_tests_properties(${_name} PROPERTIES
            ENVIRONMENT "MARVIN_TEST_DATA=${MARVIN_TEST_DATA}"
            FIXTURES_REQUIRED marvin_test_data
            SKIP_RETURN_CODE 77)
    endforeach()
endif()
