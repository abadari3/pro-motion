cmake_minimum_required(VERSION 3.10)
project(webcam CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

# Embed index.html into the binary so the Pi can serve it on its own.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../index.html" INDEX_HTML_CONTENT)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/index_html.h"
"#pragma once
constexpr char INDEX_HTML[] = R\"__webcam_html__(${INDEX_HTML_CONTENT})__webcam_html__\";
")

add_executable(webcam main.cpp)
target_include_directories(webcam PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(webcam PRIVATE -O2 -DNDEBUG)
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    target_compile_options(webcam PRIVATE -march=armv8-a -mtune=cortex-a53)
endif()
target_link_options(webcam PRIVATE -s)
target_link_libraries(webcam PRIVATE asound Threads::Threads)
