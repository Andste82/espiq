# SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
# Host unit tests of the host-buildable firmware components (PLAN.md 9).
#   cmake -S tests/host -B build/host -G Ninja && ninja -C build/host && ctest --test-dir build/host
cmake_minimum_required(VERSION 3.20)
project(espiq_host_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(FW ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components)

add_compile_options(-Wall -Wextra -Werror -O2 -g)
if(ESPIQ_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(espiq_proto STATIC ${FW}/espiq_proto/src/frame.c ${FW}/espiq_proto/src/items.c)
target_include_directories(espiq_proto PUBLIC ${FW}/espiq_proto/include)

add_library(espiq_core STATIC ${FW}/espiq_core/src/core.c ${FW}/espiq_core/src/caps.c
            ${FW}/espiq_core/src/stream.c ${FW}/espiq_core/src/rx_frames.c
            ${FW}/espiq_core/src/tx.c)
target_include_directories(espiq_core PUBLIC ${FW}/espiq_core/include ${FW}/espiq_hal/include)
target_link_libraries(espiq_core PUBLIC espiq_proto espiq_dsp)

add_library(espiq_dsp STATIC ${FW}/espiq_dsp/src/cic2.c ${FW}/espiq_dsp/src/rx_chain.c
            ${FW}/espiq_dsp/src/tx_interp.c)
target_include_directories(espiq_dsp PUBLIC ${FW}/espiq_dsp/include ${FW}/espiq_platform/include)
target_link_libraries(espiq_dsp PUBLIC espiq_proto m)

enable_testing()
set(VECTORS ${CMAKE_CURRENT_SOURCE_DIR}/../vectors)

add_executable(test_proto test_proto.c)
target_link_libraries(test_proto espiq_proto)
target_compile_definitions(test_proto PRIVATE VECTORS_FILE="${VECTORS}/frames.txt")
add_test(NAME proto COMMAND test_proto)

add_executable(test_vectors test_vectors.c)
target_link_libraries(test_vectors espiq_proto)
target_compile_definitions(test_vectors PRIVATE VECTORS="${VECTORS}")
add_test(NAME vectors COMMAND test_vectors)

add_executable(test_core test_core.c fake_chip.c)
target_link_libraries(test_core espiq_core)
target_compile_definitions(test_core PRIVATE VECTORS="${VECTORS}")
add_test(NAME core COMMAND test_core)

add_executable(test_dsp test_dsp.c)
target_link_libraries(test_dsp espiq_dsp m)
add_test(NAME dsp COMMAND test_dsp)

add_executable(test_dsp_tx test_dsp_tx.c)
target_link_libraries(test_dsp_tx espiq_dsp m)
add_test(NAME dsp_tx COMMAND test_dsp_tx)

add_executable(test_frame_out test_frame_out.c ${FW}/espiq_transport/src/frame_out.c ${FW}/bloc/upstream/bloc.c)
target_include_directories(test_frame_out PRIVATE ${FW}/espiq_transport/src ${FW}/bloc/upstream/include
                           ${FW}/bloc/config ${FW}/espiq_platform/include)
target_compile_definitions(test_frame_out PRIVATE BLOC_CONFIG_HEADER="espiq_bloc_config.h")
target_link_libraries(test_frame_out espiq_proto)
add_test(NAME frame_out COMMAND test_frame_out)

add_executable(test_tx test_tx.c ${FW}/espiq_transport/src/frame_in.c ${FW}/espiq_transport/src/frame_out.c
               ${FW}/bloc/upstream/bloc.c)
target_include_directories(test_tx PRIVATE ${FW}/espiq_transport/src ${FW}/bloc/upstream/include
                           ${FW}/bloc/config ${FW}/espiq_platform/include)
target_compile_definitions(test_tx PRIVATE BLOC_CONFIG_HEADER="espiq_bloc_config.h" VECTORS="${VECTORS}")
target_link_libraries(test_tx espiq_core)
add_test(NAME tx COMMAND test_tx)

# The UART transport, the core and engines that work on the other core, on a simulated line.
add_executable(test_uart_link test_uart_link.c ${FW}/espiq_transport/src/uart_link.c
               ${FW}/espiq_transport/src/frame_in.c ${FW}/espiq_transport/src/frame_out.c ${FW}/bloc/upstream/bloc.c)
target_include_directories(test_uart_link PRIVATE ${FW}/espiq_transport/include ${FW}/espiq_transport/src
                           ${FW}/bloc/upstream/include ${FW}/bloc/config ${FW}/espiq_platform/include)
target_compile_definitions(test_uart_link PRIVATE BLOC_CONFIG_HEADER="espiq_bloc_config.h")
target_link_libraries(test_uart_link espiq_core)
add_test(NAME uart_link COMMAND test_uart_link)

find_package(Threads REQUIRED)
add_executable(test_spsc test_spsc.c)
target_include_directories(test_spsc PRIVATE ${FW}/espiq_hal/include)
target_link_libraries(test_spsc Threads::Threads)
add_test(NAME spsc COMMAND test_spsc)

# The receiver of the ESP32 on a simulated capture engine
set(ESP32 ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/chips/esp32)
add_executable(test_esp32_rx test_esp32_rx.c ${ESP32}/rx.c ${ESP32}/rx_loop.c ${ESP32}/rx_kernels.c)
target_include_directories(test_esp32_rx PRIVATE ${ESP32} ${FW}/espiq_hal/include)
target_link_libraries(test_esp32_rx espiq_proto m)
add_test(NAME esp32_rx COMMAND test_esp32_rx)

# The transmitter of the ESP32 with a recorder for a converter
add_executable(test_esp32_tx test_esp32_tx.c ${ESP32}/tx_filter.c ${ESP32}/tx_loop.c ${ESP32}/tx_kernels.c)
target_include_directories(test_esp32_tx PRIVATE ${ESP32} ${FW}/espiq_hal/include)
target_link_libraries(test_esp32_tx espiq_dsp m)
add_test(NAME esp32_tx COMMAND test_esp32_tx)

# The receiver of the ESP32-S3 on a simulated capture engine
set(ESP32S3 ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/chips/esp32s3)
add_executable(test_esp32s3_rx test_esp32s3_rx.c ${ESP32S3}/rx.c ${ESP32S3}/rx_loop.c)
target_include_directories(test_esp32s3_rx PRIVATE ${ESP32S3} ${FW}/espiq_hal/include)
target_link_libraries(test_esp32s3_rx espiq_proto m)
add_test(NAME esp32s3_rx COMMAND test_esp32s3_rx)

# The transmitter of the ESP32-S3 on a simulated playback engine
add_executable(test_esp32s3_tx test_esp32s3_tx.c ${ESP32S3}/tx.c ${ESP32S3}/tx_loop.c)
target_include_directories(test_esp32s3_tx PRIVATE ${ESP32S3} ${FW}/espiq_hal/include)
target_link_libraries(test_esp32s3_tx espiq_dsp m)
add_test(NAME esp32s3_tx COMMAND test_esp32s3_tx)
