/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief ONE CONCEPT — size a node's pool from its own block shapes, so no block has a header.
 *
 * A platform allocator charges every block a header. `tr::mem::pool_source_t` charges none,
 * because every block goes back with its size. What it needs instead is a slab big enough for
 * the peak count of each shape. This example measures those counts, adds them up, and runs the
 * same node again inside exactly that slab:
 *
 *   slab = sum over the shapes of (peak blocks alive x block size)
 *
 * The counts belong to one build on one target. Run the first pass on the node you ship.
 *
 * Runs under ctest as `example_mem_exact_pool`; returns non-zero on any failed check.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <span>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"

using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t;

namespace {

/** @brief Report expectation @p what and record a failure on @p ok. */
void check(bool& ok, bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    ok = ok && cond;
}

/** @brief One block shape, and how many blocks of it are, and at most were, alive. */
struct shape_t {
    std::size_t bytes = 0;
    std::size_t align = 0;
    std::size_t live = 0;
    std::size_t peak = 0;
};

/** @brief The measuring source: the platform heap, with a census per block shape. */
class shape_census_t final : public tr::mem::block_source_t {
   public:
    shape_census_t() noexcept : block_source_t("census") {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        shape_t* const s = shape_of(bytes, align);
        void* const p = s != nullptr ? tr::mem::heap_source().try_alloc(bytes, align) : nullptr;
        if (p != nullptr) s->peak = std::max(s->peak, ++s->live);
        return p;
    }

    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        --shape_of(bytes, align)->live;
        tr::mem::heap_source().release(p, bytes, align);
    }

    /** @brief The shapes seen so far. */
    [[nodiscard]] std::span<const shape_t> shapes() const noexcept { return {shapes_.data(), n_}; }

   private:
    /** @brief The entry for this shape, widened as the pool widens it: a free block holds a link.
     */
    [[nodiscard]] shape_t* shape_of(std::size_t bytes, std::size_t align) noexcept {
        bytes = std::max(bytes, sizeof(void*));
        align = std::max(align, alignof(void*));
        for (std::size_t i = 0; i < n_; ++i)
            if (shapes_[i].bytes == bytes && shapes_[i].align == align) return &shapes_[i];
        if (n_ == shapes_.size()) return nullptr;
        shapes_[n_] = shape_t{bytes, align};
        return &shapes_[n_++];
    }

    std::array<shape_t, 32> shapes_{};
    std::size_t n_ = 0;
};

constexpr int kChildren = 20;

/** @brief The node: @ref kChildren plain children, each written twice with a 4-byte value. */
[[nodiscard]] bool run_node(tr::mem::block_source_t& mem) {
    // A 4-byte VALUE TLV: type 0x01, opt 0x00, length 4 (u16, little-endian), payload.
    constexpr std::array record{std::byte{0x01}, std::byte{0}, std::byte{4}, std::byte{0},
                                std::byte{1},    std::byte{2}, std::byte{3}, std::byte{4}};
    graph_t g(mem);
    for (int i = 0; i < kChildren; ++i) {
        char text[24];
        std::snprintf(text, sizeof text, "/node/c%02d", i);
        const auto path = path_t::parse(text, g.table_source());
        if (!path) return false;
        const auto v = g.try_register_vertex(*path, role_t::STORED_VALUE);
        if (!v) return false;
        // The second write draws its block before the first value's goes back.
        for (int round = 0; round < 2; ++round) {
            const auto value = tr::view::over_bytes(record, g.value_backend());
            if (!value || !g.write(*v, *value)) return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    bool ok = true;

    // Pass 1: measure. The heap serves the node, and the census keeps each shape's peak.
    shape_census_t census;
    check(ok, run_node(census), "the node came up on the measuring source");
    std::size_t align = alignof(void*);
    for (const shape_t& s : census.shapes()) align = std::max(align, s.align);
    std::size_t room = 0;
    std::printf("%8s %6s %6s\n", "bytes", "align", "peak");
    for (const shape_t& s : census.shapes()) {
        std::printf("%8zu %6zu %6zu\n", s.bytes, s.align, s.peak);
        room +=
            s.peak * ((s.bytes + align - 1) / align * align);  // room for the next block's align
    }
    std::printf("%d children: %zu shapes, %zu bytes\n", kChildren, census.shapes().size(), room);

    // Pass 2: the same node in a slab of exactly that size, with one class slot per shape.
    // A shipped node writes the two measured numbers down as the sizes of these arrays.
    alignas(std::max_align_t) static std::array<std::byte, 16384> slab{};
    static std::array<tr::mem::size_class_t, 32> classes{};
    check(ok, room <= slab.size(), "the measured size fits this example's array");
    if (!ok) return 1;
    tr::mem::pool_source_t<> pool{std::span(slab).first(room),
                                  std::span(classes).first(census.shapes().size())};
    check(ok, run_node(pool), "the same node came up inside the measured slab");
    check(ok, pool.refused() == 0, "nothing was refused: the slab is large enough");
    check(ok, pool.overflowed() == 0, "every shape found a class slot: every block recycles");
    std::printf("pool: %zu of %zu bytes carved, %zu class slots\n", pool.used(), room,
                pool.classes_used());
    return ok ? 0 : 1;
}
