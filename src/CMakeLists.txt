cmake_minimum_required(VERSION 3.10)
project(webcam CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(webcam main.cpp)
target_compile_options(webcam PRIVATE -O2 -march=armv8-a -mtune=cortex-a53 -DNDEBUG)
target_link_options(webcam PRIVATE -s)
