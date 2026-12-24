/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * socket — the posix-sockets block's I/O seam: the BSD socket calls and types.
 */
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

/**
 * @file
 * @brief The `socket` seam (#3253) as the posix-sockets block provides it: the BSD socket
 *        calls and types (`socket`, `bind`, `recvmsg`, `sendmsg`, `close`, `iovec`, `msghdr`,
 *        `sockaddr_in`, `inet_pton`, the `MSG_*` flags).
 *
 * A link module reads and writes a socket through this header name,
 * `libtracer/platform/socket.hpp`, and never through a system header of its own; the platform
 * the build selects (`LIBTRACER_PLATFORM`) decides which file answers it. The posix-sockets
 * block answers with the POSIX headers, which lwIP's socket layer provides under the same names
 * on a chip with lwIP sockets. The one nonblocking socket write the links share is the block's
 * private `socket_send.hpp`, defined by the platform's write (`socket_send_posix.cpp` here,
 * `socket_send_lwip.cpp` in the lwip-sockets block).
 */
