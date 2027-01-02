/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief ONE CONCEPT — a node on an STM32 under FreeRTOS: one graph, a TCP listener on lwIP and a
 *        CAN link on the chip's own controller.
 *
 * The TCP link runs no task of its own: a node names its wait module, and an application task
 * drives it. The CAN link takes the controller CubeMX configured, and starts one task that
 * delivers what the interrupt queued. Compile-only: CI builds this image for an STM32H743 and an
 * STM32F407, and nothing has run it on a board.
 */

#include "main.h"

#include <cstdint>
#include <utility>

#include "app_can.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/can/transport_can.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "lwip/tcpip.h"

tr::net::stm32_can_link_t* g_can = nullptr;

namespace {

/** @brief The node's TCP port. */
constexpr std::uint16_t kPort = 47301;

/** @brief The node, on a task of its own that then drives its sockets. */
void node_task(void*) {
    static tr::graph::graph_t graph;
    static tr::net::fwd_router_t router(graph, tr::net::boot_epoch_t{1});
    static tr::net::wait_module_t wait;
    (void)graph.register_vertex(tr::graph::path_t("/sensor/temp"), tr::graph::role_t::STORED_VALUE);

    tr::net::tcp_config_t tcp_config;
    tcp_config.wait = &wait;
    static tr::net::tcp_transport_t tcp(kPort, tcp_config);
    if (tcp.ok()) (void)router.attach_link("host", tcp);

    if (tr::net::hal_can::handle_t* const controller = can_init()) {
        auto link =
            tr::mem::make_poly<tr::net::stm32_can_link_t>(tr::mem::net_source(), *controller);
        g_can = link.get();
        tr::net::transport_can_config_t can_config;
        can_config.node = 1;
        can_config.path = "/stm32";
        // Starts the link, and with it the receive interrupt: g_can is set by now.
        static tr::net::can_transport_t can(std::move(link), can_config);
        (void)router.attach_link("can", can);
    }
    wait.run();
    vTaskDelete(nullptr);
}

}  // namespace

int main() {
    HAL_Init();
    tcpip_init(nullptr, nullptr);
    (void)xTaskCreate(&node_task, "node", 2048, nullptr, 5, nullptr);
    vTaskStartScheduler();
    for (;;) {
    }
}
