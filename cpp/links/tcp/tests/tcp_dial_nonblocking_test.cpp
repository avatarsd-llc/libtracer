/**
 * @file
 * @brief #2857 — a tcp dial never blocks its caller: the connect completes on the wait module,
 *        the link comes up with it, and a connect the network never answers resolves on the
 *        application's liveness check or a teardown.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `ok()` is the dial started; `link_up()` and the link-state notifier's up are the connect
 * completing; a refused or abandoned connect is a link-down. A send made before the connect
 * completes is a counted drop: no record waits for a dial. No timer and no clock read in the
 * library: the only `now` is the one this test passes to `sweep`.
 *
 * lwIP cannot shut a connect in flight down (`shutdown` answers ERR_CONN, ENOTCONN to the
 * caller). The binary links with `-Wl,--wrap=shutdown`, so one case refuses every shutdown the
 * way lwIP does and shows the link still goes down on the check, at once.
 *
 * Every link waits on a module this test's own thread drives (#3489), so its edges are counted
 * on that thread, inside a pass or inside the call that made them.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "pumped_io.hpp"
#include "test_support.hpp"

/** @brief Refuse every shutdown, as lwIP refuses one on a connect in flight. */
std::atomic<bool> g_lwip_shutdown{false};

extern "C" int __real_shutdown(int fd, int how);
extern "C" int __wrap_shutdown(int fd, int how) {
    if (g_lwip_shutdown.load()) {
        errno = ENOTCONN;  // lwIP's ERR_CONN, as its socket layer reports it
        return -1;
    }
    return __real_shutdown(fd, how);
}

namespace {

using tr::testing::check;
using tr::testing::pump;
using tr::testing::pump_for;
using namespace std::chrono_literals;

/** @brief The link-state notifier's edges, counted on the driving thread. */
struct edges_t {
    int ups = 0;
    int downs = 0;
    static void notify(void* ctx, bool up) {
        auto* self = static_cast<edges_t*>(ctx);
        ++(up ? self->ups : self->downs);
    }
    [[nodiscard]] std::pair<int, int> now() const { return {ups, downs}; }
};

/** @brief A loopback socket bound to an ephemeral port, its port in @p port; listening with
 *         backlog @p backlog, or not listening at all for a negative one. */
int bound(std::uint16_t& port, int backlog) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    if (backlog >= 0) (void)::listen(fd, backlog);
    socklen_t len = sizeof(a);
    (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    port = ntohs(a.sin_port);
    return fd;
}

/** @brief A raw nonblocking connect to 127.0.0.1:@p port, left as it lands. */
int raw_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    return fd;
}

/**
 * @brief A listener that never accepts, its queue filled so a further SYN is dropped: a
 *        connect to it stays in flight until the dialer gives it up.
 *
 * With backlog 0 the accept queue is full once it holds one connection, and the kernel then
 * drops every SYN. The fillers' handshakes complete on the kernel's own time, which a loaded
 * host defers, so the server is silent only once the listener reports a connection waiting:
 * a dial made before that could be answered (#3243).
 */
struct silent_server_t {
    int fd = -1;
    std::uint16_t port = 0;
    std::vector<int> fillers;
    bool full = false; /**< @brief The accept queue holds a connection: the server is silent. */
    silent_server_t() {
        fd = bound(port, 0);
        for (int i = 0; i < 4; ++i) fillers.push_back(raw_connect(port));
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        full = ::poll(&p, 1, 5000) == 1;  // the bound is a hang guard, not a wait for time
    }
    ~silent_server_t() {
        for (const int f : fillers) ::close(f);
        ::close(fd);
    }
    silent_server_t(const silent_server_t&) = delete;
    silent_server_t& operator=(const silent_server_t&) = delete;
};

void test_a_silent_server_does_not_hold_the_caller() {
    std::printf("a connect the server never answers holds no caller, and the check ends it:\n");
    silent_server_t server;
    check(server.full, "the silent server's accept queue is full");
    edges_t edges;
    // The server answers no SYN, so a constructor that waited for the connect would not
    // return before the kernel gave the connect up, past the test's timeout.
    tr::net::wait_module_t io;
    auto link = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", server.port,
                                                           tr::net::tcp_config_t{.wait = &io});
    check(link->ok(), "ok(): the dial started");
    check(!link->link_up(), "link_up(): false while the connect is in flight");
    link->set_link_state_notifier(&edges_t::notify, &edges);
    check(link->start_receiving(), "the connection went on the wait");
    pump_for(io, 20ms);  // a wrong edge would be reported from these passes
    check(edges.now() == std::pair<int, int>{0, 0} && !link->link_up(),
          "the connect stays in flight: no up, no down");
    // The application's clock: the first check records the dial, a second one window on with
    // nothing moved finds it frozen.
    (void)link->sweep(1000, 0);
    (void)link->sweep(3000, 1500);
    check(link->frozen_closed() == 1, "the liveness check abandoned the connect, counted");
    check(pump(io, [&] { return edges.downs != 0; }, 4s), "and the link reported down");
    check(!link->link_up() && edges.now().first == 0, "never up");
    link.reset();  // a teardown that waited for the connect would outlast the test's timeout
}

void test_an_unshut_connect_still_goes_down_on_the_check() {
    std::printf(
        "where shutdown cannot end a connect (lwIP), the check still takes the link "
        "down at once:\n");
    silent_server_t server;
    check(server.full, "the silent server's accept queue is full");
    edges_t edges;
    tr::net::wait_module_t io;
    auto link = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", server.port,
                                                           tr::net::tcp_config_t{.wait = &io});
    link->set_link_state_notifier(&edges_t::notify, &edges);
    check(link->ok() && link->start_receiving(), "dialled and on the wait");
    const std::vector<std::byte> early(16, std::byte{0x5A});
    link->send(early);
    check(link->drop_stats().dropped_tx == 1,
          "a send while the connect is in flight is a counted drop");
    g_lwip_shutdown.store(true);
    (void)link->sweep(1000, 0);
    (void)link->sweep(3000, 1500);
    check(link->frozen_closed() == 1, "the check abandoned the connect, counted");
    check(edges.now().second == 1, "the down was reported from the check itself, at once");
    check(!link->link_up(), "link_up(): false");
    const auto before = link->drop_stats().dropped_tx;
    link->send(early);
    check(link->drop_stats().dropped_tx == before + 1, "a send after the abandon is shed, counted");
    pump_for(io, 20ms);  // the socket still connects: a second edge would be reported here
    g_lwip_shutdown.store(false);
    link.reset();
    // Read after the teardown, this covers the link's whole life: the socket, still
    // connecting, never brought the link up.
    check(edges.now() == std::pair<int, int>{0, 1}, "exactly one down, and no up");
}

void test_a_teardown_ends_a_connect_in_flight() {
    std::printf("a teardown ends a connect in flight at once:\n");
    silent_server_t server;
    check(server.full, "the silent server's accept queue is full");
    tr::net::wait_module_t io;
    auto link = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", server.port,
                                                           tr::net::tcp_config_t{.wait = &io});
    check(link->ok() && link->start_receiving() && !link->link_up(),
          "dialled, on the wait, not up");
    // The server answers no SYN: a destructor that waited for the connect would outlast the
    // test's timeout.
    link.reset();
}

void test_a_refused_connect_is_a_link_down() {
    std::printf("a refused connect is a link-down (or a dial that never started):\n");
    // A port bound and never listened on, held for the whole case: the kernel refuses a SYN to
    // it, and no other process can take the port meanwhile, as one could a port closed here.
    std::uint16_t port = 0;
    const int held = bound(port, -1);
    edges_t edges;
    tr::net::wait_module_t io;
    tr::net::tcp_transport_t link("127.0.0.1", port, {.wait = &io});
    link.set_link_state_notifier(&edges_t::notify, &edges);
    if (!link.ok()) {
        check(true, "refused at once: the dial did not start, and ok() says so");
    } else {
        check(link.start_receiving(), "the connection went on the wait");
        check(
            pump(io, [&] { return edges.downs != 0; }, 4s), "the refusal came back as a link-down");
    }
    check(!link.link_up() && edges.now().first == 0, "never up");
    ::close(held);
}

/** @brief One record's bytes as the peer reads it. */
std::vector<std::byte> record(std::uint8_t fill, std::size_t n) {
    std::vector<std::byte> out(4 + n, std::byte{fill});
    tr::wire::store_le(std::span<std::byte>(out), static_cast<std::uint32_t>(n), 4);
    return out;
}

void test_sends_before_the_connect_are_counted_drops() {
    std::printf("sends made before the connect completes are counted drops; after it, sent:\n");
    std::uint16_t port = 0;
    const int lfd = bound(port, 4);
    edges_t edges;
    tr::net::wait_module_t io;
    tr::net::tcp_transport_t link("127.0.0.1", port, {.wait = &io});
    check(link.ok(), "dialled");
    link.set_link_state_notifier(&edges_t::notify, &edges);
    const std::vector<std::byte> a(16, std::byte{0xA1});
    const std::vector<std::byte> b(32, std::byte{0xB2});
    link.send(a);  // before the wait: the connect has not been observed
    link.send(a);
    check(link.drop_stats().dropped_tx == 2, "each send before the connect is a counted drop");
    check(link.start_receiving(), "the connection went on the wait");
    check(pump(
              io, [&] { return edges.ups != 0; }, 4s),
          "the notifier reported up when the connect completed");
    check(pump(io, [&] { return link.link_up(); }), "link_up(): true");
    link.send(b);
    const int peer = ::accept(lfd, nullptr, nullptr);
    const std::vector<std::byte> want = record(0xB2, 32);
    std::vector<std::byte> got(want.size() + 1);
    std::size_t have = 0;
    while (have < want.size()) {
        if (!tr::testing::pump_readable(io, peer, 4s)) break;
        const ssize_t n = ::recv(peer, got.data() + have, got.size() - have, 0);
        if (n <= 0) break;
        have += static_cast<std::size_t>(n);
    }
    got.resize(have);
    check(got == want, "the peer read only the send made after the connect, whole");
    check(link.drop_stats().dropped_tx == 2, "and nothing more was dropped");
    check(edges.now() == std::pair<int, int>{1, 0}, "exactly one up, no down");
    ::close(peer);
    ::close(lfd);
}

}  // namespace

int main() {
    std::printf("== #2857: a tcp dial never blocks its caller ==\n");
    test_a_silent_server_does_not_hold_the_caller();
    test_an_unshut_connect_still_goes_down_on_the_check();
    test_a_teardown_ends_a_connect_in_flight();
    test_a_refused_connect_is_a_link_down();
    test_sends_before_the_connect_are_counted_drops();
    return tr::testing::summary("tcp_dial_nonblocking");
}
