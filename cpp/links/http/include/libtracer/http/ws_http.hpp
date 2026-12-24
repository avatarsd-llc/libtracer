/**
 * @file
 * @brief What the WebSocket server and the HTTP responder share: the raw-HTTP seam a server
 *        hands a request that is not an upgrade to, and the HTTP header lookups
 *        (case-insensitive comparison, OWS trimming, one header's value in a raw block, and a
 *        token in a list).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Kept apart from `libtracer/ws/ws.hpp`, which includes this header, so that a translation unit
 * reading HTTP heads (`http_responder.hpp`) takes none of the frame codec: core includes
 * `ws.hpp` from `transport_ws.cpp` alone (see cpp/bench/CMakeLists.txt, bench_peer_counts).
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

namespace tr::net {

/**
 * @brief The raw-HTTP seam of a WebSocket server (#2152): where a request that is not a
 *        WebSocket upgrade goes, so the application serves its own HTTP on the same port.
 *
 * libtracer parses no HTTP beyond the upgrade. A connection whose request headers end without
 * a `Sec-WebSocket-Key` is taken off the server and handed to @ref fn : the socket, and the
 * request line and headers through their blank line. Nothing past the headers is read: a
 * request body, or a pipelined request, is still on the socket. From then on the socket is
 * the application's: it reads what it needs, writes the response, and keeps or closes the
 * connection. The call runs on the server's driving thread, so it must not block: answer
 * what fits, or attach the socket to the same `wait_module_t` as a source of its own and
 * serve it on the readiness that module reports. With no @ref fn the connection is closed.
 * `http_responder.hpp` (#3194) does that work: `tr::net::http_server_t::seam` is such a
 * handler.
 */
struct ws_http_seam_t {
    /** @brief The handler: @p ctx , the connection's socket @p fd (non-blocking, now the
     *         application's to close), and the @p request line and headers, valid for the
     *         call only. */
    using fn_t = void (*)(void* ctx, int fd, std::span<const std::byte> request);
    fn_t fn = nullptr;   /**< @brief The handler, or null: close such a connection. */
    void* ctx = nullptr; /**< @brief Its context, which must outlive the server. */
};

}  // namespace tr::net

namespace tr::net::ws {

/**
 * @brief Whether ASCII @p text equals @p lower ignoring case, @p lower given in lower case.
 *
 * Compared in place, so nothing is lowered into a copy (#1780).
 */
[[nodiscard]] inline bool equals_lower(std::string_view text, std::string_view lower) noexcept {
    return std::ranges::equal(text, lower, [](char c, char l) {
        return ((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c) == l;
    });
}

/** @brief @p text without its leading and trailing spaces and tabs (HTTP's OWS). */
[[nodiscard]] inline std::string_view trim_ows(std::string_view text) noexcept {
    const std::size_t b = std::min(text.find_first_not_of(" \t"), text.size());
    return text.substr(b, text.find_last_not_of(" \t") + 1 - b);
}

/**
 * @brief Case-insensitive lookup of one HTTP header in a raw header block; its value,
 *        trimmed of spaces and tabs, as a view into @p block : empty for a header sent with no
 *        value, `std::nullopt` for one not sent.
 *
 * Each line is matched in place, so nothing is lowered into a copy (#1780). HTTP header names
 * are ASCII (RFC 9110 §5.1).
 *
 * @param block The header block, request or status line first, CRLF-separated.
 * @param name  The header's name in lower case, e.g. `"sec-websocket-key"`.
 */
[[nodiscard]] inline std::optional<std::string_view> header_value(std::string_view block,
                                                                  std::string_view name) noexcept {
    for (std::size_t line = 0; line < block.size();) {
        const std::size_t eol = std::min(block.find("\r\n", line), block.size());
        const std::string_view text = block.substr(line, eol - line);
        line = eol + 2;
        if (text.size() > name.size() && text[name.size()] == ':' &&
            equals_lower(text.substr(0, name.size()), name))
            return trim_ows(text.substr(name.size() + 1));
    }
    return std::nullopt;
}

/**
 * @brief Whether the comma-separated token list @p list (RFC 9110 §5.6.1, a `Connection`
 *        value) carries @p token , given in lower case, in any case and with any OWS.
 */
[[nodiscard]] inline bool has_token(std::string_view list, std::string_view token) noexcept {
    for (;;) {
        const std::size_t end = std::min(list.find(','), list.size());
        if (equals_lower(trim_ows(list.substr(0, end)), token)) return true;
        if (end == list.size()) return false;
        list.remove_prefix(end + 1);
    }
}

}  // namespace tr::net::ws
