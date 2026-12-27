/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief Ladder step 2, a handler vertex: a write runs the owner's code instead of being
 *        stored, and a read is computed when asked. Page: docs/examples/ladder-handler.md.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t;
using tr::graph::result_t, tr::graph::value_ref_t, tr::graph::value_t, tr::graph::write_ctx_t;

// The same eight-byte VALUE TLV as the first program: type 0x01, length 4, a u32.
constexpr std::array<std::byte, 8> value_of(std::uint8_t v) {
    return {std::byte{0x01}, std::byte{0}, std::byte{4}, std::byte{0},
            std::byte{v},    std::byte{0}, std::byte{0}, std::byte{0}};
}

// The device this vertex fronts: a heater with a setpoint and a count of commands.
struct heater_t {
    std::uint8_t setpoint = 18;
    int commands = 0;
};

// The write seam: the device acts. The value is borrowed for the call; nothing is stored.
result_t<void> heater_write(void* ctx, const value_t& in, const write_ctx_t&) {
    auto& h = *static_cast<heater_t*>(ctx);
    h.setpoint = std::to_integer<std::uint8_t>(in.only().bytes()[4]);
    ++h.commands;
    std::printf("heater: setpoint -> %u (command %d)\n", unsigned(h.setpoint), h.commands);
    return {};
}

// The read seam: the answer is computed now, from the device, and handed back as a fresh value.
result_t<value_ref_t> heater_read(void* ctx) {
    const auto& h = *static_cast<const heater_t*>(ctx);
    return value_ref_t::copy(value_of(h.setpoint));
}

int example_main() {
    heater_t heater;  // declared first, so it outlives the graph: the handlers keep its address
    graph_t g;

    tr::graph::handlers_t handlers;
    handlers.on_write = {heater_write, &heater};
    handlers.on_read = {heater_read, &heater};
    const auto sp = g.register_vertex(path_t("/heater/setpoint"), role_t::HANDLER, handlers);

    const auto before = g.read(sp);
    if (!before) return 1;
    std::printf("read: /heater/setpoint = %u\n", unsigned((*before)->only().bytes()[4]));

    const auto v = tr::view::over_bytes(value_of(21), g.value_backend());
    if (!v || !g.write(sp, *v)) return 1;

    const auto after = g.read(sp);
    if (!after) return 1;
    std::printf("read: /heater/setpoint = %u\n", unsigned((*after)->only().bytes()[4]));
    return heater.commands == 1 && heater.setpoint == 21 ? 0 : 1;
}
