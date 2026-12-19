# Standalone build of the line codec tools (decode/codec/README.md): the codec itself lives in
# src/engine/pin_codec.c (it is also built and tested by the main build). Not part of the main
# build tree:
#   cmake -S decode/codec -B build/wip-codec -DCMAKE_BUILD_TYPE=Release && cmake --build build/wip-codec
#   ctest --test-dir build/wip-codec
cmake_minimum_required(VERSION 3.16)
project(pin_codec_tools C)
set(CMAKE_C_STANDARD 11)
set(PIN_ENGINE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../src/engine)

option(CODEC_SANITIZE "build with AddressSanitizer + UBSan" OFF)
if(CODEC_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -g)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(pin_codec STATIC ${PIN_ENGINE_DIR}/pin_codec.c)
target_include_directories(pin_codec PUBLIC ${PIN_ENGINE_DIR})

find_library(MATH_LIB m)
add_executable(codec_bench codec_bench.c)
target_link_libraries(codec_bench PRIVATE pin_codec)
add_executable(codec_fit codec_fit.c) # includes pin_codec.c itself (needs its tables)
add_executable(codec_cvbs codec_cvbs.c) # composite predictor study (own cost model, acap-image.md 15)
if(MATH_LIB)
    target_link_libraries(codec_bench PRIVATE ${MATH_LIB})
    target_link_libraries(codec_fit PRIVATE ${MATH_LIB})
    target_link_libraries(codec_cvbs PRIVATE ${MATH_LIB})
endif()

enable_testing()
add_executable(test_pin_codec ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/engine/test_pin_codec.c)
target_link_libraries(test_pin_codec PRIVATE pin_codec)
add_test(NAME test_pin_codec COMMAND test_pin_codec)
