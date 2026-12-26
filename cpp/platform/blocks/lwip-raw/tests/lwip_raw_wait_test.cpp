/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lwip-raw block's wait contract on lwIP's Unix port built `NO_SYS` 1 (#2149):
 *        readiness from lwIP's raw callbacks (a connect, an accept, a receive, an ACK, a FIN, a
 *        reset), level-triggered passes, detach and stop, and teardown, all through the socket
 *        seam's BSD names on one main loop.
 *
 * Both ends of every connection live in this process, over lwIP's loopback interface at
 * 127.0.0.1, and every call goes through the seam's names (`socket`, `connect`, `recv`), which
 * the host build routes to the block's descriptor table, as the links and the stream endpoint
 * make them.
 */

#include <fcntl.h>
#include <lwip/init.h>
#include <lwip/opt.h>

#include <array>
#include <cerrno>
#include <chrono>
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
using tr::net::wait_source_t;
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

/** @brief A listener on 127.0.0.1 and an ephemeral port, which @p port receives. */
int listener(std::uint16_t& port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a = loopback(0);
    socklen_t len = sizeof(a);
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 ||
        ::listen(fd, 4) != 0 || ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0)
        return -1;
    port = ntohs(a.sin_port);
    return fd;
}

/** @brief A dial to 127.0.0.1:@p port , under way; -1 unless connect answered EINPROGRESS. */
int dial(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const sockaddr_in a = loopback(port);
    const int r = ::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
    return fd >= 0 && r == -1 && errno == EINPROGRESS ? fd : -1;
}

/** @brief Print what the table holds for @p fd , for a failure's log. */
void dump(const char* what, int fd) {
    const auto st = tr::net::raw::stats(fd);
    std::printf("    [diag] %s: fd %d, records in use %zu, ready %u, refused %u, dropped %u\n",
                what, fd, tr::net::raw::in_use(), tr::net::raw::ready_of(fd, true, true),
                st.refused, st.dropped);
}

/** @brief The pass reads no timeout and waits for nothing; a stopped module answers false. */
void pass_waits_for_nothing() {
    std::printf("a pass on the main loop:\n");
    wait_module_t m;
    check(m.ok(), "the module opens with nothing to open");
    const auto t0 = std::chrono::steady_clock::now();
    check(m.run_once(wait_module_t::kWaitForever), "a pass with nothing attached answers true");
    check(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1),
          "... at once: the longest timeout is not waited out, as nothing could end a wait");
    probe_t not_ours(0);
    check(!m.attach(not_ours.src), "a descriptor outside the table is refused at attach");
    m.stop();
    check(!m.run_once(0), "a stopped module's pass answers false");
}

/** @brief Connect, accept, receive and FIN, each reported by the pass that follows it. */
void readiness_from_callbacks() {
    std::printf("readiness from lwIP's callbacks:\n");
    wait_module_t m;
    std::uint16_t port = 0;
    const int lfd = listener(port);
    check(lfd >= 0 && tr::net::raw::owns(lfd), "a listener is a descriptor of the table");
    probe_t lp(lfd);
    check(m.attach(lp.src), "the listener is attached");
    check(!m.attach(lp.src), "... once: a second attach of it is refused");

    const int dfd = dial(port);
    check(dfd >= 0, "a dial answers EINPROGRESS");
    probe_t dp(dfd);
    check(m.attach(dp.src), "the dial is attached");
    m.want_write(dp.src, true);
    check(pump(m, [&] { return dp.saw(ready_t::WRITE); }),
          "the connect's completion makes the dial writable");
    int err = -1;
    socklen_t elen = sizeof(err);
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    check(::getsockopt(dfd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0 &&
              ::getpeername(dfd, reinterpret_cast<sockaddr*>(&peer), &plen) == 0 &&
              ntohs(peer.sin_port) == port,
          "... with no error, and the listener as its peer: the stream endpoint's dial check");
    m.want_write(dp.src, false);

    check(pump(m, [&] { return lp.saw(ready_t::READ); }), "the accept makes the listener readable");
    const int afd = ::accept(lfd, nullptr, nullptr);
    check(afd >= 0 && afd != dfd, "accept hands out the queued connection");
    check(::accept(lfd, nullptr, nullptr) == -1 && errno == EAGAIN,
          "... and then answers EAGAIN, the queue empty");
    probe_t ap(afd);
    check(m.attach(ap.src), "the accepted connection is attached");
    turn(m);
    check(ap.fires == 0, "a quiet connection is not fired");

    const char hello[] = "hello";
    check(::send(dfd, hello, 5, MSG_DONTWAIT) == 5, "the dial writes 5 bytes");
    check(pump(m, [&] { return ap.saw(ready_t::READ); }),
          "the receive makes the other end readable");
    ap.reset();
    turn(m);
    turn(m);
    check(ap.fires >= 2, "level-triggered: unread bytes fire every pass with no new event");
    std::array<char, 8> buf{};
    check(::recv(afd, buf.data(), buf.size(), MSG_PEEK) == 5 &&
              std::memcmp(buf.data(), hello, 5) == 0,
          "MSG_PEEK reads the bytes and leaves them");
    check(::recv(afd, buf.data(), buf.size(), MSG_DONTWAIT) == 5 &&
              std::memcmp(buf.data(), hello, 5) == 0,
          "recv takes them");
    check(::recv(afd, buf.data(), buf.size(), MSG_DONTWAIT) == -1 && errno == EAGAIN,
          "... and then answers EAGAIN");
    turn(m);
    ap.reset();
    turn(m);
    check(ap.fires == 0, "a drained connection is not fired again");

    m.pause_reads(ap.src, true);
    check(::send(dfd, hello, 5, 0) == 5, "the dial writes again");
    // Nagle holds the second write until the first is acknowledged: turn until it is queued.
    check(pump(m, [&] { return tr::net::raw::ready_of(afd, true, false) != 0; }),
          "the bytes arrive");
    check(ap.fires == 0, "a source whose reads are paused is not fired for bytes");
    m.pause_reads(ap.src, false);
    turn(m);
    check(ap.saw(ready_t::READ), "... and is, at the first pass after its reads resume");
    check(::recv(afd, buf.data(), buf.size(), 0) == 5, "the bytes are read");

    check(::shutdown(dfd, SHUT_WR) == 0, "the dial shuts its write side");
    ap.reset();
    check(pump(m, [&] { return ap.saw(ready_t::READ); }), "the FIN makes the other end readable");
    check(::recv(afd, buf.data(), buf.size(), 0) == 0, "... and its read answers end of stream");

    m.detach(ap.src);
    ap.reset();
    turn(m);
    check(ap.fires == 0, "a detached source is never fired, end of stream pending or not");
    m.detach(ap.src);  // a second detach is a no-op
    m.detach(dp.src);
    m.detach(lp.src);
    check(::close(afd) == 0 && ::close(dfd) == 0 && ::close(lfd) == 0, "every descriptor closes");
    check(::close(afd) == -1 && errno == EBADF, "a closed descriptor answers EBADF");
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");
}

/** @brief A full send buffer is not writable; the ACK that frees it is (readiness on sent). A
 *         reader that stops closes the window: the sender's bytes wait in lwIP, not here. */
void readiness_on_sent() {
    std::printf("readiness on sent, and the receiver's window:\n");
    wait_module_t m;
    std::uint16_t port = 0;
    const int lfd = listener(port);
    check(lfd >= 0, "a listener");
    const int dfd = dial(port);
    probe_t dp(dfd);
    check(m.attach(dp.src), "the dial is attached");
    m.want_write(dp.src, true);
    check(pump(m, [&] { return dp.saw(ready_t::WRITE); }), "the dial connects");
    int afd = -1;
    check(pump(m, [&] { return (afd = ::accept(lfd, nullptr, nullptr)) >= 0; }), "it is accepted");
    if (afd < 0) {
        dump("listener", lfd);
        dump("dial", dfd);
    }

    std::array<std::uint8_t, 1024> chunk{};
    std::size_t sent = 0;
    ssize_t n = 0;
    while ((n = ::send(dfd, chunk.data(), chunk.size(), MSG_DONTWAIT)) > 0)
        sent += static_cast<std::size_t>(n);
    check(n == -1 && errno == EAGAIN && sent >= static_cast<std::size_t>(TCP_SND_BUF),
          "the dial writes until its send buffer is full, then answers EAGAIN");
    dp.reset();
    (void)m.run_once(0);
    check(!dp.saw(ready_t::WRITE), "a full send buffer is not writable");
    check(pump(m, [&] { return dp.saw(ready_t::WRITE); }),
          "the ACK that frees it makes the dial writable, with the reader not reading");

    // Keep writing, never reading, until the window is closed: the bytes wait in lwIP's queues.
    for (int i = 0; i < 200; ++i) {
        while ((n = ::send(dfd, chunk.data(), chunk.size(), MSG_DONTWAIT)) > 0)
            sent += static_cast<std::size_t>(n);
        turn(m);
    }
    std::size_t got = 0;
    std::array<std::uint8_t, 2048> sink{};
    while ((n = ::recv(afd, sink.data(), sink.size(), MSG_DONTWAIT)) > 0)
        got += static_cast<std::size_t>(n);
    check(got >= static_cast<std::size_t>(TCP_WND - TCP_MSS) &&
              got <= static_cast<std::size_t>(TCP_WND),
          "a reader that stops holds at most its window: backpressure, no library buffer");
    check(pump(m,
               [&] {
                   while ((n = ::recv(afd, sink.data(), sink.size(), MSG_DONTWAIT)) > 0)
                       got += static_cast<std::size_t>(n);
                   return got == sent;
               }),
          "reading reopens the window, and every byte written arrives");
    m.detach(dp.src);
    (void)::close(afd);
    (void)::close(dfd);
    (void)::close(lfd);
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");
}

/** @brief A reset and a refused dial each report a hang-up, and the read names the error. */
void readiness_on_err() {
    std::printf("readiness on err:\n");
    wait_module_t m;
    std::uint16_t port = 0;
    const int lfd = listener(port);
    const int dfd = dial(port);
    probe_t dp(dfd);
    check(m.attach(dp.src), "the dial is attached");
    int afd = -1;
    check(pump(m, [&] { return (afd = ::accept(lfd, nullptr, nullptr)) >= 0; }), "it is accepted");
    if (afd < 0) {
        dump("listener", lfd);
        dump("dial", dfd);
    }
    const char x[] = "unread";
    check(::send(dfd, x, sizeof(x), 0) == sizeof(x),
          "the dial writes bytes the other end never reads");
    for (int i = 0; i < 20; ++i) turn(m);  // the bytes arrive, and are acknowledged
    check(::close(afd) == 0, "the other end closes with them unread, which resets the connection");
    check(pump(m, [&] { return dp.saw(ready_t::HANGUP); }), "the reset reports a hang-up");
    check(dp.saw(ready_t::READ), "... as readable, so the read reports it");
    std::array<char, 8> buf{};
    check(::recv(dfd, buf.data(), buf.size(), 0) == -1 && errno == ECONNRESET,
          "the read answers ECONNRESET");
    int err = 0;
    socklen_t elen = sizeof(err);
    check(::getsockopt(dfd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == ECONNRESET,
          "SO_ERROR names it");
    check(::send(dfd, x, sizeof(x), 0) == -1 && errno == ECONNRESET, "a write answers it too");
    m.detach(dp.src);
    (void)::close(dfd);

    (void)::close(lfd);  // nothing listens on the port now
    const int rfd = dial(port);
    probe_t rp(rfd);
    check(rfd >= 0 && m.attach(rp.src), "a dial to a port nobody listens on is attached");
    m.want_write(rp.src, true);
    check(pump(m, [&] { return rp.saw(ready_t::HANGUP); }), "the refusal reports a hang-up");
    check(rp.saw(ready_t::WRITE), "... as writable, where the stream endpoint looks for its dial");
    check(::getsockopt(rfd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == ECONNREFUSED,
          "SO_ERROR answers ECONNREFUSED");
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    check(::getpeername(rfd, reinterpret_cast<sockaddr*>(&peer), &plen) == -1 && errno == ENOTCONN,
          "and getpeername ENOTCONN");
    m.detach(rp.src);
    (void)::close(rfd);
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");
}

/** @brief A callback that detaches and closes its own source; a source left attached past its
 *         close hears a hang-up; every record frees and serves again. */
void teardown() {
    std::printf("teardown:\n");
    wait_module_t m;
    std::uint16_t port = 0;
    const int lfd = listener(port);
    const int dfd = dial(port);
    int afd = -1;
    check(pump(m, [&] { return (afd = ::accept(lfd, nullptr, nullptr)) >= 0; }),
          "a connection is up");

    struct self_closing_t {
        wait_source_t src{};
        wait_module_t* m = nullptr;
        int fires = 0;
    } sc;
    sc.m = &m;
    sc.src.ctx = &sc;
    sc.src.fd.store(afd);
    sc.src.fire = [](void* ctx, wait_source_t& self, std::uint8_t /*ready*/) {
        auto& s = *static_cast<self_closing_t*>(ctx);
        ++s.fires;
        s.m->detach(self);  // from inside its own callback: waits for nothing
        (void)::close(self.fd.load());
    };
    check(m.attach(sc.src), "a source that closes itself from its callback is attached");
    check(::send(dfd, "x", 1, 0) == 1, "a byte is written to it");
    check(pump(m, [&] { return sc.fires == 1; }), "its callback detaches and closes it");
    for (int i = 0; i < 10; ++i) turn(m);
    check(sc.fires == 1, "... and it is never fired again");

    probe_t dp(dfd);
    check(m.attach(dp.src), "the dial is attached");
    check(::close(dfd) == 0, "the dial is closed while still attached");
    turn(m);
    check(dp.saw(ready_t::HANGUP), "its source hears a hang-up, which its read confirms");
    m.detach(dp.src);
    (void)::close(lfd);
    check(pump(m, [] { return tr::net::raw::in_use() == 0; }), "every record is free again");

    std::array<int, tr::net::raw::kSockets> fds{};
    bool all = true;
    for (int& fd : fds) all = (fd = ::socket(AF_INET, SOCK_DGRAM, 0)) >= 0 && all;
    check(all, "the whole table serves again");
    for (const int fd : fds) (void)::close(fd);
    check(tr::net::raw::in_use() == 0, "and frees again");
}

}  // namespace

int main() {
    std::printf("== #2149: the lwip-raw block's wait, NO_SYS 1 ==\n");
    lwip_init();
    pass_waits_for_nothing();
    readiness_from_callbacks();
    readiness_on_sent();
    readiness_on_err();
    teardown();
    return tr::testing::summary("lwip_raw_wait_test");
}
