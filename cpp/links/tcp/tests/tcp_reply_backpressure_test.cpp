/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #3210: a TCP server session's own replies are never shed while its reader stalls,
 *        the WebSocket server's shape (#3154, #3197).
 *
 * A raw client pipelines small requests and reads no reply for a while. Each request is
 * answered on the server's driving thread (the test's own, #3489), through the session's control
 * lane, with a reply far larger than the request, so the replies fill the socket long before the
 * requests do. The server reads a session only while its egress is idle, and one read completes at
 * most two records, so the replies waiting at once always fit the lane: while they wait, the
 * client's writes stall on a closed TCP window instead of the server shedding replies. Once
 * the client reads, every request has exactly one reply and no frame was dropped.
 *
 * The bite is a socket with room for one or two replies and many requests waiting: before
 * #3210 one read completed every record its read-ahead held (up to 144 of these), each reply
 * past the room waited in the lane, and the lane shed the oldest.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "libtracer/tcp/transport_tcp.hpp"
#include "pumped_io.hpp"
#include "test_support.hpp"

namespace {

using namespace std::chrono_literals;
using tr::testing::check;
using tr::testing::pump_for;
using tr::testing::pump_readable;

/** @brief Each request's payload, and each reply's: small requests, large replies. */
constexpr std::size_t kRequestBytes = 4;
constexpr std::size_t kReplyBytes = 16384;
/** @brief A record on the wire: its u32-LE length prefix, then the body. */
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

/** @brief Read exactly @p n bytes within @p budget , driving @p io while none is there; the
 *         bytes read. */
std::size_t read_n(tr::net::wait_module_t& io, int fd, std::size_t n,
                   std::chrono::milliseconds budget) {
    std::array<char, 16384> chunk{};
    std::size_t got = 0;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (got < n) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (!pump_readable(io, fd, left)) break;
        const ssize_t r = ::recv(fd, chunk.data(), std::min(chunk.size(), n - got), 0);
        if (r <= 0) break;
        got += static_cast<std::size_t>(r);
    }
    return got;
}

/** @brief No byte arrives on @p fd within @p quiet of driving @p io: nothing was sent twice. */
bool stays_quiet(tr::net::wait_module_t& io, int fd, std::chrono::milliseconds quiet) {
    return !pump_readable(io, fd, quiet);
}

/** @brief One request record: its length prefix, then @ref kRequestBytes of body. */
std::array<std::byte, 4 + kRequestBytes> request_record() {
    std::array<std::byte, 4 + kRequestBytes> r{};
    r[0] = static_cast<std::byte>(kRequestBytes);  // u32-LE, the high bytes 0
    for (std::size_t i = 0; i < kRequestBytes; ++i) r[4 + i] = static_cast<std::byte>(i);
    return r;
}

/**
 * @brief A server whose receiver answers every request with one reply on the driving thread,
 *        as the router answers a request: to the session that sent it (`inbound_reply_to`),
 *        on that session's control lane.
 *
 * Not a broadcast (#3375): the sanitizer legs run on the CI host, whose loopback other jobs'
 * tests share, and a stranger's connect that lands on this ephemeral port is a second
 * session. A broadcast wrote every reply to it too, and each one that session could not take
 * once it left was a counted shed, while the client still read every reply.
 */
struct echo_server_t {
    tr::net::wait_module_t io;  // driven by the test, and outlives the server on it
    tr::net::tcp_server_transport_t server{0, {.wait = &io}};
    std::atomic<std::size_t> requests{0};
    std::array<std::byte, kReplyBytes> reply{};
    /** @brief The receiver, bound by address. */
    struct answer_t {
        echo_server_t* self;
        void operator()(std::span<const std::byte>) const {
            self->requests.fetch_add(1);
            const std::span<const std::byte> one[1] = {self->reply};
            self->server.send_to(self->server.inbound_reply_to(),
                                 std::span<const std::span<const std::byte>>(one));
        }
    } answer{this};
    echo_server_t() { server.set_receiver(answer); }
};

/**
 * @brief @p total requests from a writer that never waits for a reply, @p burst records per
 *        write (0: all in one), while the reader starts only after a pause.
 */
void stalled_reader_case(std::size_t total, std::size_t burst) {
    std::printf("-- %zu pipelined requests, %s per write: one reply each, none shed\n", total,
                burst == 0 ? "all" : std::to_string(burst).c_str());
    echo_server_t e;
    check(e.server.ok(), "the server listens");
    const int fd = tcp_connect(e.server.local_port());
    check(fd >= 0, "the client connects");
    // The requests go in writes of @p burst records each (all of them at once for 0), so the
    // server finds many records waiting in one read's reach.
    const auto record = request_record();
    const std::size_t per_write = burst == 0 ? total : burst;
    std::vector<std::byte> batch;
    for (std::size_t i = 0; i < per_write; ++i)
        batch.insert(batch.end(), record.begin(), record.end());
    std::thread writer([&] {
        for (std::size_t sent = 0; sent < total; sent += per_write) {
            const std::size_t n = std::min(per_write, total - sent) * record.size();
            if (!write_all(fd, batch.data(), n)) return;
        }
    });
    // The client reads nothing yet: the replies fill the server's socket and the client's
    // window, and the server stops reading while the requests wait in TCP. On a loaded host
    // the fill takes longer: wait for reads to stop, up to 5 s.
    bool paused = false;
    for (int i = 0; i < 25 && !paused; ++i) {
        const std::size_t at = e.requests.load();
        pump_for(e.io, 200ms);
        paused = e.requests.load() == at && at < total;
    }
    check(paused, "the server paused reading the session while requests waited");
    check(e.server.drop_stats().dropped_tx == 0, "no reply was shed while reads paused");
    // Five times, the client takes two replies: the socket has room for about that much again,
    // and the server resumes with many requests waiting in one read's reach. Each read leaves at
    // most two replies waiting, so the lane still holds them all.
    std::size_t got = 0;
    for (int i = 0; i < 5; ++i) {
        got += read_n(e.io, fd, 2 * kReplyWire, 5s);
        pump_for(e.io, 100ms);
    }
    check(e.server.drop_stats().dropped_tx == 0,
          "no reply was shed each time the socket freed a little room");
    got += read_n(e.io, fd, total * kReplyWire - got, 20s);
    writer.join();
    check(got == total * kReplyWire, "every request got exactly one reply");
    check(stays_quiet(e.io, fd, 100ms), "and no reply came twice");
    check(e.requests.load() == total, "every request was read");
    check(e.server.drop_stats().dropped_tx == 0, "and no reply was shed");
    ::close(fd);
}

}  // namespace

int main() {
    std::printf("== #3210: a stalled TCP reader's own replies are never shed ==\n");
    stalled_reader_case(2000, 0);
    stalled_reader_case(2000, 64);
    stalled_reader_case(2000, 256);
    return tr::testing::summary("tcp_reply_backpressure_test");
}
