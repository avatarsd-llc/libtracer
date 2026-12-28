/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief @ref tr::net::detail::socket_send and @ref tr::net::detail::socket_send_pinned over
 *        the lwip-raw block's descriptor table (#2149): a stream's write through its record's
 *        send side (`tcp_send.hpp`), by reference to the pin of a pinned one (#3353), a
 *        datagram copied into one pbuf.
 *
 * A build compiles this TU or one of its twins, never two: see socket_send.hpp. The call goes
 * to the table directly, not through the socket seam's names, so it needs no routing.
 */
#include "raw_socket.hpp"
#include "socket_send.hpp"

namespace tr::net::detail {

ssize_t socket_send(int fd, const ::msghdr& msg) noexcept {
    return raw::sendmsg(fd, &msg, msg.msg_flags & kSendMore);
}

/** @brief A pinned stream write: the record's send side holds @p pin 's bytes by reference
 *         until the peer acknowledges them (#3353). */
ssize_t socket_send_pinned(int fd, const ::msghdr& msg, const send_pin_t& pin) noexcept {
    return raw::sendmsg(fd, &msg, msg.msg_flags & kSendMore, &pin);
}

}  // namespace tr::net::detail
