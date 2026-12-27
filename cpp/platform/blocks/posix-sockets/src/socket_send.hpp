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
 * option the TCP and WebSocket links and the HTTP responder take, on either socket layer.
 */
#pragma once

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <algorithm>
#include <cstddef>

#include "send_pin.hpp"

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
 *
 * A stream's entries each hold bytes (#3235): lwIP's TCP write fails the call at an entry
 * with no base, even an empty one, after the entries before it are queued, so every caller
 * leaves out its empty ones; the host's socket write asserts it, so the test suites catch a
 * caller that does not. A datagram may carry empty
 * entries: lwIP's datagram write copies them into one buffer and takes an empty one.
 * @return The bytes the socket took, or -1 with `errno` set, as the call returned it. lwIP can
 *         answer -1 after queueing part of the bytes when the connection itself fails under
 *         the write (no route, or closed); a stream so failed is not written again.
 *
 */
ssize_t socket_send(int fd, const ::msghdr& msg) noexcept;

/**
 * @brief @ref socket_send for a stream write whose bytes @p pin owns, which the socket layer
 *        may hold by reference until the peer acknowledges them (send_pin.hpp, #3353).
 *
 * Referenced only by a build that sends by reference (`LIBTRACER_SEND_BY_REF_MIN`), so a
 * default build carries no call to it. A socket layer that sends by reference defines it (the
 * lwip-raw block, #2149). The host's socket write defines it as a copy, so a host build can run
 * the by-reference path's framing; lwIP's socket layer does not, so a chip build that turns the
 * policy on without lwip-raw fails to link.
 */
ssize_t socket_send_pinned(int fd, const ::msghdr& msg, const send_pin_t& pin) noexcept;

#ifdef MSG_MORE
/** @brief The hold-for-more hint @ref socket_send reads from `msg_flags`: `MSG_MORE`. */
inline constexpr int kSendMore = MSG_MORE;
#else
/** @brief No `MSG_MORE` in this socket layer: every write goes out as it is. */
inline constexpr int kSendMore = 0;
#endif

/**
 * @brief @ref socket_send 's precondition: a stream's entries each hold bytes (#3235).
 *        Asserted by the host's socket write; a datagram may carry empty ones.
 */
[[nodiscard]] inline bool entries_hold_bytes(const ::msghdr& msg) noexcept {
    const auto* const first = static_cast<const ::iovec*>(msg.msg_iov);
    return msg.msg_name != nullptr || std::all_of(first, first + msg.msg_iovlen,
                                                  [](const ::iovec& v) { return v.iov_len != 0; });
}

/**
 * @brief Turn Nagle's algorithm off on stream socket @p fd .
 *
 * A write must then not wait behind the peer's ACK of the one before it: against a peer that
 * delays its ACKs, that costs tens of milliseconds per exchange. Set on every socket the TCP
 * and WebSocket links accept or dial, and on every connection the HTTP responder adopts. A
 * burst of small frames then goes out one segment per frame unless its producer holds every
 * write but the last for the one that follows (@ref tr::net::more_follows_t, #3225, which a
 * stream link's write passes on as @ref kSendMore): Linux then merges the burst into full
 * segments, and its last write sends them. lwIP holds nothing for the hint, so there each
 * write still leaves at once.
 */
inline void set_nodelay(int fd) noexcept {
    const int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

}  // namespace tr::net::detail
