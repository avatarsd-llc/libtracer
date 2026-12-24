/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #3194: the HTTP responder on the WebSocket server's raw-HTTP seam. Its parsing limits
 *        (431 for a head past the buffer, 413 for any request that declares a body, closed
 *        with the body unread and never parsed as a request), a keep-alive sequence of pages,
 *        conditional and redirect answers, pulled and chunked bodies and pipelined requests,
 *        malformed requests, the connection pool's 503 and idle reuse; the TX window (header
 *        lines and pulled pieces written into the connection's buffer), header() presence, the
 *        socket a connection names, a close from its own callback, and sweep(now).
 */

#include "libtracer/http/http_responder.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/platform/wait.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "lwip_send_rule.hpp"
#include "test_support.hpp"

namespace {

using tr::net::http_conn_t;
using tr::net::http_request_t;
using tr::testing::check;

/** @brief Each connection's buffer: a request head, and its response's head behind it. */
constexpr std::size_t kBuf = 1024;
/** @brief The header lines every request leaves room for. */
constexpr std::size_t kRoom = 128;
/** @brief The longest request head a connection takes. */
constexpr std::size_t kHeadMax = kBuf - http_conn_t::kResponseRoom - kRoom;

std::span<const std::byte> bytes_of(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

/** @brief A gzip member of the text "hello\n", as a pre-compressed page is stored. */
constexpr unsigned char kGz[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
                                 0x03, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0xe7, 0x02, 0x00,
                                 0x20, 0x30, 0x3a, 0x36, 0x06, 0x00, 0x00, 0x00};

/** @brief The page's entity tag. */
constexpr std::string_view kEtag = "\"hello-1\"";

/** @brief Write @p lines into the connection's head window; their length, or SIZE_MAX (which
 *         every respond refuses) when they do not fit. */
std::size_t put(http_conn_t& c, std::string_view lines) {
    const std::span<char> w = c.head_window();
    if (lines.size() > w.size()) return SIZE_MAX;
    std::memcpy(w.data(), lines.data(), lines.size());
    return lines.size();
}

/** @brief Byte @p at of a large pulled body: a pattern a reader can check anywhere. */
char pattern(std::size_t at) { return static_cast<char>('a' + at % 26); }

/** @brief The application: routes on the target, and counts what reached it. */
/** @brief The board's response (#3235, #3239): 103 B of header lines and a 161 KB pulled
 *         body. */
constexpr std::size_t kBoardBody = 161 * 1024;
constexpr std::string_view kBoardLines =
    "Content-Type: text/html\r\nContent-Encoding: gzip\r\nContent-Length: 164864\r\n"
    "ETag: \"a\"\r\nCache-Control: ma\r\n";
static_assert(kBoardLines.size() == 103);

struct app_t {
    std::mutex m;
    std::size_t heads = 0;         /**< Head callbacks. */
    std::size_t closed = 0;        /**< Closed callbacks. */
    std::size_t pulled = 0;        /**< Pieces pulled, over every connection. */
    std::string last_head;         /**< The last request head it saw. */
    std::size_t window = 0;        /**< The last head window offered, in bytes. */
    bool refused_overlong = false; /**< A respond past the window was refused. */
    bool refused_second = false;   /**< A second respond to one request was refused. */
    /** @brief The socket of every connection at its head callback, and at its close. */
    std::vector<int> head_fds, closed_fds;
    std::vector<tr::net::http_close_t> reasons; /**< Each closed callback's reason, in order. */
    /** @brief `X-Empty` (sent with no value) and `X-Absent` (not sent), as `header` told them. */
    std::optional<std::string_view> empty_header, absent_header;
    bool closed_inside_call = false; /**< A closed callback ran inside a head or more call. */
    bool in_call = false;            /**< A head or more callback is running. */
    /** @brief Per connection: its route, its pulled pieces and bytes so far. */
    struct conn_state_t {
        std::string route;
        int pulls = 0;
        std::size_t sent = 0;
    };
    std::map<const http_conn_t*, conn_state_t> conns;

    static void head(void* ctx, http_conn_t& c, const http_request_t& req) {
        auto& a = *static_cast<app_t*>(ctx);
        const std::lock_guard lock(a.m);
        a.in_call = true;
        ++a.heads;
        a.last_head = std::string(req.head);
        a.conns[&c] = {std::string(req.target), 0, 0};
        a.head_fds.push_back(c.fd());
        a.window = c.head_window().size();
        const std::string_view t = req.target;
        if (t == "/page" && req.header("if-none-match") == kEtag) {
            c.respond(304, put(c, "ETag: \"hello-1\"\r\n"));
        } else if (t == "/page") {
            c.respond(200,
                      put(c,
                          "Content-Type: text/plain\r\nContent-Encoding: gzip\r\n"
                          "ETag: \"hello-1\"\r\n"),
                      std::as_bytes(std::span(kGz)));
        } else if (t == "/etag-body") {
            c.respond(304, put(c, "ETag: \"hello-1\"\r\n"), std::as_bytes(std::span(kGz)));
        } else if (t == "/old") {
            c.respond(302, put(c, "Location: /page\r\n"));
        } else if (t == "/chunks" || t.starts_with("/bigchunks") || t == "/stop-chunks") {
            c.respond_pulled(200, 0, http_conn_t::kChunked);
        } else if (t == "/pulled" || t == "/cut" || t == "/overfill" || t == "/sweep-in-more") {
            c.respond_pulled(200, 0, 10);
        } else if (t == "/board" || t == "/board-whole") {
            // The board's send buffer: lwIP's default TCP_SND_BUF, or the least the host takes.
            const int snd = 5760;
            ::setsockopt(c.fd(), SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
            // Pulled, or whole from read-only memory as the board's flash page is.
            static const std::array<std::byte, kBoardBody> whole{};
            if (t == "/board")
                c.respond_pulled(200, put(c, kBoardLines), kBoardBody);
            else
                c.respond(200, put(c, kBoardLines), whole);
        } else if (t.starts_with("/big")) {
            c.respond_pulled(200, 0, std::stoul(std::string(t.substr(5))));
        } else if (t == "/close") {
            c.respond(200, put(c, "Connection: close\r\n"), bytes_of("bye"));
        } else if (t == "/close-list") {
            c.respond(200, put(c, "Connection: keep-alive, Close\r\n"), bytes_of("bye"));
        } else if (t == "/headers") {
            a.empty_header = req.header("x-empty");
            a.absent_header = req.header("x-absent");
            c.respond(204, 0);
        } else if (t == "/window") {
            a.refused_overlong = !c.respond(200, c.head_window().size() + 1);
            const std::size_t n = put(c, "X-Fill: " + std::string(a.window - 10, 'w') + "\r\n");
            c.respond(200, n);
            a.refused_second = !c.respond(200, 0) && c.head_window().empty();
        } else if (t == "/drop") {
            c.close();  // never answered, closed once this returns
        } else if (t == "/answer-then-drop") {
            c.respond(200, 0, bytes_of("never sent"));
            c.close();
        } else if (t != "/hold") {  // /hold is never answered: its connection stays busy
            c.respond(404, 0, bytes_of("no such page"));
        }
        a.in_call = false;
    }
    static std::size_t more(void* ctx, http_conn_t& c, std::span<std::byte> w) {
        auto& a = *static_cast<app_t*>(ctx);
        const std::lock_guard lock(a.m);
        conn_state_t& s = a.conns[&c];
        const int n = s.pulls++;
        ++a.pulled;
        const auto give = [&](std::string_view piece) {
            std::memcpy(w.data(), piece.data(), std::min(piece.size(), w.size()));
            return piece.size();
        };
        if (s.route == "/board") {
            const std::size_t k = std::min(w.size(), kBoardBody - s.sent);
            std::memset(w.data(), 'x', k);
            s.sent += k;
            return k;
        }
        if (s.route.starts_with("/big")) {
            // Every window filled, to the length asked (a chunked one stops at 16 KiB).
            const std::size_t want =
                s.route.starts_with("/bigchunks") ? 16384 : std::stoul(s.route.substr(5));
            const std::size_t k = std::min(w.size(), want - s.sent);
            for (std::size_t i = 0; i < k; ++i) w[i] = static_cast<std::byte>(pattern(s.sent + i));
            s.sent += k;
            return k;
        }
        if (s.route == "/sweep-in-more" && n == 0) {
            a.in_call = true;
            // The liveness check, run from inside this callback: the first stamps the write,
            // the second finds it stuck past its deadline and closes it once this returns.
            (void)c.sweep(100, 0, 0);
            (void)c.sweep(1000, 900, 900);
            a.in_call = false;
            return give("never sent");
        }
        if (s.route == "/stop-chunks" && n == 1) {
            a.in_call = true;
            c.close();  // stops the body here: no last chunk goes out
            a.in_call = false;
            return give("never sent");
        }
        if (s.route == "/chunks" || s.route == "/stop-chunks")
            return give(n == 0 ? "alpha" : n == 1 ? "beta" : "");
        if (s.route == "/cut") return give(n == 0 ? "01234" : "");
        // More than the window holds counts as the window, and a Content-Length body takes
        // only what it still owes.
        if (s.route == "/overfill") return n == 0 ? give("0123456789") + w.size() : 0;
        return give(n == 0 ? "01234" : n == 1 ? "56789" : "");
    }
    static void on_closed(void* ctx, http_conn_t& c, tr::net::http_close_t why) {
        auto& a = *static_cast<app_t*>(ctx);
        const std::lock_guard lock(a.m);
        ++a.closed;
        a.reasons.push_back(why);
        a.closed_fds.push_back(c.fd());
        a.closed_inside_call = a.closed_inside_call || a.in_call;
        a.conns.erase(&c);
    }
    std::size_t heads_seen() {
        const std::lock_guard lock(m);
        return heads;
    }
    std::size_t closed_seen() {
        const std::lock_guard lock(m);
        return closed;
    }
    std::vector<tr::net::http_close_t> reasons_seen() {
        const std::lock_guard lock(m);
        return reasons;
    }
    std::size_t pulls_seen() {
        const std::lock_guard lock(m);
        return pulled;
    }
};

/** @brief The node: a wait module its own thread drives, the WebSocket server on it, and an
 *         HTTP server of @p Conns connections on its raw-HTTP seam. The driver also runs each
 *         liveness check the test posts, between two passes, as an application loop does. */
template <std::size_t Conns, std::size_t Bytes = kBuf, std::size_t Room = kRoom>
struct node_t {
    app_t app;
    tr::net::http_handler_t handler{
        .head = &app_t::head, .more = &app_t::more, .closed = &app_t::on_closed, .ctx = &app};
    tr::net::wait_module_t wait;
    tr::net::http_server_t<Bytes, Conns, Room> http{wait, handler};
    tr::net::ws_server_transport_t ws{
        0, tr::net::ws_server_config_t{.wait = &wait, .http = http.seam()}};
    std::mutex sweep_m;
    std::condition_variable sweep_cv;
    std::optional<std::array<std::uint64_t, 3>> sweep_ask; /**< now, idle and stall deadlines */
    std::optional<std::uint64_t> sweep_next;               /**< what the check answered */
    std::thread driver{[this] {
        while (wait.run_once(tr::net::wait_module_t::kWaitForever)) {
            const std::lock_guard lock(sweep_m);
            if (!sweep_ask) continue;
            sweep_next = http.sweep((*sweep_ask)[0], (*sweep_ask)[1], (*sweep_ask)[2]);
            sweep_ask.reset();
            sweep_cv.notify_all();
        }
    }};
    ~node_t() {
        wait.stop();
        driver.join();
    }
    std::uint16_t port() const { return ws.local_port(); }
    /** @brief The application's clock reads @p now : the check, on the driving thread. */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t idle_deadline,
                        std::uint64_t stall_deadline) {
        std::unique_lock lock(sweep_m);
        sweep_ask = {now, idle_deadline, stall_deadline};
        sweep_next.reset();
        wait.wake();
        sweep_cv.wait(lock, [&] { return sweep_next.has_value(); });
        return *sweep_next;
    }
};

/** @brief The value of header @p name in a response head, as the responder's own lookup reads it.
 */
std::optional<std::string_view> hv(std::string_view head, std::string_view name) {
    return http_request_t{.head = head}.header(name);
}

/** @brief A blocking client connection, with a read timeout so a hang fails the check. */
struct client_t {
    int fd = -1;
    std::string in;  // bytes read past the last response

    explicit client_t(std::uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        timeval tv{.tv_sec = 10, .tv_usec = 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            fd = -1;
        }
    }
    ~client_t() {
        if (fd >= 0) ::close(fd);
    }
    client_t(const client_t&) = delete;
    client_t& operator=(const client_t&) = delete;

    bool send(std::string_view s) const {
        while (!s.empty()) {
            const ssize_t n = ::send(fd, s.data(), s.size(), MSG_NOSIGNAL);
            if (n <= 0) return false;
            s.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }
    /** @brief Read until @p in holds at least @p n bytes; false on close or timeout. */
    bool fill(std::size_t n) {
        char buf[4096];
        while (in.size() < n) {
            const ssize_t got = ::recv(fd, buf, sizeof(buf), 0);
            if (got <= 0) return false;
            in.append(buf, static_cast<std::size_t>(got));
        }
        return true;
    }
    /** @brief True once the server closed the connection and sent nothing more, within
     *         @p ms : an orderly close, or a reset where the server closed with bytes of the
     *         request left unread. */
    bool closed_by_peer(int ms = 10000) {
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        char c;
        return in.empty() && ::poll(&p, 1, ms) == 1 && ::recv(fd, &c, 1, MSG_DONTWAIT) <= 0;
    }

    struct resp_t {
        int status = 0;
        std::string head;
        std::string body;
    };
    /** @brief Read one response: its head, then (unless @p body is false, as for a HEAD) its
     *         body by Content-Length or chunks. */
    resp_t read(bool body = true) {
        resp_t r;
        std::size_t end;
        while ((end = in.find("\r\n\r\n")) == std::string::npos) {
            if (!fill(in.size() + 1)) return r;
        }
        r.head = in.substr(0, end + 4);
        in.erase(0, end + 4);
        r.status = r.head.size() > 12 ? std::atoi(r.head.c_str() + 9) : 0;
        if (r.status < 200 || !body) return r;
        if (!hv(r.head, "transfer-encoding")) {
            const std::size_t len = static_cast<std::size_t>(
                std::atoll(std::string(hv(r.head, "content-length").value_or("")).c_str()));
            if (!fill(len)) return {};
            r.body = in.substr(0, len);
            in.erase(0, len);
            return r;
        }
        for (;;) {
            std::size_t eol;
            while ((eol = in.find("\r\n")) == std::string::npos) {
                if (!fill(in.size() + 1)) return {};
            }
            const std::size_t size = std::stoul(in.substr(0, eol), nullptr, 16);
            in.erase(0, eol + 2);
            if (!fill(size + 2)) return {};
            r.body += in.substr(0, size);
            in.erase(0, size + 2);  // the data's CRLF, or the empty trailer's
            if (size == 0) return r;
        }
    }
};

std::string get(std::string_view target, std::string_view extra = "") {
    return "GET " + std::string(target) + " HTTP/1.1\r\nHost: node\r\n" + std::string(extra) +
           "\r\n";
}

void test_keep_alive_sequence() {
    std::printf("-- keep-alive: several requests and answers on one connection\n");
    node_t<4> node;
    client_t cl(node.port());
    check(cl.send(get("/page")), "the first request goes through the WebSocket server's seam");
    client_t::resp_t r = cl.read();
    check(r.status == 200 &&
              r.body == std::string_view(reinterpret_cast<const char*>(kGz), sizeof(kGz)),
          "a pre-compressed page comes back byte for byte");
    check(hv(r.head, "content-encoding") == "gzip" && hv(r.head, "etag") == kEtag,
          "with the application's Content-Encoding and ETag");
    check(hv(r.head, "content-length") == std::to_string(sizeof(kGz)), "and its Content-Length");
    r = (cl.send(get("/page", "If-None-Match: \"hello-1\"\r\n")), cl.read());
    check(r.status == 304 && r.body.empty() && !hv(r.head, "content-length") &&
              hv(r.head, "etag") == kEtag,
          "If-None-Match on the current tag: 304, its ETag, no framing header and no body");
    r = (cl.send(get("/old")), cl.read());
    check(r.status == 302 && hv(r.head, "location") == "/page" && r.body.empty(),
          "a moved page: 302 with the application's Location");
    r = (cl.send(get("/etag-body", "If-None-Match: \"hello-1\"\r\n")), cl.read());
    check(r.status == 304 && r.body.empty() && cl.in.empty(),
          "a 304 the application gave a body is sent without it");
    r = (cl.send("POST /pulled HTTP/1.1\r\nHost: node\r\nContent-Length: 0\r\n\r\n"), cl.read());
    check(r.status == 200 && r.body == "0123456789" && hv(r.head, "content-length") == "10",
          "a POST with one Content-Length: 0 reaches the application; a pulled body comes in its "
          "pieces");
    r = (cl.send(get("/chunks")), cl.read());
    check(r.status == 200 && r.body == "alphabeta" && hv(r.head, "transfer-encoding") == "chunked",
          "a chunked response");
    // Two requests in one write: the second waits on the socket, unread, for the first's
    // response to go out.
    check(cl.send(get("/pulled") + get("/nothing")), "two pipelined requests");
    r = cl.read();
    const client_t::resp_t r2 = cl.read();
    check(r.status == 200 && r.body == "0123456789" && r2.status == 404, "are answered in order");
    r = (cl.send(get("/close")), cl.read());
    check(r.status == 200 && r.body == "bye", "a response with Connection: close");
    check(cl.closed_by_peer(), "closes the connection once it is out");
    check(node.app.heads_seen() == 9, "every request reached the head callback");
}

/** @brief A client that asks to keep the connection gets it kept (#3235): after the answer the
 *         connection stays open, unclosed and with no `Connection: close`, and the next request
 *         on the same socket is answered. */
void test_keep_alive_header() {
    std::printf("-- Connection: keep-alive: the connection stays open for the next request\n");
    node_t<4> node;
    client_t cl(node.port());
    client_t::resp_t r = (cl.send(get("/pulled", "Connection: keep-alive\r\n")), cl.read());
    check(r.status == 200 && r.body == "0123456789" && !hv(r.head, "connection"),
          "answered, with no Connection: close");
    check(!cl.closed_by_peer(200), "the connection stays open after the answer");
    r = (cl.send(get("/pulled", "Connection: keep-alive\r\n")), cl.read());
    check(r.status == 200 && r.body == "0123456789", "the next request on it is answered");
    check(!cl.closed_by_peer(200), "and it stays open again");
}

/** @brief A refused body is answered whole and the connection ends in an orderly close, never
 *         a reset, although the body was never read (#3235). */
void test_refusal_closes_without_reset() {
    std::printf("-- a refused body: the whole 413, then an orderly close, no reset\n");
    node_t<4> node;
    client_t cl(node.port());
    check(cl.send("POST /page HTTP/1.1\r\nHost: node\r\nContent-Length: 5\r\n\r\nhello"),
          "a POST with a five-byte body");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the close happens meanwhile
    const client_t::resp_t r = cl.read();
    check(r.status == 413 && hv(r.head, "connection") == "close", "the whole 413 arrives");
    char c = 0;
    errno = 0;
    const ssize_t n = ::recv(cl.fd, &c, 1, 0);
    check(n == 0 && errno != ECONNRESET, "then an orderly end of stream, not a reset");
}

/** @brief A kept-alive connection taken for a newcomer is closed in order: its client reads an
 *         end of stream, not a reset (#3235). */
void test_eviction_closes_without_reset() {
    std::printf("-- an idle connection taken for a newcomer: an orderly end, no reset\n");
    node_t<1> node;
    client_t a(node.port());
    check(a.send(get("/pulled")) && a.read().status == 200, "one kept-alive connection, idle");
    client_t b(node.port());
    check(b.send(get("/pulled")) && b.read().status == 200, "a newcomer takes its record");
    pollfd p{.fd = a.fd, .events = POLLIN, .revents = 0};
    char c = 0;
    errno = 0;
    check(::poll(&p, 1, 2000) == 1 && ::recv(a.fd, &c, 1, 0) == 0 && errno != ECONNRESET,
          "the idle one reads an end of stream, not a reset");
}

/** @brief A lone kept-alive connection stays open beside WebSocket sessions upgraded through
 *         the same seam, one of them after the HTTP connection is open, for a HEAD and for a GET
 *         (#3235). */
void test_keep_alive_beside_websockets() {
    std::printf("-- keep-alive beside WebSocket sessions on the same listener\n");
    static constexpr std::string_view kUpgrade =
        "GET / HTTP/1.1\r\nHost: node\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    const auto upgraded = [](client_t& ws) {
        return ws.send(kUpgrade) && ws.read(false).status == 101;
    };
    for (const std::string_view method : {"HEAD", "GET"}) {
        node_t<2> node;
        client_t ws1(node.port());
        check(upgraded(ws1), "  a WebSocket session upgraded before");
        client_t cl(node.port());
        const std::string req =
            std::string(method) + " /page HTTP/1.1\r\nHost: node\r\nConnection: keep-alive\r\n\r\n";
        client_t::resp_t r = (cl.send(req), cl.read(method == "GET"));
        check(r.status == 200 && !hv(r.head, "connection"), "  the lone connection is answered");
        client_t ws2(node.port());
        check(upgraded(ws2), "  a WebSocket session upgraded while it is open");
        // Both liveness checks run, as a node's loop runs them.
        // A node's loop: now in ms, both deadlines the absolute cutoff now - 10 s, checks at
        // irregular steps of 2 ms to 2 s, 9.2 s in all; then a stall window of 10 ms beside it.
        std::uint64_t now = 20'000;
        for (const std::uint64_t step : {0, 2, 5, 250, 2000, 13, 1000, 400, 2000, 7, 1500, 2000}) {
            now += step;
            node.sweep(now, now - 10'000, now - 10'000);
            (void)node.ws.sweep(now, now - 10'000);
        }
        for (std::uint64_t at = now; at <= now + 200; at += 2) node.sweep(at, at - 10'000, at - 10);
        check(!cl.closed_by_peer(100) && node.app.reasons_seen().empty(),
              "  it stays open: nothing closed, by stall or otherwise");
        r = (cl.send(req), cl.read(method == "GET"));
        check(r.status == 200, "  and the next request on it is answered");
    }
}

/** @brief fd() names the connection's socket for its whole open life, between a response and
 *         the next request too, and in its closed callback; -1 once it has closed (#3235). */
void test_fd_held_for_open_life() {
    std::printf("-- fd(): the socket for the whole open life, -1 only after\n");
    for (const std::string_view target : {"/pulled", "/big/400000"}) {
        node_t<2> node;
        client_t cl(node.port());
        check(cl.send(get(target)) && cl.read().status == 200, "  a kept-alive response");
        const int fd = node.app.head_fds.back();
        const auto held = [&] {
            for (const auto& c : node.http.conns())
                if (c.fd() == fd) return true;
            return false;
        };
        bool always = true;
        for (int i = 0; i < 50; ++i, std::this_thread::sleep_for(std::chrono::milliseconds(2)))
            always = always && held();
        check(always, "  held between the response and the next request");
        check(cl.send(get("/pulled")) && cl.read().status == 200 && held(),
              "  and after the next response");
        ::shutdown(cl.fd, SHUT_WR);
        while (node.app.closed_seen() == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        check(node.app.closed_fds.back() == fd, "  its closed callback still reads it");
        // The driver lets the fd go just after the callback returns, so give it that moment.
        for (int i = 0; i < 1000 && held(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        check(!held() && node.app.reasons_seen().back() == tr::net::http_close_t::PEER,
              "  then -1, the close heard as PEER");
    }
}

/** @brief Each close is heard with its reason (#3235). */
void test_close_reasons() {
    std::printf("-- the closed callback's reason\n");
    using tr::net::http_close_t;
    node_t<1> node;
    const auto last = [&] { return node.app.reasons_seen().back(); };
    const auto wait_closed = [&](std::size_t n) {
        while (node.app.closed_seen() < n)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
    };
    {
        client_t cl(node.port());
        check(cl.send(get("/drop")), "a request the application drops");
        wait_closed(1);
        check(last() == http_close_t::APP, "  APP");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/close")) && cl.read().status == 200,
              "a response with Connection: close");
        ::shutdown(cl.fd, SHUT_WR);
        wait_closed(2);
        check(last() == http_close_t::RESPONSE_CLOSE, "  RESPONSE_CLOSE, at the client's end");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/pulled")) && cl.read().status == 200, "an idle kept-alive connection");
        client_t next(node.port());
        check(next.send(get("/pulled")) && next.read().status == 200, "taken for a newcomer");
        wait_closed(3);
        check(last() == http_close_t::EVICTED, "  EVICTED");
    }
}

/** @brief The board's own shape (#3235): a 1024-byte, 4-connection server leaving 112 bytes of
 *         header room, a handler set positionally with no closed callback, 103 bytes of the
 *         application's header lines (its own Content-Length among them), and a client's HEAD and
 *         GET with Connection: keep-alive, each one write. The connection stays open for the
 *         next request either way. */
void test_board_shape_keeps_alive() {
    std::printf("-- the board's shape: <1024, 4, 112>, 103 B of lines, HEAD and GET kept alive\n");
    struct board_t {
        std::atomic<std::size_t> sent{0};
        static void on_head(void* ctx, http_conn_t& c, const http_request_t&) {
            auto& b = *static_cast<board_t*>(ctx);
            b.sent = 0;
            c.respond_pulled(200, put(c, kBoardLines), kBoardBody);
        }
        static std::size_t on_more(void* ctx, http_conn_t&, std::span<std::byte> w) {
            auto& b = *static_cast<board_t*>(ctx);
            const std::size_t k = std::min(w.size(), kBoardBody - b.sent);
            std::memset(w.data(), 'x', k);
            b.sent += k;
            return k;
        }
    } board;
    tr::net::wait_module_t wait;
    tr::net::http_server_t<1024, 4, 112> http{
        wait, tr::net::http_handler_t{&board_t::on_head, &board_t::on_more, nullptr, &board}};
    tr::net::ws_server_transport_t ws{
        0, tr::net::ws_server_config_t{.wait = &wait, .http = http.seam()}};
    std::thread driver{[&] {
        while (wait.run_once(tr::net::wait_module_t::kWaitForever)) {
        }
    }};
    for (const bool head : {true, false}) {
        client_t cl(ws.local_port());
        const std::string req = std::string(head ? "HEAD" : "GET") +
                                " / HTTP/1.1\r\nHost: 10.1.2.3\r\nConnection: keep-alive\r\n\r\n";
        for (int round = 0; round < 3; ++round) {
            const client_t::resp_t r = (cl.send(req), cl.read(!head));
            check(r.status == 200 && !hv(r.head, "connection") &&
                      (head || r.body.size() == kBoardBody),
                  head ? "  HEAD answered, no Connection: close" : "  GET answered whole");
            check(!cl.closed_by_peer(100), "  and the connection stays open");
        }
    }
    wait.stop();
    driver.join();
}

/** @brief A response the client stopped reading is in flight: never taken for a newcomer, and
 *         closed as STALL at the stall deadline, not the idle one (#3239). */
void test_stalled_response_is_busy() {
    std::printf("-- a response its client stopped reading: busy, never evicted, closed as STALL\n");
    node_t<2> node;
    client_t slow(node.port());
    const int small = 4096;
    ::setsockopt(slow.fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    check(slow.send(get("/big/67108864")), "a large body the client stops reading");
    for (std::size_t seen = 0; seen != node.app.pulls_seen();) {
        seen = node.app.pulls_seen();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    client_t idle(node.port());
    check(idle.send(get("/pulled")) && idle.read().status == 200, "and one idle connection");
    client_t next(node.port());
    check(next.send(get("/pulled")) && next.read().status == 200, "a newcomer is served");
    check(idle.closed_by_peer(500), "  taking the idle connection's record");
    check(node.app.reasons_seen().back() == tr::net::http_close_t::EVICTED, "  heard as EVICTED");
    // The idle window is long, the stall window short: only the stall deadline closes it.
    const std::size_t closed = node.app.closed_seen();
    node.sweep(1000, 0, 0);
    node.sweep(2000, 0, 1500);
    check(node.app.closed_seen() == closed + 1 &&
              node.app.reasons_seen().back() == tr::net::http_close_t::STALL,
          "the stalled response closes at the stall deadline, as STALL");
}

/** @brief With every record busy, a newcomer is answered 503 (#3239). */
void test_all_busy_is_503() {
    std::printf("-- four connections in flight and a newcomer: 503\n");
    node_t<4> node;
    std::vector<std::unique_ptr<client_t>> held;
    for (int i = 0; i < 4; ++i) {
        held.push_back(std::make_unique<client_t>(node.port()));
        check(held.back()->send(get("/hold")), "  a request the application holds");
    }
    while (node.app.heads_seen() < 4) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    client_t next(node.port());
    const client_t::resp_t r = (next.send(get("/pulled")), next.read());
    check(r.status == 503 && hv(r.head, "connection") == "close", "the newcomer is answered 503");
    check(node.app.closed_seen() == 0, "and no connection in flight was taken");
}

/** @brief With every record idle, a newcomer takes the one idle longest (#3239). */
void test_evicts_the_longest_idle() {
    std::printf("-- four idle connections and a newcomer: the one idle longest is taken\n");
    node_t<4> node;
    std::vector<std::unique_ptr<client_t>> idle;
    for (std::uint64_t i = 0; i < 4; ++i) {
        // Each served, then stamped by its own check: the first is idle longest.
        idle.push_back(std::make_unique<client_t>(node.port()));
        check(idle.back()->send(get("/pulled")) && idle.back()->read().status == 200,
              "  a kept-alive connection");
        node.sweep(100 * (i + 1), 0, 0);
    }
    client_t next(node.port());
    check(next.send(get("/pulled")) && next.read().status == 200, "a newcomer is served");
    check(idle[0]->closed_by_peer(500), "  taking the record of the one idle longest");
    bool others = true;
    for (std::size_t i = 1; i < 4; ++i) others = others && !idle[i]->closed_by_peer(50);
    check(others, "  and no other");
}

/** @brief A connection whose next head has begun is in flight: never taken for a newcomer, and
 *         closed as STALL at the stall deadline (#3239). */
void test_half_head_is_busy() {
    std::printf("-- a head begun: busy, never evicted, closed as STALL\n");
    node_t<2> node;
    client_t half(node.port());
    check(half.send(get("/pulled")) && half.read().status == 200 &&
              half.send("GET /pulled HTTP/1.1\r\n"),
          "a kept-alive connection whose next head stops half-way");
    client_t idle(node.port());
    check(idle.send(get("/pulled")) && idle.read().status == 200, "and one idle connection");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    client_t next(node.port());
    check(next.send(get("/pulled")) && next.read().status == 200, "a newcomer is served");
    check(idle.closed_by_peer(500) && !half.closed_by_peer(50),
          "  taking the idle connection's record, not the half head's");
    const std::size_t closed = node.app.closed_seen();
    node.sweep(1000, 0, 0);
    node.sweep(2000, 0, 1500);
    check(half.closed_by_peer(500) && node.app.closed_seen() == closed + 1 &&
              node.app.reasons_seen().back() == tr::net::http_close_t::STALL,
          "the half head closes at the stall deadline, as STALL");
}

/** @brief The board's stalled body, modelled (#3239): a <1024, 4, 112> server whose socket
 *         takes 5,760 B, a 161 KB body (pulled, or whole from read-only memory), a client with a
 *         4 KB receive buffer that reads a few KB and stops, three idle connections and a
 *         newcomer, and the board's checks (now in ms, both deadlines now - 10 s, every 250 ms).
 *         The stalled response is never taken; the newcomer takes an idle record; the stalled
 *         one closes as STALL. */
/** @brief A head that begins after a long idle phase gets a whole stall window from its first
 *         bytes: the idle phase's stamp does not count against it (#3239). */
void test_half_head_after_long_idle() {
    std::printf("-- a head begun after a long idle phase: a whole stall window from its start\n");
    node_t<2> node;
    client_t cl(node.port());
    check(cl.send(get("/pulled")) && cl.read().status == 200, "a kept-alive connection");
    // Idle, stamped, then kept well past one stall window (500) by checks with no idle limit.
    node.sweep(1000, 0, 0);
    node.sweep(2000, 0, 1500);
    check(cl.send("GET /pulled HTTP/1.1\r\n"), "its next head begins");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    node.sweep(2100, 0, 1600);
    node.sweep(2500, 0, 2000);
    check(!cl.closed_by_peer(100) && node.app.closed_seen() == 0,
          "it is kept for a stall window from the head's first check");
    node.sweep(2700, 0, 2200);
    check(cl.closed_by_peer(500) && node.app.reasons_seen().back() == tr::net::http_close_t::STALL,
          "and closed as STALL past it");
}

void test_board_stalled_body() {
    for (const std::string_view target : {"/board", "/board-whole"}) {
        std::printf("-- the board's stalled body (%.*s): busy, never evicted, STALL\n",
                    static_cast<int>(target.size()), target.data());
        node_t<4, 1024, 112> node;
        client_t slow(node.port());
        const int rcv = 4096;
        ::setsockopt(slow.fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        check(slow.send(get(target, "Connection: keep-alive\r\n")) && slow.fill(1),
              "  a client reads the first of the board's response, then stops");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::vector<std::unique_ptr<client_t>> idle;
        for (int i = 0; i < 3; ++i) {
            idle.push_back(std::make_unique<client_t>(node.port()));
            check(idle.back()->send(get("/pulled")) && idle.back()->read().status == 200,
                  "  an idle kept-alive connection");
        }
        std::uint64_t now = 20'000;
        for (int i = 0; i < 8; ++i, now += 250) node.sweep(now, now - 10'000, now - 10'000);
        client_t next(node.port());
        check(next.send(get("/pulled")) && next.read().status == 200, "  a newcomer is served");
        check(node.app.closed_seen() == 1 &&
                  node.app.reasons_seen().back() == tr::net::http_close_t::EVICTED,
              "  taking an idle record");
        for (; now <= 31'000; now += 250) node.sweep(now, now - 10'000, now - 10'000);
        // The stalled one: read off what it was sent, to the end the stall close makes.
        bool ended = false;
        for (char buf[4096]; !ended;) {
            const ssize_t got = ::recv(slow.fd, buf, sizeof(buf), 0);
            ended = got == 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
            if (got < 0 && !ended) break;  // the read timeout: never closed
        }
        // Each idle one meets the idle deadline in the same checks; the stalled one alone
        // closes as STALL.
        const std::vector<tr::net::http_close_t> why = node.app.reasons_seen();
        check(ended && std::ranges::count(why, tr::net::http_close_t::STALL) == 1 &&
                  std::ranges::count(why, tr::net::http_close_t::EVICTED) == 1,
              "  the stalled response closes at the stall deadline, as STALL");
    }
}

void test_head() {
    std::printf("-- HEAD: the GET's head, no body, nothing pulled, keep-alive intact\n");
    node_t<4> node;
    client_t cl(node.port());
    const std::size_t pulls = node.app.pulls_seen();
    const auto head = [](std::string_view target) {
        return "HEAD " + std::string(target) + " HTTP/1.1\r\nHost: node\r\n\r\n";
    };
    client_t::resp_t r = (cl.send(head("/page")), cl.read(false));
    check(r.status == 200 && hv(r.head, "content-length") == "26" && hv(r.head, "etag") == kEtag,
          "HEAD of a sized page carries its GET's Content-Length");
    r = (cl.send(head("/pulled")), cl.read(false));
    check(r.status == 200 && hv(r.head, "content-length") == "10",
          "HEAD of a pulled sized body carries its length");
    r = (cl.send(head("/chunks")), cl.read(false));
    check(r.status == 200 && hv(r.head, "transfer-encoding") == "chunked",
          "HEAD of a chunked body says chunked");
    check(node.app.pulls_seen() == pulls, "no HEAD pulled a piece of its body");
    r = (cl.send(get("/chunks")), cl.read());
    check(r.status == 200 && r.body == "alphabeta" && cl.in.empty(),
          "a GET after them on the same connection is answered whole: no body byte, chunk "
          "or terminator was sent for a HEAD");
    r = (cl.send(get("/page")), cl.read());
    check(r.status == 200 &&
              r.body == std::string_view(reinterpret_cast<const char*>(kGz), sizeof(kGz)),
          "and the next one too");
    check(!cl.closed_by_peer(200), "the connection stays open");
}

void test_body_refused_unread() {
    std::printf("-- a request that declares a body: 413, closed, its body never parsed\n");
    node_t<4> node;
    const auto refused = [&](std::string_view req, std::string_view what) {
        client_t cl(node.port());
        const std::size_t before = node.app.heads_seen();
        check(cl.send(req), what);
        const client_t::resp_t r = cl.read();
        check(r.status == 413 && hv(r.head, "connection") == "close" &&
                  hv(r.head, "content-length") == "0",
              "  answered 413 with Connection: close");
        check(cl.closed_by_peer(), "  and closed with nothing after it");
        check(node.app.heads_seen() == before, "  never reaching the application");
    };
    // Each body is a whole request of its own: had it been read as one, it would be answered,
    // and the application would see its head.
    const std::string inner = get("/page");
    refused("POST /page HTTP/1.1\r\nHost: node\r\nContent-Length: " + std::to_string(inner.size()) +
                "\r\n\r\n" + inner,
            "a Content-Length body carrying a request");
    refused("POST /page HTTP/1.1\r\nHost: node\r\nTransfer-Encoding: chunked\r\n\r\n" +
                std::string("0\r\n\r\n") + inner,
            "a chunked body, then a request");
    refused("GET /page HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n" + inner, "any transfer coding");
    refused("GET /page HTTP/1.1\r\nContent-Length: 0\r\nContent-Length: " +
                std::to_string(inner.size()) + "\r\n\r\n" + inner,
            "a Content-Length of 0, then another line with the length");
    refused("GET /page HTTP/1.1\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n",
            "two Content-Length lines, both 0");
    refused(
        "GET /page HTTP/1.1\r\nTransfer-Encoding:\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\n\r\n" +
            inner,
        "an empty Transfer-Encoding line, then a chunked one");
    refused("GET /page HTTP/1.1\r\nTransfer-Encoding:\r\n\r\n", "an empty Transfer-Encoding");
    refused("GET /page HTTP/1.1\r\nContent-Length: 12x\r\n\r\n", "a Content-Length not a number");
    refused("POST /page HTTP/1.1\r\nContent-Length: 99999999999999999999999999\r\n\r\n",
            "a Content-Length past any size");
    {
        client_t cl(node.port());
        check(cl.send(get("/pulled")) && cl.read().status == 200, "after a served request");
        check(cl.send("PUT /page HTTP/1.1\r\nContent-Length: 4\r\n\r\nGET " + inner),
              "a kept-alive request with a body");
        check(cl.read().status == 413 && cl.closed_by_peer(), "is refused 413 and closed");
        check(node.app.heads_seen() == 1, "and nothing after it reached the application");
    }
}

void test_limits() {
    std::printf("-- the head bound: 431 for a head past the buffer\n");
    node_t<4> node;
    {
        client_t cl(node.port());
        check(cl.send(get("/page", "X-Big: " + std::string(kBuf, 'b') + "\r\n")),
              "a first head longer than the buffer");
        check(cl.read().status == 431, "is refused 431");
        check(cl.closed_by_peer(), "and closed");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/pulled")) && cl.read().status == 200, "a first request is served");
        check(cl.send(get("/page", "X-Big: " + std::string(kBuf, 'b') + "\r\n")),
              "a kept-alive head longer than the buffer");
        check(cl.read().status == 431 && cl.closed_by_peer(), "is refused 431 and closed");
    }
    {
        client_t cl(node.port());
        const std::string fits =
            get("/pulled", "X-Pad: " + std::string(kHeadMax - 45, 'p') + "\r\n");
        check(fits.size() == kHeadMax && cl.send(fits) && cl.read().status == 200,
              "a head that leaves exactly the header room and the response's room is served");
        const std::lock_guard lock(node.app.m);
        check(node.app.window == kRoom, "and its head window is the header room, whole");
    }
    {
        client_t cl(node.port());
        const std::string over =
            get("/pulled", "X-Pad: " + std::string(kHeadMax - 44, 'p') + "\r\n");
        check(cl.send(over) && cl.read().status == 431 && cl.closed_by_peer(),
              "one byte longer is refused 431 and closed");
    }
    // The same bound on a kept-alive request, read by the responder itself.
    for (const std::size_t extra : {std::size_t{0}, std::size_t{1}}) {
        client_t cl(node.port());
        const std::string head =
            get("/pulled", "X-Pad: " + std::string(kHeadMax - 45 + extra, 'p') + "\r\n");
        check(cl.send(get("/pulled")) && cl.read().status == 200 && cl.send(head),
              "a kept-alive head " + std::to_string(head.size()) + " B long");
        const int got = cl.read().status;
        check(
            extra == 0 ? got == 200 && !cl.closed_by_peer(100) : got == 431 && cl.closed_by_peer(),
            extra == 0 ? "  at the bound: served, kept alive" : "  one past it: 431, closed");
    }
    // A handler that leaves no head room, or names no module, serves nothing.
    for (const bool no_wait : {false, true}) {
        int sv[2];
        check(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "a socket pair");
        tr::net::wait_module_t wait;
        tr::net::http_handler_t h{.head = &app_t::head, .ctx = &node.app};
        h.wait = no_wait ? nullptr : &wait;
        h.header_room = no_wait ? 0 : 128 - http_conn_t::kResponseRoom;
        tr::net::http_conn_storage_t<128> c;
        c.adopt(h, sv[0], bytes_of(get("/pulled")));
        char buf[64] = {};
        const ssize_t n = ::recv(sv[1], buf, sizeof(buf) - 1, 0);
        check(!c.open() && n > 0 && std::string_view(buf).starts_with("HTTP/1.1 503 "),
              no_wait ? "  no module: answered 503, the record stays closed"
                      : "  no head room: answered 503, the record stays closed");
        ::close(sv[1]);
    }
}

void test_malformed() {
    std::printf("-- malformed requests are refused 400 and closed\n");
    node_t<4> node;
    const auto refused = [&](std::string_view req, std::string_view what) {
        client_t cl(node.port());
        check(cl.send(req), what);
        const int got = cl.read().status;
        check(got == 400 && cl.closed_by_peer(), "  answered 400, got " + std::to_string(got));
    };
    refused("BLAH\r\nHost: node\r\n\r\n", "a request line with no method or version");
    refused("GET  HTTP/1.1\r\nHost: node\r\n\r\n", "a request line with no target");
    refused("GET / HTTP/2.0\r\nHost: node\r\n\r\n", "an unknown version");
    refused("GET / HTTP/1.0\r\n\r\n", "HTTP/1.0, which this responder does not speak");
    refused("GET /page HTTP/1.1\r\nTransfer-Encoding : chunked\r\n\r\n",
            "space between a header name and its colon");
    refused("GET /page HTTP/1.1\r\nHost\t: node\r\n\r\n", "a tab between a name and its colon");
    refused("GET /page HTTP/1.1\r\nHost: node\r\nno colon here\r\n\r\n", "a line with no colon");
    refused("GET /page HTTP/1.1\r\n: no name\r\n\r\n", "a line with no name");
    refused("GET /page HTTP/1.1\r\nHost: node\nTransfer-Encoding: chunked\r\n\r\n",
            "a bare LF before a line");
    refused("GET /page HTTP/1.1\r\nHost: no\rde\r\n\r\n", "a bare CR inside a line");
    {
        client_t cl(node.port());
        check(cl.send(get("/pulled")) && cl.read().status == 200, "after a served request");
        check(cl.send("garbage\r\n\r\n") && cl.read().status == 400 && cl.closed_by_peer(),
              "a malformed kept-alive request is refused 400 and closed");
    }
    {
        client_t cl(node.port());
        check(cl.send("GET /pulled HTTP/1.1\r\nConnection: keep-alive, Close\r\n\r\n"),
              "a request whose Connection list carries close");
        const client_t::resp_t r = cl.read();
        check(r.status == 200 && cl.closed_by_peer(), "is served, then closed");
    }
    {
        client_t cl(node.port());
        check(cl.send("GET /pulled HTTP/1.1\r\nConnection: close\r\n\r\n"),
              "a request with Connection: close");
        const client_t::resp_t r = cl.read();
        check(r.status == 200 && r.body == "0123456789" && cl.closed_by_peer(),
              "is served, then closed");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/cut")), "a pulled response the application cuts short");
        while (cl.fill(cl.in.size() + 1)) {
        }
        check(cl.in.find("Content-Length: 10\r\n") != std::string::npos &&
                  cl.in.ends_with("\r\n\r\n01234"),
              "ends at what it gave, with the connection closed");
    }
}

void test_pool() {
    std::printf("-- the connection pool: 503 when every connection is busy, idle ones reused\n");
    {
        node_t<2> node;
        // Two connections whose requests the application has not answered hold both records.
        client_t a(node.port());
        client_t b(node.port());
        check(a.send(get("/hold")) && b.send(get("/hold")), "two requests left unanswered");
        while (node.app.heads_seen() < 2) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        client_t c(node.port());
        check(c.send(get("/page")) && c.read().status == 503 && c.closed_by_peer(),
              "a third is answered 503 and closed");
    }
    node_t<2> node;
    client_t a(node.port());
    client_t b(node.port());
    check(a.send(get("/pulled")) && a.read().status == 200 && b.send(get("/pulled")) &&
              b.read().status == 200,
          "two kept-alive connections, idle");
    client_t c(node.port());
    check(c.send(get("/pulled")) && c.read().status == 200,
          "a third takes the record of an idle one");
    const bool a_closed = a.closed_by_peer(500);
    const bool b_closed = b.closed_by_peer(500);
    check(a_closed != b_closed, "which alone was closed");
}

void test_windows() {
    std::printf("-- the TX window: header lines and pulled pieces written into the buffer\n");
    node_t<4> node;
    client_t cl(node.port());
    client_t::resp_t r = (cl.send(get("/window")), cl.read());
    const std::size_t head = get("/window").size();
    check(node.app.window == kBuf - http_conn_t::kResponseRoom - head && node.app.window >= kRoom,
          "the head window is the buffer behind the request head, less the response's room");
    check(node.app.refused_overlong, "a respond past the window is refused, nothing sent");
    check(r.status == 200 && hv(r.head, "x-fill").value_or("").size() == node.app.window - 10,
          "header lines that fill the window go out whole, framing and all");
    check(node.app.refused_second, "a second respond is refused, and the window is gone");
    r = (cl.send(get("/overfill")), cl.read());
    check(r.status == 200 && r.body == "0123456789" && cl.in.empty(),
          "a piece past the window counts as the window; a sized body takes what it owes");
    for (const std::size_t n : {std::size_t{1024}, std::size_t{4096}, std::size_t{16384}}) {
        r = (cl.send(get("/big/" + std::to_string(n))), cl.read());
        bool same = r.body.size() == n;
        for (std::size_t i = 0; same && i < n; ++i) same = r.body[i] == pattern(i);
        check(r.status == 200 && same,
              "a " + std::to_string(n) + "-byte pulled body comes whole, window by window");
    }
    r = (cl.send(get("/bigchunks")), cl.read());
    bool same = r.body.size() == 16384;
    for (std::size_t i = 0; same && i < r.body.size(); ++i) same = r.body[i] == pattern(i);
    check(r.status == 200 && same, "and a 16 KiB chunked one, chunk by chunk");
    check(!cl.closed_by_peer(200), "the connection stays open");
    r = (cl.send(get("/close-list")), cl.read());
    check(r.status == 200 && r.body == "bye" &&
              r.head.find("Connection") == r.head.rfind("Connection"),
          "an application Connection list carrying close goes out once, unchanged");
    check(cl.closed_by_peer(), "and closes the connection once the response is out");
}

void test_header_presence() {
    std::printf("-- header(): a header sent empty is told from one not sent\n");
    node_t<4> node;
    client_t cl(node.port());
    check(cl.send(get("/headers", "X-Empty:\r\n")) && cl.read().status == 204, "a request");
    const std::lock_guard lock(node.app.m);
    check(node.app.empty_header.has_value() && node.app.empty_header->empty(),
          "a header sent with no value is present and empty");
    check(!node.app.absent_header.has_value(), "a header not sent is absent");
}

void test_socket_identity() {
    std::printf("-- fd(): each connection names its socket, at its head and at its close\n");
    node_t<4> node;
    {
        client_t a(node.port());
        client_t b(node.port());
        check(a.send(get("/pulled")) && a.read().status == 200 && b.send(get("/pulled")) &&
                  b.read().status == 200,
              "two kept-alive connections, open together");
    }
    while (node.app.closed_seen() < 2) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::lock_guard lock(node.app.m);
    std::vector<int> heads = node.app.head_fds;
    std::vector<int> closes = node.app.closed_fds;
    std::ranges::sort(heads);
    std::ranges::sort(closes);
    check(heads.size() == 2 && heads[0] >= 0 && heads[0] != heads[1],
          "hold two sockets, each named at its head callback");
    check(closes == heads, "and each closed callback names the socket its head callback did");
}

void test_self_close() {
    std::printf("-- close() from a callback: deferred until it returns\n");
    node_t<4> node;
    {
        client_t cl(node.port());
        check(cl.send(get("/drop")) && cl.closed_by_peer(),
              "a request the head callback drops is never answered, and the connection closes");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/answer-then-drop")) && cl.closed_by_peer(),
              "a close after a respond in the same callback sends nothing");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/stop-chunks")), "a chunked body its more callback stops");
        while (cl.fill(cl.in.size() + 1)) {
        }
        check(cl.in.ends_with("\r\n5\r\nalpha") && cl.in.find("never") == std::string::npos,
              "ends at the last whole chunk, with no last chunk, and closes");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/sweep-in-more")), "a liveness check deferred inside a more callback");
        while (cl.fill(cl.in.size() + 1)) {
        }
        check(cl.in.find("never") == std::string::npos, "sends nothing of the piece, and closes");
    }
    while (node.app.closed_seen() < 4) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::lock_guard lock(node.app.m);
    check(node.app.closed == 4 && !node.app.closed_inside_call,
          "each closed callback ran once, after the callback that asked returned");
    check(std::ranges::all_of(
              node.app.reasons,
              [](tr::net::http_close_t r) { return r == tr::net::http_close_t::APP; }),
          "each heard as APP, a more callback's stop and a deferred check among them");
}

void test_sweep() {
    std::printf("-- sweep(now): the idle and stalled-write deadlines on the application's clock\n");
    node_t<4> node;
    check(node.sweep(10, 0, 0) == 0, "no connection: nothing due");
    {
        client_t cl(node.port());
        check(cl.send(get("/pulled")) && cl.read().status == 200, "a kept-alive connection");
        check(node.sweep(100, 50, 50) == 151, "the first check stamps it, due one window later");
        check(node.sweep(140, 90, 90) == 151 && !cl.closed_by_peer(50), "kept inside the window");
        check(node.sweep(160, 110, 110) == 0, "past it: closed, nothing more due");
        check(cl.closed_by_peer(), "the idle connection is closed");
        check(node.app.reasons_seen().back() == tr::net::http_close_t::IDLE, "heard as IDLE");
    }
    {
        client_t cl(node.port());
        // A first head reaches a connection whole (the WebSocket server holds it until then);
        // the next one, on the kept-alive connection, comes in pieces.
        check(cl.send(get("/pulled")) && cl.read().status == 200 &&
                  cl.send("GET /pulled HTTP/1.1\r\n"),
              "a kept-alive connection whose next head trickles");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(node.sweep(200, 150, 150) == 251, "stamped by the first check");
        check(cl.send("Host: node\r\n"), "more of it comes");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        node.sweep(260, 210, 210);
        check(cl.closed_by_peer(), "it is judged from its first stamp, and closed unanswered");
    }
    {
        client_t cl(node.port());
        const std::size_t heads = node.app.heads_seen();
        check(cl.send(get("/hold")), "a request the application holds");
        while (node.app.heads_seen() == heads)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        check(node.sweep(300, 250, 250) == 0 && node.sweep(900, 850, 850) == 0 &&
                  !cl.closed_by_peer(100),
              "a response awaited is the application's: never judged");
    }
    {
        client_t cl(node.port());
        const int small = 4096;
        ::setsockopt(cl.fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        check(cl.send(get("/big/67108864")), "a large body the client stops reading");
        // The socket fills: the pulls stop.
        for (std::size_t seen = 0; seen != node.app.pulls_seen();) {
            seen = node.app.pulls_seen();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        check(node.sweep(1000, 0, 900) == 1101, "a stalled write is stamped");
        check(node.sweep(1050, 0, 950) == 1101 && !cl.closed_by_peer(50), "kept inside the window");
        const std::size_t closed = node.app.closed_seen();
        node.sweep(1200, 0, 1100);
        check(node.app.closed_seen() == closed + 1 &&
                  node.app.reasons_seen().back() == tr::net::http_close_t::STALL,
              "past it, with no byte taken: closed, heard as STALL");
    }
    {
        client_t cl(node.port());
        check(cl.send(get("/big/67108864")), "a large body the client reads");
        check(cl.fill(1 << 16), "some of it comes");
        node.sweep(2000, 0, 1900);
        const std::size_t closed = node.app.closed_seen();
        bool kept = true;
        for (std::uint64_t now = 2200; kept && now < 3000; now += 200) {
            // Read until the server writes again (it pulls a piece), then check.
            const std::size_t pulls = node.app.pulls_seen();
            while (kept && node.app.pulls_seen() == pulls) {
                cl.in.clear();
                kept = cl.fill(1 << 16);
            }
            node.sweep(now, 0, now - 100);
        }
        check(kept && node.app.closed_seen() == closed,
              "a write that moves between checks is restamped and kept");
    }
}

}  // namespace

int main() {
    std::printf("== #3194: the HTTP responder on the raw-HTTP seam ==\n");
    test_keep_alive_sequence();
    test_keep_alive_header();
    test_refusal_closes_without_reset();
    test_eviction_closes_without_reset();
    test_keep_alive_beside_websockets();
    test_fd_held_for_open_life();
    test_close_reasons();
    test_board_shape_keeps_alive();
    test_stalled_response_is_busy();
    test_all_busy_is_503();
    test_evicts_the_longest_idle();
    test_half_head_is_busy();
    test_half_head_after_long_idle();
    test_board_stalled_body();
    test_head();
    test_body_refused_unread();
    test_limits();
    test_malformed();
    test_pool();
    test_windows();
    test_header_presence();
    test_socket_identity();
    test_self_close();
    test_sweep();
    return tr::testing::summary("http_responder_test");
}
