/**
 * @file
 * @brief @ref tr::net::detail::socket_send over the C library's sockets: a host, and the ESP-IDF
 * `linux` target (#3127).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A build compiles this TU or its twin, never both: see socket_send.hpp.
 */
#include <cassert>

#include "socket_send.hpp"

namespace tr::net::detail {

namespace {
#ifndef MSG_NOSIGNAL
constexpr int MSG_NOSIGNAL = 0;
#endif
/** @brief The flags every write carries: `MSG_DONTWAIT` (#2252), and `MSG_NOSIGNAL`, so a
 *         write to a stream its peer reset does not raise SIGPIPE in the application (a
 *         platform without the flag uses 0). */
constexpr int kSendFlags = MSG_NOSIGNAL | MSG_DONTWAIT;
}  // namespace

ssize_t socket_send(int fd, const ::msghdr& msg) noexcept {
    assert(entries_hold_bytes(msg));
    const int flags = kSendFlags | (msg.msg_flags & kSendMore);
    if (msg.msg_iovlen != 1 || msg.msg_controllen != 0) return ::sendmsg(fd, &msg, flags);
    if (msg.msg_name == nullptr)
        return ::send(fd, msg.msg_iov[0].iov_base, msg.msg_iov[0].iov_len, flags);
    return ::sendto(fd, msg.msg_iov[0].iov_base, msg.msg_iov[0].iov_len, flags,
                    static_cast<const ::sockaddr*>(msg.msg_name), msg.msg_namelen);
}

/** @brief The host's socket layer copies whatever it is given, so a pinned write is a copy. */
ssize_t socket_send_pinned(int fd, const ::msghdr& msg, const send_pin_t& /*pin*/) noexcept {
    return socket_send(fd, msg);
}

}  // namespace tr::net::detail
