/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #2152: the WebSocket server's admission and in-band authentication. The admission
 *        hook sees the handshake's bytes; a pending session reaches its auth hook and nothing
 *        else, is held to the pending message cap, and is closed at its deadline by the
 *        application's liveness check, called from a thread that is not the server's. A
 *        served session stays open across its frames and the checks, and a multi-message
 *        handshake completes, under lwIP's recvmsg rule (`recvmsg` is wrapped to apply it).
 *        #3199: a connection owes its opening request within its own window, and one past
 *        `max_sockets` gets the busy response whole, under lwIP's close rule (`shutdown` is
 *        wrapped to apply it). #3501: the admission hook's answer binds a subject, through the
 *        one check an ACCEPT's subject takes, and the `:acl` judges the session under it.
 *        #3414: with `config_t::kWsBusyUpgrade`, an upgrade past `max_sockets` gets its 101
 *        and a CLOSE of 1013, and only another request gets the busy response.
 *        #3742: a shut-down on another thread meets a handshake still in flight.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::net::ws_admission_result_t;
using tr::net::ws_admission_t;
using tr::net::ws_auth_result_t;
using tr::net::ws_auth_verdict_t;
using tr::net::ws_server_transport_t;
using tr::testing::check;

/** @brief lwIP's `lwip_recvmsg` refuses an iovec entry with a null base or no length (EINVAL),
 *         where glibc takes it; with this set, the wrapped `recvmsg` below refuses it the
 *         same way, so the host runs the socket rule a chip target's stack applies. */
std::atomic<bool> lwip_rule{false};
/** @brief The reads the lwIP rule refused. */
std::atomic<int> lwip_refused{0};
/** @brief The shut-downs the lwIP rule turned into a reset: lwIP's `tcp_close_shutdown` resets
 *         a connection shut for reading while received bytes are still unread, and the reset
 *         drops what the server wrote and the client has not read. */
std::atomic<int> lwip_resets{0};
/** @brief With this set, every socket the server writes gets a small send buffer, so a
 *         response larger than it waits in the session's egress for the client to read. */
std::atomic<bool> small_send_buffer{false};
/** @brief The bytes the server's writes put on the wire while @ref small_send_buffer is set. */
std::atomic<std::size_t> sent_small{0};
}  // namespace

/** @brief Gives @p fd the small send buffer and counts what @p n moved, for a nonblocking
 *         write (the server's; the test's own blocking sends pass untouched). */
ssize_t small_buffer_write(int fd, int flags, const auto& write) {
    if (!small_send_buffer.load() || (flags & MSG_DONTWAIT) == 0) return write();
    const int small = 4096;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    const ssize_t n = write();
    sent_small.fetch_add(n > 0 ? static_cast<std::size_t>(n) : 0);
    return n;
}

extern "C" ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);
extern "C" ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    return small_buffer_write(fd, flags, [&] { return __real_sendmsg(fd, msg, flags); });
}
extern "C" ssize_t __real_send(int fd, const void* buf, std::size_t len, int flags);
extern "C" ssize_t __wrap_send(int fd, const void* buf, std::size_t len, int flags) {
    return small_buffer_write(fd, flags, [&] { return __real_send(fd, buf, len, flags); });
}

extern "C" int __real_shutdown(int fd, int how);
extern "C" int __wrap_shutdown(int fd, int how) {
    int unread = 0;
    if (lwip_rule.load() && how != SHUT_WR && ::ioctl(fd, FIONREAD, &unread) == 0 && unread > 0) {
        lwip_resets.fetch_add(1);
        const ::linger reset{.l_onoff = 1, .l_linger = 0};  // the close that follows resets
        ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
    }
    return __real_shutdown(fd, how);
}

extern "C" ssize_t __real_recvmsg(int fd, msghdr* msg, int flags);
extern "C" ssize_t __wrap_recvmsg(int fd, msghdr* msg, int flags) {
    const std::span<const ::iovec> iov(msg->msg_iov, msg->msg_iovlen);
    if (lwip_rule.load() && std::ranges::any_of(iov, [](const ::iovec& v) {
            return v.iov_base == nullptr || v.iov_len == 0;
        })) {
        lwip_refused.fetch_add(1);
        errno = EINVAL;
        return -1;
    }
    return __real_recvmsg(fd, msg, flags);
}

namespace {

constexpr std::string_view kUpgrade =
    "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

/** @brief The request a server past `max_sockets` answers with its busy response: any request,
 *         or, with `config_t::kWsBusyUpgrade`, one that is not an upgrade (#3414). */
constexpr std::string_view kGetsBusyResponse =
    tr::net::kWsBusyUpgrade ? "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" : kUpgrade;

/** @brief A raw client: the upgrade, masked frames out, the server's frames in. */
struct client_t {
    int fd = -1;
    std::string head;  // the handshake reply, through its blank line
    std::vector<std::byte> rest;

    explicit client_t(std::uint16_t port, std::string_view req = kUpgrade) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) return;
        timeval tv{.tv_sec = 2, .tv_usec = 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
        char c;
        while (!head.ends_with("\r\n\r\n") && ::recv(fd, &c, 1, 0) == 1) head.push_back(c);
    }
    ~client_t() { ::close(fd); }
    client_t(const client_t&) = delete;
    client_t& operator=(const client_t&) = delete;

    [[nodiscard]] bool upgraded() const { return head.starts_with("HTTP/1.1 101"); }

    /** @brief One masked frame of @p op carrying @p payload (any length up to 64 KiB). */
    void send_frame(std::uint8_t op, std::string_view payload) const {
        const std::vector<std::byte> f = frame_of(op, payload);
        (void)::send(fd, f.data(), f.size(), MSG_NOSIGNAL);
    }
    /** @brief One masked client frame's bytes. */
    static std::vector<std::byte> frame_of(std::uint8_t op, std::string_view payload) {
        std::vector<std::byte> f{std::byte(0x80U | op)};
        if (payload.size() < 126) {
            f.push_back(std::byte(0x80U | payload.size()));
        } else {
            f.push_back(std::byte(0x80U | 126U));
            f.push_back(std::byte(payload.size() >> 8));
            f.push_back(std::byte(payload.size() & 0xFFU));
        }
        const std::array<std::byte, 4> mask{std::byte(1), std::byte(2), std::byte(3), std::byte(4)};
        f.insert(f.end(), mask.begin(), mask.end());
        for (std::size_t i = 0; i < payload.size(); ++i)
            f.push_back(std::byte(payload[i]) ^ mask[i % 4]);
        return f;
    }
    void send_binary(std::string_view payload) const { send_frame(0x2, payload); }

    /** @brief The next whole server frame: its opcode and payload; op 0xFF when the stream
     *         ended or timed out first. */
    struct frame_t {
        std::uint8_t op = 0xFF;
        std::string payload;
    };
    frame_t next() {
        const auto need = [&](std::size_t n) {
            std::byte buf[512];
            while (rest.size() < n) {
                const ssize_t got = ::recv(fd, buf, sizeof(buf), 0);
                if (got <= 0) return false;
                rest.insert(rest.end(), buf, buf + got);
            }
            return true;
        };
        if (!need(2)) return {};
        std::size_t len = std::to_integer<std::size_t>(rest[1]) & 0x7FU;
        std::size_t at = 2;
        if (len == 126) {
            if (!need(4)) return {};
            len = (std::to_integer<std::size_t>(rest[2]) << 8) |
                  std::to_integer<std::size_t>(rest[3]);
            at = 4;
        }
        if (!need(at + len)) return {};
        frame_t f{static_cast<std::uint8_t>(std::to_integer<unsigned>(rest[0]) & 0x0FU),
                  std::string(reinterpret_cast<const char*>(rest.data() + at), len)};
        rest.erase(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(at + len));
        return f;
    }
    /** @brief The close code of the next frame, which must be a CLOSE; 0 otherwise. */
    std::uint16_t close_code() {
        const frame_t f = next();
        if (f.op != 0x8 || f.payload.size() < 2) return 0;
        return static_cast<std::uint16_t>((std::uint8_t(f.payload[0]) << 8) |
                                          std::uint8_t(f.payload[1]));
    }
    /** @brief True when the server closed the stream (an end or a reset, not the timeout). */
    bool closed() {
        char c;
        const ssize_t n = ::recv(fd, &c, 1, 0);
        return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
    }
};

/** @brief Poll @p pred for up to two seconds. */
template <class P>
bool eventually(P pred) {
    for (int i = 0; i < 400; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

/** @brief The header a request names its admission subject in, for @ref app_t::admit. */
constexpr std::string_view kSubjectHeader = "X-Subject: ";

/** @brief The application: an admission verdict and subject, a credential "let-me-in", and a
 *         record of what reached the graph. */
struct app_t {
    ws_admission_t verdict = ws_admission_t::ADMIT;
    std::atomic<int> admissions{0};
    std::atomic<int> auths{0};
    std::atomic<int> delivered{0};
    std::string subject = "user:alice";
    std::string name;
    std::string admit_subject;  // the admission's subject, unless the request names one
    std::string request;

    /** @brief The verdict, with @ref admit_subject or, when the request carries
     *         @ref kSubjectHeader, that header's value as a slice of the lent request. */
    static ws_admission_result_t admit(void* ctx, int, std::span<const std::byte> req) {
        auto& a = *static_cast<app_t*>(ctx);
        a.request.assign(reinterpret_cast<const char*>(req.data()), req.size());
        a.admissions.fetch_add(1);
        const std::string_view text(reinterpret_cast<const char*>(req.data()), req.size());
        const std::size_t at = text.find(kSubjectHeader);
        if (at == std::string_view::npos)
            return {.verdict = a.verdict, .subject = a.admit_subject, .name = a.name};
        const std::string_view value = text.substr(at + kSubjectHeader.size());
        return {
            .verdict = a.verdict, .subject = value.substr(0, value.find("\r\n")), .name = a.name};
    }
    static ws_auth_result_t auth(void* ctx, int, std::span<const std::byte> payload) {
        auto& a = *static_cast<app_t*>(ctx);
        a.auths.fetch_add(1);
        const std::string_view said(reinterpret_cast<const char*>(payload.data()), payload.size());
        static constexpr std::string_view kMore = "more";
        if (said == "hello")
            return {.verdict = ws_auth_verdict_t::CONTINUE,
                    .reply = std::as_bytes(std::span(kMore.data(), kMore.size()))};
        if (said == "let-me-in")
            return {.verdict = ws_auth_verdict_t::ACCEPT, .subject = a.subject, .name = a.name};
        return {.verdict = ws_auth_verdict_t::REJECT};
    }
    void operator()(std::span<const std::byte>) { delivered.fetch_add(1); }
};

tr::net::ws_server_config_t config_of(app_t& app, bool auth = true) {
    tr::net::ws_server_config_t cfg{};
    cfg.admission = {.fn = &app_t::admit, .ctx = &app};
    if (auth) cfg.auth = {.fn = &app_t::auth, .ctx = &app};
    return cfg;
}

std::size_t listed(const ws_server_transport_t& server) {
    std::size_t n = 0;
    server.enumerate_peers([&](std::string_view) { ++n; });
    return n;
}

void test_admission_refuses() {
    std::printf("-- the admission hook sees the request; REFUSE closes with no 101\n");
    app_t app;
    app.verdict = ws_admission_t::REFUSE;
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    check(!c.upgraded() && c.head.empty(), "no 101 was written");
    check(app.admissions.load() == 1 && app.request == kUpgrade, "the hook saw the request");
    check(eventually([&] { return server.stats().peers_refused == 1; }), "counted as refused");
}

void test_refuse_after_upgrade() {
    std::printf("-- REFUSE_AFTER_UPGRADE writes the 101, then the refusal close code\n");
    app_t app;
    app.verdict = ws_admission_t::REFUSE_AFTER_UPGRADE;
    tr::net::ws_server_config_t cfg = config_of(app);
    cfg.admission.refusal_close_code = 4503;
    ws_server_transport_t server{0, cfg};
    client_t c{server.local_port()};
    check(c.upgraded(), "the 101 went out");
    check(c.close_code() == 4503, "then a CLOSE with the configured code");
    check(c.closed(), "and the connection ended");
    check(server.stats().peers_refused == 1, "counted as refused");
    check(listed(server) == 0, "it was never listed");
}

void test_refusal_reason() {
    std::printf("-- the refusal close carries the configured reason after its code\n");
    // 121 ASCII bytes then a 3-byte character: the 123-byte bound falls inside it.
    const std::string straddle = std::string(121, 'r') + "\xE2\x82\xAC" + "tail";
    const struct {
        std::string reason;
        std::string want;
        const char* what;
    } cases[] = {
        {"busy; retry in 5 s", "busy; retry in 5 s", "the reason follows it"},
        {std::string(200, 'r'), std::string(123, 'r'), "a reason past 123 B is cut there"},
        {straddle, std::string(121, 'r'), "a cut inside a UTF-8 character backs off before it"},
        {std::string(124, '\x80'), "", "no whole character before the bound: the code alone"},
    };
    for (const auto& k : cases) {
        app_t app;
        app.verdict = ws_admission_t::REFUSE_AFTER_UPGRADE;
        tr::net::ws_server_config_t cfg = config_of(app);
        cfg.admission.refusal_close_reason = k.reason;
        ws_server_transport_t server{0, cfg};
        client_t c{server.local_port()};
        check(c.upgraded(), "the 101 went out");
        const client_t::frame_t f = c.next();
        check(f.op == 0x8 && f.payload.size() >= 2 && std::uint8_t(f.payload[0]) == 0x03 &&
                  std::uint8_t(f.payload[1]) == 0xF5,
              "a CLOSE with the default 1013");
        check(f.payload.size() >= 2 && f.payload.substr(2) == k.want, k.what);
        check(c.closed(), "and the connection ended");
    }
}

void test_pending_gets_nothing_until_accepted() {
    std::printf("-- a pending session reaches its auth hook and nothing else until ACCEPT\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    server.set_receiver(app);
    client_t c{server.local_port()};
    check(c.upgraded(), "upgraded");
    c.send_binary("hello");
    const client_t::frame_t more = c.next();
    check(more.op == 0x2 && more.payload == "more", "the hook's reply came back as BINARY");
    check(app.auths.load() == 1 && app.delivered.load() == 0, "the message reached the hook only");
    check(listed(server) == 0, "a pending session is not listed");
    static constexpr std::string_view kBroadcast = "broadcast";
    server.send(std::as_bytes(std::span(kBroadcast.data(), kBroadcast.size())));
    c.send_binary("let-me-in");
    check(eventually([&] { return listed(server) == 1; }), "ACCEPT lists the session");
    std::string subject;
    std::string endpoint;
    server.enumerate_peer_stats([&](const ws_server_transport_t::peer_stats_t& p) {
        subject = p.subject;
        endpoint = p.endpoint_str;
    });
    check(subject == "user:alice", "with the subject its credential bound");
    check(endpoint.starts_with("127.0.0.1:"), "and its address");
    c.send_binary("data");
    check(eventually([&] { return app.delivered.load() == 1; }),
          "its next frame reaches the graph");
    check(app.auths.load() == 2, "and not the hook");
    std::uint32_t rx_frames = 0;
    std::uint32_t rx_bytes = 0;
    std::uint32_t tx_frames = 0;
    server.enumerate_peer_stats([&](const ws_server_transport_t::peer_stats_t& p) {
        rx_frames = p.rx_frames;
        rx_bytes = p.rx_bytes;
        tx_frames = p.tx_frames;
    });
    check(rx_frames == 1 && rx_bytes == 4, "its counters show the one message the graph got");
    check(tx_frames == 1, "and the one reply its egress took (the 101 is not a frame)");
    check(server.tx_slots_busy() == 0 && server.tx_slot_capacity() == server.max_peers(),
          "no egress holds a frame, of one per session");
    server.send(std::as_bytes(std::span(kBroadcast.data(), kBroadcast.size())));
    const client_t::frame_t got = c.next();
    check(got.op == 0x2 && got.payload == kBroadcast,
          "the first broadcast it sees is the one sent after ACCEPT");
    std::string name;
    server.enumerate_peer_stats(
        [&](const ws_server_transport_t::peer_stats_t& p) { name = p.name; });
    check(server.close_peer(name), "close_peer finds it");
    check(c.close_code() == ws_server_transport_t::kCloseRevoked, "and the peer reads CLOSE 4403");
}

void test_reject_closes() {
    std::printf("-- REJECT closes with kCloseAuthFailed\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    c.send_binary("wrong");
    check(c.close_code() == ws_server_transport_t::kCloseAuthFailed, "CLOSE 4401");
    check(c.closed(), "and the connection ended");
    check(server.stats().auth_rejected == 1, "counted in auth_rejected");
}

/** @brief A credential's lasting name (RFC-0031 Amendment 1, #3513): the session is listed and
 *         resolved by it, a second session of the name is refused before it is served, and the
 *         name is free again once the first has left. */
void test_lasting_name() {
    if constexpr (tr::graph::kLastingNames != 0) {
        std::printf("-- the credential brings a lasting name\n");
        app_t app;
        app.name = "cam";
        tr::net::ws_server_config_t cfg = config_of(app);
        cfg.peer_named = true;
        // The server is destroyed first: its loop calls into the router until it stops.
        tr::graph::graph_t graph;
        tr::net::fwd_router_t router{graph};
        ws_server_transport_t server{0, cfg};
        check(router.attach_link("ws", server), "the server is mounted");
        const auto names = [&] {
            std::vector<std::string> out;
            server.enumerate_peers([&](std::string_view n) { out.emplace_back(n); });
            return out;
        };
        {
            client_t c{server.local_port()};
            c.send_binary("let-me-in");
            check(eventually([&] { return names() == std::vector<std::string>{"cam"}; }),
                  "the session is listed by it");
            const tr::net::peer_route_t at = server.peer_route("cam");
            std::array<char, tr::net::kPeerNameChars> buf;
            const std::string_view own = server.peer_name(at.session, buf);
            check(at.link != nullptr && own.contains('~') &&
                      server.peer_route(own).session == at.session,
                  "and resolves by it and by its own name");
            client_t second{server.local_port()};
            second.send_binary("let-me-in");
            check(second.close_code() == ws_server_transport_t::kCloseAuthFailed,
                  "a second session of the name is refused");
            check(server.peer_route("cam").session == at.session && names().size() == 1,
                  "and the first is not touched");
        }
        check(eventually([&] { return names().empty(); }), "the first leaves");
        check(server.peer_route("cam").link == nullptr, "nobody has the name");
        client_t again{server.local_port()};
        again.send_binary("let-me-in");
        check(eventually([&] { return names() == std::vector<std::string>{"cam"}; }),
              "the next one gets it");
        check(
            server.close_peer("cam") && again.close_code() == ws_server_transport_t::kCloseRevoked,
            "close_peer finds it by the name");
        app.name = "not~one";
        client_t bad{server.local_port()};
        bad.send_binary("let-me-in");
        check(bad.close_code() == ws_server_transport_t::kCloseAuthFailed,
              "an illegal name is a REJECT");
        // The same from the admission, for a session served at its 101.
        app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
        app.name = "door";
        client_t door{server.local_port()};
        check(door.upgraded() &&
                  eventually([&] { return names() == std::vector<std::string>{"door"}; }),
              "an admission brings one too");
        client_t late{server.local_port()};
        check(!late.upgraded() && server.stats().peers_refused == 1,
              "and a second one is refused before its 101");
    }
}

/** @brief A message behind a REJECT in the same read is counted in `dropped_rx`: a closing
 *         session's messages reach no auth hook (#3199). */
void test_no_auth_after_reject() {
    std::printf("-- a message behind a REJECT never reaches the auth hook\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    check(c.upgraded(), "upgraded");
    std::vector<std::byte> both = client_t::frame_of(0x2, "wrong");
    const std::vector<std::byte> second = client_t::frame_of(0x2, "let-me-in");
    both.insert(both.end(), second.begin(), second.end());
    (void)::send(c.fd, both.data(), both.size(), MSG_NOSIGNAL);
    check(c.close_code() == ws_server_transport_t::kCloseAuthFailed, "CLOSE 4401");
    check(eventually([&] { return server.drop_stats().dropped_rx == 1; }),
          "the message behind it is counted in dropped_rx");
    check(app.auths.load() == 1 && listed(server) == 0,
          "the auth hook saw only the first, and nothing was served");
}

void test_illegal_subject_is_a_reject() {
    std::printf("-- an ACCEPT binding a subject past kMaxSubjectChars is a REJECT\n");
    app_t app;
    app.subject.assign(ws_server_transport_t::kMaxSubjectChars + 1, 'x');
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    c.send_binary("let-me-in");
    check(c.close_code() == ws_server_transport_t::kCloseAuthFailed, "CLOSE 4401");
    check(server.stats().auth_rejected == 1 && listed(server) == 0, "rejected, never listed");
}

void test_admit_authenticated_skips_the_frame() {
    std::printf("-- ADMIT_AUTHENTICATED serves at the 101 although an auth hook is set\n");
    app_t app;
    app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
    ws_server_transport_t server{0, config_of(app)};
    server.set_receiver(app);
    client_t c{server.local_port()};
    check(eventually([&] { return listed(server) == 1; }), "listed at once");
    c.send_binary("data");
    check(eventually([&] { return app.delivered.load() == 1; }),
          "its first frame reaches the graph");
    check(app.auths.load() == 0, "the auth hook was never asked");
}

/** @brief The subject the one served session of @p server is listed with. */
std::string listed_subject(const ws_server_transport_t& server) {
    std::string subject;
    server.enumerate_peer_stats(
        [&](const ws_server_transport_t::peer_stats_t& p) { subject = p.subject; });
    return subject;
}

void test_admission_binds_a_subject() {
    std::printf("-- ADMIT_AUTHENTICATED binds the admission's subject, as ACCEPT binds one\n");
    app_t header;
    header.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
    header.admit_subject = "node:b";
    ws_server_transport_t by_header{0, config_of(header)};
    client_t a{by_header.local_port()};
    check(eventually([&] { return listed(by_header) == 1; }), "served at the 101");
    check(listed_subject(by_header) == "node:b", "under the subject the admission bound");
    check(header.auths.load() == 0, "with no credential frame");

    app_t frame;
    frame.subject = "node:b";
    ws_server_transport_t by_frame{0, config_of(frame)};
    client_t b{by_frame.local_port()};
    b.send_binary("let-me-in");
    check(eventually([&] { return listed(by_frame) == 1; }), "an ACCEPT serves the other");
    check(listed_subject(by_frame) == listed_subject(by_header),
          "and the two doors bind the same string the same way");

    app_t named;
    named.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
    ws_server_transport_t by_name{0, config_of(named)};
    client_t c{by_name.local_port()};
    check(eventually([&] { return listed(by_name) == 1; }), "an empty subject is served");
    std::string name;
    by_name.enumerate_peer_stats(
        [&](const ws_server_transport_t::peer_stats_t& p) { name = p.name; });
    check(listed_subject(by_name) == name, "under its own name");
}

void test_accept_replaces_the_admission_subject() {
    std::printf("-- a pending session's ACCEPT replaces the admission's subject\n");
    for (const bool empty : {false, true}) {
        app_t app;  // ADMIT with an auth hook: pending until its credential
        app.admit_subject = "hook:a";
        app.subject = empty ? "" : "frame:b";
        ws_server_transport_t server{0, config_of(app)};
        client_t c{server.local_port()};
        check(c.upgraded() && listed(server) == 0, "  pending after the 101");
        c.send_binary("let-me-in");
        check(eventually([&] { return listed(server) == 1; }), "  ACCEPT serves it");
        std::string name;
        server.enumerate_peer_stats(
            [&](const ws_server_transport_t::peer_stats_t& p) { name = p.name; });
        check(listed_subject(server) == (empty ? name : std::string("frame:b")),
              empty ? "  an empty ACCEPT subject leaves its name, not hook:a"
                    : "  under the ACCEPT's subject, not hook:a");
    }
}

void test_admission_subject_from_the_request() {
    std::printf("-- a subject sliced from the lent request is bound whole\n");
    app_t app;
    app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
    ws_server_transport_t server{0, config_of(app)};
    std::string req(kUpgrade.substr(0, kUpgrade.size() - 2));
    req.append(kSubjectHeader).append("node:hdr\r\n\r\n");
    client_t c{server.local_port(), req};
    check(c.upgraded(), "upgraded");
    check(eventually([&] { return listed(server) == 1; }), "served at the 101");
    check(listed_subject(server) == "node:hdr", "under the header's value");
}

void test_illegal_admission_subject_refuses() {
    std::printf("-- an admission subject that fails ACCEPT's check refuses the handshake\n");
    const std::string longest(ws_server_transport_t::kMaxSubjectChars, 'x');
    for (const std::string& bad : {longest + "x", std::string("a\nb"), std::string("a\x7f")}) {
        app_t app;
        app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
        app.admit_subject = bad;
        ws_server_transport_t server{0, config_of(app)};
        client_t c{server.local_port()};
        check(!c.upgraded() && c.head.empty(), "  no 101 was written");
        check(eventually([&] { return server.stats().peers_refused == 1; }),
              "  counted as refused");
        check(listed(server) == 0, "  never listed");
    }
    app_t app;
    app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
    app.admit_subject = longest;
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    check(eventually([&] { return listed(server) == 1; }) && listed_subject(server) == longest,
          "one of exactly kMaxSubjectChars is bound");
}

/** @brief One inheritable ALLOW ACE for @p subject over WRITE. */
tr::graph::ace_t allow_write(std::string_view subject) {
    return tr::graph::ace_t{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::as_bytes(std::span(subject.data(), subject.size())),
        .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::WRITE),
        .expires_ns = 0,
    };
}

void test_admission_subject_is_judged() {
    std::printf("-- the :acl judges a header-admitted session under its admission subject\n");
    for (const bool bind : {true, false}) {
        app_t app;
        app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
        if (bind) app.admit_subject = "node:b";
        tr::graph::graph_t graph;
        graph.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                       {&tr::testing::caller_is_subject_into, nullptr});
        std::atomic<int> landed{0};
        tr::graph::handlers_t h;
        h.on_write = {[](void* c, const tr::graph::value_t&,
                         const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
                          static_cast<std::atomic<int>*>(c)->fetch_add(1);
                          return {};
                      },
                      &landed};
        (void)graph.register_vertex(tr::graph::path_t("/sink"), tr::graph::role_t::HANDLER, h);
        const tr::graph::ace_t grant = allow_write("node:b");
        const std::vector<std::byte> acl =
            tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&grant, 1));
        check(graph.write(tr::graph::path_t("/sink:acl"), tr::testing::make_value(acl)).has_value(),
              "  WRITE on /sink is granted to node:b alone");
        tr::net::fwd_router_t router(graph);
        ws_server_transport_t server{0, config_of(app)};
        check(router.attach_link("web", server), "  the router attached");
        client_t c{server.local_port()};
        check(c.upgraded() && eventually([&] { return listed(server) == 1; }),
              "  served at the 101");
        const std::byte one{0x5A};
        std::vector<std::byte> value;
        tr::wire::emit_tlv(value, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                           std::span<const std::byte>(&one, 1));
        const std::vector<std::byte> write =
            tr::testing::b_fwd(tr::graph::fwd_op_t::WRITE, tr::testing::b_path({"sink"}),
                               tr::testing::b_path({}), {}, value);
        c.send_binary(std::string_view(reinterpret_cast<const char*>(write.data()), write.size()));
        if (bind) {
            check(eventually([&] { return landed.load() == 1; }),
                  "  with the subject bound, its WRITE lands");
        } else {
            // The session's frames are read in order: once the PING behind the WRITE is
            // answered, the WRITE has been judged.
            c.send_frame(0x9, "ping");
            std::uint8_t op = 0;
            while (op != 0xA && op != 0xFF) op = c.next().op;
            check(op == 0xA && landed.load() == 0,
                  "  with none, its WRITE is refused under its name");
        }
        (void)router.remove_child("web");
    }
}

void test_pending_cap() {
    std::printf("-- a pending session's frame over kWsPendingMaxMessage closes it\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    c.send_binary(std::string(tr::net::kWsPendingMaxMessage + 1, 'x'));
    check(c.close_code() == 1009 && c.closed(), "closed with 1009, the frame unread");
    check(app.auths.load() == 0, "the hook never saw it");
    check(server.stats().rx_dropped_oversize == 1 && server.drop_stats().malformed_rx == 1,
          "counted in rx_dropped_oversize and malformed_rx");
    // A pending session's framing-rule breach is not an over-cap frame (#3534).
    client_t broke{server.local_port()};
    broke.send_frame(0x3, "x");
    check(broke.close_code() == 1002 && broke.closed(), "a reserved opcode closes with 1002");
    check(server.stats().rx_dropped_oversize == 1 && server.drop_stats().malformed_rx == 2,
          "counted in malformed_rx alone");
    // The same size from a served session is a plain message.
    app_t open_app;
    ws_server_transport_t open_server{0, config_of(open_app, false)};
    open_server.set_receiver(open_app);
    client_t d{open_server.local_port()};
    d.send_binary(std::string(tr::net::kWsPendingMaxMessage + 1, 'x'));
    check(eventually([&] { return open_app.delivered.load() == 1; }), "a served session sends it");
}

/** @brief A raw TCP connection to @p port that sends nothing by itself. */
int raw_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) return -1;
    timeval tv{.tv_sec = 0, .tv_usec = 50'000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/** @brief What @p fd reads now: 1 if bytes came, 0 if it ended with none, -1 if still open. */
int read_state(int fd) {
    char c = 0;
    const ssize_t n = ::recv(fd, &c, 1, 0);
    if (n > 0) return 1;
    return n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) ? 0 : -1;
}

/** @brief A server holding one served session, refusing past @p max_sockets with
 *         @p busy (empty: no response), with @p max_peers slots. */
struct busy_server_t {
    app_t app;
    std::unique_ptr<ws_server_transport_t> server;
    std::unique_ptr<client_t> served;
    busy_server_t(std::uint16_t max_sockets, std::size_t max_peers, std::string_view busy,
                  bool auth = false) {
        tr::net::ws_server_config_t cfg = config_of(app, auth);
        cfg.max_peers = max_peers;
        cfg.max_sockets = max_sockets;
        cfg.busy_response = std::as_bytes(std::span(busy.data(), busy.size()));
        server = std::make_unique<ws_server_transport_t>(0, cfg);
        server->set_receiver(app);
        served = std::make_unique<client_t>(server->local_port());
    }
};

/** @brief With an empty `busy_response`, a connection past `max_sockets` is closed with no
 *         response, counted once (#3199). */
void test_busy_with_no_response() {
    std::printf("-- past max_sockets with no busy response: closed, nothing sent\n");
    busy_server_t b{1, 4, {}};
    check(b.served->upgraded(), "  the first connection is served");
    client_t late{b.server->local_port(), kGetsBusyResponse};
    check(late.head.empty() && late.closed(), "  the newest is closed with no byte sent");
    check(eventually([&] { return b.server->stats().busy_refused == 1; }),
          "  counted once in busy_refused");
    check(b.server->drop_stats().dropped_tx == 0, "  no response was shed: there was none");
}

/** @brief A busy response larger than the socket buffer waits in the session's egress: the
 *         connection stays open while the client reads nothing, and closes at the auth
 *         window with no 4408 after the response; a frame it sends meanwhile reaches no auth
 *         hook. Counted once (#3199). */
void test_busy_larger_than_the_socket() {
    std::printf("-- a busy response larger than the socket: no 4408, counted once\n");
    std::string busy = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 48000\r\n\r\n";
    busy.append(48'000, 'x');
    busy_server_t b{1, 4, busy, true};
    b.served->send_binary("let-me-in");
    check(eventually([&] { return listed(*b.server) == 1; }), "  the first connection is served");
    std::uint64_t now = 100'000;
    (void)b.server->sweep(now, now - 60'000);
    sent_small.store(0);
    small_send_buffer.store(true);
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    const int small = 2048;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(b.server->local_port());
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    check(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "  connected");
    (void)::send(fd, kGetsBusyResponse.data(), kGetsBusyResponse.size(), MSG_NOSIGNAL);
    check(eventually([&] { return b.server->stats().busy_refused == 1; }),
          "  the newest is refused");
    // The client reads nothing: the response stops part-way, and the connection waits for it.
    std::size_t was = 0;
    check(eventually([&] {
              std::this_thread::sleep_for(std::chrono::milliseconds(50));
              const std::size_t now_sent = sent_small.load();
              const bool settled = now_sent == was && now_sent > 0;
              was = now_sent;
              return settled;
          }),
          "  the response's writes stop");
    check(was < busy.size(), "  part-way: the rest waits in the egress");
    const std::vector<std::byte> f = client_t::frame_of(0x2, "let-me-in");
    (void)::send(fd, f.data(), f.size(), MSG_NOSIGNAL);
    (void)b.server->sweep(now, now - 60'000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    char peek = 0;
    check(::recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT) == 1,
          "  still open inside the auth window");
    check(b.app.auths.load() == 1, "  its frame reached no auth hook");
    // Past the auth window the sweep closes it; what it reads is the response's start alone.
    now += tr::net::kWsAuthWindow + 1;
    (void)b.server->sweep(now, now - 60'000);
    small_send_buffer.store(false);
    timeval tv{.tv_sec = 2, .tv_usec = 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string got;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) got.append(buf, static_cast<std::size_t>(n));
    check(n == 0 || errno == ECONNRESET, "  closed past the auth window");
    check(!got.empty() && got.size() < busy.size() && busy.starts_with(got),
          "  it read the response's start, nothing after it, no 4408");
    const auto st = b.server->stats();
    check(st.busy_refused == 1 && st.peers_refused == 0 && st.auth_expired == 0 &&
              st.request_expired == 0,
          "  counted once, in busy_refused alone");
    check(b.app.auths.load() == 1, "  the auth hook saw only the served session's credential");
    ::close(fd);
}

/** @brief `max_sockets` at `max_peers` never acts: the slots fill with served sessions and
 *         the next connection is closed at accept, with no busy response (#3199). */
void test_max_sockets_at_max_peers() {
    std::printf("-- max_sockets at max_peers never answers busy\n");
    static constexpr std::string_view kBusy = "HTTP/1.1 503 Service Unavailable\r\n\r\n";
    busy_server_t b{2, 2, kBusy};
    client_t second{b.server->local_port()};
    check(b.served->upgraded() && second.upgraded(), "  both slots serve");
    client_t third{b.server->local_port()};
    check(third.head.empty(), "  the next is closed at accept, with no busy response");
    check(eventually([&] { return listed(*b.server) == 2; }), "  the served sessions stay");
}

/**
 * @brief A connection is pending from accept: one that sends nothing, one that sends its
 *        request a byte at a time, and one that stops partway through it are each closed at
 *        the request window from the first check that saw them, with no response, counted
 *        in `request_expired`, with an auth hook (@p hook) or without one (#3199). A session
 *        upgraded at that check and owing its credential is judged by the auth window.
 */
void test_request_phase_window(bool hook) {
    std::printf("-- the request window covers the opening request (auth hook: %d)\n", int(hook));
    static_assert(tr::net::kWsRequestWindow < tr::net::kWsAuthWindow,
                  "the default request window is the shorter one");
    app_t app;
    ws_server_transport_t server{0, config_of(app, hook)};
    client_t upgraded{server.local_port()};  // pending its credential when there is a hook
    check(upgraded.upgraded(), "  one connection completes its request");
    constexpr std::uint64_t kWindow = tr::net::kWsRequestWindow;
    constexpr std::uint64_t kLiveness = 60'000;
    std::uint64_t now = 100'000;
    const int silent = raw_connect(server.local_port());
    const int trickle = raw_connect(server.local_port());
    const int partial = raw_connect(server.local_port());
    constexpr std::string_view kPartial = "GET / HTTP/1.1\r\nHost: 127.0";
    (void)::send(partial, kPartial.data(), kPartial.size(), MSG_NOSIGNAL);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // all three accepted
    // The first check that sees all three stamps them.
    check(eventually([&] {
              (void)server.sweep(now, now - kLiveness);
              return server.sweep(now, now - kLiveness) == now + kWindow + 1;
          }),
          "  the first check stamps them, due one window later");
    // A byte of the request every quarter window: the reads never extend its window.
    const std::uint64_t stamp = now;
    std::size_t sent = 0;
    for (; now <= stamp + kWindow; now += kWindow / 4) {
        (void)::send(trickle, kUpgrade.data() + sent, 1, MSG_NOSIGNAL);
        ++sent;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        (void)server.sweep(now, now - kLiveness);
        check(read_state(silent) == -1 && read_state(trickle) == -1 && read_state(partial) == -1,
              "  inside the window all three stay open");
    }
    check(server.stats().request_expired == 0, "  none expired inside the window");
    (void)server.sweep(now, now - kLiveness);
    check(eventually([&] {
              return read_state(silent) == 0 && read_state(trickle) == 0 &&
                     read_state(partial) == 0;
          }),
          "  past the window all three end, with no byte sent back");
    check(server.stats().request_expired == 3 && server.stats().auth_expired == 0,
          "  each counted in request_expired, none in auth_expired");
    check(server.frozen_closed() == 3, "  and in the check's own closes");
    check(app.admissions.load() == 1, "  no partial request reached the admission hook");
    check(read_state(upgraded.fd) == -1, "  the upgraded session outlives the request window");
    for (const int fd : {silent, trickle, partial}) ::close(fd);
}

/**
 * @brief Past `max_sockets`, the newest connection to complete its request gets the
 *        application's busy response, whole, under lwIP's close rule, and is closed and
 *        counted in `busy_refused`; the older connections, served or still sending their
 *        request, are untouched (#3199).
 */
void test_busy_past_max_sockets() {
    std::printf("-- a connection past max_sockets gets the busy response whole\n");
    static constexpr std::string_view kBusy =
        "HTTP/1.1 503 Service Unavailable\r\nRetry-After: 5\r\nContent-Length: 4\r\n"
        "Connection: close\r\n\r\nbusy";
    app_t app;
    tr::net::ws_server_config_t cfg = config_of(app, false);
    cfg.max_peers = 4;
    cfg.max_sockets = 2;
    cfg.busy_response = std::as_bytes(std::span(kBusy.data(), kBusy.size()));
    ws_server_transport_t server{0, cfg};
    server.set_receiver(app);
    client_t served{server.local_port()};
    check(served.upgraded(), "  the first connection is served");
    const int quiet = raw_connect(server.local_port());  // holds the second place, no request
    check(eventually([&] { return app.admissions.load() == 1; }), "  one request admitted");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the quiet one accepted
    lwip_resets.store(0);
    lwip_rule.store(true);
    // Its request, then bytes the server never asked for, in one write.
    std::string req(kGetsBusyResponse);
    req += "trailing bytes";
    client_t late{server.local_port(), req};
    std::string got = late.head;
    char c = 0;
    while (got.size() < kBusy.size() && ::recv(late.fd, &c, 1, 0) == 1) got.push_back(c);
    check(got == kBusy, "  the newest gets the busy response, whole");
    check(late.closed(), "  and its connection ends");
    check(eventually([&] { return server.stats().busy_refused == 1; }),
          "  counted in busy_refused");
    check(server.stats().peers_refused == 0, "  and not in peers_refused");
    check(lwip_resets.load() == 0, "  shut with nothing unread: no reset under lwIP's rule");
    lwip_rule.store(false);
    check(app.admissions.load() == 1, "  its request never reached the admission hook");
    served.send_binary("data");
    check(eventually([&] { return app.delivered.load() == 1; }), "  the served session works");
    (void)::send(quiet, kUpgrade.data(), kUpgrade.size(), MSG_NOSIGNAL);
    check(eventually([&] { return listed(server) == 2; }),
          "  the older connection is served once its request completes");
    ::close(quiet);
}

/**
 * @brief With `config_t::kWsBusyUpgrade`, an upgrade past `max_sockets` gets its 101 and a CLOSE
 *        of 1013, under lwIP's close rule, with (@p busy) or without a busy response set. It is
 *        counted in `busy_refused` once, reaches neither hook, is never listed, and the served
 *        session is untouched (#3414).
 */
void test_busy_upgrade(std::string_view busy) {
    std::printf("-- an upgrade past max_sockets: 101, then 1013 (busy response: %zu bytes)\n",
                busy.size());
    busy_server_t b{1, 4, busy};
    check(b.served->upgraded(), "  the first connection is served");
    lwip_resets.store(0);
    lwip_rule.store(true);
    // Its request, then a frame sent before the answer came, in one write.
    std::string req(kUpgrade);
    const std::vector<std::byte> early = client_t::frame_of(0x2, "early");
    req.append(reinterpret_cast<const char*>(early.data()), early.size());
    client_t late{b.server->local_port(), req};
    check(late.upgraded(), "  the newest completes its upgrade");
    check(late.head.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos,
          "  with the accept value of its own key");
    check(late.close_code() == 1013 && late.closed(), "  and is closed with 1013");
    lwip_rule.store(false);
    check(lwip_resets.load() == 0, "  shut with nothing unread: no reset under lwIP's rule");
    const auto st = b.server->stats();
    check(st.busy_refused == 1 && st.peers_refused == 0, "  counted once, in busy_refused");
    check(b.app.admissions.load() == 1 && b.app.auths.load() == 0, "  it reached no hook");
    check(b.server->drop_stats().dropped_tx == 0, "  nothing was shed");
    b.served->send_binary("data");
    check(eventually([&] { return b.app.delivered.load() == 1; }),
          "  the served session works, and the early frame was not delivered");
    check(listed(*b.server) == 1, "  and is the one session listed");
}

/** @brief A request handed to the raw-HTTP seam leaves the server with its socket: the
 *         application keeps it open past the auth window, and no check touches it. */
void test_handed_off_socket_is_the_applications() {
    std::printf("-- a socket handed to the raw-HTTP seam is never swept\n");
    struct http_app_t {
        std::atomic<int> fd{-1};
        static void serve(void* ctx, int fd, std::span<const std::byte>) {
            static_cast<http_app_t*>(ctx)->fd.store(fd);  // kept open: a keep-alive
        }
    } http;
    app_t app;
    tr::net::ws_server_config_t cfg = config_of(app);
    cfg.http = {.fn = &http_app_t::serve, .ctx = &http};
    ws_server_transport_t server{0, cfg};
    const int fd = raw_connect(server.local_port());
    constexpr std::string_view kGet = "GET /index.html HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    (void)::send(fd, kGet.data(), kGet.size(), MSG_NOSIGNAL);
    check(eventually([&] { return http.fd.load() >= 0; }), "  the request was handed off");
    constexpr std::uint64_t kWindow = tr::net::kWsAuthWindow;
    for (std::uint64_t now = 100'000; now < 100'000 + 4 * kWindow; now += kWindow / 2)
        (void)server.sweep(now, now - 60'000);
    check(read_state(fd) == -1, "  four windows later the application's socket is open");
    constexpr std::string_view kOk = "HTTP/1.1 204 No Content\r\n\r\n";
    (void)::send(http.fd.load(), kOk.data(), kOk.size(), MSG_NOSIGNAL);
    check(read_state(fd) == 1, "  and the application still answers on it");
    check(server.stats().auth_expired == 0 && server.frozen_closed() == 0,
          "  the server closed nothing");
    ::close(http.fd.load());
    ::close(fd);
}

/** @brief True if this end of @p fd is still open: no end of stream or error reads back. */
bool fd_alive(int fd) {
    char c = 0;
    const ssize_t n = ::recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return n > 0 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

/**
 * @brief Hand-offs to the raw-HTTP seam race a check on another thread whose window closes
 *        every pending slot: a socket the application received open is never shut by the
 *        server after it, whichever side of the hand-off the check lands on.
 */
void test_handoff_races_the_sweep() {
    std::printf("-- raw-HTTP hand-offs race a sweep that closes pending slots\n");
    struct http_app_t {
        std::mutex m;
        std::vector<int> open_at_handoff;
        std::atomic<int> handed{0};
        static void serve(void* ctx, int fd, std::span<const std::byte>) {
            auto& a = *static_cast<http_app_t*>(ctx);
            a.handed.fetch_add(1);
            if (!fd_alive(fd)) {  // closed by the window before it came
                ::close(fd);
                return;
            }
            const std::lock_guard lock(a.m);
            a.open_at_handoff.push_back(fd);
        }
    } http;
    app_t app;
    tr::net::ws_server_config_t cfg = config_of(app);
    cfg.http = {.fn = &http_app_t::serve, .ctx = &http};
    ws_server_transport_t server{0, cfg};
    std::atomic<bool> stop{false};
    std::thread sweeper([&] {
        // Every call is a window past the last: each pending slot is stamped, then closed.
        for (std::uint64_t now = tr::net::kWsAuthWindow; !stop.load();
             now += tr::net::kWsAuthWindow + 1)
            (void)server.sweep(now, now - 1);
    });
    constexpr std::string_view kGet = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    std::vector<int> clients;
    for (int i = 0; i < 200; ++i) {
        const int fd = raw_connect(server.local_port());
        (void)::send(fd, kGet.data(), kGet.size(), MSG_NOSIGNAL);
        clients.push_back(fd);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // more sweeps after the last
    stop.store(true);
    sweeper.join();
    std::size_t shut_after = 0;
    {
        const std::lock_guard lock(http.m);
        for (const int fd : http.open_at_handoff) shut_after += fd_alive(fd) ? 0U : 1U;
        std::printf("   %d handed off, %zu open at hand-off\n", http.handed.load(),
                    http.open_at_handoff.size());
        for (const int fd : http.open_at_handoff) ::close(fd);
    }
    check(shut_after == 0, "  no socket the application received open was shut after");
    for (const int fd : clients) ::close(fd);
}

void test_deadline_through_the_sweep() {
    std::printf("-- the sweep closes a pending session at its deadline, its traffic no matter\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    client_t pending{server.local_port()};
    client_t served{server.local_port()};
    served.send_binary("let-me-in");
    check(eventually([&] { return listed(server) == 1; }), "one session served");
    // The application's clock, in ms: the first check stamps the pending session.
    constexpr std::uint64_t kWindow = tr::net::kWsAuthWindow;
    std::uint64_t now = 100'000;
    // The frozen-peer deadline the application passes is its own, a minute here: the auth
    // window (config_t::kWsAuthWindow, 10 s) is judged apart from it.
    constexpr std::uint64_t kLiveness = 60'000;
    const std::uint64_t due = server.sweep(now, now - kLiveness);
    check(due == now + kWindow + 1, "the pending session is due one window after its stamp");
    // It keeps talking (a multi-message handshake that never ends): never extended.
    pending.send_binary("hello");
    check(pending.next().payload == "more", "it is answered while pending");
    now += kWindow / 2;
    (void)server.sweep(now, now - kLiveness);
    check(server.stats().auth_expired == 0, "inside its window it lives");
    now += kWindow / 2 + 1;
    (void)server.sweep(now, now - kLiveness);
    check(pending.close_code() == ws_server_transport_t::kCloseAuthTimeout, "CLOSE 4408");
    check(pending.closed(), "and the connection ended");
    check(server.stats().auth_expired == 1, "counted in auth_expired");
    check(listed(server) == 1, "the idle served session is not closed");
}

void test_sweep_from_another_thread() {
    std::printf("-- the sweep runs on an application thread while sessions are live\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    server.set_receiver(app);
    std::atomic<bool> stop{false};
    std::thread sweeper([&] {
        // The application's clock stands still: no session outlives a window, so the
        // pending ones that come and go are stamped and judged under the same lock as the
        // accepts and none is closed.
        constexpr std::uint64_t now = 1'000'000'000;
        while (!stop.load()) {
            (void)server.sweep(now, 0);
            std::this_thread::yield();
        }
    });
    for (int round = 0; round < 20; ++round) {
        client_t c{server.local_port()};
        c.send_binary("hello");
        (void)c.next();
        c.send_binary("let-me-in");
        for (int i = 0; i < 10; ++i) c.send_binary("data");
        server.enumerate_peer_stats([](const ws_server_transport_t::peer_stats_t&) {});
    }
    check(eventually([&] { return app.delivered.load() == 200; }), "every frame was delivered");
    stop.store(true);
    sweeper.join();
    check(server.stats().auth_expired == 0, "no session was expired while the clock stood still");

    // Now the clock moves, in steps this thread takes: the sweeper closes pending sessions from
    // its own thread (the CLOSE through their egress, the shutdown under the peer lock) while the
    // driving thread serves a session that sends all the while.
    client_t served{server.local_port()};
    served.send_binary("hello");
    (void)served.next();
    served.send_binary("let-me-in");
    check(eventually([&] { return listed(server) == 1; }), "one session served");
    constexpr int kIdle = 8;
    std::vector<std::unique_ptr<client_t>> idle;
    for (int i = 0; i < kIdle; ++i) idle.push_back(std::make_unique<client_t>(server.local_port()));
    // Each past its 101 before the clock moves, so each is judged by the auth window and owes
    // the 4408; one still before its 101 would be closed with no response (#3199).
    for (const auto& c : idle)
        check(c->upgraded(), "each idle one is upgraded before the clock moves");
    // The mover checks at whatever the clock reads, over and over, and says what it has checked.
    // The clock never passes the deadline by a second window: a check that finds a session
    // already closing one window later stops waiting for its CLOSE to go out, and shuts it.
    constexpr std::uint64_t kStamp = 1;
    std::atomic<std::uint64_t> clock{kStamp};
    std::atomic<std::uint64_t> swept{0};
    stop.store(false);
    std::thread mover([&] {
        while (!stop.load()) {
            const std::uint64_t now = clock.load();
            // A frozen-peer deadline of 0 closes no served session; only the auth window acts.
            (void)server.sweep(now, 0);
            swept.store(now);
            std::this_thread::yield();
        }
    });
    const int before = app.delivered.load();
    const auto step_to = [&](std::uint64_t now) {
        clock.store(now);
        for (int i = 0; i < 50; ++i) served.send_binary("data");
        return eventually([&] { return swept.load() == now; });
    };
    check(step_to(kStamp), "a check stamps the idle sessions");
    check(step_to(kStamp + tr::net::kWsAuthWindow) && server.stats().auth_expired == 0,
          "at the end of their window none has expired");
    check(step_to(kStamp + tr::net::kWsAuthWindow + 1) && server.stats().auth_expired == kIdle,
          "one past it, every idle pending session expired off the driving thread");
    for (const auto& c : idle) check(c->close_code() == 4408, "each idle one read CLOSE 4408");
    for (int i = 0; i < 50; ++i) served.send_binary("data");
    check(eventually([&] { return app.delivered.load() == before + 200; }),
          "the served session's frames were all delivered meanwhile");
    stop.store(true);
    mover.join();
    check(server.stats().auth_expired == kIdle, "each counted once");
    check(listed(server) == 1, "the served session lives");
}

/** @brief A served session on an application-driven module, with a router attached, stays
 *         open across its frames and a liveness check every 5 s of the application's clock,
 *         under the lwIP socket rule. */
void test_served_session_stays_open(bool named, bool in_band, std::uint64_t window) {
    std::printf("-- a served session stays open (named=%d, in-band auth=%d, window %llu ms)\n",
                int(named), int(in_band), static_cast<unsigned long long>(window));
    app_t app;
    if (!in_band) app.verdict = ws_admission_t::ADMIT_AUTHENTICATED;
    tr::net::wait_module_t module;
    tr::graph::graph_t graph;
    tr::net::fwd_router_t router(graph);
    tr::net::ws_server_config_t cfg = config_of(app);
    cfg.wait = &module;
    cfg.peer_named = named;
    ws_server_transport_t server{0, cfg};
    check(router.attach_link("web", server), "  the router attached");
    std::atomic<bool> stop{false};
    std::thread driver([&] {
        while (!stop.load()) (void)module.run_once(50);
    });
    lwip_refused.store(0);
    lwip_rule.store(true);
    client_t c{server.local_port()};
    check(c.upgraded(), "  upgraded");
    if (in_band) c.send_binary("let-me-in");
    check(eventually([&] { return listed(server) == 1; }), "  served");
    bool answered = true;
    for (std::uint64_t now = 100'000; now < 160'000; now += 5'000) {
        c.send_frame(0x9, "ping");
        answered = answered && c.next().op == 0xA;
        c.send_binary("data");
        (void)server.sweep(now, now - window);
    }
    check(answered, "  every PING answered");
    check(listed(server) == 1 && server.frozen_closed() == 0, "  still served, none frozen");
    check(lwip_refused.load() == 0, "  no read the lwIP rule refuses");
    lwip_rule.store(false);
    stop.store(true);
    module.wake();
    driver.join();
}

/** @brief A multi-message in-band handshake under the lwIP socket rule: a short first
 *         frame, a challenge answered with CONTINUE, the response, then ACCEPT. Every read
 *         of a frame offers lwIP no empty iovec entry. */
void test_challenge_response_on_lwip() {
    std::printf("-- a challenge/response handshake under the lwIP socket rule\n");
    struct hook_t {
        std::atomic<int> calls{0};
        static ws_auth_result_t auth(void* ctx, int, std::span<const std::byte> payload) {
            auto& h = *static_cast<hook_t*>(ctx);
            static constexpr std::string_view kChallenge = "challenge-nonce-0123456789";
            if (h.calls.fetch_add(1) == 0)
                return {.verdict = payload.size() == 7 ? ws_auth_verdict_t::CONTINUE
                                                       : ws_auth_verdict_t::REJECT,
                        .reply = std::as_bytes(std::span(kChallenge.data(), kChallenge.size()))};
            return {.verdict = ws_auth_verdict_t::ACCEPT, .subject = "user:alice"};
        }
    } hook;
    tr::net::wait_module_t module;
    tr::graph::graph_t graph;
    tr::net::fwd_router_t router(graph);
    tr::net::ws_server_config_t cfg{};
    cfg.auth = {.fn = &hook_t::auth, .ctx = &hook};
    cfg.wait = &module;
    cfg.peer_named = true;
    ws_server_transport_t server{0, cfg};
    check(router.attach_link("web", server), "  the router attached");
    std::atomic<bool> stop{false};
    std::thread driver([&] {
        while (!stop.load()) (void)module.run_once(50);
    });
    lwip_refused.store(0);
    lwip_rule.store(true);
    client_t c{server.local_port()};
    check(c.upgraded(), "  upgraded");
    c.send_binary("hello-7");
    const client_t::frame_t challenge = c.next();
    check(challenge.op == 0x2 && challenge.payload == "challenge-nonce-0123456789",
          "  the challenge comes back as one BINARY frame");
    c.send_binary("response");
    check(eventually([&] { return listed(server) == 1; }), "  served after the response");
    check(hook.calls.load() == 2, "  the hook was asked twice");
    check(lwip_refused.load() == 0 && server.stats().socket_error == 0,
          "  no read the lwIP rule refuses, no socket error");
    lwip_rule.store(false);
    stop.store(true);
    module.wake();
    driver.join();
}
/** @brief #3207: N + 2 silent connections to a server with `max_peers = N` move
 *         `peers_refused` by 2, the two closed at accept; the N held are untouched. */
void test_cap_refusal_is_counted() {
    std::printf("-- a refusal at the max_peers cap is counted in peers_refused\n");
    constexpr std::size_t kN = 3;
    app_t app;
    tr::net::ws_server_config_t cfg = config_of(app);
    cfg.max_peers = kN;
    ws_server_transport_t server{0, cfg};
    std::vector<int> fds;
    for (std::size_t i = 0; i < kN + 2; ++i) fds.push_back(raw_connect(server.local_port()));
    check(eventually([&] { return server.stats().peers_refused == 2; }),
          "  the two past the cap are counted in peers_refused");
    check(eventually([&] {
              return std::ranges::count_if(fds, [](int fd) { return read_state(fd) == 0; }) == 2;
          }),
          "  and only those two are closed");
    for (const int fd : fds) ::close(fd);
}

/** @brief A connection refused at accept while another is answered busy is counted once
 *         each, in its own counter: `peers_refused` for the first, `busy_refused` for the
 *         second (#3207). */
void test_cap_and_busy_counted_apart() {
    std::printf("-- refused at max_peers while max_sockets answers busy: one count each\n");
    static constexpr std::string_view kBusy = "HTTP/1.1 503 Service Unavailable\r\n\r\n";
    busy_server_t b{1, 2, kBusy};
    check(b.served->upgraded(), "  the first connection is served");
    const int pending = raw_connect(b.server->local_port());  // holds the second slot
    const int capped = raw_connect(b.server->local_port());   // no slot left
    check(eventually([&] { return b.server->stats().peers_refused == 1; }),
          "  the one past max_peers is counted in peers_refused");
    check(eventually([&] { return read_state(capped) == 0; }), "  and closed at accept");
    (void)::send(pending, kUpgrade.data(), kUpgrade.size(), MSG_NOSIGNAL);
    check(eventually([&] { return b.server->stats().busy_refused == 1; }),
          "  the pending one, past max_sockets, is counted in busy_refused");
    const auto st = b.server->stats();
    check(st.peers_refused == 1 && st.busy_refused == 1, "  neither is counted twice");
    ::close(pending);
    ::close(capped);
}

/** @brief Where the published hook parks the server's driving thread. Relaxed atomics on
 *         purpose: the park must order nothing between that thread and the test's. */
struct handshake_park_t {
    std::atomic<bool> armed{false};
    std::atomic<bool> reached{false};
    std::atomic<bool> released{false};
} g_handshake_park;

/**
 * @brief A shut-down that meets a handshake still in flight on the driving thread (#3742): the
 *        shut-down, on the test's thread, tears the session down while the handshake, parked
 *        right after its 101 went out, still has the session to finish. Nothing orders the
 *        two but the session's own state, so a field the teardown writes there and the
 *        handshake reads after the park is a data race TSan reports. Once released, the
 *        handshake ends on the shut link, the peer reads the end of the stream, and a
 *        liveness check afterwards tells and counts nothing. A session @p served at its 101
 *        (no auth hook, peer-named) has its departure announced by the shut-down, and no
 *        arrival follows it.
 */
void test_shut_down_meets_a_handshake_in_flight(bool served) {
    std::printf("-- a shut-down meets a handshake in flight, %s (#3742)\n",
                served ? "served at its 101" : "pending past its 101");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        struct hook_guard_t {
            ~hook_guard_t() { tr::net::detail::ws_peer_published_hook_t::hook = nullptr; }
        } const guard;
        g_handshake_park.reached.store(false, std::memory_order_relaxed);
        g_handshake_park.released.store(false, std::memory_order_relaxed);
        tr::net::detail::ws_peer_published_hook_t::hook = [] {
            if (!g_handshake_park.armed.exchange(false, std::memory_order_relaxed)) return;
            g_handshake_park.reached.store(true, std::memory_order_relaxed);
            for (int i = 0; i < 2500 && !g_handshake_park.released.load(std::memory_order_relaxed);
                 ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        };
        /** @brief The announcements, in order: each takes the next tick. */
        struct seen_t {
            std::atomic<int> tick{0};
            std::atomic<int> up_at{0};
            std::atomic<int> down_at{0};
        } seen;
        app_t app;  // with an auth hook unless served, so the session stays pending past its 101
        tr::net::ws_server_config_t cfg = config_of(app, !served);
        cfg.peer_named = served;
        bool named = false;  // a build without the bus module announces no peer
        {
            ws_server_transport_t server{0, cfg};
            if (tr::net::bus_link_t* const bus = server.bus()) {
                named = true;
                bus->set_peer_up_notifier(
                    [](void* c, tr::net::peer_handle_t, std::string_view) {
                        auto& w = *static_cast<seen_t*>(c);
                        w.up_at.store(w.tick.fetch_add(1) + 1);
                    },
                    &seen);
                bus->set_peer_down_notifier(
                    [](void* c, tr::net::peer_handle_t, std::string_view, std::uint32_t) {
                        auto& w = *static_cast<seen_t*>(c);
                        w.down_at.store(w.tick.fetch_add(1) + 1);
                    },
                    &seen);
            }
            g_handshake_park.armed.store(true, std::memory_order_relaxed);
            client_t c{server.local_port()};
            check(c.upgraded(), "  the 101 went out");
            check(
                eventually([] { return g_handshake_park.reached.load(std::memory_order_relaxed); }),
                "  and the handshake is parked after it");
            server.shut_down();
            g_handshake_park.released.store(true, std::memory_order_relaxed);
            check(c.closed(), "  the shut-down ended the peer's stream");
            check(listed(server) == 0, "  nothing is listed");
            constexpr std::uint64_t kNow = 100'000;
            const std::uint64_t late =
                kNow + std::max(tr::net::kWsAuthWindow, tr::net::kWsRequestWindow) + 1;
            (void)server.sweep(kNow, 0);
            (void)server.sweep(late, 0);
            const auto st = server.stats();
            check(st.auth_expired == 0 && st.request_expired == 0,
                  "  a liveness check on the shut link tells and counts nothing");
        }  // the destructor joins the driving thread: the handshake has ended
        check(seen.up_at.load() == 0 && seen.down_at.load() == (named ? 1 : 0),
              served ? "  its departure is announced, and no arrival after it"
                     : "  a pending session announces nothing");
    }
}
}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("== #2152: WebSocket admission and in-band authentication ==\n");
    test_admission_refuses();
    test_refuse_after_upgrade();
    test_refusal_reason();
    test_pending_gets_nothing_until_accepted();
    test_reject_closes();
    test_no_auth_after_reject();
    test_illegal_subject_is_a_reject();
    test_lasting_name();
    test_admit_authenticated_skips_the_frame();
    test_admission_binds_a_subject();
    test_accept_replaces_the_admission_subject();
    test_admission_subject_from_the_request();
    test_illegal_admission_subject_refuses();
    test_admission_subject_is_judged();
    test_pending_cap();
    test_deadline_through_the_sweep();
    test_sweep_from_another_thread();
    for (const bool named : {false, true})
        for (const bool in_band : {true, false})
            for (const std::uint64_t window : {5'000U, 15'000U})
                test_served_session_stays_open(named, in_band, window);
    test_challenge_response_on_lwip();
    test_request_phase_window(true);
    test_request_phase_window(false);
    test_busy_past_max_sockets();
    test_busy_with_no_response();
    test_busy_larger_than_the_socket();
    if constexpr (tr::net::kWsBusyUpgrade) {
        test_busy_upgrade({});
        test_busy_upgrade("HTTP/1.1 503 Service Unavailable\r\n\r\n");
    }
    test_max_sockets_at_max_peers();
    test_cap_refusal_is_counted();
    test_cap_and_busy_counted_apart();
    test_handed_off_socket_is_the_applications();
    test_handoff_races_the_sweep();
    test_shut_down_meets_a_handshake_in_flight(false);
    test_shut_down_meets_a_handshake_in_flight(true);
    return tr::testing::summary("ws_session_auth_test");
}
