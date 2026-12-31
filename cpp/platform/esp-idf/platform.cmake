# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The esp-idf platform (#3256): lwIP sockets waited on through lwIP's own socket callbacks,
# FreeRTOS for execution, TWAI for the bus and PSA Crypto for Noise on a chip; on the IDF `linux`
# target, which is a Linux host, the linux platform's execution, epoll and SocketCAN. Composed
# from cpp/platform/blocks/ plus this folder's own chip sources (the static FreeRTOS task, the
# interrupt-masked guard and pool, and the twai module); see cpp/platform/platform.cmake for the
# seam contract.
#
# ESP-IDF builds it, through the component cpp/platform/esp-idf/libtracer/, whose CMakeLists.txt
# selects this platform and compiles what it composes; Kconfig selects the links. Its source
# groups live in the one source list, cpp/core/cmake/libtracer_sources.cmake, which the caller
# has included. Besides the seam contract's variables it sets, in the archive's member order:
#
#   LIBTRACER_PLATFORM_THREAD_SOURCES    the static thread (`sync`);
#   LIBTRACER_PLATFORM_ENDPOINT_SOURCES  the socket endpoint every socket link shares;
#   LIBTRACER_PLATFORM_SEND_SOURCES      the socket write;
#   LIBTRACER_PLATFORM_POLICY_SOURCES    the chip's interrupt-masked pool policy (a chip only).
#
# The paths are taken from this file's own folder, so the copy the release vendors into the
# component (tools/stage_esp_packages.sh) resolves the same way.

if(NOT IDF_TARGET)
    message(FATAL_ERROR "libtracer: platform 'esp-idf' builds through ESP-IDF: add "
                        "cpp/platform/esp-idf/libtracer as a component of an IDF project.")
endif()
get_filename_component(_libtracer_platforms "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(_libtracer_blocks "${_libtracer_platforms}/blocks")

set(LIBTRACER_PLATFORM_SEAMS sync thread_id random socket wait bus crypto)
# The socket write the links share (socket_send.hpp), private to the targets that compile them.
set(LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS "${_libtracer_blocks}/posix-sockets/src")
set(LIBTRACER_PLATFORM_ENDPOINT_SOURCES ${LIBTRACER_SOURCES_POSIX_ENDPOINT})
set(LIBTRACER_PLATFORM_CRYPTO_DIR_psa "${_libtracer_blocks}/psa-crypto/include")
if(IDF_TARGET STREQUAL "linux")
    # A Linux host: the std block's sync and POSIX thread, the linux platform's thread_id
    # (std::thread::id; a FreeRTOS task there is a host thread) and random (getrandom), the C library's sockets waited
    # on with epoll, and SocketCAN.
    set(LIBTRACER_PLATFORM_INCLUDE_DIRS
        "${_libtracer_blocks}/std/include"            # sync
        "${_libtracer_blocks}/inline/include"         # tr::inline_sync_t, for a fragment to bind
        "${_libtracer_platforms}/linux/include"       # thread_id, random
        "${_libtracer_blocks}/posix-sockets/include"  # socket, wait
    )
    set(LIBTRACER_PLATFORM_THREAD_SOURCES ${LIBTRACER_SOURCES_STATIC_THREAD})
    set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_EPOLL})
    set(LIBTRACER_PLATFORM_SEND_SOURCES ${LIBTRACER_SOURCES_SOCKET_SEND_POSIX})
    set(LIBTRACER_PLATFORM_BUS_SOURCES ${LIBTRACER_SOURCES_SOCKETCAN_LINUX})
    set(LIBTRACER_PLATFORM_POLICY_SOURCES "")
else()
    # A chip: the FreeRTOS block's sync and thread_id with this folder's static task, lwIP's
    # sockets (the BSD calls, as the posix-sockets block names them) waited on through lwIP's
    # socket callbacks (#2148) and written without the flag lwIP refuses (#3127), TWAI for the
    # bus, the hardware generator for random, and the interrupt-masked guard and pool the generated fragment binds.
    set(LIBTRACER_PLATFORM_INCLUDE_DIRS
        "${_libtracer_blocks}/freertos/include"       # sync, thread_id
        "${_libtracer_blocks}/inline/include"         # tr::inline_sync_t (#2596)
        "${_libtracer_blocks}/posix-sockets/include"  # socket, wait
        "${CMAKE_CURRENT_LIST_DIR}/include"           # random, the critical guard and pool
        "${CMAKE_CURRENT_LIST_DIR}/twai/include"      # bus: twai_link_t
    )
    set(LIBTRACER_PLATFORM_THREAD_SOURCES ${LIBTRACER_SOURCES_STATIC_THREAD_FREERTOS})
    set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_LWIP})
    set(LIBTRACER_PLATFORM_SEND_SOURCES ${LIBTRACER_SOURCES_SOCKET_SEND_LWIP})
    # The SocketCAN stub first, as the archive always had it: the CAN module's config factory
    # names socketcan_link_t, which a chip answers with ok() false.
    set(LIBTRACER_PLATFORM_BUS_SOURCES ${LIBTRACER_SOURCES_SOCKETCAN_STUB} ${LIBTRACER_SOURCES_TWAI})
    set(LIBTRACER_PLATFORM_POLICY_SOURCES ${LIBTRACER_SOURCES_CRITICAL_POOL})
endif()
# No platform-only module (#3257): ESPHome is a component of its own, not a libtracer target.
set_property(GLOBAL PROPERTY LIBTRACER_PLATFORM_MODULES "")
unset(_libtracer_platforms)
unset(_libtracer_blocks)
