/**
 * @file
 * @brief The RFC-0022 §6 reachability instrument: how many WRITE stores actually took the pinned
 *        subview branch versus the one-copy branch.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * §6 asks whether turning pinning on by default is a latency win. Every arm of that
 * measurement is worthless unless the arm that intends to pin *reached the pin branch* —
 * pinning needs an OWNING, view-delivered frame AND a trailer-less opt byte, and a bench
 * that satisfies neither reports a clean "no regression" on nothing (the `fold-b4` lesson:
 * a gate leg whose reachability was never checked reported failures against inert code).
 * So the decision site ticks a counter per branch and every published cell carries it.
 *
 * **Off unless asked for.** The ticks are armed by `config_t::kInstrumentCounters`, the same
 * trait that compiles in `graph_t`'s instrumentation counters (#1722 folded the old
 * `LIBTRACER_PIN_INSTRUMENT` macro into it). With the trait `false` — the shipped default —
 * every tick compiles to nothing and the counters are never touched, so the measured binaries
 * the library ships are unchanged. The bench reads the counters from its own TU, which is why
 * they live in a public header rather than beside the decision site in `cpp/core/src`.
 *
 * @section pin_instr_tls Why these are thread_local and NOT atomic
 *
 * They were `std::atomic<std::uint64_t>` for exactly one run. RFC-0022 §6's arm B — the
 * same-binary sentinel, whose whole job is to prove the implementing build is
 * indistinguishable from untouched main — came out **~20 ns per store slower** than the
 * control (185 ns against 161 ns p50, the same sign in 12 of 12 interleaved rounds). Rebuilding
 * arm B with the instrument off closed the gap to zero. One relaxed `fetch_add` on a shared
 * cache line, on the hot store path, was a fifth of the effect the bench was trying to
 * resolve: the instrument was measuring itself.
 *
 * `thread_local` plain integers cost a TLS-relative load-add-store, touch no shared line, and
 * restored arm B to parity. The price is that a counter must be READ on the thread that ticked
 * it — true for the microbench (single-threaded) and irrelevant to `bench_pin_net`, which
 * counts deliveries in the receiver's graph and never reads these.
 */
#pragma once

#include <cstdint>

#include "libtracer/core/config.hpp"

namespace tr::graph::instrument {

/** @brief Retaining stores that kept the blocks the value already sits in (ADR-0042 §3), counted
 *         at the store rule (`value_t::make_stored`, #3563), so a pin the store then copies is
 *         never counted as one (this thread's). */
inline thread_local std::uint64_t g_pin_hits = 0;
/** @brief Stores that took the ADR-0041 §2 one-copy branch (this thread's): the store rule's
 *         copy, or the terminus's copy of a payload it could not pin. */
inline thread_local std::uint64_t g_copy_hits = 0;
/**
 * @brief Stores whose ratio predicate said PIN but whose reader could not (`pin_wire` returned
 *        `nullopt` — a borrowed, span-delivered frame with no owning segment to subview).
 *
 * Separated from @ref g_copy_hits because the two mean opposite things: a copy here is the
 * transport being definitionally inert for pinning, not the predicate declining.
 */
inline thread_local std::uint64_t g_pin_refused = 0;

/** @brief Count one store that took the pinned-subview branch; nothing unless instrumented. */
inline void tick_pin() noexcept {
    if constexpr (kInstrumentCounters) ++g_pin_hits;
}
/** @brief Count one store that took the one-copy branch; nothing unless instrumented. */
inline void tick_copy() noexcept {
    if constexpr (kInstrumentCounters) ++g_copy_hits;
}
/** @brief Count one store whose predicate said PIN but whose reader could not pin; nothing
 *         unless instrumented. */
inline void tick_refused() noexcept {
    if constexpr (kInstrumentCounters) ++g_pin_refused;
}

/** @brief Zero this thread's three counters — call between interleaved arms. */
inline void reset() noexcept {
    g_pin_hits = 0;
    g_copy_hits = 0;
    g_pin_refused = 0;
}

}  // namespace tr::graph::instrument
