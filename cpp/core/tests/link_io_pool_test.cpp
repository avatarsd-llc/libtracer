/**
 * @file
 * @brief #3093: the link I/O pool behind `tr::mem::io_source()` on a static-arena build with
 *        `config_t::kLinkIoBytes` set.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Linked against the `cpp/core/tests/link_io_pool` copy of the core only: a 64 KiB arena whose
 * front 4 KiB is the pool, split between its size classes at build time (#3505). It pins each
 * class's bound and counted refusal, same-class reuse, and that no class takes another's
 * blocks: with every smaller class drained, the largest still hands out its whole count.
 * A link's default `io` is this pool, and the default root still serves values beside it.
 */

#include <array>
#include <cstddef>
#include <cstring>
#include <vector>

#include "libtracer/core/mem_arena.hpp"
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

/** @brief The bytes of @p counts blocks of each class. */
constexpr std::size_t bytes_of(const std::array<std::size_t, 7>& counts) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < counts.size(); ++i) n += counts[i] * tr::mem::kLinkIoClasses[i];
    return n;
}

/** @brief The split adds up to the pool for every size the Kconfig range allows. */
constexpr bool split_is_exact() {
    for (std::size_t bytes = 0; bytes <= 65536; bytes += 64)
        if (bytes_of(tr::mem::link_io_split(bytes)) != bytes) return false;
    return true;
}
static_assert(split_is_exact(), "the default split hands out every byte of the pool");
static_assert(tr::mem::kLinkIoCounts == std::array<std::size_t, 7>{4, 2, 2, 2, 2, 0, 0},
              "the default split of a 4 KiB pool");

/** @brief Every block of class @p i of the pool, drawn until it refuses. */
std::vector<void*> drain(std::size_t i) {
    tr::mem::block_source_t& io = tr::mem::io_source();
    const std::size_t bytes = tr::mem::kLinkIoClasses[i];
    std::vector<void*> blocks;
    for (void* p = io.try_alloc(bytes, kAlign); p != nullptr; p = io.try_alloc(bytes, kAlign)) {
        std::memset(p, static_cast<int>(i + 1), bytes);  // caught below if two blocks overlap
        blocks.push_back(p);
    }
    return blocks;
}

/** @brief Each class hands out exactly its own count, whatever the others have done (#3505). */
void no_class_starves_another() {
    tr::mem::block_source_t& io = tr::mem::io_source();
    const std::size_t refused0 = io.stats().refused;
    std::array<std::vector<void*>, 7> held;
    // The small classes first: each is drained and refuses, and the larger still have theirs.
    for (std::size_t i = 0; i < held.size() && tr::mem::kLinkIoCounts[i] != 0; ++i) {
        held[i] = drain(i);
        check(held[i].size() == tr::mem::kLinkIoCounts[i], "a class hands out exactly its count");
    }
    tr::mem::source_stats_t s = io.stats();
    check(s.refused == refused0 + 5, "each class's draw past its bound is refused and counted");
    check(s.largest_refused == 1024, "largest_refused records the widest refused draw");
    check(s.capacity == tr::mem::kLinkIoBytes && s.in_use == s.capacity && s.peak == s.capacity,
          "the classes add up to the pool");
    bool intact = true;
    for (std::size_t i = 0; i < held.size(); ++i)
        for (void* p : held[i])
            for (std::size_t k = 0; k < tr::mem::kLinkIoClasses[i]; ++k)
                intact = intact && static_cast<unsigned char*>(p)[k] == i + 1;
    check(intact, "no two blocks overlap");

    // One 1024 B block back: it serves its own class, and no smaller draw takes it.
    void* const freed = held[4].back();
    io.release(freed, 1024, kAlign);
    check(io.try_alloc(64, kAlign) == nullptr, "a 64 B draw does not take the free 1024 B block");
    void* const again = io.try_alloc(600, kAlign);
    check(again == freed, "a released block serves the next draw of its class");

    for (std::size_t i = 0; i < held.size(); ++i)
        for (void* p : held[i]) io.release(p, tr::mem::kLinkIoClasses[i], kAlign);
    check(io.stats().in_use == 0, "every block returned");
    const std::vector<void*> second = drain(4);
    check(second.size() == 2, "and a class serves its count again");
    for (void* p : second) io.release(p, 1024, kAlign);
}

/** @brief A draw no class holds, and one aligned past the bound, are refused and counted. */
void wide_draws_are_refused() {
    tr::mem::block_source_t& io = tr::mem::io_source();
    const std::size_t refused0 = io.stats().refused;
    check(io.try_alloc(1025, kAlign) == nullptr, "a draw wider than the largest class is refused");
    check(io.try_alloc(64, 128) == nullptr, "a draw aligned past 64 is refused");
    const tr::mem::source_stats_t s = io.stats();
    check(s.refused == refused0 + 2 && s.largest_refused == 1025, "both refusals are counted");
}

/** @brief A build's own counts: a class with none passes its draws to the next one up. */
void named_counts() {
    constexpr std::array<std::size_t, 2> bytes{64, 128};
    constexpr std::array<std::size_t, 2> counts{0, 1};
    alignas(64) std::array<std::byte, 128> region{};
    tr::mem::split_pool_t<tr::no_guard_t, 2> pool("named", bytes, counts, region);
    void* const p = pool.try_alloc(16, 64);
    check(p == region.data(), "a 16 B draw takes the 128 B block, the smallest class kept");
    check(pool.try_alloc(16, kAlign) == nullptr, "and the next is refused");
    pool.release(p, 16, 64);
    check(pool.stats().in_use == 0 && pool.stats().peak == 128, "it returns to that class");
}

}  // namespace

int main() {
    pool_is_the_default();
    no_class_starves_another();
    wide_draws_are_refused();
    named_counts();
    return tr::testing::summary("link_io_pool");
}
