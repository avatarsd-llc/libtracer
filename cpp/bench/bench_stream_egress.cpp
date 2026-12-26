/**
 * @file
 * @brief A stream server's egress write and role-release path, per frame size: one WebSocket
 *        session fed by one publisher (`solo`) or by two racing for its writer role (`pair`).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * @section what What this measures
 *
 * One `ws_server_transport_t` on its own driving thread, and one raw client that completes the
 * handshake and then reads everything it is sent, on its own thread. The publishers call
 * `send` back to back with frames of 64 B, 1 KiB, 4 KiB and 16 KiB, a fixed count per size;
 * every send takes the session's writer role, writes or queues, and lets the role go. The
 * `pair` arm puts two publishers on the one session, so sends find the role held, leave their
 * frame to the holder, and the driver's flushes meet a held role: the write-interest handoff
 * of #3396, on the release path every send pays.
 *
 * Per row: sends/s across the publishers, deliveries/s (sends not shed), MB/s of payload, and
 * the wall time of one `send` call (p50 / p99 / mean, ns), timed around each call.
 *
 * @section usage Usage
 *
 *     bench_stream_egress [solo|pair]   (no argument: both)
 *
 * RESULT rows (`bench_common.hpp`): system `libtracer`, mode `stream-egress-<arm>`, size,
 * fanout 1 (one session), endpoints = publishers.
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
#include <string_view>
#include <thread>
#include <vector>

#include "bench_common.hpp"
#include "libtracer/ws/transport_ws.hpp"

namespace {

/** @brief The frame sizes swept: the 1 KiB-and-above rows a perf report covers, and 64 B. */
constexpr std::array<std::size_t, 4> kSizes = {64, 1024, 4096, 16384};
/** @brief Sends per publisher per size, after the warm-up. */
constexpr std::size_t kSends = 20000;
/** @brief Warm-up sends per publisher per size, untimed. */
constexpr std::size_t kWarm = 2000;

/** @brief A raw WebSocket client of @p port that reads everything; -1 on failure. */
int ws_client(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd);
        return -1;
    }
    const std::string req =
        "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (::send(fd, req.data(), req.size(), 0) != static_cast<ssize_t>(req.size())) {
        ::close(fd);
        return -1;
    }
    std::string resp;
    char c = 0;
    while (resp.find("\r\n\r\n") == std::string::npos && ::recv(fd, &c, 1, 0) == 1) resp += c;
    if (resp.find(" 101 ") == std::string::npos) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/** @brief Wait until @p server lists one session (its 101 turn done), up to 5 s. */
bool listed(tr::net::ws_server_transport_t& server) {
    for (int i = 0; i < 2500; ++i) {
        std::size_t n = 0;
        server.enumerate_peers([&](std::string_view) { ++n; });
        if (n == 1) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

/** @brief One arm: @p publishers threads, each size in turn, on a fresh server. */
bool run_arm(const char* mode, std::size_t publishers) {
    tr::net::ws_server_transport_t server(0, tr::net::ws_server_config_t{});
    if (!server.ok()) return false;
    const int fd = ws_client(server.local_port());
    if (fd < 0 || !listed(server)) {
        if (fd >= 0) ::close(fd);
        std::fprintf(stderr, "%s: the client did not come up\n", mode);
        return false;
    }
    std::atomic<bool> done{false};
    std::thread reader([&] {
        std::vector<char> buf(1 << 20);
        while (!done.load(std::memory_order_relaxed))
            if (::recv(fd, buf.data(), buf.size(), 0) <= 0) return;
    });
    for (const std::size_t size : kSizes) {
        const std::vector<std::byte> payload(size, std::byte{0x5A});
        const std::uint64_t shed0 = server.drop_stats().dropped_tx;
        std::vector<bench::Latency> lat(publishers);
        for (bench::Latency& l : lat) l.reserve(kSends);
        std::atomic<std::size_t> ready{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> pubs;
        for (std::size_t p = 0; p < publishers; ++p)
            pubs.emplace_back([&, p] {
                for (std::size_t i = 0; i < kWarm; ++i) server.send(payload);
                ready.fetch_add(1);
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                for (std::size_t i = 0; i < kSends; ++i) {
                    const std::uint64_t a = bench::now_ns();
                    server.send(payload);
                    lat[p].add(bench::now_ns() - a);
                }
            });
        while (ready.load() != publishers) std::this_thread::yield();
        const std::uint64_t shed_warm = server.drop_stats().dropped_tx;
        const std::uint64_t t0 = bench::now_ns();
        go.store(true, std::memory_order_release);
        for (std::thread& t : pubs) t.join();
        const double secs = static_cast<double>(bench::now_ns() - t0) / 1e9;
        bench::Latency all;  // one distribution across the publishers, merged
        for (const bench::Latency& l : lat) all.merge(l);
        const std::size_t sends = kSends * publishers;
        const std::uint64_t shed = server.drop_stats().dropped_tx - shed_warm;
        const double pub_s = static_cast<double>(sends) / secs;
        const double deliv_s =
            static_cast<double>(sends - std::min<std::uint64_t>(shed, sends)) / secs;
        bench::emit("libtracer", mode, size, 1, publishers, pub_s, deliv_s,
                    deliv_s * static_cast<double>(size) / 1e6, all.summarize());
        std::fprintf(stderr, "%s size=%zu shed=%llu (warm-up shed %llu)\n", mode, size,
                     static_cast<unsigned long long>(shed),
                     static_cast<unsigned long long>(shed_warm - shed0));
    }
    done.store(true);
    ::shutdown(fd, SHUT_RDWR);
    reader.join();
    ::close(fd);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view arm = argc > 1 ? std::string_view(argv[1]) : std::string_view();
    bench::emit_clock_floor();
    bool ok = true;
    if (arm.empty() || arm == "solo") ok = run_arm("stream-egress-solo", 1) && ok;
    if (arm.empty() || arm == "pair") ok = run_arm("stream-egress-pair", 2) && ok;
    return ok ? 0 : 1;
}
