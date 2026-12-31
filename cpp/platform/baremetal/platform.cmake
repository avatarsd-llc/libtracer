# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The baremetal platform (#3260): a Cortex-M with no OS. The application's main loop is the one
# context; lwIP is built NO_SYS 1. Composed from the inline block (every lock is a no-op) and the
# lwip-raw block (sockets and the wait over lwIP's raw pcbs), plus this folder's headers and the
# few calls the bare toolchain leaves out; see cpp/platform/platform.cmake for the seam contract.
#
#   set(LIBTRACER_PLATFORM baremetal CACHE STRING "")
#   add_subdirectory(<libtracer>/cpp/core libtracer)
#   target_link_libraries(<image> PRIVATE libtracer::libtracer)
#
# It brings no third-party source. lwIP, its port and lwipopts.h are the project's, taken from the
# target below.

set(LIBTRACER_LWIP_TARGET "lwip" CACHE STRING
    "The project's target that carries lwIP: its include folders, lwipopts.h and its library")
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Generic")
    message(FATAL_ERROR "libtracer: platform 'baremetal' builds for a bare-metal target "
                        "(CMAKE_SYSTEM_NAME Generic), and this build targets "
                        "'${CMAKE_SYSTEM_NAME}'.")
endif()

set(LIBTRACER_PLATFORM_SEAMS sync thread_id random socket wait)
set(LIBTRACER_PLATFORM_INCLUDE_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/include"              # sync, thread_id, random, lwIP's BSD names
    "${LIBTRACER_BLOCKS_DIR}/inline/include"         # tr::inline_sync_t
    "${LIBTRACER_BLOCKS_DIR}/posix-sockets/include"  # socket, wait
)
set(LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS "${LIBTRACER_BLOCKS_DIR}/posix-sockets/src"
                                            "${LIBTRACER_BLOCKS_DIR}/lwip-raw/src")
set(LIBTRACER_PLATFORM_THREAD_SOURCES "")
set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_LWIP_RAW}
                                    ${LIBTRACER_SOURCES_BAREMETAL_BSD_CALLS})
set(LIBTRACER_PLATFORM_SOCKET_SOURCES ${LIBTRACER_SOURCES_POSIX_ENDPOINT}
                                      ${LIBTRACER_SOURCES_SOCKET_SEND_LWIP_RAW})
set(LIBTRACER_PLATFORM_BUS_SOURCES "")
set(LIBTRACER_PLATFORM_LINK_LIBRARIES ${LIBTRACER_LWIP_TARGET})

# What core itself links: the runtime calls, and the platform's default configuration fragment,
# which comes after the project's own include folders, so a libtracer/config_override.hpp beside
# its lwipopts.h is the one found.
add_library(libtracer_baremetal_runtime STATIC ${LIBTRACER_SOURCES_BAREMETAL_RUNTIME})
target_include_directories(libtracer_baremetal_runtime SYSTEM INTERFACE
    "$<TARGET_PROPERTY:${LIBTRACER_LWIP_TARGET},INTERFACE_INCLUDE_DIRECTORIES>"
    "${CMAKE_CURRENT_LIST_DIR}/config")
# __LINUX_ERRNO_EXTENSIONS__: newlib then names every errno the socket links classify.
target_compile_definitions(libtracer_baremetal_runtime INTERFACE __LINUX_ERRNO_EXTENSIONS__)
set_target_properties(libtracer_baremetal_runtime PROPERTIES OUTPUT_NAME tracer_baremetal_runtime)
set(LIBTRACER_PLATFORM_CORE_LIBRARIES libtracer_baremetal_runtime)

# No platform-only module (#3257).
set_property(GLOBAL PROPERTY LIBTRACER_PLATFORM_MODULES "")
