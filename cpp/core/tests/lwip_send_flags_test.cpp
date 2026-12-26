/**
 * @file
 * @brief #3127 — gathered writes reach the peer under lwIP's `sendmsg` flag rule.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * lwIP's `sendmsg` refuses every flag but `MSG_DONTWAIT` and `MSG_MORE` with EOPNOTSUPP, and
 * its `sendto` ignores flags. A write that passed `MSG_NOSIGNAL` therefore lost every frame of
 * more than one span on a chip: the tcp kind's record behind its length prefix, a kept value
 * behind its head, a gathered UDP datagram.
 *
 * This binary links `socket_send_lwip.cpp`, the socket write a chip compiles, ahead of the
 * libtracer archive, so the archive's C-library write is never pulled in; and it puts lwIP's
 * flag rule in front of the real `sendmsg` (`-Wl,--wrap=sendmsg`). Then the real tcp and udp
 * transports send gathered frames over loopback, and the peer is the judge.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "own_thread_links.hpp"
#include "socket_send.hpp"
#include "test_support.hpp"

namespace {
std::atomic<int> g_gathered{0}; /**< @brief `sendmsg` calls of 2+ entries lwIP's rule passed. */
std::atomic<int> g_refused{0};  /**< @brief `sendmsg` calls lwIP's rule refused. */
std::atomic<int> g_calls{0};    /**< @brief Every `sendmsg` call. */
}  // namespace

extern "C" {
ssize_t __real_sendmsg(int fd, const struct msghdr* msg, int flags);

/** @brief lwIP's `sendmsg` rules (lwip/src/api/sockets.c, api_msg.c, tcp_out.c), then the real
 *         call: a flag but MSG_DONTWAIT and MSG_MORE is refused, and on a stream an entry with
 *         no base fails the call (`tcp_write` checks the pointer before the length) after the
 *         entries before it are queued (#3235). */
ssize_t __wrap_sendmsg(int fd, const struct msghdr* msg, int flags) {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const std::span<const iovec> iov(msg->msg_iov, msg->msg_iovlen);
    const auto null =
        std::ranges::find_if(iov, [](const iovec& v) { return v.iov_base == nullptr; });
    if (msg->msg_name == nullptr && null != iov.end()) {
        g_refused.fetch_add(1, std::memory_order_relaxed);
        struct msghdr before = *msg;
        before.msg_iovlen = static_cast<std::size_t>(null - iov.begin());
        if (before.msg_iovlen != 0) (void)__real_sendmsg(fd, &before, flags);
        errno = EIO;
        return -1;
    }
    if ((flags & ~(MSG_DONTWAIT | MSG_MORE)) != 0) {
        g_refused.fetch_add(1, std::memory_order_relaxed);
        errno = EOPNOTSUPP;
        return -1;
    }
    if (msg->msg_iovlen > 1) g_gathered.fetch_add(1, std::memory_order_relaxed);
    return __real_sendmsg(fd, msg, flags);
}
}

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

void test_the_rule_is_lwips() {
    std::printf("the wrapped sendmsg refuses MSG_NOSIGNAL, as lwIP's does:\n");
    int sv[2] = {-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "a socketpair");
    std::byte b[2] = {std::byte{1}, std::byte{2}};
    ::iovec v[2] = {{&b[0], 1}, {&b[1], 1}};
    msghdr msg{};
    msg.msg_iov = v;
    msg.msg_iovlen = 2;
    errno = 0;
    check(::sendmsg(sv[0], &msg, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno == EOPNOTSUPP,
          "MSG_NOSIGNAL is refused with EOPNOTSUPP: the instrument is live");
    check(::sendmsg(sv[0], &msg, MSG_DONTWAIT) == 2, "MSG_DONTWAIT alone is taken");
    ::close(sv[0]);
    ::close(sv[1]);
}

/** @brief The wrapped sendmsg applies lwIP's empty-entry rule: a stream's entry with no base
 *         fails the call after the entries before it are queued (#3235). */
void test_the_empty_entry_rule_is_lwips() {
    std::printf("the wrapped sendmsg fails a stream at an entry with no base, as lwIP's does:\n");
    int sv[2] = {-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "a socketpair");
    std::byte b[1] = {std::byte{7}};
    ::iovec v[2] = {{&b[0], 1}, {nullptr, 0}};
    msghdr msg{};
    msg.msg_iov = v;
    msg.msg_iovlen = 2;
    errno = 0;
    check(::sendmsg(sv[0], &msg, MSG_DONTWAIT) < 0 && errno == EIO,
          "the call fails at the empty entry: the instrument is live");
    std::byte got{};
    check(read_n(sv[1], &got, 1) && got == b[0], "after the entry before it was queued");
    ::close(sv[0]);
    ::close(sv[1]);
}

void test_tcp_kept_value_frame_arrives() {
    std::printf("a tcp record with a kept value behind its head arrives whole:\n");
    std::uint16_t port = 0;
    const int listener = bound_socket(SOCK_STREAM, port);
    (void)::listen(listener, 1);
    auto link =
        std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", port, tr::net::tcp_config_t{});
    link->start_receiving();
    const int peer = ::accept(listener, nullptr, nullptr);
    check(link->ok() && peer >= 0 && tr::testing::wait_until_up(*link),
          "the tcp link dialled and the peer accepted");

    const auto before = tr::net::write_fault_stats();
    const int gathered = g_gathered.load();
    const int refused = g_refused.load();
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
    check(g_gathered.load() > gathered, "the record went out as one gathered sendmsg");
    check(g_refused.load() == refused, "lwIP's rule refused none of its calls");
    check(read && tr::wire::load_le<std::uint32_t>(prefix) == body.size() && got == body,
          "the peer read the length prefix and the 4 KiB value, byte for byte");
    const auto after = tr::net::write_fault_stats();
    check(after.malformed_calls == before.malformed_calls, "no malformed call was counted");
    check(link->drop_stats().dropped_tx == 0, "and nothing was dropped");
    link.reset();
    ::close(peer);
    ::close(listener);
}

void test_udp_gathered_datagram_arrives() {
    std::printf("a gathered udp datagram arrives whole:\n");
    std::uint16_t port = 0;
    const int rx = bound_socket(SOCK_DGRAM, port);
    tr::net::udp_transport_t link(0, "127.0.0.1", port);
    check(link.ok(), "the udp link is bound");
    const int gathered = g_gathered.load();
    const int refused = g_refused.load();
    const std::vector<std::byte> a(100, std::byte{0x5A});
    const std::vector<std::byte> b(200, std::byte{0xA5});
    const std::span<const std::byte> parts[2] = {a, b};
    link.send(std::span<const std::span<const std::byte>>(parts));
    std::vector<std::byte> got(a.size() + b.size() + 1);
    const ssize_t n = ::recv(rx, got.data(), got.size(), 0);
    check(g_gathered.load() > gathered && g_refused.load() == refused,
          "the datagram went out as one gathered sendmsg lwIP's rule took");
    bool same = n == static_cast<ssize_t>(a.size() + b.size());
    for (std::size_t i = 0; same && i < a.size() + b.size(); ++i)
        same = got[i] == (i < a.size() ? a[i] : b[i - a.size()]);
    check(same, "the peer read one 300-byte datagram, byte for byte");
    check(link.drop_stats().dropped_tx == 0, "and nothing was dropped");
    ::close(rx);
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("== #3127: gathered writes under lwIP's sendmsg flag rule ==\n");
    test_the_rule_is_lwips();
    test_the_empty_entry_rule_is_lwips();
    test_tcp_kept_value_frame_arrives();
    test_udp_gathered_datagram_arrives();
    return tr::testing::summary("lwip_send_flags");
}
