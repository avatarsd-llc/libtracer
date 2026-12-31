/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The baremetal platform's check on a Cortex-M: the seam contract suites, a frame each way
 *        over the tcp link, and a value written on one node arriving on another over the udp link,
 *        both ends on one main loop. The exit code, which semihosting reports, is the number of
 *        suites that failed.
 */
#include <lwip/netif.h>
#include <lwip/sys.h>
#include <lwip/timeouts.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "test_support.hpp"

extern "C" void initialise_monitor_handles();
int seam_contract_main();  // cpp/platform/blocks/contract/tests/seam_contract_test.cpp
int thread_id_main();      // cpp/platform/blocks/contract/tests/thread_id_test.cpp

namespace {

using tr::testing::check;

/** @brief One whole frame: a VALUE TLV of four bytes. */
constexpr std::array<std::byte, 8> kFrame = {std::byte{0x01}, std::byte{0}, std::byte{4},
                                             std::byte{0},    std::byte{1}, std::byte{2},
                                             std::byte{3},    std::byte{4}};

/** @brief Counts the frames that arrive as they were sent. */
struct sink_t {
    int whole = 0;
    void operator()(std::span<const std::byte> frame) {
        if (std::ranges::equal(frame, kFrame)) ++whole;
    }
};

/** @brief Turn the main loop until @p done holds, for up to 2 s; @p again runs every 20 ms. */
template <class Again, class Done>
bool turn_until(tr::net::wait_module_t& wait, Again again, Done done) {
    const std::uint32_t start = sys_now();
    std::uint32_t next = start;
    while (!done() && sys_now() - start < 2000) {
        if (sys_now() - next < 20000) {
            again();
            next += 20;
        }
        netif_poll_all();
        sys_check_timeouts();
        (void)wait.run_once(0);
        __asm__ volatile("wfi");
    }
    return done();
}

/** @brief The tcp link: a frame each way, offered again until the dial is up. */
void tcp_carries_frames(tr::net::wait_module_t& wait) {
    tr::net::tcp_config_t config;
    config.wait = &wait;
    tr::net::tcp_transport_t node(47301, config);
    tr::net::tcp_transport_t peer("127.0.0.1", 47301, config);
    sink_t at_node;
    sink_t at_peer;
    node.set_receiver(at_node);
    peer.set_receiver(at_peer);
    // A dialler goes on the wait once its owner has wired it.
    check(node.ok() && peer.start_receiving(), "tcp: one end listens and the other dials");
    check(turn_until(
              wait, [&] { peer.send(kFrame); }, [&] { return at_node.whole != 0; }),
          "tcp: a frame crosses");
    check(turn_until(
              wait, [&] { node.send(kFrame); }, [&] { return at_peer.whole != 0; }),
          "tcp: ... and one comes back");
}

/** @brief The udp link under two whole nodes: a write on one is delivered on the other. */
void udp_joins_two_nodes(tr::net::wait_module_t& wait) {
    using tr::graph::path_t;
    using tr::graph::role_t;
    tr::graph::graph_t node_a;
    tr::graph::graph_t node_b;
    tr::net::fwd_router_t router_a(node_a);
    tr::net::fwd_router_t router_b(node_b);
    const auto temp = node_a.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)node_b.register_vertex(path_t("/mirror/temp"), role_t::STORED_VALUE);
    sink_t at_b;
    auto on_mirror = [&](const tr::graph::value_t& v) { at_b(v.only().bytes()); };
    check(node_b.subscribe(path_t("/mirror/temp"), on_mirror).has_value(), "udp: B listens");

    tr::net::udp_config_t config;
    config.wait = &wait;
    tr::net::udp_transport_t link_b(47300, "", 0, config);
    tr::net::udp_transport_t link_a(0, "127.0.0.1", 47300, config);
    check(link_a.ok() && link_b.ok() && router_a.attach_link("b", link_a) &&
              router_b.attach_link("a", link_b),
          "udp: two nodes are linked");
    check(node_a.subscribe(path_t("/sensor/temp"), path_t("/b/mirror/temp")).has_value(),
          "udp: A's vertex delivers to B's");
    const auto value = tr::view::over_bytes(kFrame, node_a.value_backend());
    check(value && node_a.write(temp, *value).has_value(), "udp: a write on A");
    check(turn_until(wait, [] {}, [&] { return at_b.whole == 1; }), "udp: ... arrives on B");
}

int links_main() {
    static tr::net::wait_module_t wait;
    tcp_carries_frames(wait);
    udp_joins_two_nodes(wait);
    return tr::testing::summary("links");
}

}  // namespace

/** @brief The chip's generator, which QEMU's board does not have. */
extern "C" int _getentropy(void* out, std::size_t size) {
    std::generate_n(static_cast<std::uint8_t*>(out), size,
                    [] { return static_cast<std::uint8_t>(board_random()); });
    return 0;
}

int main() {
    initialise_monitor_handles();
    const int contract = seam_contract_main();  // first: it starts lwIP
    const int thread_id = thread_id_main();
    const int links = links_main();
    return (contract != 0 ? 1 : 0) + (thread_id != 0 ? 1 : 0) + (links != 0 ? 1 : 0);
}
