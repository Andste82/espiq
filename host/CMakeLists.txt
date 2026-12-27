# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# Host side (PLAN.md 8): libespiq, the espiq CLI and the SoapySDR driver.
#   cmake -S host -B build/hostside -G Ninja && ninja -C build/hostside && ctest --test-dir build/hostside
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

add_library(espiq STATIC libespiq/src/espiq.c libespiq/src/serial.c)
target_include_directories(espiq PUBLIC libespiq/include)
target_link_libraries(espiq PUBLIC espiq_proto)

add_executable(espiq_cli cli/espiq_cli.c cli/sweep.c cli/spectrum.c)
set_target_properties(espiq_cli PROPERTIES OUTPUT_NAME espiq)
target_link_libraries(espiq_cli espiq m)

enable_testing()
add_executable(test_spectrum ${CMAKE_CURRENT_SOURCE_DIR}/../tests/cli/test_spectrum.c cli/spectrum.c)
target_link_libraries(test_spectrum m)
add_test(NAME spectrum COMMAND test_spectrum)

# libespiq against a simulated device on a pseudo terminal
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    set(LINK_TEST ${CMAKE_CURRENT_SOURCE_DIR}/../tests/link)
    add_executable(fake_device ${LINK_TEST}/fake_device.c ${LINK_TEST}/fake_main.c)
    target_link_libraries(fake_device espiq_proto Threads::Threads)
    add_executable(test_link ${LINK_TEST}/test_link.c ${LINK_TEST}/fake_device.c libespiq/src/espiq.c
                   libespiq/src/serial.c)
    target_include_directories(test_link PRIVATE libespiq/include ${CMAKE_CURRENT_SOURCE_DIR}/../tests/host)
    target_compile_definitions(test_link PRIVATE ESPIQ_SYS_TTY="sys" ESPIQ_DEV="dev")
    target_link_libraries(test_link espiq_proto Threads::Threads)
    add_test(NAME link COMMAND test_link)
endif()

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
    add_executable(soapy_tune ${CMAKE_CURRENT_SOURCE_DIR}/../tests/hw/soapy_tune.cpp)
    add_executable(soapy_tx_live ${CMAKE_CURRENT_SOURCE_DIR}/../tests/hw/soapy_tx_live.cpp)
    target_link_libraries(soapy_rx SoapySDR)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")          # the driver against the simulated device
        add_library(fake STATIC ${LINK_TEST}/fake_device.c)      # SoapySDR adds options that are for C++ only
        target_link_libraries(fake espiq_proto)
        add_executable(test_soapy ${LINK_TEST}/test_soapy.cpp)
        target_include_directories(test_soapy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../tests/host)
        target_link_libraries(test_soapy fake SoapySDR Threads::Threads)
        add_dependencies(test_soapy SoapyESPIQ)
        add_test(NAME soapy COMMAND test_soapy $<TARGET_FILE:SoapyESPIQ>)
    endif()
    target_link_libraries(soapy_tx SoapySDR)
    target_link_libraries(soapy_tune SoapySDR)
    target_link_libraries(soapy_tx_live SoapySDR)
else()
    message(STATUS "SoapySDR not found: SoapyESPIQ is not built")
endif()
