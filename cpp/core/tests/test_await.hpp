/**
 * @file
 * @brief A suite's own wait for `graph_t::await` (RFC-0030 §10.3): the deadline the application
 *        runs, through the std block's waiter.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * libtracer reads no clock and blocks nowhere: an await is a one-shot subscription that ends on
 * the first write after it. A suite is the application here, so it waits with
 * `tr::platform::posix_waiter_t` and a deadline on the suite's steady clock, and a check written
 * against a time bound keeps that bound.
 *
 * `tr::testing` is a tests-only namespace — nothing under `cpp/core/src` or `cpp/core/include` may
 * name it.
 */
#pragma once

#include <chrono>
#include <span>
#include <string_view>
#include <type_traits>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/platform/waiter.hpp"

namespace tr::testing {

/**
 * @brief Await the next write to @p target within @p within, as the application would: a
 *        one-shot subscription, then a wait on the suite's clock.
 * @param target A vertex handle or a path; a path with a `:field` tail answers
 *        `SCHEMA_NOT_FOUND` (nothing is written to a field that an await could see).
 * @param caller The caller the await is gated for; the owner when omitted.
 * @return The value, `TIMEOUT` when nothing was written in time, or the await's refusal.
 */
template <class T>
tr::graph::result_t<tr::graph::value_ref_t> await_within(tr::graph::graph_t& g, const T& target,
                                                         std::chrono::nanoseconds within,
                                                         std::string_view caller = {}) {
    tr::mem::bytes_t key(g.table_source());
    std::span<const std::byte> at;
    if constexpr (std::is_same_v<T, tr::graph::path_t>) {
        if (!target.field().empty()) return std::unexpected(tr::graph::status_t::SCHEMA_NOT_FOUND);
        at = target.key();
    } else {
        // A handle kept across a retire names no vertex, as every handle door answers it.
        if (!g.vertex_slot(target)) return std::unexpected(tr::graph::status_t::NOT_FOUND);
        if (const auto r = g.key_of(target, key); !r) return std::unexpected(r.error());
        at = tr::mem::as_span(key);
    }
    auto p = g.make_path(at);
    if (!p) return std::unexpected(p.error());
    tr::platform::posix_waiter_t w;
    return tr::platform::await_sync(g, *p, w, tr::platform::posix_waiter_t::clock_t::now() + within,
                                    caller);
}

}  // namespace tr::testing
