# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# A node with no OS, on the baremetal platform (#3260): lwIP built NO_SYS 1, one main loop.
#
#   cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cortex-m.cmake
#   cmake --build build
#
# Two images: the node (node.elf), and the platform's check (check.elf), which runs the seam contract
# suites and passes a frame over the udp and the tcp link, and reports through semihosting:
#
#   qemu-system-arm -M mps2-an385 -nographic -semihosting -kernel build/check.elf

cmake_minimum_required(VERSION 3.22)
project(node LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# lwIP 2.2.0, fetched at a pinned commit, checked against its SHA-256 and never copied into this
# repository; the same one the stm32-freertos project takes. Its own file list builds `lwipcore`.
include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
FetchContent_Declare(lwip_src
    URL "https://github.com/lwip-tcpip/lwip/archive/0a0452b2c39bdd91e252aef045c115f88f6ca773.tar.gz"
    URL_HASH "SHA256=72856d557f72911cf6826ef745c23c54822df83a474557823241164a1d1361aa"
    SOURCE_SUBDIR "no-cmake-project")
FetchContent_MakeAvailable(lwip_src)
set(LWIP_DIR "${lwip_src_SOURCE_DIR}")
set(LWIP_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/project" "${LWIP_DIR}/src/include")
include("${LWIP_DIR}/src/Filelists.cmake")
add_library(lwip INTERFACE)
target_include_directories(lwip SYSTEM INTERFACE ${LWIP_INCLUDE_DIRS})
target_link_libraries(lwip INTERFACE lwipcore)

# --- libtracer: the lines an application adds. ---------------------------------------------------
set(LIBTRACER_PLATFORM baremetal CACHE STRING "")
set(LIBTRACER_TRANSPORT_WS OFF CACHE BOOL "")
set(LIBTRACER_TRANSPORT_HTTP OFF CACHE BOOL "")
set(LIBTRACER_CPP "${CMAKE_CURRENT_LIST_DIR}/../../../..")
add_subdirectory(${LIBTRACER_CPP}/core libtracer)

add_executable(node main.cpp board.cpp)
target_link_libraries(node PRIVATE libtracer::libtracer)
target_link_options(node PRIVATE --specs=nosys.specs)
# -------------------------------------------------------------------------------------------------

# The seam contract suites, each one's main renamed for its own file and called by check.cpp.
set(_contract "${LIBTRACER_CPP}/platform/blocks/contract/tests")
add_executable(check check.cpp board.cpp "${_contract}/seam_contract_test.cpp"
                     "${_contract}/thread_id_test.cpp")
set_source_files_properties("${_contract}/seam_contract_test.cpp"
                            PROPERTIES COMPILE_DEFINITIONS "main=seam_contract_main")
set_source_files_properties("${_contract}/thread_id_test.cpp"
                            PROPERTIES COMPILE_DEFINITIONS "main=thread_id_main")
target_include_directories(check PRIVATE "${LIBTRACER_CPP}/core/tests")
target_link_libraries(check PRIVATE libtracer::libtracer)
target_link_options(check PRIVATE --specs=rdimon.specs)

foreach(_image node check)
    target_compile_options(${_image} PRIVATE -Wall -Wextra)
    set_target_properties(${_image} PROPERTIES SUFFIX ".elf")
    target_link_options(${_image} PRIVATE "-T${CMAKE_CURRENT_LIST_DIR}/image.ld"
                                          "LINKER:-Map=${_image}.map")
endforeach()
