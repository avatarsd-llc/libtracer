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
 *
 * It also holds @ref tr::net::detail::set_nodelay , the one setter of the stream-socket
 * option the TCP link and the HTTP responder take, on either socket layer.
 */
#pragma once

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>

namespace tr::net::detail {

/**
 * @brief Write @p msg on @p fd without waiting, as one call.
 *
 * `msg.msg_flags`, which `sendmsg(2)` ignores, carries one input: @ref kSendMore asks the
 * socket layer to hold the bytes for a write that follows at once (`MSG_MORE`); the next write
 * without it sends them all. Every other bit is ignored. A caller zero-initialises its `msghdr`
 * (`msghdr msg{};`), so a field it does not set holds no stray hint.
 *
 * One entry goes out through `send(2)`, or `sendto(2)` when @p msg names an address, which
 * skips the kernel's msghdr and iovec copy-in; more go out through `sendmsg(2)`. Ancillary data
 * is not supported.
 * @return The bytes the socket took, or -1 with `errno` set, as the call returned it.
 */
ssize_t socket_send(int fd, const ::msghdr& msg) noexcept;

#ifdef MSG_MORE
/** @brief The hold-for-more hint @ref socket_send reads from `msg_flags`: `MSG_MORE`. */
inline constexpr int kSendMore = MSG_MORE;
#else
/** @brief No `MSG_MORE` in this socket layer: every write goes out as it is. */
inline constexpr int kSendMore = 0;
#endif

/**
 * @brief Turn Nagle's algorithm off on stream socket @p fd .
 *
 * A write must then not wait behind the peer's ACK of the one before it: against a peer that
 * delays its ACKs, that costs tens of milliseconds per exchange. Set on every socket the TCP
 * link accepts or dials, and on every connection the HTTP responder adopts. A WebSocket
 * session keeps Nagle's algorithm, which merges a burst of small frames into full segments.
 */
inline void set_nodelay(int fd) noexcept {
    const int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

}  // namespace tr::net::detail
