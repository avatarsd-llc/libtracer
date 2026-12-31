/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief ONE CONCEPT — a node with no OS: one graph and one UDP link, run from the application's
 *        main loop on lwIP with `NO_SYS` 1.
 *
 * libtracer starts nothing and waits for nothing. Each turn of the loop feeds lwIP, delivers what
 * arrived, does the application's own work, and sleeps until the next interrupt.
 */
#include <lwip/init.h>
#include <lwip/netif.h>
#include <lwip/timeouts.h>

#include <cstdint>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/udp/transport_udp.hpp"

namespace {

/** @brief The node's UDP port. */
constexpr std::uint16_t kPort = 47300;

}  // namespace

int main() {
    lwip_init();

    static tr::graph::graph_t graph;
    static tr::net::fwd_router_t router(graph);
    (void)graph.register_vertex(tr::graph::path_t("/sensor/temp"), tr::graph::role_t::STORED_VALUE);

    // The node's one wait module: the link puts its socket on it and starts no thread.
    static tr::net::wait_module_t wait;
    tr::net::udp_config_t config;
    config.wait = &wait;
    // No peer named: the link answers whoever wrote to it first.
    static tr::net::udp_transport_t udp(kPort, "", 0, config);
    if (!udp.ok() || !router.attach_link("host", udp)) return 1;

    for (;;) {
        netif_poll_all();        // what the interfaces received, into lwIP
        sys_check_timeouts();    // lwIP's own timers, from the application's clock
        (void)wait.run_once(0);  // every ready socket, delivered to the graph
        // The application's own work goes here: read a pin, write a vertex.
        __asm__ volatile("wfi");  // until the next interrupt: the tick, or a frame
    }
}
