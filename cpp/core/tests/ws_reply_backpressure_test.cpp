/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #3154: a reply the WebSocket server produces is never dropped while its session
 *        lives. Reply pressure pauses the session's reads; its close counts what it lost.
 *
 * A raw client writes requests faster than the replies drain, because it does not read its
 * replies for a while. Each request is answered on the server's driving thread, as the router
 * answers one, through the session's control lane. While the replies wait for the socket the
 * server stops reading that session, so the client's writes stall on a closed TCP window
 * instead of the server shedding replies. Once the client reads, every request gets exactly one
 * reply and no frame was dropped.
 *
 * Then a reply write that cuts its frame mid-way closes the session: the close counts the
 * replies still queued in the server's close statistics and on its departure notification,
 * and its cause as a cut frame, apart from a socket error. The cut is forced through the
 * link-time wraps of `send(2)` and `sendmsg(2)`, which pass every other write through.
 *
 * The window case runs at 16 and at 32 requests in flight per write burst as well as with an
 * unbounded writer: the bytes a stalled session leaves in the kernel are bounded by the
 * advertised window, not by anything the server holds.
 *
 * With a real router the same holds for its READ replies, and for the replies to a session's
 * parked AWAITs, which a write answers from the writer's thread while that session's
 * replies are stalled.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using namespace std::chrono_literals;
namespace ws = tr::net::ws;
using tr::testing::check;

/** @brief Each request's payload, and each reply's: small requests, large replies, so the
 *         replies fill the socket long before the requests do. */
constexpr std::size_t kRequestBytes = 32;
constexpr std::size_t kReplyBytes = 4096;
/** @brief A reply on the wire: a 4-byte server header (126 + 16-bit length), then the body. */
constexpr std::size_t kReplyWire = 4 + kReplyBytes;

/** @brief Connect a raw TCP client with a small receive buffer to `127.0.0.1:port`. */
int tcp_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    const int small = 4096;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/** @brief Write every byte of @p b ; false once the peer is gone. */
bool write_all(int fd, const void* b, std::size_t n) {
    const auto* p = static_cast<const char*>(b);
    for (std::size_t off = 0; off < n;) {
        const ssize_t w = ::send(fd, p + off, n - off, MSG_NOSIGNAL);
        if (w <= 0) return false;
        off += static_cast<std::size_t>(w);
    }
    return true;
}

/** @brief Read exactly @p n bytes within @p budget ; the bytes read. */
std::size_t read_n(int fd, std::size_t n, std::chrono::milliseconds budget) {
    std::array<char, 16384> chunk{};
    std::size_t got = 0;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (got < n && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 25) <= 0) continue;
        const ssize_t r = ::recv(fd, chunk.data(), std::min(chunk.size(), n - got), 0);
        if (r <= 0) break;
        got += static_cast<std::size_t>(r);
    }
    return got;
}

/** @brief No byte arrives on @p fd within @p quiet: nothing was sent twice. */
bool stays_quiet(int fd, std::chrono::milliseconds quiet) {
    pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
    return ::poll(&pfd, 1, static_cast<int>(quiet.count())) == 0;
}

/** @brief Close @p fd with a reset (`SO_LINGER` 0), not a FIN. */
void reset_close(int fd) {
    const linger l{.l_onoff = 1, .l_linger = 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    ::close(fd);
}

/** @brief Server frames read off a stream: replies (a @ref kReplyBytes payload) apart from
 *         the rest. */
struct frame_counter_t {
    std::vector<std::byte> rest;
    std::size_t replies = 0;
    std::size_t others = 0;
    /** @brief Count every whole frame in @p got. */
    void feed(std::span<const std::byte> got) {
        rest.insert(rest.end(), got.begin(), got.end());
        std::size_t at = 0;
        for (;;) {
            if (rest.size() - at < 2) break;
            std::size_t len = std::to_integer<std::size_t>(rest[at + 1]) & 0x7FU;
            std::size_t head = 2;
            if (len == 126) {
                if (rest.size() - at < 4) break;
                len = (std::to_integer<std::size_t>(rest[at + 2]) << 8) |
                      std::to_integer<std::size_t>(rest[at + 3]);
                head = 4;
            }
            if (rest.size() - at < head + len) break;
            (len == kReplyBytes ? replies : others) += 1;
            at += head + len;
        }
        rest.erase(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(at));
    }
};

constexpr std::string_view kUpgrade =
    "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

/** @brief The opening handshake; true once the whole 101 response is read. */
bool handshake(int fd) {
    if (!write_all(fd, kUpgrade.data(), kUpgrade.size())) return false;
    std::string resp;
    char c = 0;
    while (resp.find("\r\n\r\n") == std::string::npos && ::recv(fd, &c, 1, 0) == 1) resp += c;
    return resp.find("101 Switching Protocols") != std::string::npos;
}

/** @brief One masked binary request of @ref kRequestBytes (RFC 6455 §5.3). */
std::array<std::byte, 2 + 4 + kRequestBytes> request_frame() {
    std::array<std::byte, 2 + 4 + kRequestBytes> f{};
    f[0] = std::byte{0x82};
    f[1] = static_cast<std::byte>(0x80U | kRequestBytes);
    const std::array<std::uint8_t, 4> mask{0x37, 0xFA, 0x21, 0x3D};
    for (std::size_t i = 0; i < 4; ++i) f[2 + i] = static_cast<std::byte>(mask[i]);
    for (std::size_t i = 0; i < kRequestBytes; ++i)
        f[6 + i] = static_cast<std::byte>(static_cast<std::uint8_t>(i) ^ mask[i % 4]);
    return f;
}

/** @brief A server whose receiver answers every request with one reply on its own thread,
 *         as the router answers a request: the reply rides the session's control lane. */
struct echo_server_t {
    tr::net::ws_server_transport_t server{0, tr::net::ws_server_config_t{}};
    std::atomic<std::size_t> requests{0};
    std::array<std::byte, kReplyBytes> reply{};
    /** @brief The receiver, bound by address. */
    struct answer_t {
        echo_server_t* self;
        void operator()(std::span<const std::byte>) const {
            self->requests.fetch_add(1);
            self->server.send(std::span<const std::byte>(self->reply));
        }
    } answer{this};
    echo_server_t() { server.set_receiver(answer); }
};

/**
 * @brief @p total requests from a writer that never waits for a reply, in bursts of @p burst
 *        (0: one unbounded burst), while the reader starts only after a pause.
 */
void fast_writer_case(std::size_t total, std::size_t burst) {
    std::printf("-- %zu requests, %s in flight: one reply each, none shed\n", total,
                burst == 0 ? "unbounded" : std::to_string(burst).c_str());
    echo_server_t e;
    check(e.server.ok(), "the server listens");
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    const auto frame = request_frame();
    std::thread writer([&] {
        for (std::size_t i = 0; i < total; ++i) {
            if (!write_all(fd, frame.data(), frame.size())) return;
            if (burst != 0 && (i + 1) % burst == 0) std::this_thread::yield();
        }
    });
    // The client reads nothing yet: the replies fill the server's socket and the client's
    // window, and the server stops reading while the requests wait in TCP.
    // On a loaded host the fill takes longer: wait for reads to stop, up to 5 s.
    bool paused = false;
    for (int i = 0; i < 25 && !paused; ++i) {
        const std::size_t at = e.requests.load();
        std::this_thread::sleep_for(200ms);
        paused = e.requests.load() == at && at < total;
    }
    check(paused, "the server paused reading the session while requests waited");
    check(e.server.drop_stats().dropped_tx == 0, "no reply was shed while reads paused");
    const std::size_t got = read_n(fd, total * kReplyWire, 20s);
    writer.join();
    check(got == total * kReplyWire, "every request got exactly one reply");
    check(stays_quiet(fd, 100ms), "and no reply came twice");
    check(e.requests.load() == total, "every request was read");
    check(e.server.drop_stats().dropped_tx == 0, "and no reply was shed");
    ::close(fd);
}

/** @brief A peer that resets while nothing of ours is held is a socket-error close. */
void reset_with_nothing_held_case() {
    std::printf("-- a reset with nothing held is a socket-error close, nothing lost\n");
    echo_server_t e;
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    const auto frame = request_frame();
    check(write_all(fd, frame.data(), frame.size()), "one request sent");
    check(read_n(fd, kReplyWire, 5s) == kReplyWire, "its reply read");
    reset_close(fd);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (e.server.stats().socket_error == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    const auto stats = e.server.stats();
    check(stats.socket_error == 1, "the reset is counted as a socket error");
    check(stats.cut_frame == 0 && stats.lost == 0, "with no frame cut and none lost");
}

/**
 * @brief Another thread broadcasts on a vertex lane the whole time, so it often holds the
 *        session's writer role while the session's requests arrive: still one reply each.
 */
void concurrent_broadcaster_case() {
    std::printf("-- a broadcaster on another thread: one reply per request, none shed\n");
    echo_server_t e;
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    std::atomic<bool> stop{false};
    std::thread broadcaster([&] {
        static const int vertex = 0;
        const tr::graph::delivery_lane_t lane{.key = &vertex, .depth = 1, .reliable = false};
        const std::array<std::byte, 16> tick{};
        const tr::graph::value_ref_t value = tr::graph::value_ref_t::adopt(
            tr::graph::value_t::make_copy(tick, tr::mem::heap_source()));
        while (!stop.load())
            e.server.send(std::span<const std::span<const std::byte>>{}, *value, lane);
    });
    constexpr std::size_t kTotal = 500;
    const auto frame = request_frame();
    std::thread writer([&] {
        for (std::size_t i = 0; i < kTotal; ++i)
            if (!write_all(fd, frame.data(), frame.size())) return;
    });
    frame_counter_t count;
    std::array<std::byte, 16384> chunk{};
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (count.replies < kTotal && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 25) <= 0) continue;
        const ssize_t r = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (r <= 0) break;
        count.feed(std::span<const std::byte>(chunk.data(), static_cast<std::size_t>(r)));
    }
    stop.store(true);
    broadcaster.join();
    writer.join();
    std::printf("   %zu replies, %zu broadcasts\n", count.replies, count.others);
    check(count.replies == kTotal, "every request got exactly one reply");
    check(e.requests.load() == kTotal, "every request was read");
    ::close(fd);
}

/**
 * @brief The write seam, parking a write of the thread that asks for it: the writer role stays
 *        held, so the session's egress is busy on that thread for as long as the test wants.
 */
struct park_t {
    std::mutex m;
    std::condition_variable cv;
    bool parked = false;
    bool released = false;
    int fail_with = 0; /**< @brief The errno the parked write fails with once released (0: none). */
};
park_t g_park;
thread_local bool t_park_here = false; /**< @brief This thread's next write parks. */

int park_hook() noexcept {
    if (!t_park_here) return 0;
    t_park_here = false;
    std::unique_lock lock(g_park.m);
    g_park.parked = true;
    g_park.cv.notify_all();
    g_park.cv.wait(lock, [] { return g_park.released; });
    return g_park.fail_with;
}

thread_local bool t_park_release = false; /**< @brief This thread's next role release parks. */

/** @brief The role-release seam: on a thread that asks, park after the holder asked for
 *         writability and before it lets the role go (`egress_release_hook_t`, #3396). */
void park_release_hook() noexcept {
    if (!t_park_release) return;
    t_park_release = false;
    std::unique_lock lock(g_park.m);
    g_park.parked = true;
    g_park.cv.notify_all();
    g_park.cv.wait(lock, [] { return g_park.released; });
}

/** @brief Park the calling thread's next write; @p fail_with is what it fails with. */
void arm_park(int fail_with) {
    const std::lock_guard lock(g_park.m);
    g_park.parked = false;
    g_park.released = false;
    g_park.fail_with = fail_with;
}

bool await_parked() {
    std::unique_lock lock(g_park.m);
    return g_park.cv.wait_for(lock, 5s, [] { return g_park.parked; });
}

void release_park() {
    const std::lock_guard lock(g_park.m);
    g_park.released = true;
    g_park.cv.notify_all();
}

/** @brief The bytes of a reply the cut write moves: inside its 4-byte header. */
constexpr std::size_t kCutBytes = 3;
/** @brief This thread's writes left to cut: at 2 the next parks on @ref g_park and then moves
 *         @ref kCutBytes, at 1 the retry of the rest finds the socket reset. */
thread_local int t_cut_writes = 0;

/** @brief The bytes of @p len this thread's write may move; 0 fails it as a reset. */
std::size_t cut_allows(std::size_t len) {
    if (t_cut_writes == 0) return len;
    if (--t_cut_writes == 0) return 0;
    std::unique_lock lock(g_park.m);
    g_park.parked = true;
    g_park.cv.notify_all();
    g_park.cv.wait(lock, [] { return g_park.released; });
    return std::min(len, kCutBytes);
}

}  // namespace

extern "C" {
ssize_t __real_send(int fd, const void* buf, std::size_t len, int flags);
ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);

/** @brief The link-time wrap of `send(2)`: cut on cue (@ref cut_allows), else write. */
ssize_t __wrap_send(int fd, const void* buf, std::size_t len, int flags) {
    const std::size_t n = cut_allows(len);
    if (n == 0) {
        errno = ECONNRESET;
        return -1;
    }
    return __real_send(fd, buf, n, flags);
}

/** @brief The link-time wrap of `sendmsg(2)`: cut on cue (@ref cut_allows), else write. A cut
 *         moves the first entry's first bytes. */
ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    std::size_t len = 0;
    for (std::size_t i = 0; i < msg->msg_iovlen; ++i) len += msg->msg_iov[i].iov_len;
    const std::size_t n = cut_allows(len);
    if (n == 0) {
        errno = ECONNRESET;
        return -1;
    }
    if (n == len) return __real_sendmsg(fd, msg, flags);
    return __real_send(fd, msg->msg_iov[0].iov_base, std::min(n, msg->msg_iov[0].iov_len), flags);
}
}

namespace {

/**
 * @brief A reply write that cuts its frame mid-way and then finds the socket reset closes the
 *        session as a cut frame, not a socket error, and counts the replies still queued
 *        behind it, on the server and on the session's departure.
 *
 * The cut is forced, not hoped for: the replying thread's write parks in the send wrap,
 * holding the session's egress, while the test queues replies behind it. Released, it moves
 * @ref kCutBytes of its frame, and the retry of the rest is refused as a reset.
 */
void cut_frame_close_case() {
    std::printf("-- a write cut mid-frame closes as a cut frame, its queued replies counted\n");
    tr::net::ws_server_config_t cfg{};
    cfg.peer_named = true;
    tr::net::ws_server_transport_t server{0, cfg};
    const std::array<std::byte, kReplyBytes> reply{};
    tr::net::bus_link_t* const bus = server.bus();
    check(bus != nullptr, "the server is peer-named");
    if (bus == nullptr) return;
    struct asker_t {
        std::mutex m;
        std::condition_variable cv;
        tr::net::peer_handle_t peer{};
        bool asked = false;
    } asker;
    auto note = [&](tr::net::peer_handle_t from, std::span<const std::byte>) {
        const std::lock_guard lock(asker.m);
        asker.peer = from;
        asker.asked = true;
        asker.cv.notify_all();
    };
    bus->set_peer_receiver(note);
    struct down_t {
        std::atomic<std::uint32_t> lost{0};
        std::atomic<int> calls{0};
    } down;
    bus->set_peer_down_notifier(
        [](void* c, tr::net::peer_handle_t, std::string_view, std::uint32_t lost) {
            auto& d = *static_cast<down_t*>(c);
            d.lost.store(lost);
            d.calls.fetch_add(1);
        },
        &down);
    check(server.ok(), "the server listens");
    const int fd = tcp_connect(server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    const auto frame = request_frame();
    check(write_all(fd, frame.data(), frame.size()), "one request sent");
    tr::net::transport_t* to = nullptr;
    {
        std::unique_lock lock(asker.m);
        if (asker.cv.wait_for(lock, 5s, [&] { return asker.asked; }))
            to = bus->peer_link_of(asker.peer);
    }
    check(to != nullptr, "the request names its session's link");
    if (to == nullptr) {
        ::close(fd);
        return;
    }
    arm_park(0);
    std::thread holder([&] {
        t_cut_writes = 2;  // parks, then cuts its frame after kCutBytes
        to->send(std::span<const std::byte>(reply));
    });
    check(await_parked(), "the replying thread holds the session's egress");
    constexpr std::uint32_t kQueued = 3;
    for (std::uint32_t i = 0; i < kQueued; ++i) to->send(std::span<const std::byte>(reply));
    release_park();
    holder.join();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (down.calls.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    const auto stats = server.stats();
    std::printf("   lost %u on the departure, %u on the server; cut %u, error %u, shed %llu\n",
                static_cast<unsigned>(down.lost.load()), static_cast<unsigned>(stats.lost),
                static_cast<unsigned>(stats.cut_frame), static_cast<unsigned>(stats.socket_error),
                static_cast<unsigned long long>(server.drop_stats().dropped_tx));
    check(down.calls.load() == 1, "the session's departure was announced");
    check(stats.cut_frame == 1, "the close is counted as a cut frame");
    check(stats.socket_error == 0, "and not as a socket error");
    check(stats.lost == kQueued, "the replies queued behind the cut one are counted as lost");
    check(down.lost.load() == kQueued, "and so on the session's departure");
    check(server.drop_stats().dropped_tx == 1, "the cut reply itself is counted as shed");
    std::array<std::byte, 64> b{};
    std::size_t got = 0;
    for (;;) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        const ssize_t r = ::poll(&pfd, 1, 5000) == 1 ? ::recv(fd, b.data(), b.size(), 0) : -1;
        if (r <= 0) break;
        got += static_cast<std::size_t>(r);
    }
    check(got == kCutBytes, "the client reads the cut frame's first bytes, then the end");
    ::close(fd);
}

/**
 * @brief Sessions whose opening turn has ended (`ws_peer_published_hook_t`): the 101 written,
 *        the session open, and the driving thread out of its writer role.
 *
 * A client reads its 101 while the driver still holds that role, so a send it makes then can
 * find the role taken and leave its frame for the driver to write. A case that needs its own
 * thread to hold the egress waits for this instead.
 */
struct published_t {
    std::mutex m;
    std::condition_variable cv;
    std::size_t n = 0;
};
published_t g_published;

void published_hook() {
    const std::lock_guard lock(g_published.m);
    ++g_published.n;
    g_published.cv.notify_all();
}

/** @brief Sessions published so far. */
std::size_t published() {
    const std::lock_guard lock(g_published.m);
    return g_published.n;
}

/** @brief Whether a session past the first @p before has been published. */
bool await_published(std::size_t before) {
    std::unique_lock lock(g_published.m);
    return g_published.cv.wait_for(lock, 5s, [&] { return g_published.n > before; });
}

/** @brief The process's CPU time. */
std::chrono::nanoseconds cpu_now() {
    timespec ts{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
}

/**
 * @brief A request arrives while another thread holds the session's egress: the driver
 *        pauses the session's reads on the wait instead of being woken for them on every pass,
 *        and reads the request once that writer lets the egress go.
 */
void paused_read_does_not_spin_case() {
    std::printf("-- an egress busy on another thread pauses the reads: no wake-up spin\n");
    echo_server_t e;
    const std::size_t before = published();
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    check(await_published(before), "and its opening turn ended: the egress is idle");
    arm_park(0);
    std::thread holder([&] {
        t_park_here = true;  // this thread's write holds the writer role until released
        e.server.send(std::span<const std::byte>(e.reply));
    });
    check(await_parked(), "another thread holds the session's egress");
    const auto frame = request_frame();
    check(write_all(fd, frame.data(), frame.size()), "a request arrives meanwhile");
    std::this_thread::sleep_for(50ms);  // the driver sees it and pauses
    const auto cpu0 = cpu_now();
    std::this_thread::sleep_for(300ms);
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(cpu_now() - cpu0);
    std::printf("   %lld ms of CPU over 300 ms with the egress held\n",
                static_cast<long long>(spent.count()));
    check(spent < 60ms, "the driver sleeps while the egress is held");
    check(e.requests.load() == 0, "and the request is not read yet");
    release_park();
    holder.join();
    check(read_n(fd, 2 * kReplyWire, 5s) == 2 * kReplyWire,
          "released, the held frame goes out and the request is answered");
    check(e.requests.load() == 1, "the request was read once");
    ::close(fd);
}

/** @brief The next reply's number: each reply of the #3396 cases carries its own in its first
 *         8 bytes, so the client names every frame it reads. Only one thread sends at a time. */
std::uint64_t g_reply_no = 0;

/** @brief Send the next numbered reply to every session of @p server ; its number. */
std::uint64_t send_numbered(tr::net::ws_server_transport_t& server) {
    std::array<std::byte, kReplyBytes> b{};
    const std::uint64_t n = ++g_reply_no;
    std::memcpy(b.data(), &n, sizeof(n));
    server.send(std::span<const std::byte>(b));
    return n;
}

/**
 * @brief The numbers of the whole replies at the front of @p in , in order (@ref
 *        send_numbered ). @p tail is set to the bytes after the last whole reply, and to
 *        `SIZE_MAX` when a frame is not a reply.
 */
std::vector<std::uint64_t> numbers_in(const std::vector<std::byte>& in, std::size_t& tail) {
    std::vector<std::uint64_t> out;
    std::size_t at = 0;
    for (; in.size() - at >= kReplyWire; at += kReplyWire) {
        // A server reply: FIN + binary, 126 (a 16-bit length), then 4096.
        if (in[at] != std::byte{0x82} || in[at + 1] != std::byte{126} ||
            in[at + 2] != std::byte{0x10} || in[at + 3] != std::byte{0x00}) {
            tail = SIZE_MAX;
            return out;
        }
        std::uint64_t n = 0;
        std::memcpy(&n, in.data() + at + 4, sizeof(n));
        out.push_back(n);
    }
    tail = in.size() - at;
    return out;
}

/** @brief Whether @p n is strictly increasing: no reply came twice, none out of order. */
bool rising(const std::vector<std::uint64_t>& n) {
    for (std::size_t i = 1; i < n.size(); ++i)
        if (n[i] <= n[i - 1]) return false;
    return true;
}

/**
 * @brief Send numbered replies to @p server 's one session from this thread until one is shed:
 *        its socket is full, a frame is held for it and write interest is armed. Starts once
 *        the session is listed, since a send before that is a counted shed too.
 * @return Whether it got there within 10 s.
 */
bool fill_until_shed(tr::net::ws_server_transport_t& server) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (std::size_t n = 0; n == 0;) {
        server.enumerate_peers([&](std::string_view) { ++n; });
        if (std::chrono::steady_clock::now() >= deadline) return false;
        if (n == 0) std::this_thread::sleep_for(2ms);
    }
    const std::uint64_t shed = server.drop_stats().dropped_tx;
    while (server.drop_stats().dropped_tx == shed && std::chrono::steady_clock::now() < deadline)
        (void)send_numbered(server);
    return server.drop_stats().dropped_tx != shed;
}

/** @brief Append to @p in what @p fd has within 25 ms; false once the peer is gone. */
bool read_some(int fd, std::vector<std::byte>& in) {
    std::array<std::byte, 16384> chunk{};
    pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
    if (::poll(&pfd, 1, 25) <= 0) return true;
    const ssize_t r = ::recv(fd, chunk.data(), chunk.size(), 0);
    if (r <= 0) return false;
    in.insert(in.end(), chunk.begin(), chunk.begin() + r);
    return true;
}

/**
 * @brief Read @p fd into @p in until the reply numbered @p last has arrived whole, within
 *        @p budget (a failure bound, nothing waits on it); the numbers read.
 */
std::vector<std::uint64_t> read_through(int fd, std::vector<std::byte>& in, std::uint64_t last,
                                        std::chrono::seconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    std::size_t tail = 0;
    std::vector<std::uint64_t> n = numbers_in(in, tail);
    while ((n.empty() || n.back() < last) && tail != SIZE_MAX &&
           std::chrono::steady_clock::now() < deadline && read_some(fd, in))
        n = numbers_in(in, tail);
    return n;
}

/**
 * @brief Send numbered replies from a new thread until a call parks, holding the session's
 *        writer role: @p in_write parks inside its write (@ref park_hook ), otherwise after its
 *        arm and before it lets the role go (@ref park_release_hook ). A send that found the
 *        role taken parks nowhere, so it tries again. @p last is its last reply's number.
 */
std::thread park_a_sender(tr::net::ws_server_transport_t& server, bool in_write,
                          std::uint64_t& last) {
    return std::thread([&server, in_write, &last] {
        bool& flag = in_write ? t_park_here : t_park_release;
        flag = true;
        do last = send_numbered(server);
        while (flag);
    });
}

/**
 * @brief #3396, the write-side twin of paused_read_does_not_spin_case: a frame is held for
 *        a full socket and write interest is armed when another thread takes the session's
 *        writer role and keeps it. Then the socket drains and stays writable. The driver finds
 *        the role held, leaves the request for writability to the holder and sleeps, instead
 *        of being woken by the writable socket on every pass. Released, the holder asks again
 *        and its last reply arrives.
 */
void held_role_write_does_not_spin_case() {
    std::printf("-- a writer role held on another thread: no write wake-up spin\n");
    echo_server_t e;
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    check(fill_until_shed(e.server), "the session's socket is full and a frame is held for it");
    arm_park(0);
    std::uint64_t last = 0;
    std::thread holder = park_a_sender(e.server, true, last);
    check(await_parked(), "another thread holds the session's writer role");
    std::vector<std::byte> in;
    // The socket drains, and stays writable: the parked holder writes nothing. A short read
    // here only leaves more for after the release; the CPU window decides this case.
    while (!stays_quiet(fd, 100ms) && read_some(fd, in)) {
    }
    const auto cpu0 = cpu_now();
    std::this_thread::sleep_for(300ms);
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(cpu_now() - cpu0);
    std::printf("   %lld ms of CPU over 300 ms with the role held and the socket writable\n",
                static_cast<long long>(spent.count()));
    check(spent < 60ms, "the driver sleeps while the role is held");
    release_park();
    holder.join();
    const std::vector<std::uint64_t> got = read_through(fd, in, last, 20s);
    check(!got.empty() && got.back() == last && rising(got),
          "released, the holder's last reply arrives, every reply once and in order");
    ::close(fd);
}

/**
 * @brief #3396: frames queued while another thread holds the writer role go out once it lets
 *        go, with no later send. Driven to states, on a wait module the test drives itself, so
 *        a pass is an event. A frame is held for a full socket with write interest armed. A
 *        sender takes the role, finds the socket still full, asks for writability, and parks
 *        before it lets the role go (`egress_release_hook_t`): its arm has landed. The client
 *        drains the socket, and the driver's pass on it finds the role held, disarms and
 *        leaves the request to the holder, AFTER that arm. Frames queue behind the holder. Then
 *        the holder lets the role go, finds the driver's mark and asks again. Without that
 *        handoff the frames wait with write interest off and nobody asking for the socket.
 *
 * Every reply carries its number. The last one queued is never shed (its lane sheds the
 * oldest), so it must arrive with no send at all. Only after that does one more reply go out,
 * and the client reads to it: every number read is strictly rising, so none came twice, and
 * nothing sits between the last queued and that one. No step waits for a quiet window; each
 * reads to a state under a failure bound. The CI focused leg repeats it alone
 * (`ws_reply_backpressure_held_role`), under TSan too.
 */
void held_role_strands_nothing_case() {
    std::printf("-- frames queued while another thread holds the role go out once it lets go\n");
    tr::net::wait_module_t wait;
    std::atomic<std::uint64_t> passes{0};
    std::thread driver([&] {
        while (wait.run_once(tr::net::wait_module_t::kWaitForever)) passes.fetch_add(1);
    });
    tr::net::ws_server_transport_t server{0, tr::net::ws_server_config_t{.wait = &wait}};
    const int fd = tcp_connect(server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    check(fill_until_shed(server), "the session's socket is full and a frame is held for it");
    arm_park(0);
    // Passes counted from before the holder: the kernel may free room on its own, and a pass
    // between the holder's arm and a later count would leave nothing to wait for.
    const std::uint64_t p0 = passes.load();
    std::uint64_t parked_last = 0;
    std::thread holder = park_a_sender(server, false, parked_last);
    check(await_parked(), "a sender asked for writability and still holds the role");
    // The client reads until the driver has had its pass on the writable socket, with the role
    // held: it disarms after the holder's arm and leaves the request to the holder.
    std::vector<std::byte> in;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (passes.load() == p0 && std::chrono::steady_clock::now() < deadline)
        (void)read_some(fd, in);
    check(passes.load() != p0, "the driver had its pass on the writable socket");
    std::uint64_t last = 0;
    for (int i = 0; i < 4; ++i) last = send_numbered(server);  // left to the holder
    release_park();
    holder.join();
    // Phase one: the last reply queued arrives with no send at all.
    std::vector<std::uint64_t> got = read_through(fd, in, last, 20s);
    std::printf("   %zu replies read, last %llu of %llu; %llu passes\n", got.size(),
                static_cast<unsigned long long>(got.empty() ? 0 : got.back()),
                static_cast<unsigned long long>(last),
                static_cast<unsigned long long>(passes.load()));
    check(!got.empty() && got.back() == last, "every queued reply goes out, with no later send");
    // Phase two: one more reply, so anything sent twice or late is read ahead of it.
    const std::uint64_t sentinel = send_numbered(server);
    got = read_through(fd, in, sentinel, 20s);
    std::size_t tail = 0;
    (void)numbers_in(in, tail);
    check(got.size() >= 2 && got.back() == sentinel && got[got.size() - 2] == last && rising(got) &&
              tail == 0,
          "and none twice: every reply once, in order, the sentinel right after the last");
    ::close(fd);
    wait.stop();
    driver.join();
}

/**
 * @brief A write finds the socket dead at a frame boundary while frames wait in the lanes:
 *        the session is shut and torn down, and what it held is counted as lost by a socket
 *        error.
 */
void dead_between_frames_case() {
    std::printf("-- a dead socket found between frames tears the session down, lost counted\n");
    echo_server_t e;
    const std::size_t before = published();
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    check(await_published(before), "and its opening turn ended: the egress is idle");
    arm_park(ECONNRESET);
    std::thread holder([&] {
        t_park_here = true;  // fails as a dead socket once released, before its first byte
        e.server.send(std::span<const std::byte>(e.reply));
    });
    check(await_parked(), "another thread holds the session's egress");
    constexpr std::uint32_t kQueued = 3;
    for (std::uint32_t i = 0; i < kQueued; ++i) e.server.send(std::span<const std::byte>(e.reply));
    release_park();
    holder.join();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (e.server.stats().socket_error == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    const auto stats = e.server.stats();
    std::printf("   lost %u, cut %u, error %u\n", static_cast<unsigned>(stats.lost),
                static_cast<unsigned>(stats.cut_frame), static_cast<unsigned>(stats.socket_error));
    check(stats.socket_error == 1, "the session is torn down as a socket error");
    check(stats.cut_frame == 0, "with no frame cut");
    check(stats.lost == kQueued, "and the frames still waiting are counted as lost");
    std::array<std::byte, 64> b{};
    pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
    check(::poll(&pfd, 1, 5000) == 1 && ::recv(fd, b.data(), b.size(), 0) == 0,
          "and the client reads the end");
    ::close(fd);
}

/** @brief One masked binary frame carrying @p payload (up to 64 KiB). */
std::vector<std::byte> masked(std::span<const std::byte> payload) {
    std::vector<std::byte> f{std::byte{0x82}};
    if (payload.size() < 126) {
        f.push_back(static_cast<std::byte>(0x80U | payload.size()));
    } else {
        f.push_back(std::byte{0x80U | 126U});
        f.push_back(static_cast<std::byte>(payload.size() >> 8));
        f.push_back(static_cast<std::byte>(payload.size() & 0xFFU));
    }
    const std::array<std::uint8_t, 4> mask{0x37, 0xFA, 0x21, 0x3D};
    for (const std::uint8_t m : mask) f.push_back(static_cast<std::byte>(m));
    for (std::size_t i = 0; i < payload.size(); ++i)
        f.push_back(payload[i] ^ static_cast<std::byte>(mask[i % 4]));
    return f;
}

/** @brief A `VALUE` TLV of @ref kReplyBytes bytes of @p fill. */
std::vector<std::byte> big_value(std::uint8_t fill) {
    const std::vector<std::byte> raw(kReplyBytes, static_cast<std::byte>(fill));
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{}, raw);
    return out;
}

/** @brief Server frames off a stream whose payload is at least @ref kReplyBytes: the
 *         replies carrying the big value. */
struct big_counter_t {
    std::vector<std::byte> rest;
    std::size_t big = 0;
    void feed(std::span<const std::byte> got) {
        rest.insert(rest.end(), got.begin(), got.end());
        std::size_t at = 0;
        for (;;) {
            if (rest.size() - at < 2) break;
            std::size_t len = std::to_integer<std::size_t>(rest[at + 1]) & 0x7FU;
            std::size_t head = 2;
            if (len == 126) {
                if (rest.size() - at < 4) break;
                len = (std::to_integer<std::size_t>(rest[at + 2]) << 8) |
                      std::to_integer<std::size_t>(rest[at + 3]);
                head = 4;
            }
            if (rest.size() - at < head + len) break;
            big += len >= kReplyBytes ? 1U : 0U;
            at += head + len;
        }
        rest.erase(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(at));
    }
};

/**
 * @brief With a real router: a client that does not read while its READs are answered, and
 *        while @p awaits parked AWAITs of its own are answered from a writer's thread, gets
 *        every reply once it reads, and none is shed.
 *
 * With @p pings, each READ goes out with that many empty PINGs behind it, which the same read
 * completes, so its PONGs wait in the control lane behind the reply the socket holds when the
 * AWAITs are answered into it (#3197).
 */
void router_replies_case(std::size_t reads, std::size_t awaits, std::size_t pings = 0) {
    std::printf(
        "-- router: %zu READs (%zu PINGs each) and %zu AWAITs answered off the driving "
        "thread, unread\n",
        reads, pings, awaits);
    tr::graph::graph_t graph;
    const tr::graph::vertex_handle_t sink =
        graph.register_vertex(*tr::graph::path_t::parse("/sink"), tr::graph::role_t::STORED_VALUE);
    (void)graph.write(sink, tr::testing::make_value(big_value(0x11)));
    tr::net::fwd_router_t router(graph);
    tr::net::ws_server_transport_t server{0, tr::net::ws_server_config_t{}};
    check(router.attach_link("cli", server), "the router attached");
    const int fd = tcp_connect(server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");

    std::vector<std::byte> await_timeout(8);
    tr::detail::store_le<std::uint64_t>(await_timeout, 10'000'000'000ULL);
    std::vector<std::byte> timeout;
    tr::wire::emit_tlv(timeout, tr::wire::type_t::VALUE, tr::wire::opt_t{}, await_timeout);
    const auto await =
        masked(tr::testing::b_fwd(tr::graph::fwd_op_t::AWAIT, tr::testing::b_path({"sink"}),
                                  tr::testing::b_path({"cli"}), {}, timeout));
    for (std::size_t i = 0; i < awaits; ++i) (void)write_all(fd, await.data(), await.size());
    const auto parked = [&] { return router.pending_awaits() == awaits; };
    for (int i = 0; i < 400 && !parked(); ++i) std::this_thread::sleep_for(5ms);
    check(parked(), "every AWAIT parked");

    auto read = masked(tr::testing::b_fwd(tr::graph::fwd_op_t::READ, tr::testing::b_path({"sink"}),
                                          tr::testing::b_path({"cli"})));
    const std::array<std::byte, 6> ping{std::byte{0x89}, std::byte{0x80}, std::byte{0x37},
                                        std::byte{0xFA}, std::byte{0x21}, std::byte{0x3D}};
    for (std::size_t i = 0; i < pings; ++i) read.insert(read.end(), ping.begin(), ping.end());
    std::thread writer([&] {
        for (std::size_t i = 0; i < reads; ++i) (void)write_all(fd, read.data(), read.size());
    });
    // The replies fill the socket and the client's window; the server stops answering.
    const auto sent = [&] {
        std::size_t n = 0;
        server.enumerate_peer_stats(
            [&](const tr::net::ws_server_transport_t::peer_stats_t& p) { n += p.tx_frames; });
        return n;
    };
    bool stalled = false;
    for (int i = 0; i < 25 && !stalled; ++i) {
        const std::size_t at = sent();
        std::this_thread::sleep_for(200ms);
        stalled = sent() == at && at < reads * (1 + pings);
    }
    check(stalled, "the replies stalled on the unread socket");
    (void)graph.write(sink, tr::testing::make_value(big_value(0x22)));  // wakes every AWAIT

    big_counter_t count;
    std::array<std::byte, 16384> chunk{};
    const auto want = reads + awaits;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (count.big < want && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 50) <= 0) continue;
        const ssize_t r = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (r <= 0) break;
        count.feed(std::span<const std::byte>(chunk.data(), static_cast<std::size_t>(r)));
    }
    writer.join();
    std::printf("   replies %zu of %zu, dropped_tx %llu\n", count.big, want,
                static_cast<unsigned long long>(server.drop_stats().dropped_tx));
    check(count.big == want, "every READ and every AWAIT got its reply");
    check(server.drop_stats().dropped_tx == 0, "and no reply was shed");
    ::close(fd);
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("== #3154: a produced reply is never dropped silently ==\n");
    // Installed before any endpoint thread starts, and inert but for the thread that parks.
    tr::detail::write_fault_inject_hook_t::hook = &park_hook;
    tr::net::detail::ws_peer_published_hook_t::hook = &published_hook;
    tr::detail::egress_release_hook_t::hook = &park_release_hook;
    // `--held-role`: the #3396 cases alone, for the CI leg that repeats them.
    if (argc > 1 && std::string_view(argv[1]) == "--held-role") {
        if constexpr (tr::graph::config_t::kFaultInjection) {
            held_role_write_does_not_spin_case();
            held_role_strands_nothing_case();
        }
        return tr::testing::summary("ws_reply_backpressure_test --held-role");
    }
    fast_writer_case(2000, 0);
    fast_writer_case(2000, 16);
    fast_writer_case(2000, 32);
    cut_frame_close_case();
    reset_with_nothing_held_case();
    concurrent_broadcaster_case();
    router_replies_case(2000, 0);
    router_replies_case(2000, 8);
    router_replies_case(2000, tr::graph::config_t::kMaxAwaitsPerLink, 2);
    if constexpr (tr::graph::config_t::kFaultInjection) {
        paused_read_does_not_spin_case();
        held_role_write_does_not_spin_case();
        held_role_strands_nothing_case();
        dead_between_frames_case();
    }
    return tr::testing::summary("ws_reply_backpressure_test");
}
