/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwip-raw block's refusals on lwIP's Unix port built `NO_SYS` 1 (#2149): what the
 *        descriptor table answers by value, and what it drops and counts.
 *
 * - A full table refuses a socket (`EMFILE`), and a connection a listener has no record for is
 *   reset and counted on the listener, never queued in a buffer of the block's own.
 * - A datagram socket holds one datagram; one more is dropped and counted, in lwIP's memory.
 * - A family or type the block does not serve, an option it does not take, a blocking mode,
 *   `dup2` and a closed descriptor are each refused with their `errno`.
 */

#include <fcntl.h>
#include <lwip/init.h>
#include <netinet/tcp.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "libtracer/platform/socket.hpp"
#include "libtracer/platform/wait.hpp"
#include "raw_loop.hpp"
#include "raw_socket.hpp"
#include "test_support.hpp"

namespace {

using tr::net::ready_t;
using tr::net::wait_module_t;
using tr::testing::check;
using tr::testing::probe_t;
using tr::testing::pump;
using tr::testing::turn;

/** @brief 127.0.0.1, port @p port . */
sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

/** @brief @p fd bound to 127.0.0.1 and an ephemeral port, which it answers (0 on failure). */
std::uint16_t bind_loopback(int fd) {
    sockaddr_in a = loopback(0);
    socklen_t len = sizeof(a);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0)
        return 0;
    return ntohs(a.sin_port);
}

/** @brief The calls the block does not serve answer their `errno`. */
void calls_refused() {
    std::printf("calls refused by value:\n");
    check(::socket(AF_INET, SOCK_RAW, 0) == -1 && errno == EPROTONOSUPPORT,
          "a raw IPv4 socket: EPROTONOSUPPORT");
    check(tr::net::raw::socket(AF_INET6, SOCK_STREAM, 0) == -1 && errno == EAFNOSUPPORT,
          "another family, asked of the table: EAFNOSUPPORT");
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    check(tr::net::raw::owns(fd), "SOCK_NONBLOCK and SOCK_CLOEXEC are taken");
    check((::fcntl(fd, F_GETFL, 0) & O_NONBLOCK) != 0, "every descriptor is nonblocking");
    check(::fcntl(fd, F_SETFL, O_NONBLOCK) == 0, "... and may be set so");
    check(::fcntl(fd, F_SETFL, 0) == -1 && errno == EINVAL, "... but never blocking: EINVAL");
    const int one = 1;
    check(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0 &&
              ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0,
          "SO_REUSEADDR and TCP_NODELAY are taken");
    check(
        ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) == -1 && errno == ENOPROTOOPT,
        "another option: ENOPROTOOPT");
    int v = 0;
    socklen_t len = sizeof(v);
    check(::getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &len) == -1 && errno == ENOPROTOOPT,
          "any read of an option but SO_ERROR: ENOPROTOOPT");
    std::array<char, 4> buf{};
    check(::recv(fd, buf.data(), buf.size(), 0) == -1 && errno == EAGAIN,
          "a read with nothing queued: EAGAIN, never a wait");
    check(::accept(fd, nullptr, nullptr) == -1 && errno == EBADF, "accept on no listener: EBADF");
    check(::dup2(fd, 0) == -1 && errno == EBADF && ::dup2(0, fd) == -1 && errno == EBADF,
          "dup2 naming a table descriptor: EBADF, as lwIP has none");
    check(::close(fd) == 0, "the socket closes");
    check(::recv(fd, buf.data(), buf.size(), 0) == -1 && errno == EBADF && ::close(fd) == -1 &&
              errno == EBADF,
          "a closed descriptor: EBADF");
}

/** @brief A full table refuses a socket; a connection with no record is reset and counted. */
void table_full() {
    std::printf("a full table:\n");
    wait_module_t m;
    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    const std::uint16_t port = bind_loopback(lfd);
    check(port != 0 && ::listen(lfd, 4) == 0, "a listener");
    const int dfd = ::socket(AF_INET, SOCK_STREAM, 0);
    // Every other record taken, so the connection the listener takes finds none.
    std::array<int, tr::net::raw::kSockets> fill{};
    std::size_t filled = 0;
    while (filled < fill.size() && (fill[filled] = ::socket(AF_INET, SOCK_DGRAM, 0)) >= 0) ++filled;
    check(tr::net::raw::in_use() == tr::net::raw::kSockets, "the table is full");
    check(::socket(AF_INET, SOCK_DGRAM, 0) == -1 && errno == EMFILE,
          "one socket more: EMFILE, and nobody evicted");
    const sockaddr_in to = loopback(port);
    probe_t dp(dfd);
    check(m.attach(dp.src), "a dial is attached");
    check(::connect(dfd, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == -1 &&
              errno == EINPROGRESS,
          "it dials the listener");
    check(pump(m, [&] { return dp.saw(ready_t::HANGUP); }),
          "the listener has no record for the connection, so lwIP resets it");
    check(tr::net::raw::stats(lfd).refused == 1, "... counted on the listener");
    check(::accept(lfd, nullptr, nullptr) == -1 && errno == EAGAIN, "nothing is queued");
    m.detach(dp.src);
    for (std::size_t i = 0; i < filled; ++i) (void)::close(fill[i]);
    (void)::close(dfd);

    // With room again, the next connection is queued; closing the listener resets it.
    const int d2 = ::socket(AF_INET, SOCK_STREAM, 0);
    probe_t p2(d2);
    check(m.attach(p2.src), "a second dial is attached");
    m.want_write(p2.src, true);
    (void)::connect(d2, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    check(pump(m, [&] { return p2.saw(ready_t::WRITE); }), "with a record free it connects");
    for (int i = 0; i < 20; ++i) turn(m);
    check(tr::net::raw::in_use() == 3, "the listener queued it on a record of its own");
    check(::close(lfd) == 0, "the listener closes with it still queued");
    m.want_write(p2.src, false);
    p2.reset();
    check(pump(m, [&] { return p2.saw(ready_t::HANGUP); }),
          "... which resets the queued connection");
    m.detach(p2.src);
    (void)::close(d2);
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");
}

/** @brief A datagram socket holds one datagram; the next is dropped and counted. */
void one_datagram_held() {
    std::printf("one datagram held:\n");
    wait_module_t m;
    const int rx = ::socket(AF_INET, SOCK_DGRAM, 0);
    const int tx = ::socket(AF_INET, SOCK_DGRAM, 0);
    const std::uint16_t rport = bind_loopback(rx);
    const std::uint16_t tport = bind_loopback(tx);
    check(rport != 0 && tport != 0, "two datagram sockets are bound");
    probe_t rp(rx);
    check(m.attach(rp.src), "the receiver is attached");
    const sockaddr_in to = loopback(rport);
    const char first[] = "first datagram";
    const char second[] = "second";
    check(::sendto(tx, first, sizeof(first), 0, reinterpret_cast<const sockaddr*>(&to),
                   sizeof(to)) == static_cast<ssize_t>(sizeof(first)),
          "one datagram is sent");
    check(pump(m, [&] { return rp.saw(ready_t::READ); }),
          "its arrival makes the receiver readable");
    check(::sendto(tx, second, sizeof(second), 0, reinterpret_cast<const sockaddr*>(&to),
                   sizeof(to)) == static_cast<ssize_t>(sizeof(second)),
          "a second is sent while the first is unread");
    check(pump(m, [&] { return tr::net::raw::stats(rx).dropped == 1; }),
          "it is dropped, counted: the receiver holds one");
    std::array<char, 5> small{};
    iovec v{small.data(), small.size()};
    sockaddr_in from{};
    msghdr msg{};
    msg.msg_name = &from;
    msg.msg_namelen = sizeof(from);
    msg.msg_iov = &v;
    msg.msg_iovlen = 1;
    check(::recvmsg(rx, &msg, MSG_PEEK) == static_cast<ssize_t>(small.size()) &&
              (msg.msg_flags & MSG_TRUNC) != 0,
          "a short read of it sets MSG_TRUNC");
    check(ntohs(from.sin_port) == tport && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK),
          "... and names its source");
    std::array<char, 32> big{};
    check(::recv(rx, big.data(), big.size(), 0) == static_cast<ssize_t>(sizeof(first)) &&
              std::strcmp(big.data(), first) == 0,
          "MSG_PEEK left it; the read takes the first datagram whole");
    check(::recv(rx, big.data(), big.size(), 0) == -1 && errno == EAGAIN, "the second is gone");
    check(::connect(tx, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == 0 &&
              ::send(tx, second, sizeof(second), 0) == static_cast<ssize_t>(sizeof(second)),
          "a connected datagram socket sends to its peer");
    check(pump(m,
               [&] {
                   return ::recv(rx, big.data(), big.size(), 0) ==
                          static_cast<ssize_t>(sizeof(second));
               }),
          "... which receives it");
    std::printf("    [diag] rx ready %u dropped %u, tx ready %u, in use %zu\n",
                tr::net::raw::ready_of(rx, true, false), tr::net::raw::stats(rx).dropped,
                tr::net::raw::ready_of(tx, true, false), tr::net::raw::in_use());
    check(::shutdown(rx, SHUT_RDWR) == 0 && ::recv(rx, big.data(), big.size(), 0) == 0,
          "a shut datagram socket reads end of stream");
    m.detach(rp.src);
    (void)::close(rx);
    (void)::close(tx);
    check(tr::net::raw::in_use() == 0, "every record is free again");
}

}  // namespace

int main() {
    std::printf("== #2149: the lwip-raw block's refusals, NO_SYS 1 ==\n");
    lwip_init();
    calls_refused();
    table_full();
    one_datagram_held();
    return tr::testing::summary("lwip_raw_refusal_test");
}
