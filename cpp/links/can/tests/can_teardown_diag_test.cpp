// DIAG #3384 (does not land): a plane holding a CAN connection is destroyed, and then its
// router, while the CAN link's own receive thread is inside a router frame (widened by the
// diagnostic delay in fwd_router.cpp's bus rope receiver).
#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "libtracer/can/transport_can.hpp"
#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/reclaim.hpp"

extern std::atomic<bool> g_diag3384_entered;

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::printf("diag3384: reclaim policy %.*s\n",
                static_cast<int>(tr::graph::reclaim_policy_t::kName.size()),
                tr::graph::reclaim_policy_t::kName.data());
    auto probe = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0");
    if (!probe->ok()) {
        std::printf("diag3384: [SKIP] no vcan0\n");
        return 0;
    }
    probe.reset();
    tr::graph::graph_t g;
    auto router = std::make_unique<tr::net::fwd_router_t>(g);
    auto net = std::make_unique<tr::net::transport_vertex_t>(g, *router, "/net", &tr::mem::net_backend(),
                                                             tr::net::slim_net_t{});
    net->register_transport_type("can", tr::net::can_transport_factory());
    if (!net->register_module("can", "can", tr::net::conn_role_t::DIAL).has_value()) {
        std::printf("diag3384: FAIL register_module\n");
        return 1;
    }
    tr::net::conn_spec_t spec("bus");
    spec.kind("can").text("ifname", "vcan0").u16("node", 1);
    if (!g.write(tr::graph::path_t("/net/can/conn"), spec.view()).has_value()) {
        std::printf("diag3384: FAIL creating the can connection\n");
        return 1;
    }
    std::printf("diag3384: plane holds a CAN connection on vcan0\n");

    auto plink = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0");
    tr::net::can_transport_t peer(std::move(plink),
                                  {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "peer"});
    const std::vector<std::byte> frame(20, std::byte{0x5A});
    while (!g_diag3384_entered.load()) {
        peer.send(frame);
        std::this_thread::yield();
    }
    std::printf("diag3384: the CAN thread is inside a router frame; destroying the plane\n");
    net.reset();
    std::printf("diag3384: plane destroyed; destroying the router\n");
    router.reset();
    std::printf("diag3384: router destroyed; the graph goes next\n");
    return 0;
}
