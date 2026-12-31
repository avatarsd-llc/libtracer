/**
 * @file
 * @brief #2198 — the application's liveness check closes a frozen peer on every stream
 *        transport vertex, and leaves a draining or idle one alone.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The link never drops a peer that keeps its socket open and reads nothing on its own: a
 * stalled write is counted, never a verdict (#2174, #2899). The application closes it instead:
 * it calls `transport_t::sweep(now, deadline)` with `now` from its own clock (#2481), and
 * the vertex closes each peer that owed the wire progress (a frame held on it, or a frame or
 * handshake the peer began) and made none since its record fell below `deadline`, and
 * answers when an owing peer is next due. libtracer reads no clock, so the test drives `now`
 * as plain numbers.
 *
 * Per transport, three arms: a frozen peer is closed past the deadline and counted, never
 * before it; a draining peer is not; an idle peer, owing nothing, is not. Each direction is
 * its own row, on the dialers as on the servers (#2812): a server that begins a frame and
 * stops is closed by the dialer, and a self-healing link over it redials. A send burst
 * against a reader that is slow, or has stopped, sheds counted frames and closes nothing; only
 * the check, or a real socket error, takes the link down (#2899).
 *
 * Every link is driven on the test's own thread (#3489); a raw peer that blocks, a reader that
 * keeps draining and a send burst run on threads of their own beside it.
 */

#include <arpa/inet.h>
#include <linux/sockios.h>
#include <linux/tcp.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/common/self_heal_link.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "pumped_io.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;
using tr::testing::pump;
using tr::testing::pump_beside;
using tr::testing::pump_for;
using namespace std::chrono_literals;

/** @brief A loopback listener on an ephemeral port with a small receive buffer. */
struct listener_t {
    int fd = -1;            /**< @brief The listening socket. */
    std::uint16_t port = 0; /**< @brief Its bound port. */
    listener_t() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        const int small = 4096;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        (void)::listen(fd, 4);
        socklen_t len = sizeof(a);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    ~listener_t() {
        if (fd >= 0) ::close(fd);
    }
    listener_t(const listener_t&) = delete;
    listener_t& operator=(const listener_t&) = delete;
};

/** @brief A raw client socket connected to 127.0.0.1:@p port with a small receive buffer. */
int dial_raw(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const int small = 4096;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd);
        return -1;
    }
    const timeval tv{.tv_sec = 5, .tv_usec = 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/** @brief True once the far side of @p fd has closed or shut it down (EOF or reset), its link
 *         driven on @p io. */
bool sees_close(tr::net::wait_module_t& io, int fd) {
    // Reads what the link had put on the wire before it, a small window at a time; 5 s with
    // nothing to read bounds a link that never closed.
    std::vector<std::byte> buf(64 * 1024);
    for (;;) {
        if (!tr::testing::pump_readable(io, fd, 5s)) return false;
        const ssize_t r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r == 0) return true;
        if (r < 0) return errno != EAGAIN && errno != EWOULDBLOCK;
    }
}

/**
 * @brief The socket in this process at the other end of @p peer: the link's own end, found
 *        only so the test can watch its receive queue (-1 when none is open).
 */
int far_end_of(int peer) {
    sockaddr_in far{};
    sockaddr_in near{};
    socklen_t len = sizeof(far);
    if (::getpeername(peer, reinterpret_cast<sockaddr*>(&far), &len) != 0) return -1;
    len = sizeof(near);
    if (::getsockname(peer, reinterpret_cast<sockaddr*>(&near), &len) != 0) return -1;
    for (int fd = 0; fd < 1024; ++fd) {
        sockaddr_in mine{};
        sockaddr_in theirs{};
        socklen_t ml = sizeof(mine);
        socklen_t tl = sizeof(theirs);
        if (fd != peer && ::getsockname(fd, reinterpret_cast<sockaddr*>(&mine), &ml) == 0 &&
            ::getpeername(fd, reinterpret_cast<sockaddr*>(&theirs), &tl) == 0 &&
            mine.sin_family == AF_INET && mine.sin_port == far.sin_port &&
            theirs.sin_port == near.sin_port)
            return fd;
    }
    return -1;
}

/**
 * @brief Drive @p io (bounded) until the link has read @p total bytes off its socket @p fd: the
 *        kernel took them all in, and none is left queued for the link to read.
 *
 * The link reads a byte of a frame in progress with one read per readiness turn, and marks
 * the turn as read-side progress before it reads, so once this returns true that progress is
 * recorded, in a turn that began after the byte was sent.
 */
bool link_has_read(tr::net::wait_module_t& io, int fd, std::uint64_t total) {
    return pump(io, [&] {
        ::tcp_info ti{};
        socklen_t len = sizeof(ti);
        int queued = -1;
        return ::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &len) == 0 &&
               ::ioctl(fd, SIOCINQ, &queued) == 0 && ti.tcpi_bytes_received >= total && queued == 0;
    });
}

/** @brief Read and discard everything on @p fd until @p stop, adding each byte to @p got. */
void drain(int fd, const std::atomic<bool>& stop, std::atomic<std::uint64_t>& got) {
    std::vector<std::byte> buf(64 * 1024);
    const timeval tv{.tv_sec = 0, .tv_usec = 20000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (!stop.load()) {
        const ssize_t r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r > 0) got.fetch_add(static_cast<std::uint64_t>(r), std::memory_order_release);
    }
}

/** @brief Drive @p io (bounded) until @p got reaches @p want. */
template <class Count>
bool reaches(tr::net::wait_module_t& io, const std::atomic<Count>& got, Count want) {
    return pump(io, [&] { return got.load(std::memory_order_acquire) >= want; });
}

/**
 * @brief Drive @p io (bounded) until @p link owes a frame it has begun reading, by its own record:
 *        a check whose deadline is 0 closes nothing, and answers a due time only for a peer
 *        that owes. It stamps the record at `now` 1, as @ref judge's first check does.
 */
template <class Link>
bool owes(tr::net::wait_module_t& io, Link& link) {
    return pump(io, [&] { return link.sweep(1, 0) != 0; });
}

/** @brief Drive @p io (bounded) until @p server carries @p n open peers. */
template <class Server>
bool wait_peers(tr::net::wait_module_t& io, Server& server, std::size_t n) {
    return pump(io, [&] {
        std::size_t open = 0;
        server.enumerate_peers([&](std::string_view) { ++open; });
        return open == n;
    });
}

/** @brief The one peer @p server lists, or an empty name when it lists none or several. */
template <class Server>
std::string listed_peer(Server& server) {
    std::string name;
    std::size_t listed = 0;
    server.enumerate_peers([&](std::string_view n) {
        name = n;
        ++listed;
    });
    return listed == 1 ? name : std::string{};
}

/** @brief Drive @p io (bounded) until @p server lists exactly one peer, a session other than
 *         @p old: a session name carries its tenancy, so a new session never repeats it. */
template <class Server>
bool wait_new_peer(tr::net::wait_module_t& io, Server& server, const std::string& old) {
    return pump(io, [&] {
        const std::string now = listed_peer(server);
        return !now.empty() && now != old;
    });
}

/**
 * @brief The verdict sequence every arm shares: one check stamps the record at `now` 1; a
 *        stuck peer is still kept while its record is not older than the deadline, and is
 *        due one window after it; past it, a frozen one is closed.
 * @return How many closes the final check counted.
 */
template <class Link>
std::size_t judge(Link& link) {
    const std::size_t before = link.frozen_closed();
    (void)link.sweep(1, 0);  // stamps the record (moved since)
    check(link.sweep(2, 1) == 3, "  a stuck peer is due one window after its record");
    check(link.frozen_closed() == before,
          "  nothing is closed while its record is within the deadline");
    check(link.sweep(10, 5) == 0, "  a closed peer owes nothing more");  // record 1 < 5
    return link.frozen_closed() - before;
}

/** @brief Drive @p io (bounded) until @p link reports its connection gone. */
template <class Link>
bool goes_down(tr::net::wait_module_t& io, const Link& link) {
    return pump(io, [&] { return !link.link_up(); });
}

/**
 * @brief Drive @p io (bounded) until @p link reads down and @p downs counts the report, then
 * settle: the link reads down at the egress close, before the driving thread reports it, so the
 *        count is read only once it has arrived, and once more a moment on.
 * @return The number of down reports after the settle; 0 if none arrived in the bound.
 */
template <class Link>
int goes_down(tr::net::wait_module_t& io, const Link& link, const std::atomic<int>& downs) {
    if (!goes_down(io, link)) return 0;
    (void)pump(io, [&] { return downs.load() != 0; });
    pump_for(io, 50ms);  // a second report would land here
    return downs.load();
}

/** @brief The u32-LE length prefix of a 16-byte frame. */
constexpr std::array<std::byte, 4> kPrefix16{std::byte{16}, std::byte{0}, std::byte{0},
                                             std::byte{0}};

const std::vector<std::byte> kBig(8 * 1024 * 1024, std::byte{0x5a});
/** @brief A record a draining peer takes in a moment, well inside every receive cap. */
const std::vector<std::byte> kSmall(256 * 1024, std::byte{0x5b});
/** @brief One @ref kSmall record on a TCP wire: its u32 length prefix, then the bytes. */
const std::uint64_t kRecord = kPrefix16.size() + kSmall.size();

void test_tcp_dialer() {
    std::printf("tcp dialer:\n");
    {
        listener_t l;
        tr::net::wait_module_t io;
        tr::net::tcp_transport_t link("127.0.0.1", l.port, {.wait = &io});
        link.start_receiving();
        const int peer = ::accept(l.fd, nullptr, nullptr);
        check(link.ok() && peer >= 0 && pump(io, [&] { return link.link_up(); }),
              "dialed, and the peer never reads");
        check(link.sweep(100, 50) == 0 && link.frozen_closed() == 0,
              "an idle peer owes nothing: kept, and nothing is due");
        link.send(std::span(kBig));  // cut short: the rest is held on the wire
        check(judge(link) == 1, "a frozen peer is closed past the deadline");
        check(link.frozen_closed() == 1, "and the close is counted");
        check(sees_close(io, peer), "the peer sees the connection go");
        ::close(peer);
    }
    {
        listener_t l;
        tr::net::wait_module_t io;
        tr::net::tcp_transport_t link("127.0.0.1", l.port, {.wait = &io});
        link.start_receiving();
        const int peer = ::accept(l.fd, nullptr, nullptr);
        // A connect in flight is owed (#2857): every verdict below starts from a connected link.
        check(pump(io, [&] { return link.link_up(); }), "  the dial connected");
        // Two records a window, the second sent once the reader has the first, and the check
        // once it has the second: a write of the first finished and recorded its progress
        // before the second's began, so every window moved bytes, however the threads are
        // scheduled (#2928). One record waits at a time, so none is shed.
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> got{0};
        std::thread reader([&] { drain(peer, stop, got); });
        bool kept_up = true;
        for (std::uint64_t now = 1; now <= 20 && kept_up; ++now) {
            link.send(std::span(kSmall));
            kept_up = reaches(io, got, (2 * now - 1) * kRecord);
            link.send(std::span(kSmall));
            kept_up = kept_up && reaches(io, got, 2 * now * kRecord);
            (void)link.sweep(now * 10, now * 10 - 5);
        }
        stop = true;
        reader.join();
        check(kept_up, "  the reader takes every window's records");
        check(link.frozen_closed() == 0 && link.link_up(), "a draining peer is never closed");
        ::close(peer);
    }
    // RX owed (#2812): the server begins a frame, part of its prefix or part of its body,
    // and stops, its socket open; the dialer's own TX is idle.
    for (const std::size_t sent : {std::size_t{2}, kPrefix16.size() + 5}) {
        listener_t l;
        tr::net::wait_module_t io;
        tr::net::tcp_transport_t link("127.0.0.1", l.port, {.wait = &io});
        link.start_receiving();
        const int peer = ::accept(l.fd, nullptr, nullptr);
        // A connect in flight is owed (#2857): every verdict below starts from a connected link.
        check(pump(io, [&] { return link.link_up(); }), "  the dial connected");
        std::array<std::byte, 9> part{};
        std::copy(kPrefix16.begin(), kPrefix16.end(), part.begin());
        (void)::send(peer, part.data(), sent, MSG_NOSIGNAL);
        check(owes(io, link), "  the driving thread reads the partial frame");
        check(judge(link) == 1, sent == 2 ? "a server frozen mid-prefix is closed"
                                          : "a server frozen mid-body is closed");
        check(link.frozen_closed() == 1 && goes_down(io, link),
              "  counted, and the link goes down");
        check(sees_close(io, peer), "  the server sees the connection go");
        ::close(peer);
    }
    {
        // A server that sends a frame one byte a window moves bytes in every window: kept.
        // Each window closes only once the link has read its byte, so the verdict never
        // depends on how soon the driving thread is scheduled (#2928).
        listener_t l;
        tr::net::wait_module_t io;
        tr::net::tcp_transport_t link("127.0.0.1", l.port, {.wait = &io});
        link.start_receiving();
        const int peer = ::accept(l.fd, nullptr, nullptr);
        // A connect in flight is owed (#2857): every verdict below starts from a connected link.
        check(pump(io, [&] { return link.link_up(); }), "  the dial connected");
        const int own = far_end_of(peer);
        (void)::send(peer, kPrefix16.data(), kPrefix16.size(), MSG_NOSIGNAL);
        bool kept_up = own >= 0 && link_has_read(io, own, kPrefix16.size());
        for (std::uint64_t now = 1; now <= 12 && kept_up; ++now) {
            const std::byte b{0};
            (void)::send(peer, &b, 1, MSG_NOSIGNAL);
            kept_up = link_has_read(io, own, kPrefix16.size() + now);
            (void)link.sweep(now * 10, now * 10 - 5);
        }
        check(kept_up, "  the link reads each byte in its own window");
        check(link.frozen_closed() == 0 && link.link_up(),
              "a server that keeps sending slowly is never closed");
        ::close(peer);
    }
}

void test_tcp_server() {
    std::printf("tcp server:\n");
    tr::net::wait_module_t io;
    tr::net::tcp_server_transport_t server(0, {.wait = &io});
    check(server.ok(), "the server listens");
    // TX owed: the client never reads, and a broadcast is held on its wire.
    const int tx = dial_raw(server.local_port());
    check(wait_peers(io, server, 1), "the frozen-TX peer is accepted");
    check(server.sweep(100, 50) == 0 && server.frozen_closed() == 0,
          "an idle peer owes nothing: kept, and nothing is due");
    server.send(std::span(kBig));
    check(judge(server) == 1, "a peer frozen with a frame held on its wire is closed");
    check(listed_peer(server).empty(), "  and it is no longer listed, at once (#2970)");
    check(sees_close(io, tx), "it sees the connection go");
    check(wait_peers(io, server, 0), "and its slot is torn down");
    ::close(tx);
    // RX owed: the client sends two bytes of a length prefix and nothing more.
    const int rx = dial_raw(server.local_port());
    check(wait_peers(io, server, 1), "the frozen-RX peer is accepted");
    const std::string rx_name = listed_peer(server);
    const std::byte half[2] = {std::byte{0x10}, std::byte{0}};
    (void)::send(rx, half, sizeof(half), MSG_NOSIGNAL);
    check(owes(io, server), "  the poll thread reads the half prefix");
    check(judge(server) == 1, "a peer frozen mid-frame is closed");
    check(listed_peer(server).empty(), "  and it is no longer listed, at once");
    check(sees_close(io, rx), "it sees the connection go");
    ::close(rx);
    check(server.frozen_closed() == 2, "both closes are counted");
    // Draining: a reader keeps up with every broadcast.
    // Waited for by name: the broadcasts below go out only once its own session is open.
    const int ok = dial_raw(server.local_port());
    check(wait_new_peer(io, server, rx_name),
          "the draining peer is accepted, a session of its own");
    // Two records a window, each sent once the reader has the one before (#2928).
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> got{0};
    std::thread reader([&] { drain(ok, stop, got); });
    bool kept_up = true;
    for (std::uint64_t now = 1; now <= 20 && kept_up; ++now) {
        server.send(std::span(kSmall));
        kept_up = reaches(io, got, (2 * now - 1) * kRecord);
        server.send(std::span(kSmall));
        kept_up = kept_up && reaches(io, got, 2 * now * kRecord);
        (void)server.sweep(now * 10, now * 10 - 5);
    }
    stop = true;
    reader.join();
    check(kept_up, "  the reader takes every window's records");
    check(server.frozen_closed() == 2, "a draining peer is never closed");
    ::close(ok);
}

void test_ws_server() {
    std::printf("ws server:\n");
    std::atomic<int> delivered{0};
    auto rx = [&](std::span<const std::byte>) {
        delivered.fetch_add(1, std::memory_order_release);
    };
    tr::net::wait_module_t io;
    tr::net::ws_server_transport_t server(0, {.wait = &io});
    check(server.ok(), "the server listens");
    // A peer that connects and never finishes its opening handshake owes it.
    const int hs = dial_raw(server.local_port());
    const std::string_view part = "GET / HTTP/1.1\r\nHost: x\r\n";
    (void)::send(hs, part.data(), part.size(), MSG_NOSIGNAL);
    // A WS slot owes its handshake from the accept on, so owing alone does not show the read:
    // the read is shown by the server's end having taken every byte sent. A read after this
    // would mark progress inside the verdicts below.
    check(owes(io, server) && link_has_read(io, far_end_of(hs), part.size()),
          "  the poll thread reads the partial handshake");
    // Not open before its 101: a broadcast skips it, and the skip is counted (#2970).
    const std::uint64_t shed = server.drop_stats().dropped_tx;
    server.send(std::span<const std::byte>(kPrefix16));
    check(server.drop_stats().dropped_tx == shed + 1,
          "  a broadcast it cannot take yet is counted as shed");
    // Before its 101 the peer is pending (#2152): the request window judges it (#3199), apart
    // from the check's deadline, and what it sends never extends it. `owes` stamped it at 1.
    constexpr std::uint64_t kWindow = tr::net::kWsRequestWindow;
    const std::size_t before = server.frozen_closed();
    check(server.sweep(kWindow + 1, kWindow - 4) == kWindow + 2,
          "  a peer in its handshake is due one request window after its record");
    check(server.frozen_closed() == before, "  nothing is closed within the window");
    (void)server.sweep(kWindow + 2, kWindow - 3);
    check(server.frozen_closed() == before + 1 && server.stats().request_expired == 1,
          "a peer stalled in its handshake is closed at the request window");
    check(sees_close(io, hs), "it sees the connection go");
    ::close(hs);
    // A real client, open and idle, owes nothing; one that drains every broadcast is kept.
    // The server records the peer as owing nothing only when the pass that reads the handshake
    // returns, and a check made before that would close it: its fake clock is already past the
    // deadline. One tiny frame the server delivers shows that pass is over.
    server.set_receiver(rx);
    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(), {.wait = &io});
    std::atomic<int> taken{0};
    auto take = [&](std::span<const std::byte>) { taken.fetch_add(1, std::memory_order_release); };
    client.set_receiver(take);
    client.start_receiving();
    check(client.ok() && wait_peers(io, server, 1) && pump(io, [&] { return client.link_up(); }),
          "the client is open");
    const std::array<std::byte, 4> probe{};
    client.send(std::span<const std::byte>(probe));
    (void)reaches(io, delivered, 1);
    check(delivered.load(std::memory_order_acquire) == 1, "the server has read past the handshake");
    check(server.sweep(100, 50) == 0 && server.sweep(200, 150) == 0 && server.frozen_closed() == 1,
          "an idle, open peer owes nothing: kept, and nothing is due");
    // Two records a window, each sent once the client has taken the one before (#2928).
    // The client receives into its default rx backend, which a heap-rooted build bounds
    // (`kRxMaxSegment`), so a record is sized to what this client takes: at most its
    // effective cap. A larger frame would be refused and the connection failed, which is a
    // different property from the one this case pins.
    const std::span<const std::byte> record(kSmall.data(),
                                            std::min(kSmall.size(), client.effective_max_frame()));
    bool kept_up = true;
    for (int now = 1; now <= 10 && kept_up; ++now) {
        server.send(record);
        kept_up = reaches(io, taken, 2 * now - 1);
        server.send(record);
        kept_up = kept_up && reaches(io, taken, 2 * now);
        const auto at = static_cast<std::uint64_t>(1000 + now * 10);
        (void)server.sweep(at, at - 5);
    }
    check(kept_up, "  the client takes every window's records");
    check(server.frozen_closed() == 1 && client.link_up(), "a draining peer is never closed");
    check(server.frozen_closed() == 1, "the one close is counted");
}

/** @brief Accept one WS client on @p l, answer its handshake with a 101 followed by
 *         @p tail, and return the server's end; it never reads again. */
int ws_accept(const listener_t& l, std::string_view tail) {
    const int peer = ::accept(l.fd, nullptr, nullptr);
    std::string req;
    char c;
    while (req.find("\r\n\r\n") == std::string::npos && ::recv(peer, &c, 1, 0) == 1) req += c;
    const std::size_t k = req.find("Sec-WebSocket-Key: ") + 19;
    const std::string key = req.substr(k, req.find("\r\n", k) - k);
    std::string head =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    head += tr::net::ws::accept_key(key);
    head += "\r\n\r\n";
    head += tail;
    (void)::send(peer, head.data(), head.size(), MSG_NOSIGNAL);
    return peer;
}

void test_ws_client() {
    std::printf("ws client:\n");
    listener_t l;
    // A server that answers the handshake and then never reads.
    int peer = -1;
    tr::net::wait_module_t io;
    tr::net::ws_client_transport_t client("127.0.0.1", l.port, {.wait = &io});
    client.start_receiving();
    pump_beside(io, [&] { peer = ws_accept(l, {}); });
    check(client.ok() && peer >= 0 && pump(io, [&] { return client.link_up(); }),
          "the handshake completed, and the server never reads");
    check(client.sweep(100, 50) == 0 && client.frozen_closed() == 0,
          "an idle peer owes nothing: kept, and nothing is due");
    client.send(std::span(kBig));
    check(judge(client) == 1, "a frozen server is closed past the deadline");
    check(client.frozen_closed() == 1, "and the close is counted");
    check(sees_close(io, peer), "the server sees the connection go");
    ::close(peer);
    // RX owed (#2812): the server sends the first byte of a binary frame behind its 101 and
    // stops, its socket open; the client's own TX is idle.
    listener_t l2;
    tr::net::ws_client_transport_t stuck("127.0.0.1", l2.port, {.wait = &io});
    stuck.start_receiving();
    pump_beside(io, [&] { peer = ws_accept(l2, std::string_view("\x82", 1)); });
    check(pump(io, [&] { return stuck.link_up(); }) && owes(io, stuck),
          "  the driving thread feeds the partial frame");
    check(stuck.ok() && judge(stuck) == 1, "a server frozen mid-frame is closed");
    check(stuck.frozen_closed() == 1 && goes_down(io, stuck), "  counted, and the link goes down");
    check(sees_close(io, peer), "  the server sees the connection go");
    ::close(peer);
}

/**
 * @brief A self-healing link forwards the check to its current socket (#2812): a server
 *        frozen mid-frame is closed through it, and the link redials on the app's `now`.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_self_heal_redials() {
    if constexpr (kOn) {
        std::printf("self-heal over a tcp dialer:\n");
        listener_t l;
        const timeval tv{.tv_sec = 5, .tv_usec = 0};  // bounds an accept that never comes
        ::setsockopt(l.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        tr::net::conn_settings_t settings;
        settings.addr = "127.0.0.1";
        settings.port = l.port;
        settings.backoff_ms = 1;
        std::atomic<int> ups{0};
        static tr::net::wait_module_t* s_io = nullptr;  // the factory captures nothing
        tr::net::wait_module_t io;
        s_io = &io;
        tr::net::self_heal_link_t engine(
            [](const tr::net::conn_settings_t& c, const tr::wire::tlv_node_t*,
               tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                return tr::mem::make_poly<tr::net::tcp_transport_t>(
                    src, c.addr, c.port, tr::net::tcp_config_t{.wait = s_io});
            },
            settings, std::span<const std::byte>{}, false, tr::mem::default_root());
        const auto publish = [&ups](tr::net::link_state_t s) {
            if (s == tr::net::link_state_t::UP) ups.fetch_add(1);
            return true;
        };
        engine.set_liveness_publisher(publish);
        // The owner's part: each state the engine hands back is written, then `born` asks for
        // the next.
        for (auto s = engine.born(); s; s = engine.born()) publish(*s);
        for (auto s = engine.acquire(); s; s = engine.born()) publish(*s);
        const int first = ::accept(l.fd, nullptr, nullptr);
        (void)pump(io, [&] { return ups.load() != 0; });
        check(first >= 0 && ups.load() == 1, "the link dialed and came up");
        (void)::send(first, kPrefix16.data(), 2, MSG_NOSIGNAL);
        check(owes(io, engine), "  the driving thread reads the partial frame");
        (void)engine.sweep(1, 0);
        (void)engine.sweep(2, 1);
        (void)engine.sweep(10, 5);
        check(sees_close(io, first), "the frozen server is closed through the self-healing link");
        ::close(first);
        // The heal waits `backoff` on the app's clock: keep calling until it redials.
        listener_t* const lp = &l;
        int second = -1;
        std::thread acc([&] { second = ::accept(lp->fd, nullptr, nullptr); });
        for (std::uint64_t now = 11; now < 600 && ups.load() < 2; ++now) {
            (void)engine.sweep(now, now - 1);
            pump_for(io, 10ms);
        }
        acc.join();
        check(ups.load() == 2 && second >= 0, "the link redialed and came up again");
        ::close(second);
        for (auto s = engine.release(); s; s = engine.born()) publish(*s);
    }
}

/**
 * @brief Sends in one burst (#2899): far past the 512 offers (64 rings of the control lane's
 *        depth 8) in a row after which the egress used to condemn a link whose reader was
 *        still reading.
 */
constexpr int kBurst = 8192;
/** @brief One burst frame: a few of them fill the reader's small receive window. */
const std::vector<std::byte> kBurstFrame(16 * 1024, std::byte{0x5c});

/** @brief A dialed TCP or WebSocket link and the raw far end it talks to. */
template <class Link>
struct dialed_t {
    listener_t l;               /**< @brief Where the far end listens. */
    int peer = -1;              /**< @brief The far end, raw. */
    tr::net::wait_module_t io;  /**< @brief Drives @ref link, on the test's thread. */
    std::unique_ptr<Link> link; /**< @brief The link under test. */
    std::atomic<int> downs{0};  /**< @brief Link-down reports. */
    bool connected = false;     /**< @brief The dial connected before the arm began. */
    explicit dialed_t(bool ws) {
        link.reset(new Link("127.0.0.1", l.port, {.wait = &io}));
        if (link->set_link_state_notifier(
                [](void* c, bool up) {
                    if (!up) static_cast<std::atomic<int>*>(c)->fetch_add(1);
                },
                &downs))
            downs.fetch_add(1);
        link->start_receiving();
        pump_beside(io, [&] { peer = ws ? ws_accept(l, {}) : ::accept(l.fd, nullptr, nullptr); });
        // A send before the dial is up is a counted drop (#2857): every arm starts from a
        // connected link, so a burst lands on the socket, not on a dial.
        connected = pump(io, [&] { return link->link_up(); });
    }
    ~dialed_t() {
        link.reset();
        if (peer >= 0) ::close(peer);
    }
    dialed_t(const dialed_t&) = delete;
    dialed_t& operator=(const dialed_t&) = delete;

    /** @brief Send the whole burst as fast as the loop goes, sweeping nothing, on a sender
     *         thread that races the driving one. */
    void burst() {
        pump_beside(io, [&] {
            for (int i = 0; i < kBurst; ++i) link->send(std::span(kBurstFrame));
        });
    }
    /** @brief The link is still up a moment after the burst: a verdict reached in the burst
     *         would have shut the socket and the driving thread reported it down by now. */
    [[nodiscard]] bool stays_up() {
        pump_for(io, 300ms);
        return link->link_up() && downs.load() == 0;
    }
};

/**
 * @brief #2899 — a burst against a slow reader that is still reading keeps the link up: what
 *        does not fit is shed and counted, and the liveness check closes nothing.
 */
template <class Link>
void burst_against_a_slow_reader(bool ws) {
    dialed_t<Link> d(ws);
    check(d.connected && d.peer >= 0, "  dialed, and the reader reads slowly");
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> read{0};
    std::thread reader([&] {
        std::vector<std::byte> buf(16 * 1024);
        const timeval tv{.tv_sec = 0, .tv_usec = 20000};
        ::setsockopt(d.peer, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (!stop.load()) {
            const ssize_t n = ::recv(d.peer, buf.data(), buf.size(), 0);
            if (n > 0) read.fetch_add(static_cast<std::size_t>(n));
            if (n == 0) break;
            std::this_thread::sleep_for(5ms);  // slow, but it never stops
        }
    });
    d.burst();
    const bool up = d.stays_up();
    stop = true;
    reader.join();
    check(read.load() > 0, "  the reader drained bytes throughout");
    check(up, "  the link is still up after the burst");
    check(d.link->drop_stats().dropped_tx > 0, "  the excess is shed and counted");
    check(d.link->frozen_closed() == 0, "  and the liveness check closed nothing");
    std::printf("  dropped=%llu stalled=%llu read=%zu\n",
                static_cast<unsigned long long>(d.link->drop_stats().dropped_tx),
                static_cast<unsigned long long>(d.link->stalled_tx()), read.load());
}

/**
 * @brief #2899 — a reader that stopped reading survives the burst and is closed only by the
 *        application's check, one full interval on: counted once, torn down once, every
 *        egress open paired with one close.
 */
template <class Link>
void stopped_reader_closed_by_the_sweep_alone(bool ws) {
    static std::atomic<int> opens{0}, closes{0};
    opens.store(0);
    closes.store(0);
    struct hook_guard_t {
        ~hook_guard_t() { tr::detail::egress_open_close_hook_t::hook = nullptr; }
    } const guard;
    if constexpr (tr::graph::kFaultInjection)
        tr::detail::egress_open_close_hook_t::hook = [](bool opened) noexcept {
            (opened ? opens : closes).fetch_add(1);
        };
    {
        dialed_t<Link> d(ws);
        check(d.connected && d.peer >= 0, "  dialed, and the reader never reads");
        d.burst();
        check(d.stays_up(), "  the burst alone closes nothing");
        check(d.link->frozen_closed() == 0 && d.link->drop_stats().dropped_tx > 0,
              "  its excess is shed and counted, and nothing is frozen yet");
        check(judge(*d.link) == 1, "  the check closes it one full interval on");
        check(goes_down(d.io, *d.link, d.downs) == 1, "  the link goes down, once");
        check(sees_close(d.io, d.peer), "  the reader sees the connection go");
    }
    if constexpr (tr::graph::kFaultInjection)
        check(opens.load() == 1 && closes.load() == 1,
              "  torn down once: the one open paired with one close");
}

/**
 * @brief #2899 — a real socket error still condemns at once: the reader resets the connection
 *        with a frame held part-written on its wire, and the link goes down with no check run.
 */
template <class Link>
void socket_error_condemns_at_once(bool ws) {
    dialed_t<Link> d(ws);
    check(d.connected && d.peer >= 0, "  dialed");
    d.link->send(std::span(kBig));  // cut short: the rest is held on the wire
    const ::linger rst{.l_onoff = 1, .l_linger = 0};
    ::setsockopt(d.peer, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst));
    ::close(d.peer);  // RST
    d.peer = -1;
    d.link->send(std::span(kSmall));  // resumes the held frame into the reset socket
    check(goes_down(d.io, *d.link, d.downs) == 1, "  the link goes down once, with no check run");
    check(d.link->frozen_closed() == 0, "  and it was not the liveness check that closed it");
}

void test_burst_keeps_a_live_link() {
    std::printf("a send burst against a slow reader keeps the link up (#2899):\n");
    std::printf(" tcp dialer:\n");
    burst_against_a_slow_reader<tr::net::tcp_transport_t>(false);
    std::printf(" ws dialer:\n");
    burst_against_a_slow_reader<tr::net::ws_client_transport_t>(true);
    std::printf("a reader that stopped is closed by the check alone (#2899):\n");
    std::printf(" tcp dialer:\n");
    stopped_reader_closed_by_the_sweep_alone<tr::net::tcp_transport_t>(false);
    std::printf(" ws dialer:\n");
    stopped_reader_closed_by_the_sweep_alone<tr::net::ws_client_transport_t>(true);
    std::printf("a real socket error still condemns at once (#2899):\n");
    std::printf(" tcp dialer:\n");
    socket_error_condemns_at_once<tr::net::tcp_transport_t>(false);
    std::printf(" ws dialer:\n");
    socket_error_condemns_at_once<tr::net::ws_client_transport_t>(true);
}

}  // namespace

int main() {
    std::printf("== #2198: the application's liveness check closes frozen peers ==\n");
    test_tcp_dialer();
    test_tcp_server();
    test_ws_server();
    test_ws_client();
    test_self_heal_redials();
    test_burst_keeps_a_live_link();
    return tr::testing::summary("frozen_peer_test");
}
