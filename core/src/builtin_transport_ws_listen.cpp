/**
 * @file
 * @brief The built-in `ws` kind's LISTEN half (#2816): the core WS server.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A build lists this TU where the core WS server is the WebSocket server it serves: the host.
 * The generated register_builtin_transports() then calls register_ws_listen_transport before
 * register_ws_dial_transport, which registers the `ws` kind with this half. A build without
 * it (a chip target, until #2152) answers a `ws` LISTEN with SCHEMA_NOT_FOUND and links no
 * ws_server_transport_t. The keys this half reads are parsed by the dial TU, which owns the
 * kind (builtin_transport_ws_dial.cpp).
 */
#include "libtracer/builtin_transports.hpp"
#include "libtracer/transport_ws.hpp"

namespace tr::net {

namespace {

graph::result_t<transport_ptr_t> make_ws_listen(const ws_listen_args_t& a) {
    return make_checked<ws_server_transport_t>(
        a.src, a.settings.port,
        ws_server_config_t{.memory = a.memory,
                           .max_frame = a.settings.max_frame,
                           .max_peers = a.max_peers,
                           .peer_named = a.peer_named,
                           .wait = a.wait,
                           .max_handshake = a.max_handshake});
}

}  // namespace

void register_ws_listen_transport(ws_halves_t& ws) { ws.listen = &make_ws_listen; }

}  // namespace tr::net
