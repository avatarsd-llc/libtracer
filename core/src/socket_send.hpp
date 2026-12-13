/**
 * @file
 * @brief One nonblocking socket write with the flags of the socket layer the build selects
 *        (#3127).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Exactly one TU defines @ref tr::net::detail::socket_send, chosen by the build as the wait
 * adapter is: `socket_send_posix.cpp` where the C library's sockets are the socket layer (a
 * host, the ESP-IDF `linux` target), `socket_send_lwip.cpp` on a chip, where lwIP is. The two
 * differ only in their flags: lwIP's `sendmsg` refuses any flag but `MSG_DONTWAIT` and
 * `MSG_MORE`, and raises no SIGPIPE, so it is never passed `MSG_NOSIGNAL`.
 */
#pragma once

#include <sys/socket.h>
#include <sys/types.h>

namespace tr::net::detail {

/**
 * @brief Write @p msg on @p fd without waiting, as one call.
 *
 * One entry goes out through `send(2)`, or `sendto(2)` when @p msg names an address, which
 * skips the kernel's msghdr and iovec copy-in; more go out through `sendmsg(2)`. Ancillary data
 * is not supported.
 * @return The bytes the socket took, or -1 with `errno` set, as the call returned it.
 */
ssize_t socket_send(int fd, const ::msghdr& msg) noexcept;

}  // namespace tr::net::detail
