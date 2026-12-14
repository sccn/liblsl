# SPDX-License-Identifier: MIT
# Host test: runs the ESP32 outlet component (unchanged sources) on a desktop OS through a small
# FreeRTOS/ESP-IDF shim, and checks it against real liblsl inlets.
#
#   cmake -S esp32_lsl/test/host -B build-esp32-host -DCMAKE_PREFIX_PATH=<liblsl install prefix>
#   cmake --build build-esp32-host && ./build-esp32-host/test_e2e
cmake_minimum_required(VERSION 3.16)
project(lsl_esp32_host_test C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

find_package(LSL REQUIRED)
find_package(Threads REQUIRED)

set(COMPONENT ${CMAKE_CURRENT_LIST_DIR}/../../components/lsl_outlet)
add_library(lsl_outlet_host STATIC
	${COMPONENT}/lsl_outlet.c
	${COMPONENT}/lsl_proto.c
	shim/shim.c)
target_include_directories(lsl_outlet_host PUBLIC ${COMPONENT}/include ${COMPONENT} shim)
target_compile_options(lsl_outlet_host PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lsl_outlet_host PUBLIC Threads::Threads)

add_executable(test_e2e test_e2e.cpp)
target_link_libraries(test_e2e PRIVATE lsl_outlet_host LSL::lsl)
