/**
 * @file
 * @brief #3093: the link I/O pool behind `tr::mem::io_source()` on a static-arena build with
 *        `config_t::kLinkIoBytes` set.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Linked against the `cpp/core/tests/link_io_pool` copy of the core only: a 64 KiB arena whose
 * front 4 KiB is the pool, in power-of-two classes from 64 B to 4 KiB. It pins the bound (the
 * pool hands out exactly its bytes, then refuses, counted), same-class reuse, and the pool's
 * behaviour across classes as it is today: a block stays in the class it was carved for, so
 * once the region is carved a draw of another class is refused even with every block free.
 * A link's default `io` is this pool, and the default root still serves values beside it.
 */

#include <cstddef>
#include <vector>

#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/transport.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

static_assert(!tr::mem::kSlabPool && !tr::mem::kHeapRoot && tr::mem::kLinkIoBytes == 4096,
              "link_io_pool_test links only the link_io_pool preset");

constexpr std::size_t kAlign = alignof(std::max_align_t);

/** @brief The pool is its own source, and the default of a link's `io`. */
void pool_is_the_default() {
    tr::mem::block_source_t& io = tr::mem::io_source();
    check(&io != &tr::mem::net_source(), "io_source() is a pool of its own, not the net sub-pool");
    const tr::net::link_memory_t memory{};
    check(memory.io == &io, "a link's default io is io_source()");
    check(&memory.io_or_default() == &io, "io_or_default() is io_source()");
    void* const value = tr::mem::value_source().try_alloc(1024, kAlign);
    check(value != nullptr, "the default root still serves a value beside the pool");
    if (value != nullptr) tr::mem::value_source().release(value, 1024, kAlign);
}

/** @brief The bound, a counted refusal, same-class reuse, and no reuse across classes. */
void bound_reuse_and_classes() {
    tr::mem::block_source_t& io = tr::mem::io_source();
    const std::size_t refused0 = io.stats().refused;

    // The bound: 64 B blocks until the pool refuses. The region is 64-aligned, so it holds
    // exactly kLinkIoBytes / 64 of them with no padding.
    std::vector<void*> blocks;
    for (void* p = io.try_alloc(64, kAlign); p != nullptr; p = io.try_alloc(64, kAlign)) {
        blocks.push_back(p);
    }
    check(blocks.size() == tr::mem::kLinkIoBytes / 64, "the pool holds exactly its bytes");
    tr::mem::source_stats_t s = io.stats();
    check(s.refused == refused0 + 1, "the draw past the bound is refused and counted");
    check(s.largest_refused >= 64, "largest_refused records the refused draw");
    check(s.in_use == tr::mem::kLinkIoBytes && s.peak == tr::mem::kLinkIoBytes,
          "in_use and peak reach the pool's bytes");

    // Same-class reuse: a released block serves the next draw of its class.
    void* const freed = blocks.back();
    io.release(freed, 64, kAlign);
    void* const again = io.try_alloc(40, kAlign);
    check(again == freed, "a released 64 B block serves the next draw of its class");
    blocks.back() = again;

    for (void* p : blocks) io.release(p, 64, kAlign);
    check(io.stats().in_use == 0, "every block returned");

    // Across classes, as the pool is today: the region is carved into 64 B blocks, all free,
    // and a 128 B draw is still refused, because blocks never merge into a larger class.
    void* const wide = io.try_alloc(128, kAlign);
    check(wide == nullptr, "a 128 B draw is refused with only free 64 B blocks (no merging)");
    s = io.stats();
    check(s.refused == refused0 + 2, "that refusal is counted");
    check(s.largest_refused >= 128, "largest_refused records the 128 B draw");

    // A draw wider than the pool is refused, counted.
    check(io.try_alloc(tr::mem::kLinkIoBytes + 1, kAlign) == nullptr,
          "a draw wider than the pool is refused");
    check(io.stats().refused == refused0 + 3, "that refusal is counted");

    // The free 64 B blocks still serve their own class.
    void* const narrow = io.try_alloc(64, kAlign);
    check(narrow != nullptr, "a 64 B draw is served from the free list");
    if (narrow != nullptr) io.release(narrow, 64, kAlign);
}

}  // namespace

int main() {
    pool_is_the_default();
    bound_reuse_and_classes();
    return tr::testing::summary("link_io_pool");
}
