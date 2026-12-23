# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# Host side (PLAN.md 8): libespiq and the espiq CLI. SoapyESPIQ follows in phase 2.
#   cmake -S host -B build/hostside -G Ninja && ninja -C build/hostside
cmake_minimum_required(VERSION 3.20)
project(espiq_host C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)     # the static libraries go into the SoapySDR module
set(FW ${CMAKE_CURRENT_SOURCE_DIR}/../firmware/components)
add_compile_options(-Wall -Wextra -Werror -O2)

add_library(espiq_proto STATIC ${FW}/espiq_proto/src/frame.c ${FW}/espiq_proto/src/items.c)
target_include_directories(espiq_proto PUBLIC ${FW}/espiq_proto/include)

add_library(espiq STATIC libespiq/src/espiq.c)
target_include_directories(espiq PUBLIC libespiq/include)
target_link_libraries(espiq PUBLIC espiq_proto)

add_executable(espiq_cli cli/espiq_cli.c)
set_target_properties(espiq_cli PROPERTIES OUTPUT_NAME espiq)
target_link_libraries(espiq_cli espiq)

# Hardware test (tests/hw), run by hand with a device attached
add_executable(rx_stream ${CMAKE_CURRENT_SOURCE_DIR}/../tests/hw/rx_stream.c)
target_link_libraries(rx_stream espiq m)

# SoapySDR driver, built when SoapySDR is installed (Debian/Ubuntu: libsoapysdr-dev)
find_package(SoapySDR CONFIG QUIET)
if(SoapySDR_FOUND)
    find_package(Threads REQUIRED)
    add_library(SoapyESPIQ MODULE soapy/SoapyESPIQ.cpp)
    set_target_properties(SoapyESPIQ PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/soapy)
    target_link_libraries(SoapyESPIQ PRIVATE espiq SoapySDR Threads::Threads)
    install(TARGETS SoapyESPIQ LIBRARY DESTINATION lib/SoapySDR/modules${SOAPY_SDR_ABI_VERSION})
    add_executable(soapy_rx ${CMAKE_CURRENT_SOURCE_DIR}/../tests/hw/soapy_rx.cpp)
    add_executable(soapy_tx ${CMAKE_CURRENT_SOURCE_DIR}/../tests/hw/soapy_tx.cpp)
    target_link_libraries(soapy_rx SoapySDR)
    target_link_libraries(soapy_tx SoapySDR)
else()
    message(STATUS "SoapySDR not found: SoapyESPIQ is not built")
endif()
