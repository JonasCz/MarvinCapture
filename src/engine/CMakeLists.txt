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

add_library(marvin_engine_pure STATIC
    dv_subcode.c
    dv_audio.c
    dv_slow.c
    marvin_slowtry.c
    marvin_sndalign.c
    hdv_aux.c
    dv_error.c
    hdv_error.c
    marvin_mute.c
    marvin_estimate.c
    marvin_freeprobe.c
    marvin_handover.c
    marvin_devwait.c
    marvin_av_level.c
    marvin_format_opts.c
    marvin_stop.c
    marvin_vidfmt.c
    marvin_scene.c
    marvin_split.c
    marvin_holdback.c
    marvin_fmtwatch.c
    marvin_naming.c
    marvin_settings.c
    marvin_script.c
    marvin_deck_modes.c
    marvin_script_eval.c
    marvin_audio_resample.c
    marvin_usb_topology.c
    marvin_pace.c
    marvin_monbuf.c
    marvin_retry.c
    marvin_retry_fifo.c
    marvin_spool.c
    marvin_retry_section.c
    marvin_retry_merge.c
    marvin_retry_sound.c
    marvin_retry_slow.c
    marvin_retry_travel.c
    marvin_retry_log.c
    marvin_tapemap.c
    marvin_retryplan.c
    marvin_flightrec.c
    marvin_deckmodel.c
    marvin_rewlearn.c
    marvin_camstore.c
    marvin_ui_text.c
    marvin_controls.c
    marvin_drop_log.c
    marvin_signal_gap.c
    marvin_keepup.c
    marvin_devbuf.c
    marvin_usbtest.c
    marvin_usbtest_opts.c
    marvin_playdir.c
    marvin_tapeend.c
    marvin_tapesys.c
    marvin_tapespeed.c
    marvin_locate.c
    marvin_update.c
    marvin_exe_dir.c
    marvin_fpkt.c
    marvin_acap.c
    marvin_acapline.c
    marvin_ajoin.c
    marvin_acapdiag.c
    marvin_rawsamples.c
    marvin_dvrec.c
    marvin_dvsynth.c
    marvin_pci.c
)

target_include_directories(marvin_engine_pure PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(marvin_engine_pure PUBLIC c_std_11)
find_package(Threads REQUIRED)
# marvin_fs: file access on UTF-8 paths (src/core/marvin_fs.h), defined by the top-level file
target_link_libraries(marvin_engine_pure PUBLIC marvin_fs Threads::Threads)

if(WIN32)
    target_link_libraries(marvin_engine_pure PUBLIC shell32 ole32)
elseif(UNIX AND NOT APPLE)
    target_link_libraries(marvin_engine_pure PUBLIC m)
endif()

if(MARVIN_BUILD_TESTS)
    set(MARVIN_HW_ENGINE_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/engine)

    function(marvin_engine_test name)
        add_executable(${name} ${MARVIN_HW_ENGINE_TEST_DIR}/${name}.c)
        target_link_libraries(${name} PRIVATE marvin_engine_pure)
        if(UNIX AND NOT APPLE)
            target_link_libraries(${name} PRIVATE m)
        endif()
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    marvin_engine_test(test_dv_subcode)
    marvin_engine_test(test_hdv_aux)
    marvin_engine_test(test_marvin_scene)
    marvin_engine_test(test_marvin_holdback)
    marvin_engine_test(test_marvin_spool)
    marvin_engine_test(test_marvin_fmtwatch)
    marvin_engine_test(test_marvin_tapesys)
    marvin_engine_test(test_marvin_tapespeed)
    marvin_engine_test(test_marvin_naming)
    marvin_engine_test(test_marvin_fs)
    marvin_engine_test(test_marvin_settings)
    marvin_engine_test(test_marvin_script)
    marvin_engine_test(test_marvin_script_eval)
    marvin_engine_test(test_marvin_audio_resample)
    marvin_engine_test(test_dv_error)
    marvin_engine_test(test_dv_slow)
    marvin_engine_test(test_marvin_slowtry)
    marvin_engine_test(test_marvin_sndalign)
    marvin_engine_test(test_hdv_error)
    marvin_engine_test(test_marvin_mute)
    marvin_engine_test(test_marvin_estimate)
    marvin_engine_test(test_marvin_freeprobe)
    marvin_engine_test(test_marvin_handover)
    marvin_engine_test(test_marvin_devwait)
    marvin_engine_test(test_marvin_av_level)
    marvin_engine_test(test_marvin_format_opts)
    marvin_engine_test(test_marvin_stop)
    marvin_engine_test(test_marvin_vidfmt)
    marvin_engine_test(test_marvin_usb_topology)
    marvin_engine_test(test_marvin_pace)
    marvin_engine_test(test_marvin_monbuf)
    marvin_engine_test(test_marvin_u32_unwrap)
    marvin_engine_test(test_marvin_controls)
    marvin_engine_test(test_marvin_drop_log)
    marvin_engine_test(test_marvin_signal_gap)
    marvin_engine_test(test_marvin_keepup)
    marvin_engine_test(test_marvin_devbuf)
    marvin_engine_test(test_marvin_usbtest)
    marvin_engine_test(test_marvin_usbtest_opts)
    marvin_engine_test(test_marvin_playdir)
    marvin_engine_test(test_marvin_tapeend)
    marvin_engine_test(test_marvin_locate)
    marvin_engine_test(test_marvin_update)
    # in parts, to run side by side; without arguments each runs all of it
    foreach(_t test_marvin_retry test_marvin_retry_decks)
        add_executable(${_t} ${MARVIN_HW_ENGINE_TEST_DIR}/${_t}.c)
        target_link_libraries(${_t} PRIVATE marvin_engine_pure)
        if(UNIX AND NOT APPLE)
            target_link_libraries(${_t} PRIVATE m)
        endif()
    endforeach()
    foreach(_i RANGE 0 8)
        add_test(NAME test_marvin_retry_${_i} COMMAND test_marvin_retry shard ${_i} 9)
    endforeach()
    foreach(_i RANGE 0 15)
        add_test(NAME test_marvin_retry_decks_${_i} COMMAND test_marvin_retry_decks shard ${_i} 16)
    endforeach()
    # the simulated cassette itself
    add_test(NAME test_marvin_retry_physics COMMAND test_marvin_retry_decks physics)
    marvin_engine_test(test_marvin_tapemap)
    marvin_engine_test(test_marvin_retryplan)
    marvin_engine_test(test_marvin_flightrec)
    marvin_engine_test(test_marvin_deckmodel)
    marvin_engine_test(test_marvin_rewlearn)
    marvin_engine_test(test_marvin_camstore)
    marvin_engine_test(test_marvin_fpkt)
    marvin_engine_test(test_marvin_acap)
    marvin_engine_test(test_marvin_acapline)
    marvin_engine_test(test_marvin_ajoin)
    # not a ctest: the HDL benches' packet-file checker (fpga/sim/run_acap.sh)
    add_executable(acap_packets ${MARVIN_HW_ENGINE_TEST_DIR}/acap_packets.c)
    target_link_libraries(acap_packets PRIVATE marvin_engine_pure)
    # not a ctest: the usbtest bench's checker (fpga/sim/run_usbtest.sh)
    add_executable(usbtest_packets ${MARVIN_HW_ENGINE_TEST_DIR}/usbtest_packets.c)
    target_link_libraries(usbtest_packets PRIVATE marvin_engine_pure)
    marvin_engine_test(test_marvin_acapdiag)
    marvin_engine_test(test_marvin_rawsamples)
    marvin_engine_test(test_marvin_dvrec)
    marvin_engine_test(test_marvin_dvsynth)
    # the dv image USB dumps make_dvusb writes for the replay tests (marvin_test_data) decode back to
    # their sources byte for byte
    foreach(_pair "pal;dv-pal-32k.dv" "ntsc;dv-ntsc.dv" "dv-hdv-dv;dv-pal-32k.dv;hdv.ts;dv-ntsc.dv")
        list(GET _pair 0 _name)
        list(REMOVE_AT _pair 0)
        list(TRANSFORM _pair PREPEND "${MARVIN_TEST_DATA}/")
        add_test(NAME dvusb_roundtrip_${_name}
                 COMMAND test_marvin_dvsynth "${MARVIN_TEST_DATA}/dvusb-${_name}.bin" ${_pair})
        set_tests_properties(dvusb_roundtrip_${_name} PROPERTIES FIXTURES_REQUIRED marvin_test_data)
    endforeach()
    marvin_engine_test(test_marvin_pci)
    # test_dv_error also checks a camera's recording in tests/data when there
    target_compile_definitions(test_dv_error PRIVATE
        TEST_SOURCE_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../tests/data")
endif()

# marvin_engine itself (marvin_session/marvin_deck/marvin_preview) is defined in the
# top-level CMakeLists.txt, not here: it needs marvin_sinks, and
# tests/sinks needs marvin_engine_pure (defined above) to already exist,
# so neither add_subdirectory() order (src/engine first or src/sinks first)
# lets both live in the same file without one seeing the other too early.

# aplay (analog playout image) host record writer
target_sources(marvin_engine_pure PRIVATE marvin_aplay.c marvin_aplay_vcode.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_aplay)
    marvin_engine_test(test_marvin_aplay_vcode)
endif()

# acap lossless line codec, reference model + host decoder (docs/reference/codec.md)
target_sources(marvin_engine_pure PRIVATE marvin_codec.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_codec)
endif()

# acap / araw capture outputs (MarvinFpgaTool fw-acap-capture): .u8 / .wav writers, tally, registers
target_sources(marvin_engine_pure PRIVATE marvin_acapout.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_acapout)
endif()

# fw-dv-capture's pure parts (MarvinFpgaTool): IR channel, capture summary, raw IR decoder + dump file
target_sources(marvin_engine_pure PRIVATE marvin_dvcap.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_dvcap)
endif()

# The session's DV / HDV units from the dv image's records (replaces the vendor stream's reassembler)
target_sources(marvin_engine_pure PRIVATE marvin_dvunits.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_dvunits)
    marvin_engine_test(test_marvin_mode)
    target_link_libraries(test_marvin_mode PRIVATE marvin_hw_core)
    # the USB thread -> worker ring (src/core/marvin_usbring.c): overflow counted, the producer never waits
    marvin_engine_test(test_marvin_usbring)
    target_link_libraries(test_marvin_usbring PRIVATE marvin_hw_core)
    # the same test as an Android build answers it: marvin_hw_mode.c compiled with MARVIN_FORCE_PHONE (its
    # object wins over the library's copy, which is then not pulled in)
    add_executable(test_marvin_mode_phone ${MARVIN_HW_ENGINE_TEST_DIR}/test_marvin_mode.c ${CMAKE_CURRENT_SOURCE_DIR}/../core/marvin_hw_mode.c)
    target_compile_definitions(test_marvin_mode_phone PRIVATE MARVIN_FORCE_PHONE=1)
    target_include_directories(test_marvin_mode_phone PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_link_libraries(test_marvin_mode_phone PRIVATE marvin_engine_pure marvin_hw_core)
    add_test(NAME test_marvin_mode_phone COMMAND test_marvin_mode_phone)
    # the open's GUID rules: power cycle only on a mismatch, replug on the Deluxe, no Deluxe fallback
    marvin_engine_test(test_marvin_bringup_guid)
    target_include_directories(test_marvin_bringup_guid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_link_libraries(test_marvin_bringup_guid PRIVATE marvin_hw_core)
    # the running image's identity: what runs vs what a mode / command needs, the reload decision
    marvin_engine_test(test_marvin_image_ident)
    target_include_directories(test_marvin_image_ident PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    target_link_libraries(test_marvin_image_ident PRIVATE marvin_hw_core)
endif()

# analog engine (docs/reference/analog-engine.md): capture assembly for acap / araw (frame slots from
# the audio count) and the aplay playout feed (timeline, per-line audio, the A/V sync checker)
target_sources(marvin_engine_pure PRIVATE marvin_anacap.c marvin_afit.c marvin_anaplay.c marvin_rawdec.c marvin_colstd.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_colstd)
    target_include_directories(test_marvin_colstd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../core)
    marvin_engine_test(test_marvin_anacap)
    marvin_engine_test(test_marvin_anaplay)
    marvin_engine_test(test_marvin_rawdec)
    # marvin_anacap_swdec.h (header only) is compiled against marvindecode.h with a fake decoder
    target_include_directories(test_marvin_anacap PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../decode/ycdecode/include)
endif()

# dvout (DV/HDV playout image) host side: OUT record writer, CIP helpers, status decoder, drain parser,
# C model of the FPGA IT engine (docs/reference/fpga-dv.md#the-dvout-image)
target_sources(marvin_engine_pure PRIVATE marvin_itrec.c)
if(MARVIN_BUILD_TESTS)
    marvin_engine_test(test_marvin_itrec)
endif()
