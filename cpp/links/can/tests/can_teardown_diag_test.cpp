// DIAG #3384 (does not land): the same teardown as the failing repro (run 51928051193), on
// the fixed tree. The router's bus receiver sleeps 300 ms on any thread but the main one; the
// CAN connection's factory is given the test's wait module, so delivery happens on main.
#include <atomic>
#include <cstdio>
#include <memory>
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
#include "libtracer/core/reclaim.hpp"
#include "libtracer/platform/wait.hpp"

extern std::atomic<int> g_diag3384_frames;
extern std::atomic<bool> g_diag3384_off_main;

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::printf("diag3384: reclaim policy %.*s\n",
                static_cast<int>(tr::graph::reclaim_policy_t::kName.size()),
                tr::graph::reclaim_policy_t::kName.data());
    tr::net::wait_module_t io;
    auto probe = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                               std::size_t{0}, &io);
    if (!probe->ok()) {
        std::printf("diag3384: [SKIP] no vcan0\n");
        return 0;
    }
    probe.reset();
    {
        tr::graph::graph_t g;
        auto router = std::make_unique<tr::net::fwd_router_t>(g);
        auto net = std::make_unique<tr::net::transport_vertex_t>(
            g, *router, "/net", &tr::mem::net_backend(), tr::net::slim_net_t{});
        net->register_transport_type("can", tr::net::can_transport_factory(nullptr, nullptr, &io));
        if (!net->register_module("can", "can", tr::net::conn_role_t::DIAL).has_value()) return 1;
        tr::net::conn_spec_t spec("bus");
        spec.kind("can").text("ifname", "vcan0").u16("node", 1);
        if (!g.write(tr::graph::path_t("/net/can/conn"), spec.view()).has_value()) {
            std::printf("diag3384: FAIL creating the can connection\n");
            return 1;
        }
        auto plink = tr::mem::make_poly<tr::net::socketcan_link_t>(tr::mem::net_source(), "vcan0",
                                                                   std::size_t{0}, &io);
        tr::net::can_transport_t peer(std::move(plink),
                                      {0, 2, tr::net::can::can_frame_mode_t::CLASSIC, "peer"});
        const std::vector<std::byte> frame(20, std::byte{0x5A});
        peer.send(frame);
        while (g_diag3384_frames.load() == 0) (void)io.run_once(tr::net::wait_module_t::kWaitForever);
        std::printf("diag3384: a frame reached the router's bus receiver; queueing more, then "
                    "destroying the plane and the router\n");
        peer.send(frame);
        peer.send(frame);
        net.reset();
        router.reset();
        for (int i = 0; i < 8; ++i) (void)io.run_once(0);
        std::printf("diag3384: plane and router destroyed; the graph goes next\n");
    }
    const bool ok = !g_diag3384_off_main.load();
    std::printf("diag3384: %s: the router's receiver ran %s\n", ok ? "PASS" : "FAIL",
                ok ? "only on the main thread" : "on another thread");
    return ok ? 0 : 1;
}
