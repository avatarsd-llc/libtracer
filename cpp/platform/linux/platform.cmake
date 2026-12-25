# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The linux platform (#3253): the std execution seams, POSIX sockets waited on with epoll,
# SocketCAN for the bus, and OpenSSL, libsodium or PSA Crypto for Noise; the inline block's
# single-executor policy is on the include path for an override fragment to bind. Composed from
# cpp/platform/blocks/ plus this folder's own `thread_id` header (std::thread::id); see
# cpp/platform/platform.cmake for the seam contract. Its source groups live in the one source
# list, cpp/core/cmake/libtracer_sources.cmake, which the caller has included.

# epoll and PF_CAN are Linux kernel interfaces: refuse another system at configure time rather
# than fail its compile.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "libtracer: platform 'linux' builds for a Linux system, and this build "
                        "targets '${CMAKE_SYSTEM_NAME}'; no other platform is provided yet.")
endif()
set(LIBTRACER_PLATFORM_SEAMS sync thread_id socket wait bus crypto)
set(LIBTRACER_PLATFORM_INCLUDE_DIRS
    "${LIBTRACER_BLOCKS_DIR}/std/include"            # sync
    "${LIBTRACER_BLOCKS_DIR}/inline/include"         # tr::inline_sync_t, for a fragment to bind
    "${CMAKE_CURRENT_LIST_DIR}/include"              # thread_id
    "${LIBTRACER_BLOCKS_DIR}/posix-sockets/include"  # socket, wait
)
# The socket write the links share (socket_send.hpp), private to the targets that compile them.
set(LIBTRACER_PLATFORM_PRIVATE_INCLUDE_DIRS "${LIBTRACER_BLOCKS_DIR}/posix-sockets/src")
set(LIBTRACER_PLATFORM_WAIT_SOURCES ${LIBTRACER_SOURCES_WAIT_EPOLL})
set(LIBTRACER_PLATFORM_SOCKET_SOURCES ${LIBTRACER_SOURCES_POSIX_ENDPOINT}
                                      ${LIBTRACER_SOURCES_SOCKET_SEND_POSIX})
set(LIBTRACER_PLATFORM_BUS_SOURCES ${LIBTRACER_SOURCES_SOCKETCAN_LINUX})
set(LIBTRACER_PLATFORM_CRYPTO_DIR_openssl "${LIBTRACER_BLOCKS_DIR}/openssl/include")
set(LIBTRACER_PLATFORM_CRYPTO_DIR_sodium "${LIBTRACER_BLOCKS_DIR}/sodium/include")
set(LIBTRACER_PLATFORM_CRYPTO_DIR_psa "${LIBTRACER_BLOCKS_DIR}/psa-crypto/include")
