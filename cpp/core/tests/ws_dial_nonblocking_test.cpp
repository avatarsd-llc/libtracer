/**
 * @file
 * @brief #2857 — a ws dial never blocks its caller: the connect and the opening handshake
 *        complete on the wait module, the link comes up with the verified `101`, and every way
 *        the handshake can fail is a link-down.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `ok()` is the dial started; `link_up()` and the link-state notifier's up are the `101`
 * verified. The Upgrade request goes out as the connection's first frame, and a send before
 * the `101` is a counted drop, so nothing reaches the server ahead of it. A server that
 * accepts and never answers resolves on the application's liveness check, with no timer and
 * no clock read in the library: the only `now` is the one this test passes to `sweep`. A
 * reply that is not a `101`, a wrong `Sec-WebSocket-Accept` and a server that closes first are
 * each a link-down, and so is a peer that resets the connection before its `101`; a reply over
 * the handshake budget is `ws_handshake_bound_test`'s. Under the self-heal engine, a dial that
 * fails before its `101` is a failed attempt the engine dials again.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "libtracer/common/builtin_transports.hpp"
#include "libtracer/common/self_heal_link.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;
using namespace std::chrono_literals;

/** @brief The link-state notifier's edges, latched. */
struct edges_t {
    std::mutex m;
    std::condition_variable cv;
    int ups = 0;
    int downs = 0;
    static void notify(void* ctx, bool up) {
        auto* self = static_cast<edges_t*>(ctx);
        {
            const std::lock_guard lock(self->m);
            ++(up ? self->ups : self->downs);
        }
        self->cv.notify_all();
    }
    bool wait_down(std::chrono::milliseconds d) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, d, [&] { return downs != 0; });
    }
    std::pair<int, int> now() {
        const std::lock_guard lock(m);
        return {ups, downs};
    }
};

/**
 * @brief A raw loopback ws "server": it accepts one connection and reads the client's
 *        request header block whole, then answers with @ref reply (nothing when empty) and
 *        closes at once when @ref close_first is set.
 */
struct raw_server_t {
    int lfd = -1;
    int cfd = -1;
    std::uint16_t port = 0;
    std::string request;

    raw_server_t() {
        lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)::bind(lfd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        (void)::listen(lfd, 1);
        socklen_t len = sizeof(a);
        (void)::getsockname(lfd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    ~raw_server_t() {
        if (cfd >= 0) ::close(cfd);
        ::close(lfd);
    }
    raw_server_t(const raw_server_t&) = delete;
    raw_server_t& operator=(const raw_server_t&) = delete;

    /** @brief Accept, and read until the request's CRLFCRLF; false when it never came. */
    bool read_request() {
        pollfd p{.fd = lfd, .events = POLLIN, .revents = 0};
        if (::poll(&p, 1, 4000) <= 0) return false;
        cfd = ::accept(lfd, nullptr, nullptr);
        char buf[512];
        while (request.find("\r\n\r\n") == std::string::npos) {
            pollfd q{.fd = cfd, .events = POLLIN, .revents = 0};
            if (::poll(&q, 1, 4000) <= 0) return false;
            const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) return false;
            request.append(buf, static_cast<std::size_t>(n));
        }
        return true;
    }

    /** @brief Whether the client sent anything more within @p ms. */
    bool sent_more(int ms) {
        pollfd q{.fd = cfd, .events = POLLIN, .revents = 0};
        return ::poll(&q, 1, ms) > 0;
    }

    void answer(std::string_view reply) const {
        (void)::send(cfd, reply.data(), reply.size(), MSG_NOSIGNAL);
    }
};

/** @brief Wall time a call took, as the caller saw it. */
template <class Fn>
std::chrono::milliseconds timed(Fn&& fn) {
    const auto t0 = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 t0);
}

void test_a_server_that_never_answers_does_not_hold_the_caller() {
    std::printf("a server that accepts and never answers holds neither the caller nor the link:\n");
    raw_server_t server;
    edges_t edges;
    std::unique_ptr<tr::net::ws_client_transport_t> link;
    const auto took = timed(
        [&] { link = std::make_unique<tr::net::ws_client_transport_t>("127.0.0.1", server.port); });
    check(took < 1000ms, "the constructor returned at once");
    link->set_link_state_notifier(&edges_t::notify, &edges);
    check(link->ok() && link->start_receiving(), "dialled and on the wait");
    check(server.read_request(), "the Upgrade request went out on the wait");
    check(server.request.rfind("GET / HTTP/1.1\r\n", 0) == 0, "and it was the first bytes sent");
    const std::vector<std::byte> early(16, std::byte{0x5A});
    link->send(early);
    check(link->drop_stats().dropped_tx == 1, "a send before the 101 is a counted drop");
    check(!server.sent_more(100), "and nothing reached the server ahead of the 101");
    check(!link->link_up(), "link_up(): false while the 101 is owed");
    (void)link->sweep(1000, 0);
    (void)link->sweep(3000, 1500);
    check(link->frozen_closed() == 1, "the liveness check abandoned the dial, counted");
    check(edges.wait_down(4s), "and the link reported down");
    check(edges.now() == std::pair<int, int>{0, 1}, "exactly one down, and no up");
    const auto gone = timed([&] { link.reset(); });
    check(gone < 1000ms, "the link was destroyed at once");
}

/** @brief Close @p fd with a reset, not a FIN. */
void reset(int fd) {
    const ::linger rst{.l_onoff = 1, .l_linger = 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst));
    ::close(fd);
}

/** @brief The server answers its request with @p reply, closes when it is empty, and resets
 *         the connection when @p rst is set. */
void rejected(const char* what, std::string_view reply, bool rst = false) {
    std::printf("%s is a link-down:\n", what);
    raw_server_t server;
    edges_t edges;
    tr::net::ws_client_transport_t link("127.0.0.1", server.port);
    link.set_link_state_notifier(&edges_t::notify, &edges);
    check(link.ok() && link.start_receiving(), "dialled and on the wait");
    check(server.read_request(), "the request arrived");
    if (reply.empty()) {
        rst ? reset(server.cfd) : (void)::close(server.cfd);
        server.cfd = -1;
    } else {
        server.answer(reply);
    }
    check(edges.wait_down(4s), "the rejection came back as a link-down");
    check(!link.link_up() && edges.now() == std::pair<int, int>{0, 1}, "never up, one down");
    check(link.drop_stats().malformed_rx == 0, "a rejection within the budget is not malformed");
}

void test_each_rejection_is_a_link_down() {
    rejected("a reply that is not a 101", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    rejected("a wrong Sec-WebSocket-Accept",
             "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n");
    rejected("a server that closes before answering", "");
    rejected("a server that resets the connection before answering", "", true);
}

/**
 * @brief A self-healed ws dial to a peer that resets every connection before its `101`: each
 *        reset is a link-down on its own turn, with no liveness check run, and the engine dials
 *        again on the application's `now`. A template so that, on a `kSelfHealLinks = false`
 *        build, the discarded body names no engine symbol.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_a_reset_before_the_101_is_healed() {
    if constexpr (kOn) {
        std::printf("a self-healed dial whose peer resets before the 101 dials again:\n");
        raw_server_t server;
        std::atomic<int> accepted{0};
        std::atomic<bool> stop{false};
        std::thread resetter([&] {
            while (!stop.load()) {
                pollfd p{.fd = server.lfd, .events = POLLIN, .revents = 0};
                if (::poll(&p, 1, 20) <= 0) continue;
                // Counted before the reset: the client sees the reset, and the main thread
                // reads the count, only after it.
                const int fd = ::accept(server.lfd, nullptr, nullptr);
                accepted.fetch_add(1);
                reset(fd);
            }
        });
        tr::net::conn_settings_t settings;
        settings.addr = "127.0.0.1";
        settings.port = server.port;
        settings.backoff_ms = 5;
        std::atomic<int> dials{0};
        auto engine = std::make_unique<tr::net::self_heal_link_t>(
            [&dials](const tr::net::conn_settings_t& s, const tr::wire::tlv_node_t*,
                     tr::mem::block_source_t& src) {
                dials.fetch_add(1);
                return tr::net::make_checked<tr::net::ws_client_transport_t>(src, s.addr, s.port);
            },
            settings, std::span<const std::byte>{}, false, tr::mem::default_root());
        // The publisher's state, captured by one pointer: the slot holds a small callable.
        struct states_t {
            std::mutex m;
            std::condition_variable cv;
            int reconnecting = 0;
            int ups = 0;
        } states;
        states_t* const st = &states;
        const auto publish = [st](tr::net::link_state_t s) {
            {
                const std::lock_guard lock(st->m);
                st->reconnecting += s == tr::net::link_state_t::RECONNECTING ? 1 : 0;
                st->ups += s == tr::net::link_state_t::UP ? 1 : 0;
            }
            st->cv.notify_all();
            return true;
        };
        engine->set_liveness_publisher(publish);
        // The owner's part: each state the engine hands back is written, then `born` asks for
        // the next. A standing binding: the engine dials.
        for (auto s = engine->born(); s; s = engine->born()) publish(*s);
        for (auto s = engine->acquire(); s; s = engine->born()) publish(*s);
        {
            std::unique_lock lock(states.m);
            check(states.cv.wait_for(lock, 4s, [&] { return states.reconnecting != 0; }),
                  "the reset came back as a link-down, with no liveness check run");
        }
        check(accepted.load() >= 1 && dials.load() == 1, "  after one dial");
        // The application's clock spaces the attempts: a call at or past the stamped wait
        // starts the next one.
        std::uint64_t now = 1;
        for (int i = 0; i < 400 && dials.load() < 2; ++i, now += 5) {
            (void)engine->sweep(now, now);
            std::this_thread::sleep_for(10ms);
        }
        check(dials.load() >= 2, "the engine dialled again on the application's now");
        {
            const std::lock_guard lock(states.m);
            check(states.ups == 0 && !engine->link_up(), "and never came up");
        }
        for (auto s = engine->release(); s; s = engine->born()) publish(*s);
        engine.reset();
        stop = true;
        resetter.join();
    }
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("== #2857: a ws dial never blocks its caller ==\n");
    test_a_server_that_never_answers_does_not_hold_the_caller();
    test_each_rejection_is_a_link_down();
    test_a_reset_before_the_101_is_healed();
    return tr::testing::summary("ws_dial_nonblocking");
}
