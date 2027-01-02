/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief Ladder step 4, two nodes over a real link: the first program's subscription, carried
 *        by UDP datagrams instead of an in-process call. Page: docs/examples/ladder-two-nodes.md.
 */

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/udp/transport_udp.hpp"

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t, tr::graph::value_t;
using tr::net::fwd_router_t, tr::net::udp_transport_t;

// The same eight-byte VALUE TLV as the first program: type 0x01, length 4, a u32.
constexpr std::array<std::byte, 8> value_of(std::uint8_t v) {
    return {std::byte{0x01}, std::byte{0}, std::byte{4}, std::byte{0},
            std::byte{v},    std::byte{0}, std::byte{0}, std::byte{0}};
}

int example_main() {
    // A build bound to reclaim_strict_t runs no link thread (#3383), and this program's links
    // wait on a thread of their own, so it has nothing to show there until it drives a wait
    // module. 77 is ctest's skip code, as SKIP_RETURN_CODE in CMakeLists.txt says.
    if constexpr (!tr::net::kLinkThreads) {
        std::puts("SKIP: own-thread link refused under strict reclaim (#3383)");
        return 77;
    }

    // 1. Two nodes, each with its router. Node B owns the vertex A will deliver to.
    graph_t node_a, node_b;
    fwd_router_t router_a(node_a, tr::net::boot_epoch_t{1}),
        router_b(node_b, tr::net::boot_epoch_t{1});
    const auto temp = node_a.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)node_b.register_vertex(path_t("/mirror/temp"), role_t::STORED_VALUE);

    // 2. B hears each value on its link's receive thread; main waits for the one it expects.
    std::mutex m;
    std::condition_variable cv;
    unsigned last = 0;
    auto on_mirror = [&](const value_t& v) {
        const std::lock_guard lock(m);
        last = unsigned(v.only().bytes()[4]);
        std::printf("node B: /mirror/temp = %u\n", last);
        cv.notify_all();
    };
    if (!node_b.subscribe(path_t("/mirror/temp"), on_mirror)) return 1;

    // 3. B listens on a port the system picks; A dials it. Each link has a receive thread.
    //    Declared last, so the links and their threads stop before anything they call into.
    udp_transport_t at_b(/*bind_port=*/0, /*peer_host=*/"", /*peer_port=*/0);
    udp_transport_t at_a(/*bind_port=*/0, "127.0.0.1", at_b.local_port());
    if (!at_a.ok() || !at_b.ok()) return 1;
    if (!router_a.attach_link("b", at_a) || !router_b.attach_link("a", at_b)) return 1;

    // 4. The first program's line, unchanged: every write of A's vertex goes to B.
    if (!node_a.subscribe(path_t("/sensor/temp"), path_t("/b/mirror/temp"))) return 1;

    for (const std::uint8_t c : {std::uint8_t{21}, std::uint8_t{22}}) {
        std::printf("node A: write /sensor/temp = %u\n", unsigned(c));
        const auto v = tr::view::over_bytes(value_of(c), node_a.value_backend());
        if (!v || !node_a.write(temp, *v)) return 1;
        // A datagram can be lost; on loopback it is not. The wait ends on arrival, and the
        // deadline only turns a lost datagram into a failed run instead of a hung one.
        std::unique_lock lock(m);
        if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return last == c; })) return 1;
    }
    return 0;
}
