/**
 * @file
 * @brief The http module alone (#3254): a request handed to the responder through the raw-HTTP
 *        seam is answered on the platform's wait module, with no WebSocket link built or linked.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The http module stands alone: an application serves HTTP with `libtracer_http` (and so the
 * platform, links/common and core) and no WebSocket server in front of it. This program plays
 * the part a WebSocket server plays otherwise: it reads a request head off one end of a socket
 * pair and calls the seam with it, as `ws_http_seam_t` documents, then drives the wait module
 * until the other end reads the response. It links `libtracer_http` and nothing else, here and
 * in the installed-package consumer (cpp/tests/packaging), so a symbol it needs from the ws
 * module fails the link.
 */
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

#include "libtracer/http/http_responder.hpp"
#include "libtracer/platform/wait.hpp"

namespace {

/** @brief The page the handler answers every GET with. */
constexpr std::string_view kBody = "hello from the http module";

/** @brief The head callback: 200 with @ref kBody and one header line of its own. */
void on_head(void*, tr::net::http_conn_t& c, const tr::net::http_request_t& req) {
    if (req.method != "GET" || req.target != "/") {
        (void)c.respond(404, 0);
        return;
    }
    constexpr std::string_view kType = "Content-Type: text/plain\r\n";
    const std::span<char> window = c.head_window();
    std::memcpy(window.data(), kType.data(), kType.size());
    (void)c.respond(200, kType.size(), std::as_bytes(std::span(kBody)));
}

}  // namespace

int main() {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::puts("FAIL socketpair");
        return 1;
    }
    tr::net::wait_module_t wait;
    tr::net::http_server_t<1024, 2, 128> server(wait, tr::net::http_handler_t{.head = &on_head});
    constexpr std::string_view kRequest = "GET / HTTP/1.1\r\nHost: node\r\n\r\n";
    const tr::net::ws_http_seam_t seam = server.seam();
    seam.fn(seam.ctx, fds[0], std::as_bytes(std::span(kRequest)));

    char buf[512] = {};
    std::size_t got = 0;
    for (int pass = 0;
         pass < 50 && std::string_view(buf, got).find(kBody) == std::string_view::npos; ++pass) {
        (void)wait.run_once(20);
        const ssize_t n = ::recv(fds[1], buf + got, sizeof(buf) - 1 - got, MSG_DONTWAIT);
        if (n > 0) got += static_cast<std::size_t>(n);
    }
    const std::string_view response(buf, got);
    const bool ok = response.starts_with("HTTP/1.1 200 ") &&
                    response.find("Content-Type: text/plain\r\n") != std::string_view::npos &&
                    response.find("Content-Length: 26\r\n") != std::string_view::npos &&
                    response.ends_with(kBody);
    std::printf("%s the http module answers a request on its own\n", ok ? "PASS" : "FAIL");
    if (!ok) std::printf("got %zu bytes:\n%.*s\n", got, static_cast<int>(got), buf);
    ::close(fds[1]);
    return ok ? 0 : 1;
}
