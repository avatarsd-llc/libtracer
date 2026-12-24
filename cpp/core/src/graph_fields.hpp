/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The seam between `graph.cpp` and the `:`-field unit `graph_fields.cpp` (#1711).
 *
 * The colon-field surface lives in its own translation unit; what it shares with the rest of
 * the graph runtime that is not a `graph_t` member is the SUBSCRIBER admission parse, which the
 * `:subscribers` write row and `graph_t::subscribe_wire` (in `graph.cpp`) both run, and
 * @ref tr::graph::lent_bytes_t, the way a field write's caller lends the surface its payload.
 * The parse is defined beside the row, its two-of-three user, so its wire helpers compile once.
 *
 * NB this is a PRIVATE header — cpp/core/src only, never installed.
 */
#pragma once

#include <cassert>
#include <cstddef>
#include <new>
#include <span>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/status.hpp"
#include "libtracer/core/subscriber.hpp"

namespace tr::graph {

/**
 * @brief Bytes lent to the field surface for one call, as a view, with nothing allocated: the
 *        segment the view references lives here, on the lender's stack (#3297).
 *
 * The field surface keeps nothing it is handed: each door that stores copies what it stores
 * (`:settings.app.<name>` its bytes, `:acl` its parsed entries, a `:subscribers` entry its
 * record), and every hook it runs is handed the value borrowed for the call. So a field write
 * needs no block of its own, only a view of bytes that outlive the call, and this is that
 * view: a segment over the bytes whose one reference is the lender's, so a view of it never
 * releases the last one and no backend is ever asked to reclaim it. The lender must outlive
 * every view it hands out; the destructor asserts that none is left.
 */
class lent_bytes_t {
   public:
    /** @brief Nothing lent yet: no segment exists until @ref lend builds one, so a lender a
     *         path never lends through costs one store. */
    lent_bytes_t() noexcept = default;
    lent_bytes_t(const lent_bytes_t&) = delete;
    lent_bytes_t& operator=(const lent_bytes_t&) = delete;
    /** @brief Asserts that no view of the lent bytes outlived the call they were lent to. */
    ~lent_bytes_t() { assert(seg_ == nullptr || seg_->refcount.load_acquire() == 1); }

    /** @brief Lend @p bytes, which must outlive this object, as one view of them all. Called
     *         at most once per object; empty bytes lend an empty view. */
    [[nodiscard]] view::view_t lend(std::span<const std::byte> bytes) noexcept {
        seg_ = ::new (static_cast<void*>(storage_))
            view::segment_t(nullptr, {const_cast<std::byte*>(bytes.data()), bytes.size()});
        return view::view_t{view::segment_ptr_t::retain(seg_), 0, bytes.size()};
    }

   private:
    /** @brief Where @ref lend builds the segment over the lent bytes. */
    alignas(view::segment_t) std::byte storage_[sizeof(view::segment_t)];
    view::segment_t* seg_ = nullptr; /**< @brief The segment, once lent; its first reference
                                          is ours. */
};

/**
 * @brief The wire→`subscriber_t` admission parse every subscriber door shares (ADR-0049):
 *        decode and type-check the record, parse it once, and retain it zero-copy. Defined in
 *        `graph_fields.cpp`.
 *
 * The zero-copy retain is kept only by `subscribe_wire`, whose record already sits in a block
 * it owns. The `:subscribers` field door is lent its record for the call (`lent_bytes_t`,
 * #3297) and replaces the retain with its own copy before the edge is stored; a new door that
 * keeps the retain must own its record the same way.
 *
 * @param src The graph's table source: the cold half draws from it (#1885).
 * @return TYPE_MISMATCH iff @p record is not one valid SUBSCRIBER TLV — the doors' one shared
 *         refusal of the record — and BACKPRESSURE when what the record needs could not be
 *         held.
 */
[[nodiscard]] result_t<void> parse_wire_subscriber(const view::view_t& record, subscriber_t& s,
                                                   mem::block_source_t& src);

/**
 * @brief Whether two SUBSCRIBER records name the same target and the same delivery policy
 *        (RFC-0030 §9.7 rule 2): the first `PATH` child's bytes, and the `delivery_policy`
 *        the admission parse reads (the last `SETTINGS` one, 0 when absent). Every other
 *        child is ignored, as the parse ignores it. Defined in `graph_fields.cpp`.
 */
[[nodiscard]] bool same_subscription(const view::view_t& live,
                                     const view::view_t& offered) noexcept;

}  // namespace tr::graph
