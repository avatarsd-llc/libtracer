# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The linux platform (#3253): the std execution seams, POSIX sockets waited on with epoll (or
# lwIP's Unix port, LIBTRACER_LINUX_LWIP, #3258, or its NO_SYS 1 build under the lwip-raw
# block, LIBTRACER_LINUX_LWIP_RAW, #2149), SocketCAN for the bus, and OpenSSL, libsodium
# or PSA Crypto for Noise; the inline block's single-executor policy is on the include path for
# an override fragment to bind. It alone carries four modules, each a folder here (#3257): quic
# and webtransport (on msquic), and the ROS 2 package and the GPU backend, which are their own
# CMake projects over core. Composed from cpp/platform/blocks/ plus this folder's own `thread_id`
# (std::thread::id) and `random` (getrandom) headers; see cpp/platform/platform.cmake for the seam contract. Its source
# groups live in the one source list, cpp/core/cmake/libtracer_sources.cmake, which the caller
# has included.

# epoll and PF_CAN are Linux kernel interfaces: refuse another system at configure time rather
# than fail its compile.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "libtracer: platform 'linux' builds for a Linux system, and this build "
                        "targets '${CMAKE_SYSTEM_NAME}': select its platform with LIBTRACER_PLATFORM.")
endif()
# The std threads the std block's sync seam rests on, for core and everything over it.
find_package(Threads REQUIRED)
set(LIBTRACER_PLATFORM_CORE_LIBRARIES Threads::Threads)
set(LIBTRACER_PLATFORM_SEAMS sync thread_id random socket wait bus crypto)
set(LIBTRACER_PLATFORM_INCLUDE_DIRS
    "${LIBTRACER_BLOCKS_DIR}/std/include"            # sync
    "${LIBTRACER_BLOCKS_DIR}/inline/include"         # tr::inline_sync_t, for a fragment to bind
    "${CMAKE_CURRENT_LIST_DIR}/include"              # thread_id, random
    "${LIBTRACER_BLOCKS_DIR}/posix-sockets/include"  # socket, wait
)
# The socket write the links share (socket_send.hpp), private to the targets that compile them.
set(LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS "${LIBTRACER_BLOCKS_DIR}/posix-sockets/src")
set(LIBTRACER_PLATFORM_THREAD_SOURCES ${LIBTRACER_SOURCES_STATIC_THREAD})
# The socket layer: the C library's, waited on with epoll; or, with LIBTRACER_LINUX_LWIP, lwIP's
# Unix port (#3258), waited on through lwIP's socket callbacks and written as a chip writes, so
# the lwip-sockets block and the links on it run against the stack a chip runs. That build needs
# a fragment that binds kListedWaitSources (the lwIP adapter's), runs no link thread, and is a
# build-tree configuration: lwIP is fetched at configure time and is not installed. Or, with
# LIBTRACER_LINUX_LWIP_RAW, the lwip-raw block (#2149) on lwIP's Unix port built NO_SYS 1: the
# socket and wait seams over raw pcbs, as a bare-metal target runs it from its main loop; an
# executable that links the block's dispatch (libtracer_lwip_raw_executable) has its IPv4 socket
# calls routed to the block's descriptor table. The build serves the block's suites: the socket
# write and the wait are the block's for every executable. That build's fragment binds
# kListedWaitSources and the single-executor sync policy (the lwip-raw preset).
option(LIBTRACER_LINUX_LWIP
       "linux: lwIP's Unix port for the socket and wait seams (the lwip-sockets block on a host)"
       OFF)
option(LIBTRACER_LINUX_LWIP_RAW
       "linux: lwIP's Unix port, NO_SYS 1, for the socket and wait seams (the lwip-raw block)"
       OFF)
if(LIBTRACER_LINUX_LWIP AND LIBTRACER_LINUX_LWIP_RAW)
    message(FATAL_ERROR "libtracer: LIBTRACER_LINUX_LWIP and LIBTRACER_LINUX_LWIP_RAW each pick "
                        "the socket layer; turn one of them on.")
endif()
if(LIBTRACER_LINUX_LWIP)
    include("${LIBTRACER_BLOCKS_DIR}/lwip-unix/lwip-unix.cmake")
    set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_LWIP})
    set(LIBTRACER_PLATFORM_SOCKET_SOURCES ${LIBTRACER_SOURCES_POSIX_ENDPOINT}
                                          ${LIBTRACER_SOURCES_SOCKET_SEND_LWIP})
    set(LIBTRACER_PLATFORM_LINK_LIBRARIES lwip_unix)
elseif(LIBTRACER_LINUX_LWIP_RAW)
    include("${LIBTRACER_BLOCKS_DIR}/lwip-unix/lwip-unix.cmake")
    include("${LIBTRACER_BLOCKS_DIR}/lwip-raw/host/lwip-raw-host.cmake")
    set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_LWIP_RAW})
    set(LIBTRACER_PLATFORM_SOCKET_SOURCES ${LIBTRACER_SOURCES_POSIX_ENDPOINT}
                                          ${LIBTRACER_SOURCES_SOCKET_SEND_LWIP_RAW})
    set(LIBTRACER_PLATFORM_LINK_LIBRARIES lwip_unix_nosys)
    list(APPEND LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS "${LIBTRACER_BLOCKS_DIR}/lwip-raw/src")
else()
    set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_EPOLL})
    set(LIBTRACER_PLATFORM_SOCKET_SOURCES ${LIBTRACER_SOURCES_POSIX_ENDPOINT}
                                          ${LIBTRACER_SOURCES_SOCKET_SEND_POSIX})
    set(LIBTRACER_PLATFORM_LINK_LIBRARIES "")
endif()
set(LIBTRACER_PLATFORM_BUS_SOURCES ${LIBTRACER_SOURCES_SOCKETCAN_LINUX})
set(LIBTRACER_PLATFORM_CRYPTO_DIR_openssl "${LIBTRACER_BLOCKS_DIR}/openssl/include")
set(LIBTRACER_PLATFORM_CRYPTO_DIR_sodium "${LIBTRACER_BLOCKS_DIR}/sodium/include")
set(LIBTRACER_PLATFORM_CRYPTO_DIR_psa "${LIBTRACER_BLOCKS_DIR}/psa-crypto/include")
set_property(GLOBAL PROPERTY LIBTRACER_PLATFORM_MODULES quic webtransport ros2 cuda)
