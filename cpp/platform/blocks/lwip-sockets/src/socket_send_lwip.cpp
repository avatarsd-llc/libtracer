/**
 * @file
 * @brief @ref tr::net::detail::socket_send over lwIP, the socket layer of an ESP-IDF chip target
 * (#3127).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A build compiles this TU or its twin, never both: see socket_send.hpp.
 */
#include "socket_send.hpp"

namespace tr::net::detail {

namespace {
/** @brief The flags every write carries: `MSG_DONTWAIT` (#2252) and nothing else.
 *         `lwip_sendmsg` refuses every flag but `MSG_DONTWAIT` and `MSG_MORE` with EOPNOTSUPP,
 *         and lwIP raises no SIGPIPE, so `MSG_NOSIGNAL` would only fail the call. */
constexpr int kSendFlags = MSG_DONTWAIT;
}  // namespace

ssize_t socket_send(int fd, const ::msghdr& msg,
                    const send_pin_t* /*pin: this layer copies*/) noexcept {
    const int flags = kSendFlags | (msg.msg_flags & kSendMore);
    if (msg.msg_iovlen != 1 || msg.msg_controllen != 0) return ::sendmsg(fd, &msg, flags);
    if (msg.msg_name == nullptr)
        return ::send(fd, msg.msg_iov[0].iov_base, msg.msg_iov[0].iov_len, flags);
    return ::sendto(fd, msg.msg_iov[0].iov_base, msg.msg_iov[0].iov_len, flags,
                    static_cast<const ::sockaddr*>(msg.msg_name), msg.msg_namelen);
}

}  // namespace tr::net::detail
