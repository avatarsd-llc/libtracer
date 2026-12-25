/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The socket write a chip compiles (`socket_send_lwip.cpp`, #3127) on lwIP's own
 *        `sendmsg`, through lwIP's Unix port (#3258).
 *
 * lwIP's `sendmsg` refuses every flag but `MSG_DONTWAIT` and `MSG_MORE` with EOPNOTSUPP, and on
 * a stream fails the call at an entry with no base, after the entries before it are queued
 * (`tcp_write` checks the pointer before the length, #3235). The first two cases pin those two
 * rules on the lwIP this build runs, so a change of lwIP's pin that moved them is seen here.
 * Then the real tcp, udp and WebSocket links, on a wait module as on a chip, send gathered
 * frames over loopback, and the peer is the judge. The WebSocket server's retained broadcast
 * hands lwIP the frame header and the value's own bytes as separate entries (ADR-0087 §2), and
 * the client's masked send gathers its own: either one handing lwIP an entry with no base loses
 * the frame here.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "stream_pair.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/** @brief Read exactly @p n bytes from @p fd, or fail on EOF or its receive timeout. */
bool read_n(int fd, std::byte* dst, std::size_t n) {
    std::size_t off = 0;
    while (off < n) {
        const ssize_t r = ::recv(fd, dst + off, n - off, 0);
        if (r <= 0) return false;
        off += static_cast<std::size_t>(r);
    }
    return true;
}

/** @brief A loopback socket of @p type bound to an ephemeral port, with a 5 s receive bound. */
int bound_socket(int type, std::uint16_t& port) {
    const int fd = ::socket(AF_INET, type, 0);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local));
    socklen_t len = sizeof(local);
    (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len);
    port = ntohs(local.sin_port);
    const timeval tv{.tv_sec = 5, .tv_usec = 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

void test_flag_rule() {
    std::printf("lwIP's sendmsg refuses MSG_NOSIGNAL:\n");
    int sv[2] = {-1, -1};
    check(tr::testing::stream_pair(sv), "a stream pair");
    std::byte b[2] = {std::byte{1}, std::byte{2}};
    ::iovec v[2] = {{&b[0], 1}, {&b[1], 1}};
    msghdr msg{};
    msg.msg_iov = v;
    msg.msg_iovlen = 2;
    errno = 0;
    check(::sendmsg(sv[1], &msg, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno == EOPNOTSUPP,
          "MSG_NOSIGNAL is refused with EOPNOTSUPP");
    check(::sendmsg(sv[1], &msg, MSG_DONTWAIT) == 2, "MSG_DONTWAIT alone is taken");
    ::close(sv[0]);
    ::close(sv[1]);
}

void test_empty_entry_rule() {
    std::printf("lwIP's sendmsg fails a stream at an entry with no base:\n");
    int sv[2] = {-1, -1};
    check(tr::testing::stream_pair(sv), "a stream pair");
    std::byte b[1] = {std::byte{7}};
    ::iovec v[2] = {{&b[0], 1}, {nullptr, 0}};
    msghdr msg{};
    msg.msg_iov = v;
    msg.msg_iovlen = 2;
    check(::sendmsg(sv[1], &msg, MSG_DONTWAIT) < 0, "the call fails at the empty entry");
    // The entry before it is queued, not sent: it goes out with the next write.
    const std::byte next{8};
    check(::send(sv[1], &next, 1, MSG_DONTWAIT) == 1, "the next write is taken");
    const timeval tv{.tv_sec = 5, .tv_usec = 0};
    ::setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::byte got[2]{};
    check(read_n(sv[0], got, 2) && got[0] == b[0] && got[1] == next,
          "the peer reads the entry before the empty one, then the next write");
    ::close(sv[0]);
    ::close(sv[1]);
}

void test_tcp_kept_value_frame_arrives(tr::net::wait_module_t& wait) {
    std::printf("a tcp record with a kept value behind its head arrives whole:\n");
    std::uint16_t port = 0;
    const int listener = bound_socket(SOCK_STREAM, port);
    (void)::listen(listener, 1);
    auto link = std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", port,
                                                           tr::net::tcp_config_t{.wait = &wait});
    check(link->ok() && link->start_receiving(), "the tcp link is up on the module");
    const int peer = ::accept(listener, nullptr, nullptr);
    check(peer >= 0 && tr::testing::wait_until_up(*link),
          "the tcp link dialled, the peer accepted");

    const auto before = tr::net::write_fault_stats();
    std::vector<std::byte> body(4096);
    for (std::size_t i = 0; i < body.size(); ++i) body[i] = static_cast<std::byte>(i * 7 + 3);
    static int vertex = 0;  // the lane's identity: compared, never dereferenced
    const tr::graph::delivery_lane_t lane{.key = &vertex, .depth = 8, .reliable = false};
    const tr::graph::value_ref_t v =
        tr::graph::value_ref_t::adopt(tr::graph::value_t::make_copy(body, tr::mem::heap_source()));
    link->send(std::span<const std::span<const std::byte>>(), *v, lane);

    std::byte prefix[4]{};
    std::vector<std::byte> got(body.size());
    const bool read = read_n(peer, prefix, sizeof(prefix)) && read_n(peer, got.data(), got.size());
    check(read && tr::wire::load_le<std::uint32_t>(prefix) == body.size() && got == body,
          "the peer read the length prefix and the 4 KiB value, byte for byte");
    const auto after = tr::net::write_fault_stats();
    check(after.malformed_calls == before.malformed_calls, "no malformed call was counted");
    check(link->drop_stats().dropped_tx == 0, "and nothing was dropped");
    link.reset();
    ::close(peer);
    ::close(listener);
}

void test_udp_gathered_datagram_arrives(tr::net::wait_module_t& wait) {
    std::printf("a gathered udp datagram arrives whole:\n");
    std::uint16_t port = 0;
    const int rx = bound_socket(SOCK_DGRAM, port);
    tr::net::udp_transport_t link(0, "127.0.0.1", port, tr::net::udp_config_t{.wait = &wait});
    check(link.ok(), "the udp link is bound on the module");
    const std::vector<std::byte> a(100, std::byte{0x5A});
    const std::vector<std::byte> b(200, std::byte{0xA5});
    const std::span<const std::byte> parts[2] = {a, b};
    link.send(std::span<const std::span<const std::byte>>(parts));
    std::vector<std::byte> got(a.size() + b.size() + 1);
    const ssize_t n = ::recv(rx, got.data(), got.size(), 0);
    bool same = n == static_cast<ssize_t>(a.size() + b.size());
    for (std::size_t i = 0; same && i < a.size() + b.size(); ++i)
        same = got[i] == (i < a.size() ? a[i] : b[i - a.size()]);
    check(same, "the peer read one 300-byte datagram, byte for byte");
    check(link.drop_stats().dropped_tx == 0, "and nothing was dropped");
    link.shut_down();
    ::close(rx);
}

void test_ws_frames_arrive(tr::net::wait_module_t& wait) {
    std::printf("WebSocket frames arrive whole, both ways:\n");
    using namespace std::chrono_literals;
    tr::testing::frame_sink_t at_server;
    tr::testing::frame_sink_t at_client;
    // The receivers are held by reference, so they are declared before, and outlive, both links.
    auto server_rx = [&](std::span<const std::byte> f) { at_server.push(f); };
    auto client_rx = [&](std::span<const std::byte> f) { at_client.push(f); };
    tr::net::ws_server_transport_t server(0, tr::net::ws_server_config_t{.wait = &wait});
    server.set_receiver(server_rx);
    check(server.ok(), "the ws server listens on the module");
    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(),
                                          tr::net::ws_client_config_t{.wait = &wait});
    client.set_receiver(client_rx);
    check(client.ok() && client.start_receiving() && tr::testing::wait_until_up(client),
          "the ws client completed its handshake on the module");
    const auto peers = [&server] {
        std::size_t n = 0;
        server.enumerate_peers([&n](std::string_view) { ++n; });
        return n;
    };
    for (int i = 0; i < 200 && peers() == 0; ++i) std::this_thread::sleep_for(10ms);
    check(peers() == 1, "the server holds the session");

    const auto before = tr::net::write_fault_stats();
    // The server's retained broadcast: a head of its own, then a 4 KiB kept value by reference.
    const std::vector<std::byte> head(8, std::byte{0x3C});
    std::vector<std::byte> body(4096);
    for (std::size_t i = 0; i < body.size(); ++i) body[i] = static_cast<std::byte>(i * 5 + 1);
    static int vertex = 0;  // the lane's identity: compared, never dereferenced
    const tr::graph::delivery_lane_t lane{.key = &vertex, .depth = 8, .reliable = false};
    const tr::graph::value_ref_t v =
        tr::graph::value_ref_t::adopt(tr::graph::value_t::make_copy(body, tr::mem::heap_source()));
    const std::span<const std::byte> heads[1] = {head};
    server.send(std::span<const std::span<const std::byte>>(heads), *v, lane);
    std::vector<std::byte> want(head);
    want.insert(want.end(), body.begin(), body.end());
    check(at_client.wait_for_count(1, 5000ms) && at_client.at(0) == want,
          "the client read the head and the 4 KiB value as one message, byte for byte");

    // The client's gathered send, masked into one frame.
    const std::vector<std::byte> a(100, std::byte{0x5A});
    const std::vector<std::byte> b(1500, std::byte{0xA5});
    const std::span<const std::byte> parts[2] = {a, b};
    client.send(std::span<const std::span<const std::byte>>(parts));
    std::vector<std::byte> sent(a);
    sent.insert(sent.end(), b.begin(), b.end());
    check(at_server.wait_for_count(1, 5000ms) && at_server.at(0) == sent,
          "the server read the client's two parts as one message, byte for byte");
    const auto after = tr::net::write_fault_stats();
    check(after.malformed_calls == before.malformed_calls, "no malformed call was counted");
    check(server.drop_stats().dropped_tx == 0 && client.drop_stats().dropped_tx == 0,
          "and nothing was dropped");
    client.shut_down();
    server.shut_down();
}

}  // namespace

int main() {
    std::printf("== #3127: the chip's socket write on lwIP's sendmsg ==\n");
    test_flag_rule();
    test_empty_entry_rule();
    tr::net::wait_module_t wait;
    std::thread driver([&wait] { wait.run(); });
    test_tcp_kept_value_frame_arrives(wait);
    test_udp_gathered_datagram_arrives(wait);
    test_ws_frames_arrive(wait);
    wait.stop();
    driver.join();
    return tr::testing::summary("lwip_socket_write_test");
}
