cmake_minimum_required(VERSION 3.20)
project(wma_decoder_test C)
set(CMAKE_C_STANDARD 11)

add_executable(wma_decoder_test test_main.c)
target_include_directories(wma_decoder_test PRIVATE ../../src/audio)
include(${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/xbox_ffmpeg.cmake)
target_link_libraries(wma_decoder_test PRIVATE xbox::ffmpeg)
xbox_copy_ffmpeg(wma_decoder_test)

enable_testing()
add_test(NAME wma_decoder_test COMMAND wma_decoder_test
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/sine.wma")
