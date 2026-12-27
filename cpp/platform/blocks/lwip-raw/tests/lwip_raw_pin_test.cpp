/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwip-raw block's pinned writes on lwIP's Unix port built `NO_SYS` 1 (#2149, #3353):
 *        a descriptor record's send side holds a frame by reference until the peer acknowledges
 *        it, and a record closed with pins held stays until lwIP's callbacks free it.
 *
 * Each case writes through `socket_send_pinned`, the socket write a build that sends by
 * reference calls, with a frame whose pin counts its references, and drives the main loop to a
 * state, never for a time:
 *
 * - a close with the pin held keeps the record (its descriptor answers `EBADF`), and the ACK
 *   frees it from inside lwIP's sent callback and drops the reference;
 * - a close with the pin held, then a reset from the peer, frees it from the error callback,
 *   with the reference dropped once;
 * - a frame larger than the send buffer goes in pieces, each resumed when the wait pass reports
 *   the stream writable, and arrives whole.
 */

#include <lwip/init.h>
#include <lwip/opt.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "libtracer/platform/socket.hpp"
#include "libtracer/platform/wait.hpp"
#include "raw_loop.hpp"
#include "raw_socket.hpp"
#include "send_pin.hpp"
#include "socket_send.hpp"
#include "test_support.hpp"

namespace {

using tr::net::ready_t;
using tr::net::wait_module_t;
using tr::net::detail::send_pin_t;
using tr::testing::check;
using tr::testing::probe_t;
using tr::testing::pump;
using tr::testing::turn;

/** @brief A frame the egress would share, with a counted reference: 1 is the writer's own. */
struct frame_t {
    std::vector<std::uint8_t> bytes; /**< @brief The wire bytes. */
    int refs = 1;                    /**< @brief References held: the writer's and each run's. */
    int releases = 0;                /**< @brief Releases seen. */

    /** @brief A frame of @p n bytes, each its index times 13. */
    explicit frame_t(std::size_t n) : bytes(n) {
        for (std::size_t i = 0; i < n; ++i) bytes[i] = static_cast<std::uint8_t>(i * 13U);
    }
    /** @brief The pin a write of this frame carries. */
    [[nodiscard]] send_pin_t pin() noexcept {
        return send_pin_t{.owner = this,
                          .retain = [](void* o) noexcept { ++static_cast<frame_t*>(o)->refs; },
                          .release =
                              [](void* o) noexcept {
                                  auto& f = *static_cast<frame_t*>(o);
                                  --f.refs;
                                  ++f.releases;
                              }};
    }
    /** @brief Write the frame from @p off by reference on @p fd : what the socket write took. */
    ssize_t write_from(int fd, std::size_t off) noexcept {
        iovec v{bytes.data() + off, bytes.size() - off};
        msghdr msg{};
        msg.msg_iov = &v;
        msg.msg_iovlen = 1;
        const send_pin_t p = pin();
        return tr::net::detail::socket_send_pinned(fd, msg, p);
    }
};

/** @brief 127.0.0.1, port @p port . */
sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

/** @brief A connected pair over loopback: the dial, the accepted end and their listener. */
struct pair_t {
    int lfd = -1; /**< @brief The listener. */
    int dfd = -1; /**< @brief The dial. */
    int afd = -1; /**< @brief The accepted end. */
};

/** @brief Listen, dial and accept, turning @p m until each holds. */
pair_t connect_pair(wait_module_t& m) {
    pair_t p;
    p.lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = loopback(0);
    socklen_t len = sizeof(a);
    const bool listening = ::bind(p.lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
                           ::listen(p.lfd, 4) == 0 &&
                           ::getsockname(p.lfd, reinterpret_cast<sockaddr*>(&a), &len) == 0;
    p.dfd = ::socket(AF_INET, SOCK_STREAM, 0);
    const bool dialling =
        ::connect(p.dfd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == -1 &&
        errno == EINPROGRESS;
    check(listening && dialling &&
              pump(m, [&] { return (p.afd = ::accept(p.lfd, nullptr, nullptr)) >= 0; }) &&
              pump(m, [&] { return tr::net::raw::ready_of(p.dfd, false, true) != 0; }),
          "a connection is up");
    return p;
}

/** @brief Read whatever @p fd holds into @p got . */
void drain(int fd, std::vector<std::uint8_t>& got) {
    std::array<std::uint8_t, 2048> buf{};
    for (ssize_t n = 0; (n = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT)) > 0;)
        got.insert(got.end(), buf.begin(), buf.begin() + n);
}

/** @brief A close with the pin held keeps the record; the peer's ACK frees it. */
void close_held_freed_by_ack() {
    std::printf("a close with a pin held, freed by the ACK:\n");
    wait_module_t m;
    pair_t p = connect_pair(m);
    const std::size_t open = tr::net::raw::in_use();
    frame_t f(1024);
    check(f.write_from(p.dfd, 0) == 1024 && f.refs == 2,
          "a 1 KiB frame is queued by reference: its run holds one reference");
    check(::close(p.dfd) == 0, "the dial closes before the peer acknowledges it");
    check(tr::net::raw::in_use() == open && f.refs == 2,
          "its record stays, closing, while the run is pinned");
    check(::send(p.dfd, "x", 1, 0) == -1 && errno == EBADF,
          "its descriptor answers EBADF: closed for the application");
    check(pump(m, [&] { return f.refs == 1; }),
          "the ACK releases the run, from inside lwIP's sent callback");
    check(f.releases == 1 && tr::net::raw::in_use() == open - 1,
          "... once, and the closing record is free with it");
    std::vector<std::uint8_t> got;
    std::array<std::uint8_t, 4> tail{};
    check(pump(m,
               [&] {
                   drain(p.afd, got);
                   return got.size() == f.bytes.size() &&
                          ::recv(p.afd, tail.data(), tail.size(), MSG_DONTWAIT) == 0;
               }),
          "the peer reads the frame, then the FIN");
    check(got == f.bytes, "byte for byte");
    (void)::close(p.afd);
    (void)::close(p.lfd);
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");
}

/** @brief A close with the pin held, then a reset: the error callback frees the record. */
void close_held_freed_by_reset() {
    std::printf("a close with a pin held, freed by a reset:\n");
    wait_module_t m;
    pair_t p = connect_pair(m);
    check(::send(p.dfd, "u", 1, 0) == 1 &&
              pump(m, [&] { return tr::net::raw::ready_of(p.afd, true, false) != 0; }),
          "the peer holds a byte it never reads");
    const std::size_t open = tr::net::raw::in_use();
    frame_t f(1024);
    check(f.write_from(p.dfd, 0) == 1024 && f.refs == 2, "a 1 KiB frame is queued by reference");
    check(::close(p.dfd) == 0 && tr::net::raw::in_use() == open,
          "the dial closes with the run pinned, its record kept");
    check(::close(p.afd) == 0,
          "the peer closes with a byte unread, before the frame reaches it: lwIP resets");
    check(pump(m, [&] { return f.refs == 1; }),
          "the reset releases the run, from the error callback");
    check(f.releases == 1, "... once");
    check(tr::net::raw::in_use() == 1, "the closing record is free with it; the listener remains");
    (void)::close(p.lfd);
    check(tr::net::raw::in_use() == 0, "every record is free again");
}

/** @brief A frame larger than the send buffer, resumed each time the wait pass reports the
 *         stream writable, arrives whole. */
void large_frame_resumed_by_the_pass() {
    std::printf("a frame larger than the send buffer, resumed by the wait pass:\n");
    wait_module_t m;
    pair_t p = connect_pair(m);
    probe_t dp(p.dfd);
    check(m.attach(dp.src), "the dial is attached");
    frame_t f(16384);
    std::size_t off = 0;
    std::vector<std::uint8_t> got;
    int pieces = 0;
    m.want_write(dp.src, true);
    check(pump(m,
               [&] {
                   if (dp.saw(ready_t::WRITE) && off < f.bytes.size()) {
                       dp.reset();
                       const ssize_t n = f.write_from(p.dfd, off);
                       if (n > 0) {
                           off += static_cast<std::size_t>(n);
                           ++pieces;
                       }
                   }
                   drain(p.afd, got);
                   return got.size() == f.bytes.size();
               }),
          "the frame goes in pieces as the send buffer frees, and the peer reads it whole");
    check(pieces > 1 && f.bytes.size() > static_cast<std::size_t>(TCP_SND_BUF),
          "... more than one piece, since it is larger than the send buffer");
    check(got == f.bytes, "byte for byte");
    check(pump(m, [&] { return f.refs == 1; }) && f.releases >= 1,
          "every run is released once the peer acknowledges it");
    m.detach(dp.src);
    (void)::close(p.dfd);
    (void)::close(p.afd);
    (void)::close(p.lfd);
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");
}

}  // namespace

int main() {
    std::printf("== #2149: the lwip-raw block's pinned writes, NO_SYS 1 ==\n");
    lwip_init();
    close_held_freed_by_ack();
    close_held_freed_by_reset();
    large_frame_resumed_by_the_pass();
    return tr::testing::summary("lwip_raw_pin_test");
}
