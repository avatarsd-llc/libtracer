/**
 * @file
 * @brief The vertex RAM-diet regression gate (#361 §8): compile-time ceilings on
 *        `sizeof(vertex_t)` and the hot/cold split invariants, plus runtime probes that
 *        prove the cold extension block is NOT allocated for the common default leaf and
 *        IS allocated exactly when the identity needs it.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The bounds are per-pointer-width and they are RATCHETS, not ceilings with headroom: each
 * is PINNED to the size actually measured — **96 B on x86-64, 72 B on rv32** (#1487's
 * field-by-field census, re-taken after the fused #1461/#1462 receiver-ring landing and
 * unchanged by it). They live on `config_t` (`kMaxVertexBytes64` / `kMaxVertexBytes32`)
 * and are asserted in `%vertex.hpp` itself, so every translation unit on every target
 * evaluates its OWN binding; this test carries the runtime half of the gate (the hot/cold
 * split probes). Because the numbers are pinned there is zero headroom by construction:
 * re-inlining a cold member (handlers, history, the ACL trio) fails the build, which is
 * the "silent regression" this gate exists to catch. LOWERING a ratchet after a diet
 * increment happens in the same commit that shrinks the struct; RAISING one is a reviewed
 * decision (#361).
 */

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "libtracer/tracer.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::handlers_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_t;

/** @brief Assert-independent check (RelWithDebInfo defines NDEBUG — a plain `assert`
 *         would silently skip the probes there): print and hard-exit on failure. */
void require(bool ok, const char* what) {
    if (!ok) {
        std::printf("  [FAIL] %s\n", what);
        std::exit(1);
    }
}

// The `sizeof(vertex_t)` ceilings are NOT asserted here any more. They live with the type, in
// `vertex.hpp`, keyed on `config_t::kMaxVertexBytes{64,32}` — so every build on every target
// evaluates them under its own configuration. Asserting them here gated exactly one binding,
// and never the 32-bit one at all: no CI leg cross-compiled this test, while the ESP-IDF legs
// compiled `vertex_t` itself on every PR. What remains below is what a header cannot express —
// the runtime probes that prove the cold extension block is not allocated for a default leaf.

/**
 * @brief The stripe table's footprint gate: a padded stripe must be EXACTLY one padding
 *        unit wide.
 *
 * The table is `kVertexLockStripes` stripes of static RAM, so a member that pushes a stripe
 * one byte past the line silently DOUBLES it — the same class of invisible regression the
 * `vertex_t` ceilings above exist to catch, in the one global mutable buffer libtracer links
 * into a node. Skipped where padding is switched off (`kCacheLineBytes == 0`): with no
 * isolation requested the stripe is simply its payload, whatever that rounds to.
 */
static_assert(tr::graph::kCacheLineBytes == 0 ||
                  sizeof(tr::graph::vertex_stripe_t) == tr::graph::kCacheLineBytes,
              "a padded stripe must occupy exactly one cache line — a stripe that spans two "
              "doubles the process-wide table for no false-sharing gain");

/** @brief The census predicate this gate turns on: whether the lazily-allocated cold block
 *         exists on the vertex a handle names. */
[[nodiscard]] bool has_ext(tr::graph::vertex_handle_t h) {
    return std::bit_cast<std::array<vertex_t*, 2>>(h)[0]->has_extension_block();
}

/** @brief A leaf with all-default identity must not allocate the cold block. */
void default_leaf_allocates_no_ext() {
    graph_t g;
    const auto h = g.register_vertex(path_t("/diet/leaf"), role_t::STORED_VALUE);
    require(!has_ext(h), "a default leaf allocates no vertex_ext_t");
}

/** @brief REGISTRATION can no longer force the cold block (RFC-0022 §3.B): the settings
 *         parameter that used to is gone, so strictly more vertices stay extension-less
 *         than before. A STREAM identity and a handler still allocate one — the ablation
 *         that keeps this from passing against a `has_ext` stuck at false. */
void registration_cannot_force_the_ext() {
    graph_t g;
    const auto plain = g.register_vertex(path_t("/diet/plain"), role_t::STORED_VALUE);
    require(!has_ext(plain), "a plain registration allocates no vertex_ext_t");
    const auto stream = g.register_vertex(path_t("/diet/stream"), role_t::STREAM);
    require(has_ext(stream), "a STREAM identity still allocates one");
    handlers_t h;
    auto h_on_read = []() -> tr::graph::result_t<tr::graph::value_ref_t> {
        return std::unexpected(tr::graph::status_t::NOT_FOUND);
    };
    h.on_read = tr::graph::thunk(h_on_read);
    const auto handler = g.register_vertex(path_t("/diet/handler"), role_t::HANDLER, std::move(h));
    require(has_ext(handler), "a handler-bearing identity still allocates one");
}

/** @brief An OWNER-side storage declaration on a default leaf must transparently allocate
 *         the cold block and land the value (the lazy-allocation seam of #361 §1). */
void late_declaration_allocates_lazily() {
    graph_t g;
    const auto h = g.register_vertex(path_t("/diet/late"), role_t::STORED_VALUE);
    require(!has_ext(h), "the leaf starts extension-less");
    (void)g.set_policy(h, {.share_hint = tr::graph::share_hint_t::COPY});
    require(has_ext(h), "the declaration allocated the cold block");
    require(g.share_hint(h) == tr::graph::share_hint_t::COPY, "g.share_hint(h) == COPY");
}

}  // namespace

/** @brief Run the gate's runtime probes and print the measured sizes for the CI log. */
int main() {
    std::printf("sizeof(vertex_t)      = %zu (gate: <= %zu on this ABI)\n", sizeof(vertex_t),
                sizeof(void*) == 8 ? tr::graph::config_t::kMaxVertexBytes64
                                   : tr::graph::config_t::kMaxVertexBytes32);
    std::printf("sizeof(vertex_ext_t)  = %zu (lazily allocated, cold)\n",
                sizeof(tr::graph::vertex_ext_t));
    default_leaf_allocates_no_ext();
    registration_cannot_force_the_ext();
    late_declaration_allocates_lazily();
    std::puts("vertex_size_test: OK");
    return 0;
}
