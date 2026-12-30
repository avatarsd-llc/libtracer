/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #3396: while another thread holds a WebSocket session's writer role, the wait driver
 *        sleeps instead of being woken by the writable socket on every pass, and the frames
 *        queued behind the holder go out once it lets the role go, with no later send.
 *
 * The driver leaves the request for writability to the holder, which asks again after it
 * lets the role go (`egress_t::waiter_arms`). Two cases, each on a wait module the test drives
 * on its own thread (a build on lwIP's Unix port runs no link thread):
 *
 *  - the spin case: a frame held for a full socket, a sender parked inside its write with the
 *    role, the socket drained and writable; the process spends next to no CPU over 300 ms;
 *  - the strand case: a sender parked after its arm and before it lets the role go
 *    (`egress_release_hook_t`), the driver's pass on the drained socket in between, frames
 *    queued behind it; once released, every queued reply arrives with no send, each once.
 *
 * Every reply carries its number, so the client reads to a number rather than to a byte count
 * or a quiet window. The suite runs on epoll and, linked to lwIP's descriptor dispatch, on
 * lwIP's Unix port (LIBTRACER_LINUX_LWIP), where client and server both use lwIP's sockets.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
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

#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "test_support.hpp"

namespace {

using namespace std::chrono_literals;
using tr::testing::check;

/** @brief Each reply's payload. */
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
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/** @brief The opening handshake; true once the whole 101 response is read. */
bool handshake(int fd) {
    constexpr std::string_view kUpgrade =
        "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    for (std::size_t off = 0; off < kUpgrade.size();) {
        const ssize_t w = ::send(fd, kUpgrade.data() + off, kUpgrade.size() - off, 0);
        if (w <= 0) return false;
        off += static_cast<std::size_t>(w);
    }
    std::string resp;
    char c = 0;
    while (resp.find("\r\n\r\n") == std::string::npos && ::recv(fd, &c, 1, 0) == 1) resp += c;
    return resp.find("101 Switching Protocols") != std::string::npos;
}

/** @brief No byte arrives on @p fd within @p quiet. */
bool stays_quiet(int fd, std::chrono::milliseconds quiet) {
    pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
    return ::poll(&pfd, 1, static_cast<int>(quiet.count())) == 0;
}

/** @brief The process's CPU time. */
std::chrono::nanoseconds cpu_now() {
    timespec ts{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
}

/** @brief A WebSocket server on a wait module this test drives on its own thread, counting
 *         its passes (with no timeout, a pass is an event). */
struct node_t {
    tr::net::wait_module_t wait;
    std::atomic<std::uint64_t> passes{0};
    std::thread driver{[this] {
        while (wait.run_once(tr::net::wait_module_t::kWaitForever)) passes.fetch_add(1);
    }};
    tr::net::ws_server_transport_t server{0, tr::net::ws_server_config_t{.wait = &wait}};
    node_t() = default;
    node_t(const node_t&) = delete;
    node_t& operator=(const node_t&) = delete;
    ~node_t() {
        wait.stop();
        driver.join();
    }
};

/** @brief Where a parked thread waits until the test releases it. */
struct park_t {
    std::mutex m;
    std::condition_variable cv;
    bool parked = false;
    bool released = false;
};
park_t g_park;
thread_local bool t_park_here = false;    /**< @brief This thread's next write parks. */
thread_local bool t_park_release = false; /**< @brief This thread's next role release parks. */

/** @brief Park the calling thread until @ref release_park . */
void park_now() {
    std::unique_lock lock(g_park.m);
    g_park.parked = true;
    g_park.cv.notify_all();
    g_park.cv.wait(lock, [] { return g_park.released; });
}

/** @brief The write seam: on a thread that asks, park inside the write, holding the role. */
int park_hook() noexcept {
    if (!t_park_here) return 0;
    t_park_here = false;
    park_now();
    return 0;
}

/** @brief The role-release seam: on a thread that asks, park after the holder asked for
 *         writability and before it lets the role go (`egress_release_hook_t`). */
void park_release_hook() noexcept {
    if (!t_park_release) return;
    t_park_release = false;
    park_now();
}

/** @brief Ready the park for the next thread that asks. */
void arm_park() {
    const std::lock_guard lock(g_park.m);
    g_park.parked = false;
    g_park.released = false;
}

/** @brief Whether a thread parked within 10 s. */
bool await_parked() {
    std::unique_lock lock(g_park.m);
    return g_park.cv.wait_for(lock, 10s, [] { return g_park.parked; });
}

/** @brief Let the parked thread go. */
void release_park() {
    const std::lock_guard lock(g_park.m);
    g_park.released = true;
    g_park.cv.notify_all();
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
    node_t n;
    const int fd = tcp_connect(n.server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    check(fill_until_shed(n.server), "the session's socket is full and a frame is held for it");
    arm_park();
    std::uint64_t last = 0;
    std::thread holder = park_a_sender(n.server, true, last);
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
    node_t n;
    tr::net::ws_server_transport_t& server = n.server;
    std::atomic<std::uint64_t>& passes = n.passes;
    const int fd = tcp_connect(server.local_port());
    check(fd >= 0 && handshake(fd), "the client is upgraded");
    check(fill_until_shed(server), "the session's socket is full and a frame is held for it");
    arm_park();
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
}

}  // namespace

int main() {
    std::printf("== #3396: a writer role held on another thread ==\n");
    if constexpr (tr::graph::config_t::kFaultInjection) {
        // Installed before any endpoint thread starts, and inert but for a thread that parks.
        tr::detail::write_fault_inject_hook_t::hook = &park_hook;
        tr::detail::egress_release_hook_t::hook = &park_release_hook;
        held_role_write_does_not_spin_case();
        held_role_strands_nothing_case();
        return tr::testing::summary("ws_held_role_test");
    }
    return tr::testing::skipped("ws_held_role_test", "needs the fault-injection seams");
}
