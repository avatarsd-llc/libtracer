/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief Ladder step 3, a memory source: give a node a small buffer, fill it until it refuses,
 *        and read the census. Page: docs/examples/ladder-memory.md.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/status.hpp"

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t, tr::graph::status_t;

// A 256-byte VALUE TLV: type 0x01, opt 0x00, length 252 (u16, little-endian), payload.
constexpr std::array<std::byte, 256> record_of(std::uint8_t fill) {
    std::array<std::byte, 256> r{};
    r[0] = std::byte{0x01};
    r[2] = std::byte{252};
    for (std::size_t i = 4; i < r.size(); ++i) r[i] = std::byte{fill};
    return r;
}

int example_main() {
    // 1. The node's whole budget: 8 KiB, and 16 free lists to recycle blocks by size.
    alignas(std::max_align_t) static std::array<std::byte, 8192> slab{};
    static std::array<tr::mem::size_class_t, 16> classes{};
    static tr::mem::pool_source_t<> mem{slab, classes};
    graph_t g(mem);

    // 2. Fill it: one new vertex and one 256-byte value per round, until a step refuses.
    //    Every step that needs memory says no by value. None of them aborts or throws.
    int stored = 0;
    const char* step = nullptr;
    status_t why{};  // set when a step refuses
    for (;; ++stored) {
        char text[24];
        std::snprintf(text, sizeof text, "/log/%d", stored);
        // A path parsed with the node's table source keeps its block in the node's buffer.
        const auto path = path_t::parse(text, g.table_source());
        if (!path) {
            step = "parse";
            why = path.error();
            break;
        }
        const auto v = g.try_register_vertex(*path, role_t::STORED_VALUE);
        if (!v) {
            step = "register";
            why = v.error();
            break;
        }
        const auto value = tr::view::over_bytes(record_of(std::uint8_t(stored)), g.value_backend());
        if (!value) {
            step = "copy the value";
            why = status_t::BACKPRESSURE;
            break;
        }
        if (const auto w = g.write(*v, *value); !w) {
            step = "write";
            why = w.error();
            break;
        }
    }
    std::printf("stored %d values; round %d refused at '%s': %s\n", stored, stored + 1, step,
                tr::graph::to_string(why));

    // 3. The census: what the buffer holds, what it refused, and the request that did not fit.
    const tr::mem::source_stats_t s = mem.stats();
    std::printf("census: %zu of %zu bytes carved, %zu refused, largest refused %zu bytes\n",
                s.in_use, s.capacity, s.refused, s.largest_refused);

    // 4. The node still works: what is stored reads back, and nothing reached the heap.
    const auto first = g.read(path_t("/log/0"));
    if (!first) return 1;
    std::printf("/log/0 still reads back: %zu bytes\n", (*first)->total_length());
    return stored > 0 && s.refused > 0 && why == status_t::BACKPRESSURE ? 0 : 1;
}
