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

# Hardware-free engine modules: no libusb, no FFmpeg, pure C11 + libc (+ a
# few platform APIs, guarded by #ifdef, for settings paths / atomic save).
# The top-level CMakeLists.txt add_subdirectory()s this file and calls
# enable_testing() itself; this file only adds the tests via add_test().

add_library(pinnacle_engine_pure STATIC
    dv_subcode.c
    dv_audio.c
    dv_slow.c
    pin_slowtry.c
    pin_sndalign.c
    hdv_aux.c
    dv_error.c
    hdv_error.c
    pin_estimate.c
    pin_freeprobe.c
    pin_handover.c
    pin_devwait.c
    pin_av_level.c
    pin_format_opts.c
    pin_stop.c
    pin_vidfmt.c
    pin_scene.c
    pin_split.c
    pin_holdback.c
    pin_fmtwatch.c
    pin_naming.c
    pin_settings.c
    pin_script.c
    pin_deck_modes.c
    pin_script_eval.c
    pin_audio_resample.c
    pin_usb_topology.c
    pin_pace.c
    pin_monbuf.c
    pin_retry.c
    pin_retry_fifo.c
    pin_retry_section.c
    pin_retry_merge.c
    pin_retry_sound.c
    pin_retry_slow.c
    pin_retry_travel.c
    pin_retry_log.c
    pin_tapemap.c
    pin_retryplan.c
    pin_flightrec.c
    pin_deckmodel.c
    pin_ui_text.c
    pin_controls.c
    pin_drop_log.c
    pin_signal_gap.c
    pin_keepup.c
    pin_devbuf.c
    pin_usbtest.c
    pin_usbtest_opts.c
    pin_playdir.c
    pin_tapeend.c
    pin_tapesys.c
    pin_locate.c
    pin_update.c
    pin_exe_dir.c
    pin_fpkt.c
    pin_acap.c
    pin_acapline.c
    pin_ajoin.c
    pin_acapdiag.c
    pin_rawsamples.c
    pin_dvrec.c
    pin_dvsynth.c
    pin_pci.c
)

target_include_directories(pinnacle_engine_pure PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(pinnacle_engine_pure PUBLIC c_std_11)
find_package(Threads REQUIRED)
# pinnacle_fs: file access on UTF-8 paths (src/core/pin_fs.h), defined by the top-level file
target_link_libraries(pinnacle_engine_pure PUBLIC pinnacle_fs Threads::Threads)

if(WIN32)
    target_link_libraries(pinnacle_engine_pure PUBLIC shell32 ole32)
elseif(UNIX AND NOT APPLE)
    target_link_libraries(pinnacle_engine_pure PUBLIC m)
endif()

if(PIN_BUILD_TESTS)
    set(PINNACLE_ENGINE_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/engine)

    function(pinnacle_engine_test name)
        add_executable(${name} ${PINNACLE_ENGINE_TEST_DIR}/${name}.c)
        target_link_libraries(${name} PRIVATE pinnacle_engine_pure)
        if(UNIX AND NOT APPLE)
            target_link_libraries(${name} PRIVATE m)
        endif()
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    pinnacle_engine_test(test_dv_subcode)
    pinnacle_engine_test(test_hdv_aux)
    pinnacle_engine_test(test_pin_scene)
    pinnacle_engine_test(test_pin_holdback)
    pinnacle_engine_test(test_pin_fmtwatch)
    pinnacle_engine_test(test_pin_tapesys)
    pinnacle_engine_test(test_pin_naming)
    pinnacle_engine_test(test_pin_fs)
    pinnacle_engine_test(test_pin_settings)
    pinnacle_engine_test(test_pin_script)
    pinnacle_engine_test(test_pin_script_eval)
    pinnacle_engine_test(test_pin_audio_resample)
    pinnacle_engine_test(test_dv_error)
    pinnacle_engine_test(test_dv_slow)
    pinnacle_engine_test(test_pin_slowtry)
    pinnacle_engine_test(test_pin_sndalign)
    pinnacle_engine_test(test_hdv_error)
    pinnacle_engine_test(test_pin_estimate)
    pinnacle_engine_test(test_pin_freeprobe)
    pinnacle_engine_test(test_pin_handover)
    pinnacle_engine_test(test_pin_devwait)
    pinnacle_engine_test(test_pin_av_level)
    pinnacle_engine_test(test_pin_format_opts)
    pinnacle_engine_test(test_pin_stop)
    pinnacle_engine_test(test_pin_vidfmt)
    pinnacle_engine_test(test_pin_usb_topology)
    pinnacle_engine_test(test_pin_pace)
    pinnacle_engine_test(test_pin_monbuf)
    pinnacle_engine_test(test_pin_u32_unwrap)
    pinnacle_engine_test(test_pin_controls)
    pinnacle_engine_test(test_pin_drop_log)
    pinnacle_engine_test(test_pin_signal_gap)
    pinnacle_engine_test(test_pin_keepup)
    pinnacle_engine_test(test_pin_devbuf)
    pinnacle_engine_test(test_pin_usbtest)
    pinnacle_engine_test(test_pin_usbtest_opts)
    pinnacle_engine_test(test_pin_playdir)
    pinnacle_engine_test(test_pin_tapeend)
    pinnacle_engine_test(test_pin_locate)
    pinnacle_engine_test(test_pin_update)
    # in parts, to run side by side; without arguments each runs all of it
    foreach(_t test_pin_retry test_pin_retry_decks)
        add_executable(${_t} ${PINNACLE_ENGINE_TEST_DIR}/${_t}.c)
        target_link_libraries(${_t} PRIVATE pinnacle_engine_pure)
        if(UNIX AND NOT APPLE)
            target_link_libraries(${_t} PRIVATE m)
        endif()
    endforeach()
    foreach(_i RANGE 0 8)
        add_test(NAME test_pin_retry_${_i} COMMAND test_pin_retry shard ${_i} 9)
    endforeach()
    foreach(_i RANGE 0 15)
        add_test(NAME test_pin_retry_decks_${_i} COMMAND test_pin_retry_decks shard ${_i} 16)
    endforeach()
    pinnacle_engine_test(test_pin_tapemap)
    pinnacle_engine_test(test_pin_retryplan)
    pinnacle_engine_test(test_pin_flightrec)
    pinnacle_engine_test(test_pin_deckmodel)
    pinnacle_engine_test(test_pin_fpkt)
    pinnacle_engine_test(test_pin_acap)
    pinnacle_engine_test(test_pin_acapline)
    pinnacle_engine_test(test_pin_ajoin)
    # not a ctest: the HDL benches' packet-file checker (fpga/sim/run_acap.sh)
    add_executable(acap_packets ${PINNACLE_ENGINE_TEST_DIR}/acap_packets.c)
    target_link_libraries(acap_packets PRIVATE pinnacle_engine_pure)
    # not a ctest: the usbtest bench's checker (fpga/sim/run_usbtest.sh)
    add_executable(usbtest_packets ${PINNACLE_ENGINE_TEST_DIR}/usbtest_packets.c)
    target_link_libraries(usbtest_packets PRIVATE pinnacle_engine_pure)
    pinnacle_engine_test(test_pin_acapdiag)
    pinnacle_engine_test(test_pin_rawsamples)
    pinnacle_engine_test(test_pin_dvrec)
    pinnacle_engine_test(test_pin_dvsynth)
    # the dv image USB dumps make_dvusb writes for the replay tests (pin_test_data) decode back to
    # their sources byte for byte
    foreach(_pair "pal;dv-pal-32k.dv" "ntsc;dv-ntsc.dv" "dv-hdv-dv;dv-pal-32k.dv;hdv.ts;dv-ntsc.dv")
        list(GET _pair 0 _name)
        list(REMOVE_AT _pair 0)
        list(TRANSFORM _pair PREPEND "${PIN_TEST_DATA}/")
        add_test(NAME dvusb_roundtrip_${_name}
                 COMMAND test_pin_dvsynth "${PIN_TEST_DATA}/dvusb-${_name}.bin" ${_pair})
        set_tests_properties(dvusb_roundtrip_${_name} PROPERTIES FIXTURES_REQUIRED pin_test_data)
    endforeach()
    pinnacle_engine_test(test_pin_pci)
    # test_dv_error also checks a camera's recording in tests/data when there
    target_compile_definitions(test_dv_error PRIVATE
        TEST_SOURCE_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/data")
endif()

# pinnacle_engine itself (pin_session/pin_deck/pin_preview) is defined in the
# top-level CMakeLists.txt, not here: it needs pinnacle_sinks, and
# tests/sinks needs pinnacle_engine_pure (defined above) to already exist,
# so neither add_subdirectory() order (src/engine first or src/sinks first)
# lets both live in the same file without one seeing the other too early.

# aplay (analog playout image) host record writer
target_sources(pinnacle_engine_pure PRIVATE pin_aplay.c pin_aplay_vcode.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_aplay)
    pinnacle_engine_test(test_pin_aplay_vcode)
endif()

# acap lossless line codec, reference model + host decoder (docs/reference/codec.md)
target_sources(pinnacle_engine_pure PRIVATE pin_codec.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_codec)
endif()

# acap / araw capture outputs (MarvinFpgaTool fw-acap-capture): .u8 / .wav writers, tally, registers
target_sources(pinnacle_engine_pure PRIVATE pin_acapout.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_acapout)
endif()

# fw-dv-capture's pure parts (MarvinFpgaTool): IR channel, capture summary, raw IR decoder + dump file
target_sources(pinnacle_engine_pure PRIVATE pin_dvcap.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_dvcap)
endif()

# The session's DV / HDV units from the dv image's records (replaces the vendor stream's reassembler)
target_sources(pinnacle_engine_pure PRIVATE pin_dvunits.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_dvunits)
    pinnacle_engine_test(test_pin_mode)
    target_link_libraries(test_pin_mode PRIVATE pinnacle_core)
    # the USB thread -> worker ring (src/core/pin_usbring.c): overflow counted, the producer never waits
    pinnacle_engine_test(test_pin_usbring)
    target_link_libraries(test_pin_usbring PRIVATE pinnacle_core)
    # the same test as an Android build answers it: pinnacle_mode.c compiled with PIN_FORCE_PHONE (its
    # object wins over the library's copy, which is then not pulled in)
    add_executable(test_pin_mode_phone ${PINNACLE_ENGINE_TEST_DIR}/test_pin_mode.c ${CMAKE_CURRENT_SOURCE_DIR}/../core/pinnacle_mode.c)
    target_compile_definitions(test_pin_mode_phone PRIVATE PIN_FORCE_PHONE=1)
    target_include_directories(test_pin_mode_phone PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_link_libraries(test_pin_mode_phone PRIVATE pinnacle_engine_pure pinnacle_core)
    add_test(NAME test_pin_mode_phone COMMAND test_pin_mode_phone)
    # the open's GUID rules: power cycle only on a mismatch, replug on the Deluxe, no Deluxe fallback
    pinnacle_engine_test(test_pin_bringup_guid)
    target_include_directories(test_pin_bringup_guid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_link_libraries(test_pin_bringup_guid PRIVATE pinnacle_core)
    # the running image's identity: what runs vs what a mode / command needs, the reload decision
    pinnacle_engine_test(test_pin_image_ident)
    target_include_directories(test_pin_image_ident PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_link_libraries(test_pin_image_ident PRIVATE pinnacle_core)
endif()

# analog engine (docs/reference/analog-engine.md): capture assembly for acap / araw (frame slots from
# the audio count) and the aplay playout feed (timeline, per-line audio, the A/V sync checker)
target_sources(pinnacle_engine_pure PRIVATE pin_anacap.c pin_afit.c pin_anaplay.c pin_rawdec.c pin_colstd.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_colstd)
    target_include_directories(test_pin_colstd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    pinnacle_engine_test(test_pin_anacap)
    pinnacle_engine_test(test_pin_anaplay)
    pinnacle_engine_test(test_pin_rawdec)
    # pin_anacap_swdec.h (header only) is compiled against marvindecode.h with a fake decoder
    target_include_directories(test_pin_anacap PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../decode/ycdecode/include)
endif()

# dvout (DV/HDV playout image) host side: OUT record writer, CIP helpers, status decoder, drain parser,
# C model of the FPGA IT engine (docs/reference/fpga-dv.md#the-dvout-image)
target_sources(pinnacle_engine_pure PRIVATE pin_itrec.c)
if(PIN_BUILD_TESTS)
    pinnacle_engine_test(test_pin_itrec)
endif()
