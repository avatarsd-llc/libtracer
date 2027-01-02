/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief The first program: a vertex, a write, a read, the memory it came from, and a second
 *        node that sees the value across a link. Page: docs/examples/first.md.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/transport.hpp"

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t;

// A value is one VALUE TLV: type 0x01, opt 0x00, length 4 (u16, little-endian), then a u32.
// These eight bytes are what a vertex stores and what crosses a link.
constexpr std::array<std::byte, 8> value_of(std::uint8_t v) {
    return {std::byte{0x01}, std::byte{0}, std::byte{4}, std::byte{0},
            std::byte{v},    std::byte{0}, std::byte{0}, std::byte{0}};
}

// An in-process link: what one end sends, the other end receives, on the caller's thread.
class wire_t final : public tr::net::transport_t {
   public:
    using tr::net::transport_t::send;
    wire_t* peer = nullptr;
    void send(std::span<const std::byte> frame) override { peer->rx_.deliver_borrowed(frame); }
};

int example_main() {
    // 1. Memory. Each node draws from one buffer of its own; reaching its end is a value.
    alignas(std::max_align_t) static std::array<std::byte, 16384> slab_a{}, slab_b{};
    static std::array<tr::mem::size_class_t, 16> classes_a{}, classes_b{};
    static tr::mem::pool_source_t<> mem_a{slab_a, classes_a}, mem_b{slab_b, classes_b};

    // 2. A node is a graph. Create a vertex; the handle is what later calls use.
    graph_t node_a(mem_a);
    const auto temp = node_a.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

    // 3. Write it. The bytes are copied once, into a block from node A's buffer.
    const auto v21 = tr::view::over_bytes(value_of(21), node_a.value_backend());
    if (!v21 || !node_a.write(temp, *v21)) return 1;

    // 4. Read it. The result refers to the stored value; nothing is copied.
    const auto got = node_a.read(temp);
    if (!got) return 1;
    std::printf("node A: /sensor/temp = %u\n", unsigned((*got)->only().bytes()[4]));

    // 5. What did that cost?
    const tr::mem::source_stats_t s = mem_a.stats();
    std::printf("node A: %zu of %zu bytes carved, %zu refused\n", s.in_use, s.capacity, s.refused);

    // 6. A second node, and a link between them. Each router names the link by where it leads.
    graph_t node_b(mem_b);
    const auto mirror = node_b.register_vertex(path_t("/mirror/temp"), role_t::STORED_VALUE);
    tr::net::fwd_router_t router_a(node_a, tr::net::boot_epoch_t{1}),
        router_b(node_b, tr::net::boot_epoch_t{1});
    wire_t a_to_b, b_to_a;
    a_to_b.peer = &b_to_a;
    b_to_a.peer = &a_to_b;
    if (!router_a.attach_link("b", a_to_b) || !router_b.attach_link("a", b_to_a)) return 1;

    // 7. Node B is now /b in node A's address space. Deliver every write of A's vertex to B.
    if (!node_a.subscribe(path_t("/sensor/temp"), path_t("/b/mirror/temp"))) return 1;
    const auto v22 = tr::view::over_bytes(value_of(22), node_a.value_backend());
    if (!v22 || !node_a.write(temp, *v22)) return 1;

    const auto seen = node_b.read(mirror);
    if (!seen) return 1;
    std::printf("node B: /mirror/temp = %u\n", unsigned((*seen)->only().bytes()[4]));
    return (*seen)->only().bytes()[4] == std::byte{22} ? 0 : 1;
}
