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
 *        malformed requests, and the connection pool's 503 and idle reuse.
 */

#include "libtracer/http_responder.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#include "libtracer/transport_ws.hpp"
#include "libtracer/wait.hpp"
#include "test_support.hpp"

namespace {

using tr::net::http_conn_t;
using tr::net::http_request_t;
using tr::testing::check;

/** @brief Each connection's buffer: the longest request head. */
constexpr std::size_t kBuf = 1024;

std::span<const std::byte> bytes_of(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

/** @brief A gzip member of the text "hello\n", as a pre-compressed page is stored. */
constexpr unsigned char kGz[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
                                 0x03, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0xe7, 0x02, 0x00,
                                 0x20, 0x30, 0x3a, 0x36, 0x06, 0x00, 0x00, 0x00};

/** @brief The page's entity tag. */
constexpr std::string_view kEtag = "\"hello-1\"";

/** @brief The application: routes on the target, and counts what reached it. */
struct app_t {
    std::mutex m;
    std::size_t heads = 0;  /**< Head callbacks. */
    std::size_t closed = 0; /**< Closed callbacks. */
    std::size_t pulled = 0; /**< Pieces pulled, over every connection. */
    std::string last_head;  /**< The last request head it saw. */
    /** @brief Per connection: its route, its pulled pieces so far. */
    struct conn_state_t {
        std::string route;
        int pulls = 0;
    };
    std::map<const http_conn_t*, conn_state_t> conns;

    static void head(void* ctx, http_conn_t& c, const http_request_t& req) {
        auto& a = *static_cast<app_t*>(ctx);
        const std::lock_guard lock(a.m);
        ++a.heads;
        a.last_head = std::string(req.head);
        a.conns[&c] = {std::string(req.target), 0};
        const std::string_view t = req.target;
        if (t == "/page" && req.header("if-none-match") == kEtag) {
            c.respond(304, "ETag: \"hello-1\"\r\n");
        } else if (t == "/page") {
            c.respond(200,
                      "Content-Type: text/plain\r\nContent-Encoding: gzip\r\n"
                      "ETag: \"hello-1\"\r\n",
                      std::as_bytes(std::span(kGz)));
        } else if (t == "/etag-body") {
            c.respond(304, "ETag: \"hello-1\"\r\n", std::as_bytes(std::span(kGz)));
        } else if (t == "/old") {
            c.respond(302, "Location: /page\r\n");
        } else if (t == "/chunks") {
            c.respond_pulled(200, "", http_conn_t::kChunked);
        } else if (t == "/pulled" || t == "/cut") {
            c.respond_pulled(200, "", 10);
        } else if (t == "/close") {
            c.respond(200, "Connection: close\r\n", bytes_of("bye"));
        } else if (t != "/hold") {  // /hold is never answered: its connection stays busy
            c.respond(404, "", bytes_of("no such page"));
        }
    }
    static std::span<const std::byte> more(void* ctx, http_conn_t& c) {
        auto& a = *static_cast<app_t*>(ctx);
        const std::lock_guard lock(a.m);
        conn_state_t& s = a.conns[&c];
        const int n = s.pulls++;
        ++a.pulled;
        if (s.route == "/chunks") return bytes_of(n == 0 ? "alpha" : n == 1 ? "beta" : "");
        if (s.route == "/cut") return bytes_of(n == 0 ? "01234" : "");
        return bytes_of(n == 0 ? "01234" : n == 1 ? "56789" : "");
    }
    static void on_closed(void* ctx, http_conn_t& c) {
        auto& a = *static_cast<app_t*>(ctx);
        const std::lock_guard lock(a.m);
        ++a.closed;
        a.conns.erase(&c);
    }
    std::size_t heads_seen() {
        const std::lock_guard lock(m);
        return heads;
    }
    std::size_t pulls_seen() {
        const std::lock_guard lock(m);
        return pulled;
    }
};

/** @brief The node: a wait module its own thread drives, the WebSocket server on it, and an
 *         HTTP server of @p Conns connections on its raw-HTTP seam. */
template <std::size_t Conns>
struct node_t {
    app_t app;
    tr::net::http_handler_t handler{
        .head = &app_t::head, .more = &app_t::more, .closed = &app_t::on_closed, .ctx = &app};
    tr::net::wait_module_t wait;
    tr::net::http_server_t<kBuf, Conns> http{wait, handler};
    tr::net::ws_server_transport_t ws{
        0, tr::net::ws_server_config_t{.wait = &wait, .http = http.seam()}};
    std::thread driver{[this] { wait.run(); }};
    ~node_t() {
        wait.stop();
        driver.join();
    }
    std::uint16_t port() const { return ws.local_port(); }
};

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
        const std::string_view te = tr::net::ws::header_value(r.head, "transfer-encoding");
        if (te.empty()) {
            const std::size_t len = static_cast<std::size_t>(std::atoll(
                std::string(tr::net::ws::header_value(r.head, "content-length")).c_str()));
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
    check(tr::net::ws::header_value(r.head, "content-encoding") == "gzip" &&
              tr::net::ws::header_value(r.head, "etag") == kEtag,
          "with the application's Content-Encoding and ETag");
    check(tr::net::ws::header_value(r.head, "content-length") == std::to_string(sizeof(kGz)),
          "and its Content-Length");
    r = (cl.send(get("/page", "If-None-Match: \"hello-1\"\r\n")), cl.read());
    check(r.status == 304 && r.body.empty() &&
              tr::net::ws::header_value(r.head, "content-length").empty() &&
              tr::net::ws::header_value(r.head, "etag") == kEtag,
          "If-None-Match on the current tag: 304, its ETag, no framing header and no body");
    r = (cl.send(get("/old")), cl.read());
    check(r.status == 302 && tr::net::ws::header_value(r.head, "location") == "/page" &&
              r.body.empty(),
          "a moved page: 302 with the application's Location");
    r = (cl.send(get("/etag-body", "If-None-Match: \"hello-1\"\r\n")), cl.read());
    check(r.status == 304 && r.body.empty() && cl.in.empty(),
          "a 304 the application gave a body is sent without it");
    r = (cl.send("POST /pulled HTTP/1.1\r\nHost: node\r\nContent-Length: 0\r\n\r\n"), cl.read());
    check(r.status == 200 && r.body == "0123456789" &&
              tr::net::ws::header_value(r.head, "content-length") == "10",
          "a POST with one Content-Length: 0 reaches the application; a pulled body comes in its "
          "pieces");
    r = (cl.send(get("/chunks")), cl.read());
    check(r.status == 200 && r.body == "alphabeta" &&
              tr::net::ws::header_value(r.head, "transfer-encoding") == "chunked",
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

void test_head() {
    std::printf("-- HEAD: the GET's head, no body, nothing pulled, keep-alive intact\n");
    node_t<4> node;
    client_t cl(node.port());
    const std::size_t pulls = node.app.pulls_seen();
    const auto head = [](std::string_view target) {
        return "HEAD " + std::string(target) + " HTTP/1.1\r\nHost: node\r\n\r\n";
    };
    client_t::resp_t r = (cl.send(head("/page")), cl.read(false));
    check(r.status == 200 && tr::net::ws::header_value(r.head, "content-length") == "26" &&
              tr::net::ws::header_value(r.head, "etag") == kEtag,
          "HEAD of a sized page carries its GET's Content-Length");
    r = (cl.send(head("/pulled")), cl.read(false));
    check(r.status == 200 && tr::net::ws::header_value(r.head, "content-length") == "10",
          "HEAD of a pulled sized body carries its length");
    r = (cl.send(head("/chunks")), cl.read(false));
    check(r.status == 200 && tr::net::ws::header_value(r.head, "transfer-encoding") == "chunked",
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
        check(r.status == 413 && tr::net::ws::header_value(r.head, "connection") == "close" &&
                  tr::net::ws::header_value(r.head, "content-length") == "0",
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
        const std::string fits = get("/pulled", "X-Pad: " + std::string(kBuf - 60, 'p') + "\r\n");
        check(fits.size() <= kBuf && cl.send(fits) && cl.read().status == 200,
              "a head just inside the buffer is served");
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

}  // namespace

int main() {
    std::printf("== #3194: the HTTP responder on the raw-HTTP seam ==\n");
    test_keep_alive_sequence();
    test_head();
    test_body_refused_unread();
    test_limits();
    test_malformed();
    test_pool();
    return tr::testing::summary("http_responder_test");
}
