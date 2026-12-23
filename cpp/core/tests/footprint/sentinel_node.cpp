/**
 * @file
 * @brief The Cortex-M0 footprint sentinel's fixed workload — the "required modules" a minimum-
 *        feature (P0) libtracer node links: the L0/L1 substrate (bounded pool backend +
 *        segment/view/rope), the L2/L3 wire codec (frame encode, the in-place reader, the ADR-0041
 * terminus arena decode), and L4 addressing (canonical PATH validation).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * No graph runtime, no transports, no threads — the surface
 * docs/spec/v1.md §3.1 guarantees an MCU can carry.
 *
 * This is a *fixture*, not a demo: it is cross-compiled bare-metal
 * (arm-none-eabi, -Os -fno-exceptions -fno-rtti, the single-threaded node fragment
 * in cpp/core/tests/footprint/config), linked,
 * stripped, and its flash footprint gated at <= 16 KiB by
 * tools/cortexm0_footprint.py (ADR-0047 §5). Keep it stable: because the same
 * workload re-measures on every change, a size delta reflects a change in the
 * required modules, not a change here. It exercises each required entry point
 * so --gc-sections keeps the genuinely-reachable code and nothing else.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory_resource>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_pool.hpp"
// The packed PATH grammar (RFC-0018). Header-only and included DIRECTLY: the three
// headers that pull it in transitively — `key_view.hpp`, `child_registry.hpp`,
// `fwd_frame_view.hpp` — are graph and net-plane surfaces this P0 fixture deliberately
// does not link, so nothing else in the required-module set declares
// `wire::emit_path_segment`. It adds no translation unit to `REQUIRED_MODULES`.
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/tlv_arena.hpp"
#include "libtracer/core/view.hpp"

namespace {

/** @brief The MCU backend of record (ADR-0016): a caller-owned static slab, no heap. */
alignas(std::max_align_t) std::array<std::byte, 4096> g_slab{};

/** @brief Fold bytes into an accumulator so the optimizer cannot elide the work above. */
std::uint32_t fold(std::uint32_t acc, std::span<const std::byte> bytes) noexcept {
    for (const std::byte b : bytes) acc = acc * 131u + static_cast<std::uint8_t>(b);
    return acc;
}

std::vector<std::byte> to_bytes(std::string_view s) {
    const auto* p = reinterpret_cast<const std::byte*>(s.data());
    return std::vector<std::byte>(p, p + s.size());
}

}  // namespace

int main() {
    using namespace tr;
    std::uint32_t acc = 0;

    // Substrate: a bounded pool over the static slab (alloc-or-nullptr, no heap).
    mem::pool_t pool(g_slab, 256);

    // Wire: build "/sensor/temp" as a PATH TLV with a packed segment-record body
    // (RFC-0018 — the addressing shape §3.1.2 places in .rodata on a real node),
    // encode it, key it. path_key returns an optional since #681 (a body that does not
    // tile into literal records is rejected rather than keyed); the branch is what an
    // MCU caller actually links, so the fixture takes it rather than asserting it away.
    std::vector<std::byte> packed_path;
    for (const std::string_view seg : {std::string_view{"sensor"}, std::string_view{"temp"}})
        (void)wire::emit_path_segment(packed_path, seg);
    wire::tlv_t root;
    root.type = wire::type_t::PATH;  // packed body, PL = 0 (RFC-0018)
    root.payload = std::span<const std::byte>(packed_path);
    const std::vector<std::byte> bytes = wire::encode(root);
    acc = fold(acc, bytes);

    // Wire: the in-place reader (validate once, walk the children — no tree, no heap; #1829
    // retired the owning vector-tree decode) and the terminus arena decode (a flat pre-order
    // array over borrowed spans, drawn from a fixed bump_source_t over a stack buffer (#588 —
    // nothrow, so exhaustion rejects instead of throwing) — no per-node heap; ADR-0041 /
    // ADR-0039 §3).
    if (const auto node = wire::tlv_node_t::over(bytes, mem::null_source()); node) {
        for (const wire::tlv_node_t child : node->children()) acc = fold(acc, child.bytes());
        if (const auto key = wire::path_key(*node); key) acc = fold(acc, *key);
    }
    alignas(std::max_align_t) std::array<std::byte, 512> arena_buf{};
    mem::bump_source_t mr(arena_buf);
    if (const auto arena = wire::decode_into(bytes, mr); arena) {
        acc += static_cast<std::uint32_t>(arena->size());
    }

    // Substrate + L1: copy the frame into a pool segment, window it with a view,
    // scatter it as a two-link rope, then flatten back through the pool (never
    // the default heap backend — MCU nodes have none).
    if (view::segment_t* seg = pool.alloc(bytes.size())) {
        view::segment_ptr_t owner = view::segment_ptr_t::adopt(seg);
        std::memcpy(owner->bytes.data(), bytes.data(), bytes.size());
        const view::view_t whole = view::view_t::over(owner);
        const std::size_t mid = bytes.size() / 2;
        view::rope_t rope(whole.subview(0, mid));
        rope.append(whole.subview(mid, bytes.size() - mid));
        const view::view_t flat = rope.flatten(pool);
        acc = fold(acc, flat.bytes());
        acc += static_cast<std::uint32_t>(rope.link_count());
    }

    // The MCU default root (#1783): a segment from the process-default backend, which on this
    // build draws from the static arena's value sub-pool (`kArenaBytes` in the config
    // fragment), never from a heap.
    if (view::segment_ptr_t seg = view::heap_alloc(bytes.size()); seg) {
        std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
        acc = fold(acc, seg->bytes);
    }

    // Addressing: validate a canonical path (the init-time registration path,
    // §3.1.3) — the size/depth limits enforced once, off the hot path.
    if (const auto p = graph::path_t::parse("/sensor/temp"); p) acc += 1u;

    return static_cast<int>(acc & 0x7f);
}
