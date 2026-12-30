/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwip-raw block's descriptor table (#2149): the BSD socket calls the links and the
 *        stream endpoint make, answered over lwIP's raw pcbs, and the readiness the block's
 *        wait adapter reads.
 *
 * One block, `cpp/platform/blocks/lwip-raw`, fills both the `socket` and the `wait` seam over
 * raw pcbs, so the links and `posix_endpoint` stay unchanged: they call `socket`, `recvmsg`,
 * `close` through the seam's names, and the platform routes a descriptor of this table to the
 * calls below (on a Linux host the linker's `--wrap`, `lwip_raw_dispatch.cpp`). Everything runs
 * under lwIP's core: with `NO_SYS` 1 that is the application's main loop, which feeds lwIP
 * (`netif_poll_all`, `sys_check_timeouts`), makes these calls and runs the wait module's pass,
 * all on one executor. No lock, no doorbell, no timer, no clock read.
 *
 * **The table.** `LIBTRACER_LWIP_RAW_SOCKETS` records, a compile-time setting, never grown;
 * descriptor `kFdBase + i` names record `i`. A record holds its pcb, what lwIP delivered to it
 * and its TCP send side (`tcp_send.hpp`, #3353), whose pins the connection pays for. A
 * connection a listener takes is given a record at once, in lwIP's accept callback, and waits
 * on the listener's queue until `accept` hands it out; with no record free it is refused
 * (lwIP resets it) and counted on the listener.
 *
 * **Receiver pays, in lwIP's memory.** TCP: what arrives stays queued as lwIP's own pbuf chain
 * on the record, and the window reopens (`tcp_recved`) only as `recv` takes bytes out, so a
 * reader that stops reading closes the peer's window: backpressure with no library buffer.
 * UDP: a record holds at most one datagram; one that arrives while it is held is dropped and
 * counted.
 *
 * **Where readiness changes.** lwIP's raw callbacks (`tcp_recv`, `tcp_sent`, `tcp_err`,
 * `tcp_accept`, the connect completion, `udp_recv`) and the calls below change a record, and
 * @ref tr::net::raw::ready_of reads it; the wait adapter asks on every pass, so the module is
 * level-triggered as the other adapters are.
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "libtracer/platform/socket.hpp"

#ifndef LIBTRACER_LWIP_RAW_SOCKETS
/** @brief The default descriptor table size: listeners, connections and datagram sockets. */
#define LIBTRACER_LWIP_RAW_SOCKETS 8
#endif

namespace tr::net::detail {
struct send_pin_t;
}  // namespace tr::net::detail

namespace tr::net::raw {

/** @brief Records in the descriptor table, the build's `LIBTRACER_LWIP_RAW_SOCKETS`. */
inline constexpr std::size_t kSockets = LIBTRACER_LWIP_RAW_SOCKETS;
static_assert(kSockets >= 1 && kSockets <= 255, "LIBTRACER_LWIP_RAW_SOCKETS: 1..255 records");

/** @brief The first descriptor: record `i` is `kFdBase + i`. Past every descriptor a host
 *         process opens of its own, so a host build tells the table's from the C library's by
 *         number, as lwIP's `LWIP_SOCKET_OFFSET` does. */
inline constexpr int kFdBase = 0x4000;

/** @brief Whether @p fd is in the table's range, open or not: the calls below answer it. */
[[nodiscard]] constexpr bool owns(int fd) noexcept {
    return fd >= kFdBase && fd < kFdBase + static_cast<int>(kSockets);
}

/**
 * @brief A nonblocking `AF_INET` socket: `SOCK_STREAM` or `SOCK_DGRAM` (`SOCK_NONBLOCK` and
 *        `SOCK_CLOEXEC` taken and ignored: every descriptor is nonblocking).
 * @retval -1 `EAFNOSUPPORT` for another family, `EPROTONOSUPPORT` for another type, `EMFILE`
 *         with every record taken, `ENOBUFS` when lwIP has no pcb.
 */
int socket(int domain, int type, int protocol) noexcept;
/** @brief `bind(2)` on the record's pcb; port 0 takes an ephemeral one. */
int bind(int fd, const ::sockaddr* addr, ::socklen_t len) noexcept;
/** @brief `listen(2)`: the pcb becomes a listener with lwIP's backlog @p backlog . */
int listen(int fd, int backlog) noexcept;
/** @brief `accept(2)`: the oldest connection queued on the listener, or -1 `EAGAIN`. */
int accept(int fd, ::sockaddr* addr, ::socklen_t* len) noexcept;
/** @brief `connect(2)`: a TCP dial answers -1 `EINPROGRESS` and completes as writable; a
 *         datagram socket's connect sets its peer. */
int connect(int fd, const ::sockaddr* addr, ::socklen_t len) noexcept;
/** @brief `shutdown(2)`: `SHUT_RD` makes reads answer end of stream, `SHUT_WR` sends a TCP
 *         FIN; the pcb stays until `close`. */
int shutdown(int fd, int how) noexcept;
/**
 * @brief `close(2)`: the descriptor is free at once, its record once lwIP no longer names it.
 *
 * A TCP connection closes gracefully through its send side (`tcp_send.hpp`): with bytes still
 * pinned by reference the record stays until the peer acknowledges them or lwIP's error
 * callback frees them, and only then serves another descriptor. A listener resets the
 * connections still queued on it.
 */
int close(int fd) noexcept;
/** @brief `recvmsg(2)` with `MSG_PEEK` and `MSG_DONTWAIT` (every read is nonblocking); a
 *         datagram longer than the entries sets `MSG_TRUNC` in `msg_flags`. */
::ssize_t recvmsg(int fd, ::msghdr* msg, int flags) noexcept;
/** @brief `sendmsg(2)` with `MSG_MORE` and `MSG_DONTWAIT`, never waiting: TCP through the
 *         record's send side (`tcp_send.hpp`, #3353), by reference to @p pin 's owner when
 *         one is given (the socket write's, send_pin.hpp), else by copy; a datagram copied into
 *         one pbuf, any pin ignored. */
::ssize_t sendmsg(int fd, const ::msghdr* msg, int flags,
                  const detail::send_pin_t* pin = nullptr) noexcept;
/** @brief `getsockopt(2)`: `SO_ERROR` alone, the error that failed the socket (kept, not
 *         cleared). */
int getsockopt(int fd, int level, int name, void* val, ::socklen_t* len) noexcept;
/** @brief `setsockopt(2)`: `SO_REUSEADDR` and `TCP_NODELAY`; any other answers
 *         `ENOPROTOOPT`. */
int setsockopt(int fd, int level, int name, const void* val, ::socklen_t len) noexcept;
/** @brief `getsockname(2)`: the pcb's local address and port. */
int getsockname(int fd, ::sockaddr* addr, ::socklen_t* len) noexcept;
/** @brief `getpeername(2)`: a connected pcb's remote address and port, else `ENOTCONN`. */
int getpeername(int fd, ::sockaddr* addr, ::socklen_t* len) noexcept;
/** @brief `fcntl(2)`: `F_GETFL` answers `O_RDWR | O_NONBLOCK`; `F_SETFL` takes `O_NONBLOCK`
 *         and refuses to clear it (`EINVAL`), as no descriptor here can block. */
int fcntl(int fd, int cmd, int arg) noexcept;

/**
 * @brief The `tr::net::ready_t` bits @p fd holds for what its source waits on: readable while
 *        bytes, a datagram, a queued connection or the end of the stream wait to be read,
 *        writable while a connected stream has send room (a datagram socket always), and both
 *        with `HANGUP` once the socket failed. A descriptor that is not open reports
 *        `HANGUP`, which its read confirms; one that waits on nothing hears nothing.
 */
[[nodiscard]] std::uint8_t ready_of(int fd, bool want_read, bool want_write) noexcept;

/**
 * @brief One record's counters (`cpp/core/STYLE.md` §Introspection), monotonic since the
 *        descriptor opened and read under lwIP's core, as their writer runs.
 */
struct stats_t {
    std::uint32_t refused; /**< @brief A listener's connections reset with no record free. */
    std::uint32_t dropped; /**< @brief Datagrams dropped while one was already held. */
};

/** @brief @p fd 's counters; zero for a descriptor that is not open. */
[[nodiscard]] stats_t stats(int fd) noexcept;

/** @brief Records held now, open descriptors and closed ones lwIP still names: the table's
 *         `in_use`, out of @ref kSockets . */
[[nodiscard]] std::size_t in_use() noexcept;

}  // namespace tr::net::raw
