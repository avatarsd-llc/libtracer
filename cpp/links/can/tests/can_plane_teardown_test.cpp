/**
 * @file
 * @brief A plane holding a CAN connection is torn down with no CAN thread anywhere (#3384).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A CAN link that read on a thread of its own could be inside a router frame when the plane
 * that owns it was destroyed. Under `reclaim_strict_t` the plane's destruction does not wait
 * for such a frame (that policy rules out a second thread), so the router freed the
 * receiver's context under the thread. Here the `can` factory is given the test's wait
 * module: the plane's CAN link reads only inside `run_once`, on the test's thread, and the
 * plane and its router are destroyed with frames still queued in the kernel, which no thread
 * can deliver. The sanitizer legs check that nothing touches freed memory.
 *
 * On a build without link threads (`%tr::net::kLinkThreads`, any build bound to
 * `reclaim_strict_t`), a SocketCAN link given no module, and a connection the factory builds
 * with none, are refused.
 *
 * Needs the kernel `vcan` module; ctest runs it through vcan_private_ns.sh, and it self-skips
 * where no vcan0 can be bound, as transport_can_vcan_test does.
 */

#include <cstddef>
#include <cstdio>
#include <memory>
#include <string_view>
#include <vector>

#include "libtracer/can/transport_can.hpp"
#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"

namespace {

using tr::graph::path_t;
using tr::net::wait_module_t;
using tr::testing::check;

/** @brief Drive @p io on this thread until @p done holds. Each pass waits for a socket event
 *         and nothing else, so a step that never comes is caught by the test's ctest timeout,
 *         not by a clock of the test's own. */
template <class Done>
void pump(wait_module_t& io, Done done) {
    while (!done()) (void)io.run_once(wait_module_t::kWaitForever);
}

/** @brief A plane on @p g and @p router with the `can` kind, its factory given @p wait. */
std::unique_ptr<tr::net::transport_vertex_t> can_plane(tr::graph::graph_t& g,
                                                       tr::net::fwd_router_t& router,
                                                       wait_module_t* wait) {
    auto net = std::make_unique<tr::net::transport_vertex_t>(
        g, router, "/net", &tr::mem::net_backend(), tr::net::slim_net_t{});
    net->register_transport_type("can", tr::net::can_transport_factory(nullptr, nullptr, wait));
    check(net->register_module("can", "can", tr::net::conn_role_t::DIAL).has_value(),
          "the can module is declared");
    return net;
}

/** @brief Ask the plane on @p g for CAN connection `bus` as node 1 on vcan0. */
tr::graph::result_t<void> create_bus(tr::graph::graph_t& g) {
    tr::net::conn_spec_t spec("bus");
    spec.kind("can").text("ifname", "vcan0").u16("node", 1);
    return g.write(path_t("/net/can/conn"), spec.view());
}

/** @brief Whether connection `bus` of @p net has heard peer @p name. */
bool heard(const tr::net::transport_vertex_t& net, std::string_view name) {
    struct ask_t {
        std::string_view name;
        bool found = false;
    } ask{name};
    (void)net.with_link(
        "net/can/bus",
        [](void* c, tr::net::transport_t& link) {
            auto* const a = static_cast<ask_t*>(c);
            if (tr::net::bus_link_t* const bus = link.bus())
                bus->enumerate_peers(
                    [a](std::string_view p) { a->found = a->found || p == a->name; });
        },
        &ask);
    return ask.found;
}

/** @brief The plane's CAN link reads on the test's thread, and the plane and the router go
 *         with frames still queued for it: no thread is left that could deliver them. */
void teardown_with_frames_queued(wait_module_t& io) {
    tr::graph::graph_t g;
    auto router = std::make_unique<tr::net::fwd_router_t>(g);
    auto net = can_plane(g, *router, &io);
    check(create_bus(g).has_value(), "the plane makes a CAN connection on the module");

    auto link = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                              std::size_t{0}, &io);
    tr::net::can_transport_t peer(std::move(link),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "peer"});
    const std::vector<std::byte> frame(20, std::byte{0x5A});
    peer.send(frame);
    pump(io, [&] { return heard(*net, "n2"); });
    check(heard(*net, "n2"), "the plane's CAN link read the peer on the test's thread");

    // Queued in the kernel for the plane's socket, and never read: nothing drives the module
    // until the plane, the router and the graph are gone.
    peer.send(frame);
    peer.send(frame);
    net.reset();
    router.reset();
    // The plane's destruction collected its CAN link, which left the module: a pass now
    // finds the queued frames on no source and dispatches nothing that could reach the
    // freed router. Under the sanitizer legs a read of freed memory fails the run here.
    (void)io.run_once(0);
    std::printf("  the plane and its router went with frames queued and no CAN thread\n");
}

/** @brief On a build without link threads a SocketCAN link needs the node's module. */
void no_module_is_refused() {
    if constexpr (!tr::net::kLinkThreads) {
        auto link = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0");
        check(!link->ok(), "a SocketCAN link given no wait module is refused (ok() false)");
        tr::graph::graph_t g;
        tr::net::fwd_router_t router(g);
        auto net = can_plane(g, router, nullptr);
        const tr::graph::result_t<void> made = create_bus(g);
        check(!made.has_value() && made.error() == tr::graph::status_t::TRANSPORT_DOWN,
              "a CAN connection whose factory has no wait module is refused, TRANSPORT_DOWN");
    }
}

}  // namespace

int main() {
    std::printf("can_plane_teardown (#3384):\n");
    wait_module_t io;
    check(io.ok(), "the test's wait module opened");
    auto probe = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                               std::size_t{0}, &io);
    if (!probe->ok()) {
        std::printf("  [SKIP] vcan0 unavailable (no kernel CAN here)\n");
        return 0;
    }
    probe.reset();
    teardown_with_frames_queued(io);
    no_module_is_refused();
    return tr::testing::summary("can_plane_teardown");
}
