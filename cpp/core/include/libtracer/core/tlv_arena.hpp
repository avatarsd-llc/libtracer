/**
 * @file
 * @brief The terminus arena decoder: a frame parsed into a flat pre-order node array, bytes
 *        left in place.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The terminus arena decoder (ADR-0041, implementing ADR-0038 inv. #5 /
 * ADR-0039 §3): decode_into parses a frame into a flat, pre-order array of
 * arena nodes drawn from an injected nothrow tr::mem::block_source_t. Every byte
 * span points into the caller's input buffer — the arena holds structure
 * only, never bytes. It is the resolve-scoped view the FWD terminus reads;
 * the owning tlv_t model (`%frame.hpp` decode/encode) is unchanged alongside.
 *
 * The borrowed-span contract (ADR-0041 §2): a span into the inbound frame may
 * be read, copied once to its owner, or sub-viewed off a refcounted owner —
 * it may never be stored as a borrowed span.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/tlv.hpp"

namespace tr::wire {

/**
 * @brief One decoded TLV node in a @ref tlv_arena_t (structure only, zero-copy).
 *
 * Both spans borrow the `decode_into` input buffer, which must outlive the
 * arena. `wire` deliberately excludes the trailer so a whole-TLV copy made
 * from it (a stored WRITE value, the reply route bytes) is trailer-less at
 * rest by construction (ADR-0041 §4) — a copier must also clear the trailer
 * bits from the copied `opt` byte to keep the copy self-consistent.
 *
 * One pointer and three words (#3431): the header's address, the body length and the subtree
 * extent, with the type, the raw `opt` byte and the header length packed into the last word. The
 * two spans and the decoded `opt` are rebuilt on read, so a node is 16 B on ILP32 and 24 B on LP64
 * (28 B and 48 B as two spans and a decoded `opt_t`), which is what lets the terminus keep its
 * node table on the stack.
 */
struct arena_tlv_t {
    /** @brief The node's first header byte, in the decoded input. */
    const std::byte* at = nullptr;

    /** @brief The body length (the `opt.LL` field is at most 32 bits wide). */
    std::uint32_t length = 0;

    /**
     * @brief One past the last descendant's index (pre-order subtree encoding).
     *
     * Children of node `i` start at `i + 1`; iterate siblings with
     * `j = i + 1; while (j < node[i].end) { visit(j); j = node[j].end; }`.
     * An opaque node's `end` is its own index + 1.
     */
    std::uint32_t end = 0;

    type_t type{};             /**< @brief The TLV type code. */
    std::uint8_t opt_bits = 0; /**< @brief The `opt` byte as on the wire (trailer bits set). */
    std::uint8_t header = 0;   /**< @brief The header length: 4, or 6 with `opt.LL`. */

    /** @brief The decoded `opt` bits (trailer bits still set as on the wire). */
    [[nodiscard]] opt_t opt() const noexcept { return opt_t::decode(opt_bits); }

    /** @brief Header + body bytes, trailer excluded — the whole-TLV-copy span. */
    [[nodiscard]] std::span<const std::byte> wire() const noexcept {
        return {at, std::size_t{header} + length};
    }

    /** @brief The body: payload bytes (opaque) or the children region (`opt.pl`). */
    [[nodiscard]] std::span<const std::byte> body() const noexcept { return {at + header, length}; }
};

static_assert(sizeof(arena_tlv_t) == (sizeof(void*) == 4 ? 16 : 24),
              "arena_tlv_t is one pointer and three words (#3431)");

/*
 * The `canonical_path` flag is GONE (RFC-0018 §4). It asked "is every child header exactly
 * `02 00 <u16 len>`?" — the question a NAME-child `PATH` body forced, because a legal peer
 * could spell the same address with `opt.LL = 1` or a per-segment trailer and a byte key
 * would then miss. A packed `PATH` body has no per-segment option byte and so exactly ONE
 * spelling per address: the body IS the vertex-map key, unconditionally and with zero
 * materialization, and there is no longer a property to flag or a fallback to flag it for.
 */

/**
 * @brief A frame decoded as a flat pre-order node array over borrowed spans.
 *
 * Produced by `decode`_into; drawn from the injected memory resource, which
 * must outlive the arena (as must the input buffer). A resolve-scoped object:
 * read it, take the ADR-0041 ownership copies, and drop it — never store it.
 */
class tlv_arena_t {
   public:
    /** @brief An empty arena drawing its nodes from @p src. */
    explicit tlv_arena_t(mem::block_source_t& src) : nodes_(src) {}

    /** @brief The root node (index 0). Precondition: a successful decode (never empty). */
    [[nodiscard]] const arena_tlv_t& root() const noexcept { return nodes_.front(); }

    /** @brief The node at pre-order index @p i. */
    [[nodiscard]] const arena_tlv_t& operator[](std::size_t i) const noexcept { return nodes_[i]; }

    /** @brief Total node count (root + all descendants). */
    [[nodiscard]] std::size_t size() const noexcept { return nodes_.size(); }

    /** @brief Index of node @p i's first child (valid iff `first_child(i) < (*this)[i].end`). */
    [[nodiscard]] static std::uint32_t first_child(std::uint32_t i) noexcept { return i + 1; }

    /** @brief Index of node @p i's next sibling within its parent (compare against the parent's
     * `end`). */
    [[nodiscard]] std::uint32_t next_sibling(std::uint32_t i) const noexcept {
        return nodes_[i].end;
    }

    /**
     * @brief The ROOT node's decoded trailer timestamp, if the frame carried one (#1109).
     *
     * Captured at decode because the node spans deliberately EXCLUDE the trailer (the
     * ADR-0041 §4 trailer-less-at-rest rule), so nothing reachable from a node can read the
     * stamp back — and the reply echo needs exactly this value. Root-only on purpose: the
     * echo reads the request's OUTER stamp, and per-node capture would grow every
     * `arena_tlv_t` on the MCU terminus for a value only index 0 is ever asked for. A
     * TF=1 root decodes here too (`relative == true`), and the CONSUMER decides what an
     * anchorless relative stamp is worth — the echo declines it.
     */
    [[nodiscard]] std::optional<timestamp_t> root_trailer_ts() const noexcept { return root_ts_; }

   private:
    friend std::expected<tlv_arena_t, err_t> decode_into(std::span<const std::byte>,
                                                         mem::block_source_t&);
    mem::block_array_t<arena_tlv_t> nodes_;
    std::optional<timestamp_t> root_ts_{}; /**< @brief Root trailer TS, set by `decode_into`. */
};

/**
 * @brief Decode exactly one TLV filling @p input into a flat arena drawn from @p src.
 *
 * The terminus-side counterpart of `tlv_node_t::over` (ADR-0041 §1): identical
 * validation (bounds, reserved bits, type 0x00, trailer CRC, trailing bytes ⇒
 * FRAME_INVALID), iterative (no recursion) with the node array, the sink's
 * open-node stack and the walk stack all drawn from @p src — so the caller's
 * source IS the nesting-depth bound (RFC-0006; no depth constant exists) — but
 * the result is a pre-order @ref arena_tlv_t array of spans into @p input
 * instead of an owning `tlv_t` tree — zero heap when @p src is a stack-buffer
 * @ref mem::bump_source_t. @p input and @p src must outlive the arena.
 *
 * NOTHROW end to end (#588). This function is on the wire RX path and reachable
 * behind no ACL — a peer picks the frame's nesting depth and node count. Every
 * draw from @p src is guarded: exhaustion answers `TLV_NESTING_TOO_DEEP`
 * ("exceeds this receiver's decode resources"), never `std::bad_alloc`, which on
 * a `-fno-exceptions` node is the link-wrapped `abort()` stub.
 */
[[nodiscard]] std::expected<tlv_arena_t, err_t> decode_into(std::span<const std::byte> input,
                                                            mem::block_source_t& src);

}  // namespace tr::wire
