# Standalone build of the analog engine tools (docs/reference/analog-engine.md): anacheck and anabench.
# They are also built (and anacheck / anabench tested) by the main build (tests/CMakeLists.txt).
#   cmake -S decode/analog -B build/wip-analog -DCMAKE_BUILD_TYPE=Release && cmake --build build/wip-analog
# Android arm64 (anabench): decode/analog/build-android.sh
cmake_minimum_required(VERSION 3.16)
project(marvin_analog_tools C)
set(CMAKE_C_STANDARD 11)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(ENG ${ROOT}/src/engine)
add_library(analog_engine STATIC ${ENG}/marvin_anacap.c ${ENG}/marvin_afit.c ${ENG}/marvin_rawdec.c ${ENG}/marvin_anaplay.c ${ENG}/marvin_acap.c ${ENG}/marvin_acapline.c ${ENG}/marvin_ajoin.c ${ENG}/marvin_acapout.c
    ${ENG}/marvin_aplay.c ${ENG}/marvin_aplay_vcode.c ${ENG}/marvin_codec.c ${ENG}/marvin_fpkt.c ${ROOT}/src/core/marvin_fs.c)
target_include_directories(analog_engine PUBLIC ${ENG} ${ROOT}/src/core)
find_package(Threads REQUIRED)
target_link_libraries(analog_engine PUBLIC Threads::Threads)
find_library(MATH_LIB m)
if(MATH_LIB)
    target_link_libraries(analog_engine PUBLIC ${MATH_LIB})
endif()
add_executable(anacheck anacheck.c ${ROOT}/src/core/avi_writer.c)
target_link_libraries(anacheck PRIVATE analog_engine)
add_executable(anabench anabench.c)
target_include_directories(anabench PRIVATE ${ROOT}/tests/engine)
target_link_libraries(anabench PRIVATE analog_engine)
