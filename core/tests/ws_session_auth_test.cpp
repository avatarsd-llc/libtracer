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
 */

#include <arpa/inet.h>
#include <netinet/in.h>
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

#include "libtracer/config.hpp"
#include "libtracer/fwd_router.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/transport_ws.hpp"
#include "libtracer/wait.hpp"
#include "test_support.hpp"

namespace {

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
}  // namespace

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
        (void)::send(fd, f.data(), f.size(), MSG_NOSIGNAL);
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

/** @brief The application: an admission verdict, a credential "let-me-in", and a record of
 *         what reached the graph. */
struct app_t {
    ws_admission_t verdict = ws_admission_t::ADMIT;
    std::atomic<int> admissions{0};
    std::atomic<int> auths{0};
    std::atomic<int> delivered{0};
    std::string subject = "user:alice";
    std::string request;

    static ws_admission_t admit(void* ctx, int, std::span<const std::byte> req) {
        auto& a = *static_cast<app_t*>(ctx);
        a.request.assign(reinterpret_cast<const char*>(req.data()), req.size());
        a.admissions.fetch_add(1);
        return a.verdict;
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
            return {.verdict = ws_auth_verdict_t::ACCEPT, .subject = a.subject};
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

void test_pending_cap() {
    std::printf("-- a pending session's frame over kWsPendingMaxMessage closes it\n");
    app_t app;
    ws_server_transport_t server{0, config_of(app)};
    client_t c{server.local_port()};
    c.send_binary(std::string(tr::net::kWsPendingMaxMessage + 1, 'x'));
    check(c.close_code() == 0 && c.closed(), "closed, the frame unread");
    check(app.auths.load() == 0, "the hook never saw it");
    check(server.stats().rx_dropped_oversize == 1, "counted in rx_dropped_oversize");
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

/**
 * @brief A connection is pending from accept: one that sends nothing, one that sends its
 *        request a byte at a time, and one that stops partway through it are each closed at
 *        the auth window from the first check that saw them, with no response, counted in
 *        `auth_expired`, with an auth hook (@p hook) or without one.
 */
void test_request_phase_window(bool hook) {
    std::printf("-- the auth window covers the opening request (auth hook: %d)\n", int(hook));
    app_t app;
    ws_server_transport_t server{0, config_of(app, hook)};
    constexpr std::uint64_t kWindow = tr::net::kWsAuthWindow;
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
    check(server.stats().auth_expired == 0, "  none expired inside the window");
    (void)server.sweep(now, now - kLiveness);
    check(eventually([&] {
              return read_state(silent) == 0 && read_state(trickle) == 0 &&
                     read_state(partial) == 0;
          }),
          "  past the window all three end, with no byte sent back");
    check(server.stats().auth_expired == 3, "  each counted in auth_expired");
    check(server.frozen_closed() == 3, "  and in the check's own closes");
    check(app.admissions.load() == 0, "  no request reached the admission hook");
    for (const int fd : {silent, trickle, partial}) ::close(fd);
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

    // Now the clock moves: the sweeper closes pending sessions from its own thread (the
    // CLOSE through their egress, the shutdown under the peer lock) while the driving thread
    // serves a session that sends all the while.
    client_t served{server.local_port()};
    served.send_binary("hello");
    (void)served.next();
    served.send_binary("let-me-in");
    check(eventually([&] { return listed(server) == 1; }), "one session served");
    constexpr int kIdle = 8;
    std::vector<std::unique_ptr<client_t>> idle;
    for (int i = 0; i < kIdle; ++i) idle.push_back(std::make_unique<client_t>(server.local_port()));
    stop.store(false);
    std::thread mover([&] {
        // A frozen-peer deadline of 0 closes no served session; only the auth window acts.
        for (std::uint64_t now = 1; !stop.load(); now += tr::net::kWsAuthWindow / 4) {
            (void)server.sweep(now, 0);
            std::this_thread::yield();
        }
    });
    const int before = app.delivered.load();
    for (int i = 0; i < 200; ++i) served.send_binary("data");
    check(eventually([&] { return server.stats().auth_expired == kIdle; }),
          "every idle pending session expired off the driving thread");
    check(eventually([&] { return app.delivered.load() == before + 200; }),
          "the served session's frames were all delivered meanwhile");
    stop.store(true);
    mover.join();
    for (const auto& c : idle) check(c->close_code() == 4408, "each idle one read CLOSE 4408");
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
}  // namespace

int main() {
    std::printf("== #2152: WebSocket admission and in-band authentication ==\n");
    test_admission_refuses();
    test_refuse_after_upgrade();
    test_refusal_reason();
    test_pending_gets_nothing_until_accepted();
    test_reject_closes();
    test_illegal_subject_is_a_reject();
    test_admit_authenticated_skips_the_frame();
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
    test_handed_off_socket_is_the_applications();
    test_handoff_races_the_sweep();
    return tr::testing::summary("ws_session_auth_test");
}
