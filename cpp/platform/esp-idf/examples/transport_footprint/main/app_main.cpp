/**
 * @file
 * @brief transport_footprint — links the CAN and WebSocket transports for the size gate.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A footprint-only image (#2678): full_node creates no CAN and no WebSocket connection, so
 * --gc-sections drops both and tools/esp_size_gate.py has nothing to pin. This app
 * constructs each link the way a node owns one and attaches it to a router, so the linked
 * image keeps what a node using that transport keeps. CI builds it and reads its map; it is
 * never flashed, and it does not have to bring any link up.
 */

#include "libtracer/can/transport_can.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/twai/twai_link.hpp"
#include "libtracer/ws/transport_ws.hpp"

extern "C" void app_main(void) {
    tr::graph::graph_t graph;

    // One wait module delivers every link's frames, as on a chip node (#2148, #2261).
    tr::net::wait_module_t wait;
    // CAN: the portable transport over the TWAI-backed raw link.
    tr::net::transport_can_config_t can_config;
    can_config.node = 1;
    tr::net::can_transport_t can(
        tr::mem::make_poly<tr::net::twai_link_t>(tr::mem::net_source(),
                                                 tr::net::twai_link_config_t{.wait = &wait}),
        can_config);
    // WebSocket: core's server and client on the same module (#2152, #2816: both on lwIP's
    // sockets).
    tr::net::ws_server_transport_t ws_server(80, tr::net::ws_server_config_t{.wait = &wait});
    tr::net::ws_client_transport_t ws_client("192.0.2.1", 80,
                                             tr::net::ws_client_config_t{.wait = &wait});

    // Declared after the links, so it is destroyed first and never outlives one.
    tr::net::fwd_router_t router(graph);
    const bool attached = router.attach_link("can", can) && router.attach_link("ws", ws_server) &&
                          router.attach_link("wsc", ws_client);
    static_cast<void>(attached);
}
