/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief Ladder step 1, in-process publish and subscribe: a callback on a vertex, a second
 *        vertex as a subscription target, and unsubscribe. Page: docs/examples/ladder-pubsub.md.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t, tr::graph::value_t;

// The same eight-byte VALUE TLV as the first program: type 0x01, length 4, a u32.
constexpr std::array<std::byte, 8> value_of(std::uint8_t v) {
    return {std::byte{0x01}, std::byte{0}, std::byte{4}, std::byte{0},
            std::byte{v},    std::byte{0}, std::byte{0}, std::byte{0}};
}

// The u32's low byte, from a stored or delivered value.
unsigned reading(const value_t& v) { return unsigned(v.only().bytes()[4]); }

int example_main() {
    graph_t g;
    const auto temp = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    const auto display = g.register_vertex(path_t("/display/temp"), role_t::STORED_VALUE);

    // 1. A callback. It runs inside write(), on the writer's thread, once per write.
    int deliveries = 0;
    auto on_temp = [&](const value_t& v) {
        ++deliveries;
        std::printf("callback: /sensor/temp = %u\n", reading(v));
    };
    const auto sub = g.subscribe(path_t("/sensor/temp"), on_temp);
    if (!sub) return 1;

    // 2. A vertex as the target. Delivery is a write to /display/temp; nothing is copied.
    if (!g.subscribe(path_t("/sensor/temp"), path_t("/display/temp"))) return 1;

    for (const std::uint8_t c : {std::uint8_t{20}, std::uint8_t{21}}) {
        const auto v = tr::view::over_bytes(value_of(c), g.value_backend());
        if (!v || !g.write(temp, *v)) return 1;
    }
    const auto shown = g.read(display);
    if (!shown) return 1;
    std::printf("/display/temp = %u\n", reading(**shown));

    // 3. Unsubscribe the callback. The next write still reaches /display/temp.
    if (!g.unsubscribe(*sub)) return 1;
    const auto v = tr::view::over_bytes(value_of(22), g.value_backend());
    if (!v || !g.write(temp, *v)) return 1;
    const auto after = g.read(display);
    if (!after) return 1;
    std::printf("after unsubscribe: %d callbacks, /display/temp = %u\n", deliveries,
                reading(**after));
    return deliveries == 2 && reading(**after) == 22 ? 0 : 1;
}
