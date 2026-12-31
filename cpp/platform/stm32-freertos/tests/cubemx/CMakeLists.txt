# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# A CubeMX-style CMake project on the stm32-freertos platform (#3262): the layout STM32CubeMX
# generates for its CMake toolchain (a `stm32cubemx` target that carries the include folders and
# definitions, Core/Inc and Core/Src, a linker script), with core, the tcp link and the can link
# added to it. Compile-only: .github/workflows/stm32-freertos.yml builds it, nothing runs it.
#
#   cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake -DSTM32_FAMILY=h7
#
# STM32_FAMILY picks the chip: h7 (STM32H743, Cortex-M7, FDCAN) or f4 (STM32F407, Cortex-M4,
# bxCAN). It builds two images, the node (app.elf) and the seam contract suite
# (seam_contract.elf), and links both, so an unresolved seam fails here.

cmake_minimum_required(VERSION 3.22)
project(app LANGUAGES C CXX ASM)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# What CubeMX generates: the HAL, FreeRTOS and lwIP, behind the `stm32cubemx` target.
include(cmake/stm32cubemx.cmake)

# --- libtracer: the lines an application adds to a generated project. ----------------------------
set(LIBTRACER_PLATFORM stm32-freertos CACHE STRING "")
set(LIBTRACER_TRANSPORT_CAN ON CACHE BOOL "")
set(LIBTRACER_TRANSPORT_UDP ON CACHE BOOL "")
set(LIBTRACER_TRANSPORT_WS ON CACHE BOOL "")
set(LIBTRACER_TRANSPORT_HTTP ON CACHE BOOL "")
set(LIBTRACER_STM32_CAN ${STM32_CAN} CACHE STRING "")
set(LIBTRACER_CPP "${CMAKE_CURRENT_LIST_DIR}/../../../..")
add_subdirectory(${LIBTRACER_CPP}/core libtracer)

add_executable(app Core/Src/main.cpp Core/Src/${STM32_FAMILY}_can.cpp)
target_link_libraries(app PRIVATE stm32cubemx stm32cubemx_sources libtracer::libtracer)
# -------------------------------------------------------------------------------------------------

# The seam contract suite for the target: the two suites every platform runs, each one's main
# renamed for its own file, called by Core/Src/seam_contract.cpp.
set(_contract "${LIBTRACER_CPP}/platform/blocks/contract/tests")
add_executable(seam_contract Core/Src/seam_contract.cpp "${_contract}/seam_contract_test.cpp"
                             "${_contract}/thread_id_test.cpp")
set_source_files_properties("${_contract}/seam_contract_test.cpp"
                            PROPERTIES COMPILE_DEFINITIONS "main=seam_contract_main")
set_source_files_properties("${_contract}/thread_id_test.cpp"
                            PROPERTIES COMPILE_DEFINITIONS "main=thread_id_main")
target_include_directories(seam_contract PRIVATE "${LIBTRACER_CPP}/core/tests")
target_link_libraries(seam_contract PRIVATE stm32cubemx stm32cubemx_sources libtracer::platform)

foreach(_image app seam_contract)
    target_compile_options(${_image} PRIVATE -Wall -Wextra)
    set_target_properties(${_image} PROPERTIES SUFFIX ".elf")
    target_link_options(${_image} PRIVATE "LINKER:-Map=${_image}.map")
endforeach()
