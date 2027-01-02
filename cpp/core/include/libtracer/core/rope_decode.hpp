/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The rope-source cursor + rope validator (ADR-0048 §1): the link-walking twin of
 * grammar::span_cursor_t. It satisfies the same structural cursor concept the one
 * grammar core (`%grammar.hpp`) reads through, so the identical header/trailer rules
 * validate a frame delivered as a scatter-gather rope (CAN reassembly, WS
 * fragments) WITHOUT first flattening it — a header or trailer that straddles a
 * link boundary is stitched a byte at a time (they are small and bounded), and a
 * payload the CRC must cover is fed link-by-link (grammar's incremental CRC).
 *
 * This is a SEPARATE translation unit from grammar.hpp so a span-only target (an
 * MCU that never links a rope-delivering transport) never instantiates the rope
 * cursor (ADR-0048 §1, the ADR-0016/0047 inside-a-module templating rule).
 *
 * SINK NOTE: this validates STRUCTURE + CRC over a rope; it does not yet
 * materialize a rope frame into a tlv_t / arena node, because both sink node
 * types hold a borrowed contiguous std::span that cannot name a straddling
 * payload (ADR-0041 §2). Producing sink nodes from a rope is the ratification-
 * gated follow-on (the rope-aware-decode sink-type proposal).
 */
#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <type_traits>
#include <utility>

#include "libtracer/core/error.hpp"
#include "libtracer/core/grammar.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/view.hpp"

/**
 * @file
 * @brief The rope byte-source cursor + `wire::validate_rope` (ADR-0048 §1).
 */

namespace tr::wire::grammar {

/**
 * @brief The rope byte-source cursor — the link-walking twin of `span_cursor_t`.
 *
 * Reads the grammar's bytes across an ordered chain of @ref view::view_t links so
 * the same `parse_header` rules serve a scatter-gather frame. A window of @ref size
 * bytes ANCHORED at a `(link index, intra-link offset)` origin; @ref region narrows
 * it to descend into a structured node's children region — the rope analogue of the
 * span cursor's `subspan`.
 *
 * ## Why the origin is a link anchor and not an absolute offset (#917)
 *
 * The cursor used to hold an absolute `[base, end)` and resolve every read with a
 * `locate()` that scanned the chain **from link 0**. `region` was then O(1) but every
 * read through the narrowed cursor re-paid the walk to its origin, so `grammar::walk`
 * — which regions once per child — cost Θ(children × links), and `load_le` paid one
 * full scan PER BYTE (a timestamp's 8-byte tail load: eight chain scans).
 *
 * Anchoring the origin instead moves that walk to @ref region, where it advances
 * FORWARD from the parent's own anchor: the whole child sweep costs O(links) once,
 * not O(links) per child, and a read at a small offset (the header bytes every
 * `parse_header` starts with) resolves in about one step. Nothing else changes —
 * the cursor stays trivially copyable, as the walk stack's relocation memcpy needs.
 *
 * @warning Reads dereference link bytes on the CPU, so every link must be HOST
 *          (@ref view::rope_t::all_host). `validate_rope` enforces this.
 */
class rope_cursor_t {
   public:
    /** @brief An empty cursor (zero bytes) — the walk-stack inline-slot default. */
    rope_cursor_t() noexcept = default;

    /** @brief A cursor over the whole of rope @p r. */
    explicit rope_cursor_t(const view::rope_t& r) noexcept
        : links_(r.links()), size_(r.total_length()) {
        at_.set(links_, 0, 0);
    }

    /**
     * @brief A cursor over @p len bytes of @p links starting at link @p li, byte
     *        @p intra — the RESUMABLE form.
     *
     * Lets a caller that already walked to a position (the lazy child iterator,
     * `%tlv_view.hpp`) re-enter the chain there instead of from link 0, which is the
     * same Θ(children × links) the anchored origin removes inside `grammar::walk`.
     * @note Precondition: the anchor names a byte the chain holds (or its exact end,
     *       for an empty window) and @p len bytes follow it.
     */
    [[nodiscard]] static rope_cursor_t at(std::span<const view::view_t> links, std::size_t li,
                                          std::size_t intra, std::size_t len) noexcept {
        rope_cursor_t c;
        c.links_ = links;
        c.size_ = len;
        c.at_.set(c.links_, li, intra);
        return c;
    }

    /** @brief Number of bytes available from this cursor's origin. */
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    /**
     * @brief Links in the chain this cursor walks — the whole chain's, not only the ones its
     *        window touches. A forward hop sizes its gather table by it (#2471).
     */
    [[nodiscard]] std::size_t link_count() const noexcept { return links_.size(); }

    /**
     * @brief Has any read through THIS cursor been truncated at the window edge? (#986)
     *
     * The release-mode half of @ref for_each_span's containment contract. A bulk feed
     * that overshoots the window is clamped rather than served, and latches this — so
     * the decode boundary can answer `FRAME_TRUNCATED` (`parse_header` does) instead of
     * consuming a short feed as if it were whole. Sticky: it is never cleared, because a
     * frame that produced one wrong-length read is not made sound by a later good one.
     *
     * @note Checked on the cursor that was FED. @ref region hands out a copy, so a
     *       sub-cursor's latch does not travel back to its parent; the boundaries that
     *       map this to an error (`parse_header`, the forward-plane gather) each test
     *       the cursor they passed, which is why a temporary sub-cursor — the shape
     *       `walk` and `peek_fwd_*` descend with — is still covered.
     * @note Point reads (@ref byte_at, @ref load_le) keep the debug-only contract:
     *       their callers bounds-check per read against @ref size, and a wrong point
     *       read is one byte where a wrong feed is an unbounded run. Closing them for
     *       release is a separate signature question (they return values, not void).
     */
    [[nodiscard]] bool poisoned() const noexcept { return at_.poisoned != 0; }

    /** @brief This cursor's origin as a `(link index, intra-link offset)` anchor. */
    [[nodiscard]] std::pair<std::size_t, std::size_t> anchor() const noexcept {
        return {std::size_t{at_.li}, at_.offset(links_)};
    }

    /**
     * @brief A sub-cursor over the `[off, off + len)` window of this cursor.
     *
     * O(links crossed by @p off) — walks the anchor forward from THIS cursor's origin
     * (never from link 0) and re-windows, sharing the same link chain and copying no
     * link. Used to descend into a node's children region exactly as `decode_into`
     * `subspan`s the payload.
     * @note Precondition: `off + len <= size()` (debug-asserted) — the same
     *       containment contract `span_cursor_t::region` gets for free from
     *       `std::span::subspan`, and that @ref view::view_t::subview asserts.
     */
    [[nodiscard]] rope_cursor_t region(std::size_t off, std::size_t len) const noexcept {
        // Precondition, enforced in debug builds (zero release cost; fuzz + sanitizer CI
        // catches a violation): the sub-window must lie within this cursor's window. An
        // unclamped region would otherwise let a cursor claim bytes that do not exist.
        assert(off + len <= size());
        rope_cursor_t c = *this;
        c.size_ = len;
        // Fast path — the sub-window opens inside the SAME link. This is what a header
        // region is on any rope whose links are larger than a TLV header, so it must not
        // pay a loop: the old absolute-offset cursor made `region` two adds, and charging
        // even a short walk to every descent cost the 2-link hop ~3% before this branch
        // existed. Not merely an optimisation of the loop below — it is the case the loop
        // is amortised over.
        if (c.at_.advance(links_, off)) return c;
        // Advancing the anchor is the only walk the whole descent pays. `off` may land
        // exactly on the chain's end (an empty region at the tail), which leaves
        // `at_.li == links_.size()` — a legal empty cursor, not a violation.
        std::size_t li = at_.li;
        std::size_t intra = at_.offset(links_) + off;
        while (li < links_.size() && intra >= links_[li].length) {
            intra -= links_[li].length;
            ++li;
        }
        c.at_.set(c.links_, li, intra);
        return c;
    }

    /**
     * @brief The unsigned byte at offset @p off (walks to its link).
     * @note Precondition: `off < size()` (debug-asserted). The grammar callers
     *       bounds-check before every read; this makes that contract visible and
     *       a violation loud instead of a silent wrong byte.
     */
    [[nodiscard]] std::uint8_t byte_at(std::size_t off) const noexcept {
        // Precondition, enforced in debug builds (zero release cost; fuzz + sanitizer CI
        // catches a violation): the byte must lie inside this cursor's window.
        assert(off < size());
        // A byte in the anchor's own link (every head byte of a frame whose head sits in its
        // first link) is one load; only a byte past it walks the chain.
        if (const std::byte* p = at_.near(off, 1)) return std::to_integer<std::uint8_t>(*p);
        const auto [li, intra] = seek(off);
        return std::to_integer<std::uint8_t>(links_[li].bytes()[intra]);
    }

    /**
     * @brief Load @p n little-endian bytes at @p off as a u64 (stitched across links).
     *
     * ONE `seek` then a forward walk — not @p n seeks. The trailer loads
     * (`parse_header`'s length field, a CRC value, an 8-byte timestamp) are the
     * cursor's densest reads, and paying the chain walk per byte made a straddling
     * timestamp cost eight of them.
     */
    [[nodiscard]] std::uint64_t load_le(std::size_t off, std::size_t n) const noexcept {
        // Same window containment @ref byte_at asserted once per byte.
        assert(n == 0 || off + n <= size());
        if (n == 0) return 0;
        std::uint64_t v = 0;
        unsigned shift = 0;
        if (const std::byte* p = at_.near(off, n)) {
            for (std::size_t k = 0; k < n; ++k, shift += 8u)
                v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(p[k])) << shift;
            return v;
        }
        std::size_t remaining = n;
        auto [li, intra] = seek(off);
        while (remaining > 0 && li < links_.size()) {
            const std::span<const std::byte> lb = links_[li].bytes();
            const std::size_t take = std::min(remaining, lb.size() - intra);
            for (std::size_t k = 0; k < take; ++k) {
                v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(lb[intra + k]))
                     << shift;
                shift += 8u;
            }
            remaining -= take;
            ++li;
            intra = 0;
        }
        return v;
    }

    /**
     * @brief Visit the @p n bytes at @p off as contiguous per-link sub-spans, in order.
     *
     * The CRC-feed seam: a range wholly inside one link yields a single span; a
     * straddling range yields one span per link it crosses, so the grammar's
     * incremental CRC crosses a link boundary with no concatenation buffer.
     * @note Precondition: `off + n <= size()`. Violating it is DEFINED, in every
     *       build (#986): the feed is truncated to the window, so no byte from
     *       outside it is ever handed to @p fn, and @ref poisoned latches — see
     *       that accessor for why the window is enforced here rather than left
     *       to the caller. The debug assert below still fires first, so a
     *       violation stays loud in a debug build and CI.
     */
    template <class Fn>
    void for_each_span(std::size_t off, std::size_t n, Fn&& fn) const {
        // The RELEASE guarantee (#986), not merely a debug precondition. `seek`'s
        // past-chain assert and the walk's `li < links_.size()` guard both miss a feed
        // that overshoots a NARROWED window while staying inside the chain: those bytes
        // really are in the chain, so nothing faults and no sanitizer can see it, and the
        // caller would be handed real bytes from the wrong place and told it succeeded.
        // Clamping is what makes the overshoot unable to produce a wrong byte at all;
        // the latch is what lets the decode boundary answer FRAME_TRUNCATED for it.
        // Taken by subtracting FROM size_ so no sum can wrap (`off + n` can).
        const std::size_t avail = size_ - (off < size_ ? off : size_);
        if (n > avail) [[unlikely]] {
            at_.poisoned = true;
            n = avail;
        }
        assert(!at_.poisoned && "rope_cursor_t: feed overshoots the cursor's window");
        // An empty feed names no byte, so it must not `seek` one: the grammar's CRC
        // feed calls this with n == 0 for an absent payload or trailer, at an offset
        // that is legitimately the end of the window.
        if (n == 0) return;
        if (const std::byte* p = at_.near(off, n)) {
            fn(std::span<const std::byte>(p, n));
            return;
        }
        std::size_t remaining = n;
        auto [li, intra] = seek(off);
        while (remaining > 0 && li < links_.size()) {
            const std::span<const std::byte> lb = links_[li].bytes();
            const std::size_t take = std::min(remaining, lb.size() - intra);
            if (take > 0) {
                fn(lb.subspan(intra, take));
                remaining -= take;
            }
            ++li;
            intra = 0;
        }
    }

   private:
    // Window offset -> (link index, intra-link offset), walking FORWARD from this
    // cursor's own anchor. The reads that use it (header/trailer stitching) sit at
    // small offsets, so this is about one step; bulk payload goes through
    // for_each_span, which seeks once then walks forward.
    [[nodiscard]] std::pair<std::size_t, std::size_t> seek(std::size_t off) const noexcept {
        std::size_t li = at_.li;
        std::size_t intra = at_.offset(links_) + off;
        while (li < links_.size() && intra >= links_[li].length) {
            intra -= links_[li].length;
            ++li;
        }
        // Precondition, enforced in debug builds (zero release cost; fuzz + sanitizer CI
        // catches a violation): `off` must name a byte the chain actually holds. The walk
        // above leaves `li == links_.size()` on a violation, which makes it an out-of-range
        // subscript in byte_at — the form the sanitizers DO see, rather than a real-but-
        // wrong byte they cannot — while for_each_span's `li < links_.size()` guard still
        // stops cleanly on it.
        assert(li < links_.size() && "rope_cursor_t: offset is past the end of the link chain");
        return {li, intra};
    }

    /** @brief The highest link index the fast path's 31-bit field holds. */
    static constexpr std::size_t kMaxLinkIndex = (std::size_t{1} << 31) - 1;

    /**
     * @brief The anchor without the fast path: a link index and the offset into that link.
     *        Every read walks the chain from it.
     */
    struct anchor_offset_t {
        std::size_t li = 0;     // link holding the cursor's first byte
        std::size_t intra = 0;  // offset of that byte within link `li`
        bool poisoned = false;  // the truncation latch, see `at_`

        [[nodiscard]] std::size_t offset(std::span<const view::view_t>) const noexcept {
            return intra;
        }
        void set(std::span<const view::view_t>, std::size_t link, std::size_t within) noexcept {
            li = link;
            intra = within;
        }
        // `region`'s shortcut: a sub-window that opens inside the anchor's own link.
        [[nodiscard]] bool advance(std::span<const view::view_t> links, std::size_t off) noexcept {
            if (li >= links.size() || off >= links[li].length - intra) return false;
            intra += off;
            return true;
        }
        // No byte is served without the walk.
        [[nodiscard]] static constexpr const std::byte* near(std::size_t, std::size_t) noexcept {
            return nullptr;
        }
    };

    /**
     * @brief The anchor with the fast path (`config_t::kRopeAnchorReads`): the cursor's first
     *        byte and the bytes from it to its link's end, which byte_at, load_le,
     *        for_each_span and region serve with no walk.
     *
     * The link index takes 31 bits and the latch the 32nd: one word, so caching the anchor's
     * bytes costs the cursor no size on any target. Its offset in the link is not stored
     * either; `offset` derives it from `base` on the slow paths, the only ones that need it.
     * 2^31 links would be a link table of tens of gigabytes, so the index never needs the bit.
     */
    struct anchor_reads_t {
        const std::byte* base = nullptr;
        std::size_t room = 0;
        std::uint32_t li : 31 = 0;
        std::uint32_t poisoned : 1 = 0;

        [[nodiscard]] std::size_t offset(std::span<const view::view_t> links) const noexcept {
            return li < links.size() ? static_cast<std::size_t>(base - links[li].bytes().data())
                                     : 0;
        }
        void set(std::span<const view::view_t> links, std::size_t link,
                 std::size_t within) noexcept {
            assert(link <= kMaxLinkIndex);
            li = static_cast<std::uint32_t>(link);
            if (li >= links.size()) {
                base = nullptr;
                room = 0;
                return;
            }
            const std::span<const std::byte> b = links[li].bytes();
            assert(within <= b.size() && "rope_cursor_t: anchor past its link's end");
            base = b.data() + within;
            room = b.size() - within;
        }
        [[nodiscard]] bool advance(std::span<const view::view_t>, std::size_t off) noexcept {
            if (off >= room) return false;
            base += off;
            room -= off;
            return true;
        }
        // The `n` bytes at `off` when they all lie in the anchor's own link, else nullptr.
        [[nodiscard]] const std::byte* near(std::size_t off, std::size_t n) const noexcept {
            return n <= room && off <= room - n ? base + off : nullptr;
        }
    };

    std::span<const view::view_t> links_;
    // The anchor, and the sticky window-truncation latch (#986) beside it. `mutable` for the
    // latch: the reads that set it are const and take the cursor by const&, which is exactly
    // what lets a boundary holding only a `const Cursor&` — parse_header — see its own feed's
    // violation. Nothing but `for_each_span`'s latch writes `at_` through a const cursor.
    // Keeps the cursor trivially copyable, as the walk stack's relocation memcpy needs.
    mutable std::conditional_t<graph::config_t::kRopeAnchorReads, anchor_reads_t, anchor_offset_t>
        at_;
    std::size_t size_ = 0;  // bytes available from the anchor
};

// The walk stack holds eight of these inline (`rope_decode.cpp`), so the cursor's size is stack
// on every rope decode: caching the anchor's bytes must not grow it. Six words on LP64 and on
// ILP32, with `config_t::kRopeAnchorReads` and without.
static_assert(sizeof(rope_cursor_t) <= 6 * sizeof(std::size_t),
              "rope_cursor_t grew: the rope walk stack carries eight of them");

}  // namespace tr::wire::grammar

namespace tr::wire {

/**
 * @brief The cheap INGRESS check (CONTEXT.md §Validation timing): top-level
 *        header + total-size anchor + the whole-frame trailer CRC, one linear scan.
 *
 * Everything ingress is allowed to verify, and nothing more: `parse_header` on
 * the root (bounds, `type == 0x00` reject, reserved-bit reject, `LL` width,
 * trailer sizing, and — when `opt.CR` is set — the trailer CRC, a LINEAR
 * link-by-link scan that never needs the tree) plus the `total == size` anchor.
 * No descent: a malformed child TLV surfaces its error where that level is
 * CONSUMED (per-TLV verify-at-access, ADR-0053), never at ingress. The strict
 * whole-tree walk remains available as the opt-in `validate_rope`.
 *
 * @param r The reassembled frame. Every link MUST be HOST (@ref
 *          view::rope_t::all_host) — a device link cannot be CPU-read to verify a
 *          CRC and is rejected with `FRAME_INVALID`.
 * @return `{}` when the root header, size anchor and (if present) root CRC hold;
 *         otherwise the `err_t` the grammar rejects with.
 */
[[nodiscard]] std::expected<void, err_t> check_frame(const view::rope_t& r);

/**
 * @brief STRICTLY validate one whole TLV frame delivered as a scatter-gather rope
 *        (ADR-0048 §1) — the opt-in eager whole-tree walk.
 *
 * Applies the exact `grammar::parse_header` grammar — bounds, `type == 0x00`
 * reject, reserved-bit reject, `LL` width, trailer sizing, the two-region CRC,
 * and trailing-bytes reject — over EVERY level of the rope's links WITHOUT
 * flattening. Iterative (no recursion) via the one `grammar::walk`; nesting
 * depth is bounded by the walk stack's spill source (RFC-0006 — no depth
 * constant), which is @p spill. NOT an ingress step (ingress is `check_frame`):
 * this is the strict mode a verify-all-then-apply consumer or a differential
 * test opts into (ADR-0053 §4).
 *
 * The sink models nothing, so the spill block is the ONLY allocation this call can
 * make: validating over an injected @p spill is allocation-free with respect to the
 * process heap, and `%mem::null_source()` turns it into a fixed 8-level bound that
 * answers `TLV_NESTING_TOO_DEEP` (#873, ADR-0079).
 *
 * @param r The reassembled frame. Every link MUST be HOST (@ref
 *          view::rope_t::all_host) — a device link cannot be CPU-read to verify a
 *          CRC and is rejected with `FRAME_INVALID`.
 * @param spill The block source the walk stack spills into once its inline slots are
 *              full. Default: the build's default root (#2288).
 * @return `{}` when @p r is exactly one valid frame; otherwise the `err_t` the
 *         grammar rejects with — identical to `tlv_node_t::over(flatten(r))`'s error for the
 *         same bytes, PROVIDED both are given the same depth resources.
 */
[[nodiscard]] std::expected<void, err_t> validate_rope(
    const view::rope_t& r, mem::block_source_t& spill = mem::default_root());

}  // namespace tr::wire
