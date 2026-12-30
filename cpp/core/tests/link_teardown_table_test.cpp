/**
 * @file
 * @brief The teardown table (#2813, `link_teardown_table.hpp`) over every host link adapter:
 *        UDP, TCP dial and listen, the TCP and WebSocket stream servers and the WebSocket
 *        client.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Each connection's peer is a link of the opposite role, and the table asks it whether it saw
 * the close (`peer_saw_close`): a dialer's `link_up`, a one-peer listener's, or a server's
 * open sessions. UDP has no connection and leaves it out.
 *
 * Each socket adapter runs the table twice: on a thread of its own (the thread-per-link
 * fallback) and on a node wait module that another thread drives, where the link owns no thread
 * and its callbacks share the module's. The same table runs over CAN in `transport_can_test`
 * (an in-memory bus whose link delivers on a receive thread of its own, as the SocketCAN and TWAI
 * links do), and over QUIC and WebTransport in `quic_test` and `webtransport_test`. The
 * WebSocket client rows are the one dialer every target runs, a chip's included.
 *
 * Built under TSan in the sanitizer legs: rows 2 and 3 race the owner's `shut_down` against the
 * link's own callback, and row 3 sends on the link from that callback across it.
 *
 * Ablation, by hand: a `shut_down` that joins the fallback thread, or detaches with a wait, off
 * a callback thread (the pre-#2813 branch) sticks at row 2 on every socket adapter. An attach
 * that does not read the shut mark reds row 5 on the TCP listener and the held-accept case.
 */

#include "link_teardown_table.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "own_thread_links.hpp"
#include "libtracer/ws/ws.hpp"
#include "test_support.hpp"

namespace {

/**
 * @brief Row 5's lever: the socket reads and accepts one thread makes, counted, and parked
 *        while held: a read before it runs, an accept once it has returned its peer. The
 *        link's calls reach it through the link-time wraps below
 *        (`-Wl,--wrap=recvmsg,--wrap=recv,--wrap=accept` on this target); every other
 *        thread's go straight through.
 */
struct io_watch_t {
    std::mutex m;
    std::condition_variable cv;
    std::thread::id thread;    /**< @brief The watched thread; none when unset. */
    bool hold = false;         /**< @brief Its next call parks until released. */
    bool held = false;         /**< @brief A call is parked. */
    std::atomic<int> calls{0}; /**< @brief Its calls since the watch began. */

    /** @brief Called on entry to every wrapped call. */
    void enter() {
        std::unique_lock lk(m);
        if (std::this_thread::get_id() != thread) return;
        calls.fetch_add(1);
        held = hold;
        cv.wait(lk, [this] { return !hold; });
        held = false;
    }
};

io_watch_t& io_watch() {
    static io_watch_t w;
    return w;
}

}  // namespace

extern "C" ssize_t __real_recvmsg(int fd, msghdr* msg, int flags);
extern "C" ssize_t __wrap_recvmsg(int fd, msghdr* msg, int flags) {
    io_watch().enter();
    return __real_recvmsg(fd, msg, flags);
}
extern "C" ssize_t __real_recv(int fd, void* buf, std::size_t len, int flags);
extern "C" ssize_t __wrap_recv(int fd, void* buf, std::size_t len, int flags) {
    io_watch().enter();
    return __real_recv(fd, buf, len, flags);
}
extern "C" int __real_accept(int fd, sockaddr* addr, socklen_t* len);
extern "C" int __wrap_accept(int fd, sockaddr* addr, socklen_t* len) {
    const int peer = __real_accept(fd, addr, len);
    io_watch().enter();
    return peer;
}

namespace {

using namespace std::chrono_literals;
using tr::net::transport_t;
using tr::net::wait_module_t;

const std::array<std::byte, 4> kFrame{std::byte{0x01}, std::byte{0x02}, std::byte{0x03},
                                      std::byte{0x04}};

/** @brief The peer's one frame. */
std::span<const std::byte> frame() { return std::span<const std::byte>(kFrame); }

/** @brief A node wait module and the thread that drives it, or neither (@p kOn false). */
template <bool kOn>
struct module_t {
    module_t() {
        if constexpr (kOn) driver = std::thread([this] { module.run(); });
    }
    ~module_t() {
        if constexpr (kOn) {
            module.stop();
            driver.join();
        }
    }
    module_t(const module_t&) = delete;
    module_t& operator=(const module_t&) = delete;
    /** @brief What the link's config names: the module, or null for the fallback. */
    wait_module_t* wait() { return kOn ? &module : nullptr; }
    wait_module_t module;
    std::thread driver;
};

/** @brief The rig name for @p kOn . */
constexpr const char* on(bool kOn, const char* fallback, const char* module) {
    return kOn ? module : fallback;
}

/** @brief Row 5's static members, over @ref io_watch. */
struct io_rig_t {
    /** @brief Watch @p thread , parking its next read or accept while @p hold . */
    static void watch_io(std::thread::id thread, bool hold) {
        io_watch_t& w = io_watch();
        const std::lock_guard lk(w.m);
        w.thread = thread;
        w.hold = hold;
        w.calls.store(0);
        w.cv.notify_all();
    }
    /** @brief Let a parked call go; later ones are counted and pass. */
    static void release_io() {
        io_watch_t& w = io_watch();
        const std::lock_guard lk(w.m);
        w.hold = false;
        w.cv.notify_all();
    }
    /** @brief A call is parked. */
    static bool io_held() {
        io_watch_t& w = io_watch();
        const std::lock_guard lk(w.m);
        return w.held;
    }
    /** @brief The watched thread's calls since the watch began. */
    static int io_calls() { return io_watch().calls.load(); }
};

/** @brief UDP: the link under test learns its peer from the first datagram. */
template <bool kOn>
struct udp_rig_t {
    static constexpr const char* name = on(kOn, "udp", "udp on a wait module");
    udp_rig_t() {
        link_ = std::make_unique<tr::net::udp_transport_t>(
            0, "", 0, tr::net::udp_config_t{.wait = m_.wait()});
        peer_ = std::make_unique<tr::net::udp_transport_t>(0, "127.0.0.1", link_->local_port());
    }
    bool ok() { return link_->ok() && peer_->ok(); }
    transport_t& link() { return *link_; }
    void poke() { peer_->send(frame()); }
    void destroy_link() { link_.reset(); }
    module_t<kOn> m_;
    std::unique_ptr<tr::net::udp_transport_t> link_;
    std::unique_ptr<tr::net::udp_transport_t> peer_;
};

/** @brief TCP, the link under test listening for its one peer. */
template <bool kOn>
struct tcp_listen_rig_t : io_rig_t {
    static constexpr const char* name = on(kOn, "tcp listen", "tcp listen on a wait module");
    tcp_listen_rig_t() {
        link_ =
            std::make_unique<tr::net::tcp_transport_t>(0, tr::net::tcp_config_t{.wait = m_.wait()});
        peer_ = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", link_->local_port());
        (void)peer_->start_receiving();
    }
    bool ok() { return link_->ok() && peer_->ok(); }
    transport_t& link() { return *link_; }
    void poke() { peer_->send(frame()); }
    void destroy_link() { link_.reset(); }
    void drop_peer() { peer_.reset(); }
    bool peer_saw_close() { return !peer_->link_up(); }
    module_t<kOn> m_;
    std::unique_ptr<tr::net::tcp_transport_t> link_;
    std::unique_ptr<tr::net::tcp_transport_t> peer_;
};

/** @brief TCP, the link under test dialling a listener that sends it frames. */
template <bool kOn>
struct tcp_dial_rig_t : io_rig_t {
    static constexpr const char* name = on(kOn, "tcp dial", "tcp dial on a wait module");
    tcp_dial_rig_t() {
        peer_ = std::make_unique<tr::net::tcp_transport_t>(0);
        peer_->set_receiver(heard_rx_);
        link_ = std::make_unique<tr::net::tcp_transport_t>(
            "127.0.0.1", peer_->local_port(), tr::net::tcp_config_t{.wait = m_.wait()});
        // The connect completes on the wait (#2857): armed, then up, before anything is sent.
        (void)link_->start_receiving();
        (void)tr::testing::wait_until_up(*link_);
        // The listener sends only once its accept has finished: a frame it heard from the link
        // was read on the session that accept opened.
        up_ = tr::testing::teardown::eventually([&] {
            link_->send(frame());
            std::this_thread::sleep_for(5ms);
            return heard_.load() != 0;
        });
    }
    ~tcp_dial_rig_t() {
        link_.reset();
        peer_.reset();
    }
    tcp_dial_rig_t(const tcp_dial_rig_t&) = delete;
    tcp_dial_rig_t& operator=(const tcp_dial_rig_t&) = delete;
    bool ok() { return up_ && link_->ok() && peer_->ok(); }
    transport_t& link() { return *link_; }
    void poke() { peer_->send(frame()); }
    void destroy_link() { link_.reset(); }
    void drop_peer() { peer_.reset(); }
    /** @brief The one-peer listener is between peers again. */
    bool peer_saw_close() { return !peer_->link_up(); }
    module_t<kOn> m_;
    std::atomic<int> heard_{0};
    std::function<void(std::span<const std::byte>)> heard_rx_ = [this](std::span<const std::byte>) {
        heard_.fetch_add(1);
    };
    std::unique_ptr<tr::net::tcp_transport_t> peer_;
    std::unique_ptr<tr::net::tcp_transport_t> link_;
    bool up_ = false;
};

/** @brief The TCP stream server (slot server), one dialled session. */
template <bool kOn>
struct tcp_server_rig_t : io_rig_t {
    static constexpr const char* name = on(kOn, "tcp server", "tcp server on a wait module");
    tcp_server_rig_t() {
        link_ = std::make_unique<tr::net::tcp_server_transport_t>(
            0, tr::net::tcp_server_config_t{.wait = m_.wait()});
        peer_ = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", link_->local_port());
        (void)peer_->start_receiving();
    }
    bool ok() { return link_->ok() && peer_->ok(); }
    transport_t& link() { return *link_; }
    void poke() { peer_->send(frame()); }
    void destroy_link() { link_.reset(); }
    void drop_peer() { peer_.reset(); }
    bool peer_saw_close() { return !peer_->link_up(); }
    module_t<kOn> m_;
    std::unique_ptr<tr::net::tcp_server_transport_t> link_;
    std::unique_ptr<tr::net::tcp_transport_t> peer_;
};

/** @brief The WebSocket stream server, one client session. */
template <bool kOn>
struct ws_server_rig_t : io_rig_t {
    static constexpr const char* name = on(kOn, "ws server", "ws server on a wait module");
    ws_server_rig_t() {
        link_ = std::make_unique<tr::net::ws_server_transport_t>(
            0, tr::net::ws_server_config_t{.wait = m_.wait()});
        peer_ = std::make_unique<tr::net::ws_client_transport_t>("127.0.0.1", link_->local_port());
        (void)peer_->start_receiving();
    }
    bool ok() { return link_->ok() && peer_->ok(); }
    transport_t& link() { return *link_; }
    void poke() { peer_->send(frame()); }
    void destroy_link() { link_.reset(); }
    void drop_peer() { peer_.reset(); }
    bool peer_saw_close() { return !peer_->link_up(); }
    module_t<kOn> m_;
    std::unique_ptr<tr::net::ws_server_transport_t> link_;
    std::unique_ptr<tr::net::ws_client_transport_t> peer_;
};

/** @brief The WebSocket client, its server sending it frames. */
template <bool kOn>
struct ws_client_rig_t : io_rig_t {
    static constexpr const char* name = on(kOn, "ws client", "ws client on a wait module");
    ws_client_rig_t() {
        peer_ = std::make_unique<tr::net::ws_server_transport_t>(0);
        link_ = std::make_unique<tr::net::ws_client_transport_t>(
            "127.0.0.1", peer_->local_port(), tr::net::ws_client_config_t{.wait = m_.wait()});
    }
    bool ok() { return link_->ok() && peer_->ok(); }
    transport_t& link() { return *link_; }
    void poke() { peer_->send(frame()); }
    void destroy_link() { link_.reset(); }
    void drop_peer() { peer_.reset(); }
    /** @brief The server holds no session any more. */
    bool peer_saw_close() {
        int sessions = 0;
        auto count = [&](std::string_view) { ++sessions; };
        peer_->enumerate_peers(count);
        return sessions == 0;
    }
    module_t<kOn> m_;
    std::unique_ptr<tr::net::ws_server_transport_t> peer_;
    std::unique_ptr<tr::net::ws_client_transport_t> link_;
};

void check(bool ok, std::string_view what) { tr::testing::check(ok, what); }

/**
 * @brief The one-peer TCP listener held between its accept and taking the peer, across the
 *        owner's shut_down: the link takes no session from a peer it accepted before the
 *        shut-down but takes after it. The peer sees its connection close, nothing it sends is
 *        delivered, the link stays off the wait, and the destructor returns.
 */
void test_listener_held_before_its_accept() {
    using tr::testing::teardown::eventually;
    using tr::testing::teardown::kQuiet;
    using tr::testing::teardown::returns_within;
    using tr::testing::teardown::stuck_unless;
    std::printf("  tcp listen on a wait module, held between its accept and the session\n");
    module_t<true> m;
    auto link =
        std::make_unique<tr::net::tcp_transport_t>(0, tr::net::tcp_config_t{.wait = m.wait()});
    std::atomic<int> entries{0};
    auto rx = [&](std::span<const std::byte>) { entries.fetch_add(1); };
    link->set_receiver(rx);
    io_rig_t::watch_io(m.driver.get_id(), true);
    check(link->ok() && link->start_receiving(), "the listener came up");
    tr::net::tcp_transport_t peer("127.0.0.1", link->local_port());
    (void)peer.start_receiving();
    stuck_unless(eventually([] { return io_rig_t::io_held(); }), "tcp listen",
                 "held after its accept");
    std::atomic<bool> shut{false};
    const bool returned = returns_within([&] { link->shut_down(); }, shut);
    io_rig_t::release_io();
    stuck_unless(returned, "tcp listen", "shut_down (it waited)");
    check(eventually([&] { return !peer.link_up(); }),
          "the peer accepted after shut_down sees its connection close");
    for (int i = 0; i < 5; ++i) peer.send(frame());
    std::this_thread::sleep_for(kQuiet);
    const int calls = io_rig_t::io_calls();
    std::this_thread::sleep_for(kQuiet);
    check(entries.load() == 0, "nothing the peer sent is delivered");
    check(io_rig_t::io_calls() == calls,
          "the link stays off the wait: no read or accept runs after the held one");
    std::atomic<bool> gone{false};
    stuck_unless(returns_within([&] { link.reset(); }, gone), "tcp listen", "destroy");
    check(gone.load(), "the destructor joins and returns");
    io_rig_t::watch_io(std::thread::id{}, false);
}

/** @brief A raw loopback client socket connected to 127.0.0.1:@p port , or -1. */
int dial_raw(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) return fd;
    ::close(fd);
    return -1;
}

/** @brief Read @p fd up to the end of an HTTP header block; what was read, short on a close. */
std::string read_head(int fd) {
    std::string head;
    char c = 0;
    while (head.find("\r\n\r\n") == std::string::npos && ::recv(fd, &c, 1, 0) == 1) head += c;
    return head;
}

/** @brief Send all of @p bytes on @p fd in ONE write. */
bool send_once(int fd, std::span<const std::byte> bytes) {
    return ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
           static_cast<ssize_t>(bytes.size());
}

/**
 * @brief Two frames in ONE write, the first one's callback shutting the link down (#2951): the
 *        second is already in the same read, and is dropped and counted, never delivered.
 *
 * @p up brings the link's peer up and answers it, or -1; @p two is the two frames on the wire.
 * Deterministic: the test waits until the link has accounted for both frames, delivered or
 * dropped (#3199), and only then reads which; a link that delivers the second fails here on
 * every run.
 */
template <class Link, class Up>
void frames_behind_a_shut_down(const char* name, std::unique_ptr<Link> link, Up up,
                               std::span<const std::byte> two) {
    using tr::testing::teardown::eventually;
    std::printf("  %s: two frames in one write behind a shut_down\n", name);
    transport_t& t = *link;  // the transport_t surface, as the table drives it
    std::atomic<int> entries{0};
    std::atomic<bool> returned{false};
    auto rx = [&](std::span<const std::byte>) {
        if (entries.fetch_add(1) != 0) return;
        t.shut_down();
        returned.store(true);
    };
    t.set_receiver(rx);
    check(link->ok() && t.start_receiving(), "the link came up");
    const int peer = up(*link);
    check(peer >= 0, "its peer came up");
    const std::uint64_t dropped = t.drop_stats().dropped_rx;
    check(peer >= 0 && send_once(peer, two), "the peer sent both frames in one write");
    const auto accounted = [&] {
        return returned.load() && entries.load() + (t.drop_stats().dropped_rx - dropped) >= 2;
    };
    check(eventually(accounted), "the link accounted for both frames");
    check(entries.load() == 1, "exactly one is delivered: the one whose callback shut it down");
    check(t.drop_stats().dropped_rx - dropped == 1, "the frame behind it is dropped, counted");
    link.reset();
    if (peer >= 0) ::close(peer);
}

/** @brief A length-prefixed frame (4-byte little-endian length), twice. */
constexpr std::array<std::byte, 16> kTwoTcp{std::byte{4}, std::byte{0}, std::byte{0}, std::byte{0},
                                            std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                            std::byte{4}, std::byte{0}, std::byte{0}, std::byte{0},
                                            std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
/** @brief A client's binary WebSocket frame, masked with the all-zero key, twice. */
constexpr std::array<std::byte, 20> kTwoWsMasked{
    std::byte{0x82}, std::byte{0x84}, std::byte{0}, std::byte{0}, std::byte{0},
    std::byte{0},    std::byte{1},    std::byte{2}, std::byte{3}, std::byte{4},
    std::byte{0x82}, std::byte{0x84}, std::byte{0}, std::byte{0}, std::byte{0},
    std::byte{0},    std::byte{5},    std::byte{6}, std::byte{7}, std::byte{8}};
/** @brief A server's binary WebSocket frame, unmasked, twice. */
constexpr std::array<std::byte, 12> kTwoWs{
    std::byte{0x82}, std::byte{0x04}, std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
    std::byte{0x82}, std::byte{0x04}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};

/** @brief The number of sessions @p server lists. */
template <class Server>
int listed(const Server& server) {
    int n = 0;
    server.enumerate_peers([&](std::string_view) { ++n; });
    return n;
}

void test_frames_behind_a_shut_down() {
    using tr::testing::teardown::eventually;
    // Not "tcp listen": its one-peer read turn stops at shut_down and never frames the second
    // frame, so there is no frame to deliver or count and no race to pin (#2951).
    frames_behind_a_shut_down(
        "tcp server", std::make_unique<tr::net::tcp_server_transport_t>(0),
        [](tr::net::tcp_server_transport_t& l) {
            const int fd = dial_raw(l.local_port());
            return fd >= 0 && eventually([&] { return listed(l) == 1; }) ? fd : -1;
        },
        kTwoTcp);
    frames_behind_a_shut_down(
        "ws server", std::make_unique<tr::net::ws_server_transport_t>(0),
        [](tr::net::ws_server_transport_t& l) {
            constexpr std::string_view kGet =
                "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: "
                "Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n";
            const int fd = dial_raw(l.local_port());
            return fd >= 0 && send_once(fd, std::as_bytes(std::span(kGet))) &&
                           read_head(fd).starts_with("HTTP/1.1 101") &&
                           eventually([&] { return listed(l) == 1; })
                       ? fd
                       : -1;
        },
        kTwoWsMasked);
    // The WebSocket client dials a raw listener that answers its handshake with a 101.
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t alen = sizeof(a);
    check(::bind(listen_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 &&
              ::listen(listen_fd, 1) == 0 &&
              ::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&a), &alen) == 0,
          "the raw listener for the ws client came up");
    frames_behind_a_shut_down(
        "ws client",
        std::make_unique<tr::net::ws_client_transport_t>("127.0.0.1", ntohs(a.sin_port)),
        [listen_fd](tr::net::ws_client_transport_t& l) {
            const int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return -1;
            const std::string req = read_head(fd);
            const std::size_t k = req.find("Sec-WebSocket-Key: ");
            std::string reply =
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
                "Upgrade\r\nSec-WebSocket-Accept: ";
            if (k != std::string::npos)
                reply += tr::net::ws::accept_key(req.substr(k + 19, req.find("\r\n", k) - k - 19));
            reply += "\r\n\r\n";
            return k != std::string::npos && send_once(fd, std::as_bytes(std::span(reply))) &&
                           tr::testing::wait_until_up(l)
                       ? fd
                       : -1;
        },
        kTwoWs);
    ::close(listen_fd);
}

template <template <bool> class Rig>
void both_waits() {
    tr::testing::teardown::run_table<Rig<false>>(check);
    tr::testing::teardown::run_table<Rig<true>>(check);
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("== #2813: shut_down never waits; the destructor is the one join ==\n");
    both_waits<udp_rig_t>();
    both_waits<tcp_listen_rig_t>();
    both_waits<tcp_dial_rig_t>();
    both_waits<tcp_server_rig_t>();
    both_waits<ws_server_rig_t>();
    both_waits<ws_client_rig_t>();
    test_listener_held_before_its_accept();
    test_frames_behind_a_shut_down();
    return tr::testing::summary("link_teardown_table");
}
