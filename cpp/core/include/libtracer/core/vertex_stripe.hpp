/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The shared vertex lock STRIPE table (#361 §2): the mutex a SET of vertices ride instead
 * of a per-vertex `std::mutex` + `std::condition_variable`, and the address-derived stripe
 * selection.
 *
 * Extracted from `vertex.hpp` (#868). This is process-global state, not vertex state —
 * a `constinit` table plus its lookup functions — and it was the one part of that header
 * with no dependency on any vertex type at all, which is why it comes out cleanly.
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "libtracer/core/config.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/platform/sync.hpp"

/**
 * @file
 * @brief `tr::graph` shared vertex lock stripes (#361 §2, ADR-0068 knobs).
 */

namespace tr::graph {

// The stripe count and the padding width both live in libtracer/core/config.hpp (ADR-0068):
// kVertexLockStripes and kCacheLineBytes are ordinary constexprs shared by every TU
// through ONE header, so a per-target override (CMake cache variable / Kconfig) can never
// diverge across TUs the way a bare `-D` compile definition could (the std::array size
// below, and now the stripe's alignment, would be an ODR violation).

/**
 * @brief The stripe's alignment: @ref kCacheLineBytes, floored at the payload's own
 *        natural alignment.
 *
 * `alignas` may only ever STRENGTHEN alignment — [dcl.align]/5 makes a weaker request
 * ill-formed, and GCC accepts it silently rather than diagnosing it, so a target that sets
 * @ref kCacheLineBytes to 0 or 4 must not hand that number to `alignas` unchecked. Taking
 * the max of the members' own alignments keeps every value of the knob well-formed, and the
 * `static_assert` under the struct proves the request survived.
 */
inline constexpr std::size_t kStripeAlign = std::max({kCacheLineBytes, alignof(tr::mutex_t)});

/**
 * @brief One shared lock stripe: the mutex a SET of vertices ride (#361 §2), replacing a
 *        per-vertex `std::mutex` + `std::condition_variable`.
 *
 * Why: the blocking primitives were the single largest per-vertex RAM cost on
 * the MCU target — ESP-IDF pthreads lazily allocate a FreeRTOS mutex (~90 B)
 * plus condvar state PER VERTEX on first touch, and the host paid 88 B of
 * struct. The LKV read/write hot path takes no VERTEX lock (the atomic shared_ptr
 * swap), so a stripe serializes only control-plane verbs (ring trim, edge
 * mutation, ACL state) — cross-vertex contention is wiring-frequency, not per-publish.
 * Nothing waits on a stripe: libtracer holds no condition variable (RFC-0030 §10.3).
 */
struct alignas(kStripeAlign) vertex_stripe_t {  // one cache line per stripe where a second
                                                // core exists to false-share with (see
                                                // kStripeAlign); packed tight where none does
    tr::mutex_t m; /**< @brief Serializes the stripe's vertices' verbs. */
};

static_assert(alignof(vertex_stripe_t) == kStripeAlign,
              "the stripe's alignas was silently dropped — kStripeAlign must never ask for "
              "less than the payload's natural alignment (see its derivation above)");

/**
 * @brief The stripe table: `constinit` where `tr::mutex_t` is the platform's `std::mutex` and
 *        constexpr-constructible, so the per-verb lookup is a plain indexed load with
 *        NO function-local-static init-guard check on the hot path (#370). libstdc++
 *        makes the ctor constexpr only when its gthreads port supports static mutex
 *        init (`__GTHREAD_MUTEX_INIT`) — ESP-IDF's does NOT — and libc++'s always is;
 *        the fallback is a guarded function-local static (one predicted branch per
 *        verb — the MCU's constraint is RAM, not that branch). A libstdc++ built without
 *        threads has no `std::mutex` at all, so there `tr::mutex_t` is the platform's own
 *        type and takes the fallback too (#3262).
 */
#if (defined(__GTHREAD_MUTEX_INIT) && defined(_GLIBCXX_HAS_GTHREADS)) || defined(_LIBCPP_VERSION)
inline constinit std::array<vertex_stripe_t, kVertexLockStripes> vertex_stripes{};

/** @brief The stripe at table slot @p idx (guard-free constant-initialized table). */
inline vertex_stripe_t& vertex_stripe_at(std::size_t idx) noexcept { return vertex_stripes[idx]; }
#else
/** @brief The stripe at table slot @p idx (guarded-static fallback: this platform's
 *         `std::mutex` has no constexpr ctor, so the table cannot be `constinit`). */
inline vertex_stripe_t& vertex_stripe_at(std::size_t idx) noexcept {
    static std::array<vertex_stripe_t, kVertexLockStripes> stripes{};
    return stripes[idx];
}
#endif

/** @brief The stripe slot of a pinned vertex address (ADR-0056/0057 — the address is a
 *         stable identity). Same vertex ⇒ same slot, always. */
inline std::size_t vertex_stripe_index(const void* v) noexcept {
    std::uintptr_t h = reinterpret_cast<std::uintptr_t>(v);
    h ^= h >> 9;  // fold higher entropy into the allocation-aligned low bits
    return (h >> 6) % kVertexLockStripes;
}

/** @brief The stripe a vertex rides (its mutex). */
inline vertex_stripe_t& vertex_stripe_of(const void* v) noexcept {
    return vertex_stripe_at(vertex_stripe_index(v));
}

}  // namespace tr::graph
