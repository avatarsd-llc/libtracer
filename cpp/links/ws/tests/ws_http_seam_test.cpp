/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #2152: the WebSocket server's raw-HTTP seam. A request that is not an upgrade goes to
 *        the application with its socket and the bytes read so far, on the same port the
 *        WebSocket peers use; with no handler it is closed. The server is driven on the test's
 *        own thread (#3489), while the client waits for its answer.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "libtracer/ws/transport_ws.hpp"
#include "pumped_io.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

int tcp_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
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

/** @brief Send @p req , then read until the peer closes, the server driven on @p io ; what it
 *         answered. A server that never closes leaves the read after 10 s, marked "[open]". */
std::string exchange(tr::net::wait_module_t& io, std::uint16_t port, std::string_view req,
                     bool until_close = true) {
    const int fd = tcp_connect(port);
    if (fd < 0) return {};
    (void)::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
    std::string out;
    char buf[512];
    for (;;) {
        if (!tr::testing::pump_readable(io, fd, std::chrono::seconds(10))) {
            out += "[open]";
            break;
        }
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, static_cast<std::size_t>(n));
        if (!until_close && out.find("\r\n\r\n") != std::string::npos) break;
    }
    ::close(fd);
    return out;
}

constexpr std::string_view kGet = "GET /index.html HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
constexpr std::string_view kUpgrade =
    "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

/** @brief The application's handler: it answers on the socket it was handed and closes it. */
struct app_t {
    int calls = 0;
    std::string request;
    static void serve(void* ctx, int fd, std::span<const std::byte> req) {
        auto& a = *static_cast<app_t*>(ctx);
        a.request.assign(reinterpret_cast<const char*>(req.data()), req.size());
        ++a.calls;
        constexpr std::string_view kOk = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        (void)::send(fd, kOk.data(), kOk.size(), MSG_NOSIGNAL);
        ::close(fd);
    }
};

void test_app_serves_http_on_the_ws_port() {
    std::printf("-- a request that is not an upgrade reaches the application's handler\n");
    app_t app;
    tr::net::wait_module_t io;
    tr::net::ws_server_config_t cfg{};
    cfg.wait = &io;
    cfg.http = {.fn = &app_t::serve, .ctx = &app};
    tr::net::ws_server_transport_t server{0, cfg};
    check(server.ok(), "the server listens");
    const std::string resp = exchange(io, server.local_port(), kGet);
    check(app.calls == 1, "the handler ran once");
    check(app.request == kGet, "with the request bytes as they arrived");
    check(resp.ends_with("\r\n\r\nok"), "and its answer reached the client");
    const std::string up = exchange(io, server.local_port(), kUpgrade, false);
    check(up.find("101 Switching Protocols") != std::string::npos,
          "an upgrade on the same port is still a WebSocket session");
    check(app.calls == 1, "and never reaches the handler");
    check(server.stats().socket_error == 0, "the handed-over socket is no close error");
}

void test_no_handler_closes() {
    std::printf("-- with no handler a request that is not an upgrade is closed\n");
    tr::net::wait_module_t io;
    tr::net::ws_server_transport_t server{0, tr::net::ws_server_config_t{.wait = &io}};
    check(server.ok(), "the server listens");
    check(exchange(io, server.local_port(), kGet).empty(), "closed with no answer");
}

}  // namespace

int main() {
    std::printf("== #2152: the raw-HTTP seam ==\n");
    test_app_serves_http_on_the_ws_port();
    test_no_handler_closes();
    return tr::testing::summary("ws_http_seam_test");
}
