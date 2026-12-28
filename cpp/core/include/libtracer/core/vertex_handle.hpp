/**
 * @file
 * @brief The vertex handle, the vertex slot and the retirement-generation helpers: the names
 *        code needs to hold or compare a vertex reference without the graph.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A leaf on purpose (#1707): it includes no graph or vertex header, so code that only stores
 * a handle or checks a generation (the route handle, for one) does not parse `graph_t`.
 * `graph.hpp` and `vertex.hpp` include it back, so their users see no change.
 */
#pragma once

#include <cstdint>
#include <type_traits>

#include "libtracer/core/pair.hpp"

namespace tr::graph {

class graph_t;   // fwd-decl: vertex_handle_t names it as its sole constructing friend.
class vertex_t;  // fwd-decl: the handle wraps a pointer and never dereferences it here.

/**
 * @brief A non-owning, non-null, opaque handle to one registration of a graph vertex
 *        (ADR-0056, as amended by #3428).
 *
 * The caller-held result of @ref graph_t::register_vertex / @ref graph_t::find and the
 * token handed back into every `graph_t` data op (read / write / await / assign /
 * propagate / subscribe / history / field-write). It is the vertex's address and the
 * retirement generation the vertex carried when the handle was minted: the registration it
 * names. Trivially copyable, two words (8 B on a 32-bit target), and it exposes no
 * `operator*` or raw-pointer accessor: a `vertex_t` is opaque L4 state, never dereferenced by
 * callers. Constructed ONLY by @ref graph_t (the `friend`), which owns the pinned,
 * pointer-stable, insert-only vertex map, so the address never dangles.
 *
 * **A stale handle acts on nothing** (#3428). @ref graph_t::retire empties the vertex in place
 * and moves its generation, and a later registration at the same path reuses the vertex. Every
 * door that takes a handle compares the handle's generation with the vertex's
 * (`bound_generation_matches`) and answers a handle from an earlier registration as it answers
 * an unregistered vertex, `NOT_FOUND`, without touching the new tenant. There is no
 * invalid/null state; "no such vertex" is modelled by the `std::optional<vertex_handle_t>`
 * @ref graph_t::find returns.
 */
class vertex_handle_t {
   public:
    /** @brief Two handles compare equal iff they name the same registration of the same
     *         vertex. (`!=` is synthesized.) */
    [[nodiscard]] friend bool operator==(vertex_handle_t a, vertex_handle_t b) noexcept {
        return a.ptr_ == b.ptr_ && a.gen_ == b.gen_;
    }
    /** @brief Do @p a and @p b address the same vertex, whichever registration each names? A
     *         retire empties a vertex in place and a later registration reuses it, so a handle
     *         from before and one from after address the same vertex and compare unequal. */
    [[nodiscard]] friend bool same_vertex(vertex_handle_t a, vertex_handle_t b) noexcept {
        return a.ptr_ == b.ptr_;
    }

   private:
    friend class graph_t;  // sole constructor + the only code that unwraps to `vertex_t*`.
    vertex_handle_t(vertex_t* ptr, std::uint32_t gen) noexcept : ptr_(ptr), gen_(gen) {}
    /** @brief The vertex while it still holds the registration this handle was minted for,
     *         else null: the one generation check every door makes (defined in vertex.hpp,
     *         which completes `vertex_t`). */
    [[nodiscard]] vertex_t* get() const noexcept;
    /** @brief The generation the handle was minted under. */
    [[nodiscard]] std::uint32_t gen() const noexcept { return static_cast<std::uint32_t>(gen_); }
    vertex_t* ptr_; /**< @brief The vertex: pinned, never freed while the graph lives. */
    /** @brief Its retirement generation when the handle was minted, held in a pointer-wide
     *         word so the handle has no padding: a table that keeps handles as bytes
     *         (`subscription_selector_t`) compares them byte for byte. */
    std::uintptr_t gen_;
};

// Passed by value like the pointer it was before #3428: exactly two words, and no padding, so
// its bytes are its value.
static_assert(std::is_trivially_copyable_v<vertex_handle_t>);
static_assert(sizeof(vertex_handle_t) == 2 * sizeof(vertex_t*));
static_assert(std::has_unique_object_representations_v<vertex_handle_t>);

/**
 * @brief One node-scoped vertex reference — a slot index AND the generation stamping it
 *        (RFC-0024 §4.4 / §6.4).
 *
 * The pair is the unit a mint hands out, never two separately-read numbers: an index without
 * the generation that was current when it was read is not a reference to a vertex, it is a
 * reference to whatever the slot holds later. Retirement moves the generation and takes the
 * graph's map lock uniquely, so reading both under one hold is what makes the pair name a
 * single tenancy of the slot.
 *
 * The shared PAIR (`pair.hpp`): the same value RFC-0029 carries as a path element and
 * RFC-0024 as a path-ref element, so a mint hands its slot to the wire without a conversion.
 */
using vertex_slot_t = wire::pair_t;

/**
 * @brief The terminal value of a vertex's retirement generation (RFC-0024 §4.4 rule 3).
 *
 * The generation SATURATES here rather than wrapping. Wrapping is the #603 failure class
 * transposed onto the guard: a stale reference whose generation came back around compares
 * equal again and the operation is delivered into whatever now occupies the vertex — a
 * misroute, not a drop. At this value the counter stops moving, the vertex is permanently
 * unbindable, and every bound-path mint for it declines and leaves the caller on the
 * canonical form, which always works.
 */
inline constexpr std::uint32_t kGenerationSaturated = 0xFFFFFFFFu;

/**
 * @brief The generation after @p g — saturating at `kGenerationSaturated` (RFC-0024 §4.4).
 *
 * The whole of the no-wrap rule, as one total function, so the rule can be exercised at the
 * ceiling: reaching it through the retire path takes 2^32 retirements of one vertex, which no
 * test performs, and a guard nothing can reach is a guard nothing is checking.
 */
[[nodiscard]] constexpr std::uint32_t saturating_next_generation(std::uint32_t g) noexcept {
    return g == kGenerationSaturated ? kGenerationSaturated : g + 1;
}

static_assert(saturating_next_generation(0) == 1);
static_assert(saturating_next_generation(kGenerationSaturated - 1) == kGenerationSaturated);
// The clause the whole element shape rests on: at the ceiling the counter STOPS. If this ever
// read 0, a stale bound-path element would compare equal again and the operation would land on
// the vertex's successor — #603's misroute, with the guard in place of the address.
static_assert(saturating_next_generation(kGenerationSaturated) == kGenerationSaturated);

/**
 * @brief Does a bound-path element stamped @p element_gen still name the tenancy a slot whose
 *        stamp is @p slot_gen is holding (RFC-0024 §5.1 step 2)?
 *
 * The whole of the deref's generation rule, as one total function, for the reason
 * `saturating_next_generation` is one: the interesting case is the CEILING, and reaching
 * it through the retire path takes 2^32 retirements of one vertex, which no test performs.
 * A guard nothing can reach is a guard nothing is checking — and this one had that shape.
 *
 * Below the ceiling the rule is plain equality, and it is safe because generations only move
 * forward: a stale element compares lower and can never become valid again by waiting. AT the
 * ceiling the counter stops, so that argument stops with it. A saturated element would keep
 * comparing equal to its slot for the rest of the node's life, through every subsequent
 * retire and revive — tenant A's operations delivered into B, then C, then D, with staleness
 * detection permanently dead for that slot. So saturation is refused OUTRIGHT, on the side
 * that honours an element and not only on the side that issues one; that is what makes
 * "permanently unbindable" (§4.4 rule 3) a property of the vertex.
 */
[[nodiscard]] constexpr bool bound_generation_matches(std::uint32_t slot_gen,
                                                      std::uint32_t element_gen) noexcept {
    return element_gen != kGenerationSaturated && element_gen == slot_gen;
}

static_assert(bound_generation_matches(0, 0));
static_assert(!bound_generation_matches(1, 0), "a stale element compares lower and is refused");
static_assert(!bound_generation_matches(0, 1), "a forged-ahead element is refused too");
// THE clause the saturation rule rests on, and the one a plain `==` gets wrong: at the ceiling
// the slot and the element agree and the answer is STILL no. Written as `==` this reads true,
// and the element would validate forever across every retire — #603's misroute with the guard
// in place of the address.
static_assert(!bound_generation_matches(kGenerationSaturated, kGenerationSaturated));

}  // namespace tr::graph
