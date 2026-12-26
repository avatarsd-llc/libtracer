/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief @ref tr::net::detail::socket_send over the lwip-raw block's descriptor table (#2149):
 *        a stream's write through its record's send side (`tcp_send.hpp`), by reference to
 *        the write's pin when the build sends by reference (#3353), a datagram copied into one
 *        pbuf.
 *
 * A build compiles this TU or one of its twins, never two: see socket_send.hpp. The call goes
 * to the table directly, not through the socket seam's names, so it needs no routing.
 */
#include "raw_socket.hpp"
#include "socket_send.hpp"

namespace tr::net::detail {

ssize_t socket_send(int fd, const ::msghdr& msg, const send_pin_t* pin) noexcept {
    return raw::sendmsg(fd, &msg, msg.msg_flags & kSendMore, pin);
}

}  // namespace tr::net::detail
