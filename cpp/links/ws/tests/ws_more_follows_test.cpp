/**
 * @file
 * @brief #3225: every WebSocket socket has Nagle's algorithm off, and a producer's
 *        @ref tr::net::more_follows_t holds its writes for the one that follows.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A client link dials a server link over loopback. This binary links with `--wrap=send` and
 * `--wrap=sendmsg` (the two calls a stream write ends in, `socket_send.hpp`), and the wrappers
 * record, for each write on either end of that connection, whether the socket had
 * `TCP_NODELAY` set and whether the call carried `MSG_MORE`.
 *
 * - Every write, the handshake's included, is on a socket with `TCP_NODELAY`: the accepted
 *   session's and the dialled one's.
 * - A burst sent with the hint on every frame but the last writes those frames with
 *   `MSG_MORE` and the last without it, in both directions, and every frame arrives: the last
 *   write sends what the socket held.
 * - The hint nests, restores what it found, and holds only the thread it is on.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "libtracer/common/egress.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

using tr::testing::check;
using namespace std::chrono_literals;

namespace {

/** @brief One write a wrapper saw on the connection under test. */
struct write_seen_t {
    bool server;  /**< @brief Written by the server's session (else by the client). */
    bool nodelay; /**< @brief The socket had `TCP_NODELAY` set. */
    bool more;    /**< @brief The call carried `MSG_MORE`. */
};

std::mutex g_m;                   /**< @brief Guards the two below. */
std::uint16_t g_port = 0;         /**< @brief The server's port: 0 records nothing. */
std::vector<write_seen_t> g_seen; /**< @brief The writes seen, in call order. */

/** @brief The port of @p fd 's local (@p peer false) or remote end, or 0. */
std::uint16_t port_of(int fd, bool peer) {
    sockaddr_in a{};
    socklen_t len = sizeof(a);
    const int rc = peer ? ::getpeername(fd, reinterpret_cast<sockaddr*>(&a), &len)
                        : ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    return rc == 0 ? ntohs(a.sin_port) : 0;
}

/** @brief Record a write on @p fd with @p flags when it is on the connection under test. */
void record(int fd, int flags) {
    const std::lock_guard lock(g_m);
    if (g_port == 0) return;
    const bool server = port_of(fd, false) == g_port;
    if (!server && port_of(fd, true) != g_port) return;
    int on = 0;
    socklen_t len = sizeof(on);
    (void)::getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, &len);
    g_seen.push_back({server, on != 0, (flags & MSG_MORE) != 0});
}

}  // namespace

extern "C" {
ssize_t __real_send(int fd, const void* buf, std::size_t len, int flags);
ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);

/** @brief The link-time wrap of `send(2)`: record, then write. */
ssize_t __wrap_send(int fd, const void* buf, std::size_t len, int flags) {
    record(fd, flags);
    return __real_send(fd, buf, len, flags);
}

/** @brief The link-time wrap of `sendmsg(2)`: record, then write. */
ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    record(fd, flags);
    return __real_sendmsg(fd, msg, flags);
}
}

namespace {

/** @brief A collecting span sink with a deadline wait. */
struct frame_sink_t {
    std::mutex m;                               /**< @brief Guards @ref frames. */
    std::condition_variable cv;                 /**< @brief Signalled per frame. */
    std::vector<std::vector<std::byte>> frames; /**< @brief The frames, in arrival order. */

    /** @brief The receiver callable (bound by address via set_receiver(F&)). */
    void operator()(std::span<const std::byte> f) {
        {
            const std::lock_guard lock(m);
            frames.emplace_back(f.begin(), f.end());
        }
        cv.notify_all();
    }
    /** @brief True once at least @p n frames arrived before @p timeout. */
    bool wait_count(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= n; });
    }
};

/** @brief The writes seen so far by one end (@p server), in call order. */
std::vector<write_seen_t> seen_by(bool server) {
    const std::lock_guard lock(g_m);
    std::vector<write_seen_t> out;
    for (const write_seen_t& w : g_seen)
        if (w.server == server) out.push_back(w);
    return out;
}

/** @brief Send @p n frames through @p send, the hint alive for every one but the last. */
template <class Send>
void burst(std::size_t n, Send&& send) {
    for (std::size_t i = 0; i < n; ++i) {
        const tr::net::more_follows_t more(i + 1 < n);
        const std::array<std::byte, 3> payload{std::byte{0x5A}, static_cast<std::byte>(i),
                                               std::byte{0xA5}};
        send(std::span<const std::byte>(payload));
    }
}

/** @brief The last @p n writes of @p w carry the hint on all but the last of them. */
bool held_but_last(const std::vector<write_seen_t>& w, std::size_t n) {
    if (w.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i)
        if (w[w.size() - n + i].more != (i + 1 < n)) return false;
    return true;
}

/** @brief Nagle off on both ends, and a held burst arrives whole, in both directions. */
void test_nodelay_and_held_bursts() {
    std::printf("ws link — Nagle off on every socket; a burst held for its last write:\n");
    frame_sink_t at_server;
    frame_sink_t at_client;
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "server listening");
    {
        const std::lock_guard lock(g_m);
        g_port = server.local_port();
    }
    server.set_receiver(at_server);
    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port());
    client.set_receiver(at_client);
    check(client.start_receiving() && tr::testing::wait_until_up(client), "client up");

    constexpr std::size_t kBurst = 8;
    burst(kBurst, [&](std::span<const std::byte> f) { client.send(f); });
    check(at_server.wait_count(kBurst, 3s), "every client frame of the burst arrives");
    burst(kBurst, [&](std::span<const std::byte> f) { server.send(f); });
    check(at_client.wait_count(kBurst, 3s), "every server frame of the burst arrives");

    const std::vector<write_seen_t> srv = seen_by(true);
    const std::vector<write_seen_t> cli = seen_by(false);
    // The server's 101 and the client's Upgrade request come first, then each burst.
    check(srv.size() > kBurst && cli.size() > kBurst, "both ends' writes were seen");
    bool all_nodelay = true;
    for (const std::vector<write_seen_t>* w : {&srv, &cli})
        for (const write_seen_t& s : *w) all_nodelay = all_nodelay && s.nodelay;
    check(all_nodelay, "every write, the handshake's included, has TCP_NODELAY on its socket");
    check(!srv.front().more && !cli.front().more, "the handshake writes are not held");
    check(held_but_last(cli, kBurst), "the client holds each frame of its burst but the last");
    check(held_but_last(srv, kBurst), "the server holds each frame of its burst but the last");
    const std::lock_guard lock(g_m);
    g_port = 0;
}

/** @brief The hint nests, restores what it found, and is the calling thread's alone. */
void test_hint_scope() {
    std::printf("more_follows_t — nests, restores, and holds only its own thread:\n");
    check(!tr::net::more_follows_t::held(), "no hint by default");
    {
        const tr::net::more_follows_t outer;
        check(tr::net::more_follows_t::held(), "a scope holds this thread's writes");
        {
            const tr::net::more_follows_t inner(false);
            check(!tr::net::more_follows_t::held(), "an inner false scope lets them go");
        }
        check(tr::net::more_follows_t::held(), "and restores the outer hint");
        bool other = true;
        std::thread([&] { other = tr::net::more_follows_t::held(); }).join();
        check(!other, "another thread's writes are not held");
    }
    check(!tr::net::more_follows_t::held(), "the outer scope restores no hint");
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    test_hint_scope();
    test_nodelay_and_held_bursts();
    return tr::testing::summary("ws_more_follows");
}
