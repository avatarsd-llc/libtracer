/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/core/mem_source.hpp"

#include <cstdlib>

#include "libtracer/core/init_fault.hpp"

/**
 * @file
 * @brief The process-wide default @ref tr::mem::block_source_t.
 */

namespace tr::mem {
namespace {

/**
 * @brief The process-wide null source.
 *
 * Namespace-scope `constinit`, NOT a function-local static: the latter (as in
 * @ref heap_backend, `mem_heap.cpp`) costs a `__cxa_guard` word in `.bss` and an
 * acquire fence on EVERY call. The platform-heap source keeps the same discipline, inline
 * in `%mem_source.hpp` (#2288).
 */
constinit null_source_t g_null_source{};

}  // namespace

block_source_t& null_source() noexcept { return g_null_source; }

void exhausted_at_init(const block_source_t& src, const char* what) noexcept {
    const source_stats_t s = src.stats();
    // Reported through the build's sink, not written here: core owns no output stream (#1885).
    graph::config_t::fault_sink_t::report(init_fault_t{.kind = init_fault_kind_t::SOURCE_EXHAUSTED,
                                                       .call = what,
                                                       .source = src.name(),
                                                       .needed = s.largest_refused,
                                                       .in_use = s.in_use});
    std::abort();
}

void lent_outlived(std::size_t refs) noexcept {
    graph::config_t::fault_sink_t::report(init_fault_t{
        .kind = init_fault_kind_t::LENT_OUTLIVED, .call = "~lent_segment_t", .in_use = refs});
    std::abort();
}

}  // namespace tr::mem
