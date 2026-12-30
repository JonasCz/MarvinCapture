# Our own FX2 firmware (fx2fw/, docs/reference/fx2-firmware.md) in the core.
#
# - fx2fw/include (fx2fw_proto.h, the EP1 protocol shared with the firmware) on marvin_hw_core's
#   include path;
# - the four generated image arrays, committed in src/core/fx2fw_images/ (owner, 2026-12-18: no
#   compiler the app build already needs targets the 8051, so sdcc output is committed), compiled in
#   with MARVIN_FX2FW_EMBED when all are present. A checkout without them still builds; the core then
#   says "image not built into this program" and MarvinFpgaTool fw-load takes --ihx FILE.
# - regenerate: scripts/fx2fw-embed.sh (needs sdcc 4.6); the ctest fx2fw_images_current
#   (scripts/fx2fw-embed.sh --check) fails when they differ from what fx2fw/ builds, and is
#   skipped without sdcc 4.6.

target_include_directories(marvin_hw_core PUBLIC ${CMAKE_SOURCE_DIR}/fx2fw/include)

set(_fx2fw_img_dir ${CMAKE_SOURCE_DIR}/src/core/fx2fw_images)
set(_fx2fw_img_srcs)
set(_fx2fw_img_ok ON)
foreach(_img marvin56_full marvin56_minimal deluxe_full deluxe_minimal)
    if(EXISTS ${_fx2fw_img_dir}/fx2fw_${_img}.c AND EXISTS ${_fx2fw_img_dir}/fx2fw_${_img}.h)
        list(APPEND _fx2fw_img_srcs ${_fx2fw_img_dir}/fx2fw_${_img}.c)
    else()
        set(_fx2fw_img_ok OFF)
    endif()
endforeach()
if(_fx2fw_img_ok)
    target_sources(marvin_hw_core PRIVATE ${_fx2fw_img_srcs})
    target_include_directories(marvin_hw_core PRIVATE ${_fx2fw_img_dir})
    set_source_files_properties(${CMAKE_SOURCE_DIR}/src/core/marvin_hw_fx2fw_images.c
        PROPERTIES COMPILE_DEFINITIONS MARVIN_FX2FW_EMBED=1)
    message(STATUS "Own FX2 firmware: 4 images embedded (src/core/fx2fw_images)")
else()
    message(STATUS "Own FX2 firmware: no embedded images (run scripts/fx2fw-embed.sh)")
endif()
set(MARVIN_FX2FW_EMBEDDED ${_fx2fw_img_ok})
