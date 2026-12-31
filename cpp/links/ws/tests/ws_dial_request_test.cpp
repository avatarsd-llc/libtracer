/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The dialer's opening request names its server (#2296): the `Host` header and the request path
 * are the config's when it gives them, the address dialled and `/` when it does not, and a value
 * that cannot go into a request never reaches the wire. Read where a server decides on them: in
 * its admission hook.
 */
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "libtracer/ws/transport_ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

using tr::net::ws_client_config_t;
using tr::net::ws_client_transport_t;
using tr::net::ws_server_transport_t;
using tr::testing::check;

/** @brief Admits every handshake and keeps the last one's bytes. The dial's 101, which the test
 *         waits for, is written after it returns. */
tr::net::ws_admission_result_t keep_request(void* ctx, int /*fd*/,
                                            std::span<const std::byte> request) {
    static_cast<std::string*>(ctx)->assign(reinterpret_cast<const char*>(request.data()),
                                           request.size());
    return {.verdict = tr::net::ws_admission_t::ADMIT, .subject = {}};
}

/** @brief Dial @p server once with @p config and answer whether the link came up. */
bool dial(const ws_server_transport_t& server, const ws_client_config_t& config) {
    ws_client_transport_t client("127.0.0.1", server.local_port(), config);
    return client.ok() && client.start_receiving() && tr::testing::wait_until_up(client);
}

void test_the_request_names_its_server() {
    std::printf("ws client — the request carries the configured name and path:\n");
    std::string seen;
    ws_server_transport_t server(0, {.admission = {.fn = &keep_request, .ctx = &seen}});
    check(server.ok() && server.start_receiving(), "the server listens");
    const std::string port = std::to_string(server.local_port());

    check(dial(server, {}), "a dial with neither comes up");
    check(seen.starts_with("GET / HTTP/1.1\r\nHost: 127.0.0.1:" + port + "\r\n"),
          "it asks for / at the address it dialled");

    check(dial(server, {.server_name = "relay.example", .path = "/node/7?v=1"}),
          "a dial with both comes up");
    check(seen.starts_with("GET /node/7?v=1 HTTP/1.1\r\nHost: relay.example:" + port + "\r\n"),
          "it asks for the path at the name");

    // Longer than any fixed request buffer: nothing here bounds it but the server's budget.
    const std::string path = "/" + std::string(1000, 'a');
    check(dial(server, {.path = path}), "a dial with a 1,001-byte path comes up");
    check(seen.starts_with("GET " + path + " HTTP/1.1\r\n"), "the path arrives whole");
}

void test_what_cannot_be_sent_is_refused() {
    std::printf("ws client — a name or path that would break the request is refused:\n");
    using namespace std::string_view_literals;
    const std::string long_name(ws_client_config_t::kMaxRequestChars + 1, 'n');
    const std::string long_path = "/" + long_name;
    for (const std::string_view bad :
         {std::string_view(long_path), "node"sv, "/a b"sv, "/a\r\nX: y"sv, "/a#b"sv, "/\0"sv,
          "/\x7F"sv, "/\xC3\xA9"sv}) {
        const ws_client_config_t config{.path = bad};
        check(!config.request_ok() && !ws_client_transport_t("127.0.0.1", 9, config).ok(),
              "a bad path does not dial");
    }
    for (const std::string_view bad : {std::string_view(long_name), "a/b"sv, "a?b"sv, "a#b"sv,
                                       "me@a"sv, "a b"sv, "a\r\nX: y"sv, "\0"sv, "\xC3\xA9"sv}) {
        const ws_client_config_t config{.server_name = bad};
        check(!config.request_ok() && !ws_client_transport_t("127.0.0.1", 9, config).ok(),
              "a bad name does not dial");
    }
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    test_the_request_names_its_server();
    test_what_cannot_be_sent_is_refused();
    return tr::testing::summary("ws_dial_request");
}
