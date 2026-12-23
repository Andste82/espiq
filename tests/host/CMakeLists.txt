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
            ${FW}/espiq_core/src/stream.c ${FW}/espiq_core/src/tx.c)
target_include_directories(espiq_core PUBLIC ${FW}/espiq_core/include ${FW}/espiq_hal/include)
target_link_libraries(espiq_core PUBLIC espiq_proto espiq_dsp)

add_library(espiq_dsp STATIC ${FW}/espiq_dsp/src/cic2.c ${FW}/espiq_dsp/src/rx_chain.c
            ${FW}/espiq_dsp/src/tx_interp.c)
target_include_directories(espiq_dsp PUBLIC ${FW}/espiq_dsp/include ${FW}/espiq_platform/include)
target_link_libraries(espiq_dsp PUBLIC espiq_proto m)

enable_testing()

add_executable(test_proto test_proto.c)
target_link_libraries(test_proto espiq_proto)
target_compile_definitions(test_proto PRIVATE VECTORS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/../vectors/frames.txt")
add_test(NAME proto COMMAND test_proto)

add_executable(test_core test_core.c fake_chip.c)
target_link_libraries(test_core espiq_core)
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
target_compile_definitions(test_tx PRIVATE BLOC_CONFIG_HEADER="espiq_bloc_config.h")
target_link_libraries(test_tx espiq_core)
add_test(NAME tx COMMAND test_tx)
