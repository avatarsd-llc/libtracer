/**
 * @file
 * @brief `value_t` — the one block a publish costs (RFC-0028 §5.1, slice 3), and
 *        `value_ref_t`, the owning handle over it.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Before this header a vertex held its last-known value as a
 * `std::shared_ptr<const rope_t>`: a 16 B control block plus an 80 B `rope_t`, of which 48 B
 * were two inline `view_t`s that a single-link value leaves half empty — 104 B per publish on
 * the host, drawn through a throwing pmr channel that ADR-0079 Decision 3 had already ruled off
 * the hot path. ADR-0060 §1 named the end-state: one block packing the refcount and the value.
 * This is that block.
 *
 * ## Layout
 *
 * ```text
 * value_t                       (one try_alloc from the vertex's block_source_t per publish)
 * ┌──────────────┬────────────┬───────────┬──────────────────────────────────────────────┐
 * │ refs u32     │ links u32  │ source*   │ view_t links[n]                              │
 * └──────────────┴────────────┴───────────┴──────────────────────────────────────────────┘
 * ```
 *
 * The header is 16 B on a 64-bit host (12 B on rv32) and the payload is the value's link
 * chain, laid out in the same block: a single-link value is **40 B** on the host, where the
 * wrapper it replaces was 104 B. `refs` is a 32-bit atomic because a 32-bit AMO is native on
 * every target the library builds for, rv32 included. `source` is where the block came from,
 * so the last `release` reclaims it through the seam that served it (sized reclaim: the link
 * count is on the block, so no pool needs a header) — and a value therefore outlives nothing it
 * should not: an outstanding `value_ref_t` pins the block, exactly as the reader's own
 * `shared_ptr` did before (ADR-0069, deferred reclamation).
 *
 * The payload is a LINK CHAIN: a `value_t` is what a `rope_t` is to its readers — `links()`,
 * `only()`, `total_length()`, `walk()`, `materialize()` — and a SHARED value's bytes stay where
 * the producer or the transport put them (zero-copy is preserved, ADR-0053 §6). `rope_t` stays
 * the EGRESS and the WRITE type: a caller that needs one clones the links with
 * @ref tr::graph::value_t::rope.
 *
 * ## The inline arm (RFC-0028 §5.1, slice 5)
 *
 * A value BELOW its vertex's share threshold is COPIED, and the copy lands in the value's own
 * block — no second allocation for the bytes, no third for a segment header:
 *
 * ```text
 * value_t, inline                (one try_alloc; value_t::make_inline)
 * ┌──────────┬──────────┬─────────┬──────────────┬──────────────────────┬──────────────┐
 * │ refs u32 │ links=1  │ source* │ view_t link  │ segment_t (embedded) │ bytes[len]   │
 * └──────────┴──────────┴─────────┴──────────────┴──────────────────────┴──────────────┘
 * ```
 *
 * The one link is an ordinary `view_t` over a `segment_t` embedded in the same block, so the
 * whole read surface — `links()`, `only()`, `materialize()`, a `rope()` clone a sink keeps —
 * works unchanged: `view_t` has no owner-less byte form, and a `segment_t` is the smallest
 * owner it has. That owner is why the block is **80 + len bytes on the host (44 + len on
 * rv32)** and not the prototype's 24 + len: 16 B header + 24 B link + 40 B segment (12 + 12 +
 * 20 on rv32). It replaces the copy arm's THREE blocks (the value's link block, the copied
 * segment's header, its bytes) of the same total size.
 *
 * Two lifetimes share the block. `refs` counts VALUE references (slots, handles); the embedded
 * segment's refcount counts the LINK and every clone of it. The last value reference drops the
 * link's segment reference and nothing else, and the block goes back to its source when the
 * segment's count reaches zero — so a `rope_t` a sink cloned out of the value keeps the bytes
 * alive past the value, exactly as it would for a shared value's segment.
 *
 * A rope that is exactly one live inline value's bytes IS that value:
 * @ref tr::graph::value_t::make adopts it (one reference) instead of drawing a block, which is
 * how a terminus hands an inline copy to `graph_t::write`'s `rope_t` surface and still publishes
 * ONE block.
 *
 * ## Ownership
 *
 * A fresh block holds ONE reference, the maker's. `retain` / `release` move it around;
 * @ref tr::graph::value_ref_t is the RAII spelling and the only one application code should need.
 * The LKV slot policies (`%lkv_slot.hpp`) hold one reference per published value and hand one to
 * every reader; a STREAM ring holds one per retained entry; a subscribe-time latch holds one
 * until it has delivered.
 *
 * A value delivered to a subscriber callback (`const value_t&`) is valid **for the call**. A
 * sink that wants to keep it clones its links (@ref tr::graph::value_t::rope) — the delivered
 * object may be a stack-resident @ref tr::graph::value_storage_t that a branch write built over a
 * slice it never stored.
 */
#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <new>
#include <span>
#include <utility>
#include <vector>

#include "libtracer/core/backend.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/pin_instrument.hpp"
#include "libtracer/core/placement.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/segment.hpp"
#include "libtracer/core/view.hpp"

namespace tr::graph {

/**
 * @brief The lane a remote delivery rides toward its peer, and the shape of that lane's ring
 *        (ADR-0087 §2, #2144).
 *
 * A link that queues frames per peer keeps one ring per lane: one per (peer, vertex). The
 * graph fills this from the subscription edge, whose admission recorded the local vertex's
 * declaration; the link only applies it. Opaque to the link: @ref key is compared, never
 * dereferenced.
 */
struct delivery_lane_t {
    /** @brief The subscription edge the delivery comes from — one per (local vertex,
     *         subscriber), so per peer it names the vertex. Null: a frame from no vertex (a
     *         reply, a control frame), which rides the link's control lane. Always aligned to
     *         at least 4 bytes, so a link may keep a tag in its two low bits. */
    const void* key = nullptr;
    /** @brief The local vertex's retention depth at subscribe time: `1` is a SAMPLE (latest
     *         wins), `N` a STREAM of depth N. `0` reads as 1. */
    std::uint16_t depth = 1;
    /** @brief The vertex's §4.4 arm for a full STREAM ring: `false` sheds the oldest waiting
     *         frame, `true` refuses the newest. */
    bool reliable = false;
};

/**
 * @brief The reclaimer of an inline value's embedded segment (RFC-0028 §5.1, slice 5).
 *
 * One process-wide instance, @ref inline_value_backend. It allocates nothing: its only job is
 * the last segment reference's `destroy`, which hands the WHOLE block — header, link, segment
 * and bytes — back to the `block_source_t` the value was drawn from. It is also the identity
 * that marks a segment as embedded: a segment whose backend is this one lives inside a
 * `value_t`'s block (`value_t::inline_owner`).
 */
class inline_value_backend_t final : public mem::mem_backend_t {
   public:
    /** @brief The singleton's name, as census and diagnostics print it. */
    inline_value_backend_t() noexcept : mem::mem_backend_t("value_inline") {}
    /** @brief Return the enclosing value block to its source. Defined after `value_t`. */
    void destroy(view::segment_t* seg) noexcept override;
    /** @brief The inline bytes follow the segment header, so they are aligned to it. */
    [[nodiscard]] std::size_t alignment() const noexcept override {
        return mem::kInlinePayloadAlign;
    }
};

/**
 * @brief The one @ref inline_value_backend_t.
 *
 * Constructed on first use into static storage and NEVER destroyed: a value released during
 * static destruction (a graph with static storage duration) still reaches a live reclaimer.
 */
[[nodiscard]] inline inline_value_backend_t& inline_value_backend() noexcept {
    alignas(inline_value_backend_t) static std::byte storage[sizeof(inline_value_backend_t)];
    static inline_value_backend_t* const b = new (storage) inline_value_backend_t();
    return *b;
}

/**
 * @brief The "source" of a value whose header lives in a loaned receive block (RFC-0028 §6.9,
 *        #1626) — it serves nothing and reclaims nothing.
 *
 * A loaned value's header sits in the receive block's reserve (`mem::kRxLoanBytes`), and the
 * block goes back to ITS backend when the last segment reference drops, exactly as it did
 * before the value existed. So there is nothing for a value source to hand out or take back:
 * `try_alloc` refuses and `release` is never asked. It exists as an IDENTITY — non-null, so a
 * loaned value is a published block to every seam that tells a stack value from a shared one
 * (`value_ref_t::keep`, the target adopt), and unique, so the last release knows which arm it
 * is on.
 */
class rx_loan_source_t final : public mem::block_source_t {
   public:
    /** @brief The singleton's name, as census and diagnostics print it. */
    rx_loan_source_t() noexcept : mem::block_source_t("rx_loan") {}
    /** @brief Refuses: a loaned header is never drawn, it is placed. */
    [[nodiscard]] void* try_alloc(std::size_t, std::size_t) noexcept override { return nullptr; }
    /** @brief Never reached: the loaned arm of the last release returns before it. */
    void release(void*, std::size_t, std::size_t) noexcept override {}
};

/**
 * @brief The one @ref rx_loan_source_t. Static storage, never destroyed, for the reason
 *        @ref inline_value_backend gives.
 */
[[nodiscard]] inline rx_loan_source_t& rx_loan_source() noexcept {
    alignas(rx_loan_source_t) static std::byte storage[sizeof(rx_loan_source_t)];
    static rx_loan_source_t* const s = new (storage) rx_loan_source_t();
    return *s;
}

/**
 * @brief One published value: an intrusive refcount, its source, and its link chain, in one
 *        block (RFC-0028 §5.1).
 *
 * Never constructed directly — @ref make draws the block from a `block_source_t` and places the
 * header and the links in it; the last @ref release destroys the links and hands the block
 * back to that source. The read surface is the read-only half of `rope_t`'s, so a consumer
 * that used to receive `const rope_t&` reads a `const value_t&` the same way.
 */
class value_t {
   public:
    /** @brief Alignment every block is drawn and released at — the links' own. */
    static constexpr std::size_t kAlign = alignof(view::view_t) > alignof(void*)
                                              ? alignof(view::view_t)
                                              : alignof(void*);

    value_t(const value_t&) = delete;
    value_t& operator=(const value_t&) = delete;

    /**
     * @brief The block size a value with @p links links occupies — header plus chain.
     *
     * This is what a publish costs in bytes and what @ref release hands back to the source.
     */
    [[nodiscard]] static constexpr std::size_t bytes_for(std::size_t links) noexcept {
        return sizeof(value_t) + links * sizeof(view::view_t);
    }

    /**
     * @brief Mint a value over @p links, MOVING the chain out of the rope — no refcount
     *        traffic on the links.
     *
     * One `try_alloc` on @p source, nothrow (#477): exhaustion is `nullptr` and @p links is
     * left intact, so the caller still owns the chain it offered and can soft-fail.
     *
     * @param links  The chain to publish. Emptied on success; untouched on `nullptr`.
     * @param source The block source the value's block is drawn from and released to. Must
     *               outlive every reference to the value (the "handles do not outlive the
     *               graph's memory" contract the injection seam already imposes).
     * @return The value, holding ONE reference (the caller's), or `nullptr` when @p source
     *         refused the block.
     */
    [[nodiscard]] static value_t* make(view::rope_t&& links, mem::block_source_t& source) noexcept {
        // A rope that is exactly one live inline value's bytes IS that value: adopt it (one
        // reference) rather than drawing a second block that links to the first.
        if (links.link_count() == 1) {
            value_t* const inl = inline_owner(links.links()[0]);
            if (inl != nullptr && inl->try_retain()) {
                links = view::rope_t{};
                return inl;
            }
            // A loaned receive block (RFC-0028 §6.9): the record goes IN the block. One byte
            // tested inline; the claim and the placement are out of line and cold.
            const view::segment_t* const seg = links.links()[0].owner.get();
            if (seg != nullptr && seg->rx_loan != 0) [[unlikely]] {
                if (value_t* const loaned = make_loaned(links)) return loaned;
            }
        }
        const std::span<view::view_t> in = links.links();
        value_t* v = place(in.size(), source);
        if (v == nullptr) return nullptr;
        view::view_t* out = v->slots();
        for (std::size_t i = 0; i < in.size(); ++i) new (out + i) view::view_t(std::move(in[i]));
        links = view::rope_t{};  // the moved-from chain: drop it so the rope is empty, not a husk
        return v;
    }

    /**
     * @brief A delivery block (#3563): @ref make over @p links past the stack bound, for a
     *        vertex that retains nothing (a relay, a handler), marked so a later
     *        @ref value_ref_t::keep runs the class test on its links unless @p keep_shares (the
     *        delivering vertex declared `SHARE`). A keep of a published block still shares it.
     */
    [[nodiscard]] static value_t* make_delivered(std::span<const view::view_t> links,
                                                 mem::block_source_t& source,
                                                 bool keep_shares) noexcept {
        value_t* const v = make(links, source);
        if (v != nullptr && !keep_shares) v->n_ |= kKeepTests;
        return v;
    }
    /** @brief @ref make_delivered over a rope the caller hands over (links MOVE in). */
    [[nodiscard]] static value_t* make_delivered(view::rope_t&& links, mem::block_source_t& source,
                                                 bool keep_shares) noexcept {
        value_t* const v = make(std::move(links), source);
        // `make` may adopt a live inline value, which another thread can already read: only a
        // fresh block (never inline) is marked.
        if (v != nullptr && !keep_shares && !v->is_inline()) v->n_ |= kKeepTests;
        return v;
    }

    /**
     * @brief Mint a value over a COPY of @p links (one refcount clone per link).
     *
     * The spelling for a chain the caller does not own — a subview of an inbound frame, another
     * value's links. Same one-`try_alloc`, nothrow contract as the rope form.
     */
    [[nodiscard]] static value_t* make(std::span<const view::view_t> links,
                                       mem::block_source_t& source) noexcept {
        value_t* v = place(links.size(), source);
        if (v == nullptr) return nullptr;
        view::view_t* out = v->slots();
        for (std::size_t i = 0; i < links.size(); ++i) new (out + i) view::view_t(links[i]);
        return v;
    }

    /**
     * @brief The block size an INLINE value of @p len bytes occupies: header, its one link,
     *        the embedded segment, and the bytes — laid out by the placement module
     *        (@ref tr::mem::inline_block_bytes).
     */
    [[nodiscard]] static constexpr std::size_t inline_bytes_for(std::size_t len) noexcept {
        return mem::inline_block_bytes(bytes_for(1), len);
    }

    /**
     * @brief Mint an INLINE value of @p len bytes — the copy arm of the copy-or-share policy
     *        (RFC-0028 §5.1 / §5.3): ONE `try_alloc` of `inline_bytes_for(len)` on @p source.
     *
     * The bytes are UNINITIALISED: the maker fills them through @ref inline_bytes before it
     * publishes the value or hands out a reference (the only window in which a value's bytes
     * may be written). Nothrow (#477): exhaustion is `nullptr`.
     *
     * @return The value, holding ONE reference (the caller's), or `nullptr` when @p source
     *         refused the block or @p len does not fit the header's count.
     */
    [[nodiscard]] static value_t* make_inline(std::size_t len,
                                              mem::block_source_t& source) noexcept {
        if constexpr (sizeof(std::size_t) > sizeof(std::uint32_t)) {
            if (len > UINT32_MAX) return nullptr;
        }
        void* p = source.try_alloc(inline_bytes_for(len), kAlign);
        if (p == nullptr) return nullptr;
        // Born settled: its one link is the whole of its own block, owned and in HOST memory, so
        // the store rule shares it on every hint but `COPY` (@ref settled), by construction.
        auto* v = new (p) value_t(1U | kSettled, &source);
        view::segment_t* const seg =
            mem::place_inline(&inline_value_backend(), p, bytes_for(1), len);
        new (v->slots()) view::view_t{view::segment_ptr_t::adopt(seg), 0, len};
        return v;
    }

    /** @brief @ref make_inline over a copy of @p bytes — one block, one `memcpy`. */
    [[nodiscard]] static value_t* make_copy(std::span<const std::byte> bytes,
                                            mem::block_source_t& source) noexcept {
        value_t* v = make_inline(bytes.size(), source);
        if (v != nullptr && !bytes.empty())
            std::memcpy(v->inline_bytes().data(), bytes.data(), bytes.size());
        return v;
    }

    /**
     * @brief THE store decision (#3563): the block a vertex RETAINS for @p links under the
     *        vertex's effective @p hint, drawn from @p source.
     *
     * One rule for the local write and the received frame alike (@ref copies): owned bytes
     * are retained by reference, one link block and one refcount clone per link (@ref make),
     * unless the vertex declared `COPY` or, on `DEFAULT`, a copy of any link would draw a
     * smaller block than the one it sits in (`tr::mem::share_fits`). A chain with any LENT link
     * (`view_t::lent`: bytes the store does not own) is copied whatever the hint, so nothing a slot
     * or a ring holds outlives its lender. A copy is the whole chain in ONE inline block (@ref
     * make_inline). Exactly one live inline value's bytes is that value, already a block of its
     * own: one reference, no draw. Either arm is at most one `try_alloc`.
     *
     * @return The value holding ONE reference, or `nullptr` when @p source refused the block,
     *         or when a lent link is in DEVICE space (the CPU cannot copy it; such a value can be
     *         delivered, never retained). Owned DEVICE bytes are shared whatever the hint
     *         (@ref copies): the CPU does not copy them.
     */
    [[nodiscard]] static value_t* make_stored(std::span<const view::view_t> links,
                                              share_hint_t hint,
                                              mem::block_source_t& source) noexcept {
        if (links.size() == 1) {
            value_t* const inl = inline_owner(links[0]);
            if (inl != nullptr && inl->try_retain()) return inl;
        }
        const unsigned r = rule(links, hint);
        if ((r & kRuleCopies) == 0) {
            instrument::tick_pin();  // the block retained is the one the links already sit in
            value_t* const v = make(links, source);  // a fresh block: no other thread sees it
            if (v != nullptr && (r & kRuleSettled) != 0) v->n_ |= kSettled;
            return v;
        }
        std::size_t total = 0;
        for (const view::view_t& l : links) {
            if (!l.is_host()) return nullptr;  // only a lent DEVICE link is copied (@ref rule)
            total += l.length;
        }
        instrument::tick_copy();
        value_t* const v = make_inline(total, source);
        if (v == nullptr) return nullptr;
        std::byte* out = v->inline_bytes().data();
        for (const view::view_t& l : links) {
            if (l.length != 0) std::memcpy(out, l.bytes().data(), l.length);
            out += l.length;
        }
        return v;
    }

    /** @brief @ref make_stored over a rope the caller hands over: shared links MOVE in (no
     *         refcount traffic, @ref make, which adopts a whole inline value, as the span arm
     *         does, and may place an ingress loan); a copied chain leaves @p links as it was.
     *         Inline into the local write: it is that write's store decision. */
    [[gnu::always_inline]] [[nodiscard]] static value_t* make_stored(
        view::rope_t&& links, share_hint_t hint, mem::block_source_t& source) noexcept {
        // The local write's common shape, decided on the loads `make` takes anyway, by the
        // segment's backend tag: a HEAP or POOL segment is owned and never an inline value's
        // bytes (that backend is untagged), so a HOST one not loaned out that leaves at
        // most `fit_slack()` of itself unread passes the class test by that compare alone. It
        // is shared, and settled, on every hint but `COPY`. A BORROWED (lent, HOST) link on
        // the same loads is copied straight into one inline block, whatever the hint, as
        // @ref rule and the span arm would copy it. Any other link takes @ref rule.
        // On success the rope keeps the moved-from link, which its destructor drops.
        if (links.link_count() == 1) {
            view::view_t& l = links.links()[0];
            const view::segment_t* const o = l.owner.get();
            const mem::backend_tag tag = o != nullptr ? o->btag : mem::backend_tag::UNKNOWN;
            if (tag == mem::backend_tag::BORROWED) {
                instrument::tick_copy();
                value_t* const v = make_inline(l.length, source);
                if (v != nullptr && l.length != 0)
                    std::memcpy(v->inline_bytes().data(), l.bytes().data(), l.length);
                return v;
            }
            if ((tag == mem::backend_tag::HEAP || tag == mem::backend_tag::POOL) &&
                hint != share_hint_t::COPY && o->space == mem::mem_space_t::HOST &&
                o->rx_loan == 0 && o->bytes.size() - l.length <= fit_slack()) {
                value_t* const v = place(1, source, kSettled);
                if (v == nullptr) return nullptr;
                new (v->slots()) view::view_t(std::move(l));
                instrument::tick_pin();
                return v;
            }
        }
        const unsigned r = rule(std::as_const(links).links(), hint);
        if ((r & kRuleCopies) != 0) return make_stored(std::as_const(links).links(), hint, source);
        value_t* const v = make(std::move(links), source);
        if constexpr (kInstrumentCounters) {
            if (v != nullptr && !v->is_inline()) instrument::tick_pin();  // not an adoption
        }
        // Fresh unless `make` adopted a live inline value, which is born settled: so the
        // header is written only while no other thread can see the block.
        if (v != nullptr && (r & kRuleSettled) != 0 && !v->settled()) v->n_ |= kSettled;
        return v;
    }

    /**
     * @brief THE copy-or-share rule (RFC-0022 Amendment 4, #3563): whether a retaining store
     *        copies @p links rather than referencing them, under the vertex's effective @p hint.
     *
     * A lent link always copies; an owned DEVICE link never does. `DEFAULT` shares only when EVERY
     * link passes the class test
     * (`tr::mem::share_fits`: a copy of that link would draw no smaller a block than the one it
     * sits in), one link or many, so a rope of small windows into large blocks never holds one
     * receive block per frame. `COPY` and `SHARE` are the owner's overrides of that test. The
     * same rule on every build and on both paths, the local write and the received frame.
     */
    [[nodiscard]] static bool copies(std::span<const view::view_t> links,
                                     share_hint_t hint) noexcept {
        return (rule(links, hint) & kRuleCopies) != 0;
    }

    /** @brief @ref rule's answer: the store copies the chain. */
    static constexpr unsigned kRuleCopies = 1;
    /** @brief @ref rule's answer: every link is owned, HOST and passes the class test, so the
     *         block minted over the chain is @ref settled. */
    static constexpr unsigned kRuleSettled = 2;

    /**
     * @brief @ref copies, and whether the chain would pass it under `DEFAULT` whatever @p hint
     *        is (`kRuleSettled`): one pass over the chain, one load of each link's owner.
     *
     * The class test's ceiling is skipped for a link that leaves at most `fit_slack()` bytes of
     * its segment unread: its block is then no larger than a copy's, which no ceiling makes
     * smaller, so it passes. The slack is fixed by the build's layout, so the common link, the
     * whole of its own segment, is decided by one compare.
     */
    [[nodiscard]] static unsigned rule(std::span<const view::view_t> links,
                                       share_hint_t hint) noexcept {
        bool host = true;
        bool fit = true;
        for (const view::view_t& l : links) {
            const view::segment_t* const o = l.owner.get();
            if (o == nullptr) {  // no owned block: not lent, host, and it cannot be shared
                fit = false;
                continue;
            }
            if (l.lent()) return kRuleCopies;  // copied whatever the hint, the test unread
            host &= l.is_host();
            const std::size_t size = o->bytes.size();
            fit &= size - l.length <= fit_slack() ||
                   mem::share_fits(mem::segment_block_bytes(size, alignof(std::max_align_t)),
                                   inline_bytes_for(l.length));
        }
        const unsigned settled = (host && fit) ? kRuleSettled : 0U;
        // Owned DEVICE bytes are shared whatever the hint: the CPU does not copy them.
        if (!host || hint == share_hint_t::SHARE) return settled;
        if (hint == share_hint_t::COPY) return kRuleCopies | settled;
        return fit ? settled : kRuleCopies;
    }

    /**
     * @brief Whether this block is SETTLED (#3563): minted by the store rule over a chain that
     *        passed the class test with every link owned and in HOST memory, or an inline value.
     *
     * The mark is a fact about the links, which a block never changes once published, so a
     * retaining target under `DEFAULT` or `SHARE` takes the block as it is (@ref
     * shares_as_is) instead of running the test again. Only a fresh block is marked: a block
     * minted any other way (@ref make, @ref make_delivered, a `value_storage_t`, a copy of
     * another block's links) is not, whatever it links to.
     */
    [[nodiscard]] bool settled() const noexcept { return (n_ & kSettled) != 0; }

    /** @brief Whether a retaining store under @p hint takes this block with no test: it is
     *         @ref settled, not a delivery block (@ref keep_tests), and @p hint is not `COPY`. */
    [[nodiscard]] bool shares_as_is(share_hint_t hint) const noexcept {
        return ((n_ & (kSettled | kKeepTests)) == kSettled) & (hint != share_hint_t::COPY);
    }

    /** @brief Whether any of @p links is lent (`view_t::lent`): what @ref make_stored copies. */
    [[nodiscard]] static bool lends(std::span<const view::view_t> links) noexcept {
        bool any = false;
        for (const view::view_t& l : links) any |= l.lent();
        return any;
    }

    /**
     * @brief The inline value whose embedded segment @p link is the WHOLE of, or `nullptr`.
     *
     * The backend identity says the segment lives inside a value block; the full-window test
     * says the link is the value's bytes and not a subview of them (a subview is a different
     * value, and publishes as a link to this one).
     */
    [[nodiscard]] static value_t* inline_owner(const view::view_t& link) noexcept {
        view::segment_t* const seg = link.owner.get();
        if (seg == nullptr || seg->backend != &inline_value_backend()) return nullptr;
        if (link.offset != 0 || link.length != seg->bytes.size()) return nullptr;
        return reinterpret_cast<value_t*>(mem::inline_block_of(seg, bytes_for(1)));
    }

    /** @brief Whether this value's header lives in a loaned receive block (RFC-0028 §6.9). */
    [[nodiscard]] bool is_loaned() const noexcept { return source_ == &rx_loan_source(); }

    /** @brief Whether this value's bytes live in its own block (the copy arm). */
    [[nodiscard]] bool is_inline() const noexcept {
        return count() == 1 && slots()[0].owner.get() == embedded_segment() &&
               embedded_segment()->backend == &inline_value_backend();
    }

    /**
     * @brief The inline bytes, WRITABLE — for the maker to fill between @ref make_inline and
     *        publication. Precondition: @ref is_inline.
     */
    [[nodiscard]] std::span<std::byte> inline_bytes() noexcept {
        assert(is_inline());
        return embedded_segment()->bytes;
    }

    /** @brief Take one more reference. Relaxed: a holder retaining already owns one. */
    void retain() const noexcept { refs_.fetch_add(1, std::memory_order_relaxed); }

    /**
     * @brief Drop one reference; the last one destroys the links and returns the block to
     *        its source. Null-safe.
     *
     * Acquire-release on the decrement, the canonical intrusive release: the thread that frees
     * sees every write the other holders made before they released.
     */
    static void release(const value_t* v) noexcept { release_inline(v); }

    /** @brief The current reference count (a snapshot; for tests and accounting). */
    [[nodiscard]] std::uint32_t use_count() const noexcept {
        return refs_.load(std::memory_order_acquire);
    }

    /** @brief The source the block is released to, or `nullptr` for storage the caller owns
     *         (@ref value_storage_t). */
    [[nodiscard]] mem::block_source_t* source() const noexcept { return source_; }

    /** @brief The block's size in bytes: @ref inline_bytes_for its length for an inline value,
     *         else @ref bytes_for its link count. */
    [[nodiscard]] std::size_t block_bytes() const noexcept {
        return is_inline() ? inline_bytes_for(slots()[0].length) : bytes_for(count());
    }

    // ---- the read surface: `rope_t`'s read-only half ------------------------------------

    /** @brief The link chain, in order. */
    [[nodiscard]] std::span<const view::view_t> links() const noexcept {
        return std::span<const view::view_t>(slots(), count());
    }

    /** @brief Number of links in the chain. */
    [[nodiscard]] std::size_t link_count() const noexcept { return count(); }
    /** @brief Whether a keep runs the class test on this value's links: a delivery block
     *         @ref make_delivered minted, or a `value_storage_t` built, for a vertex that is not
     *         `SHARE`. A published block is never marked. */
    [[nodiscard]] bool keep_tests() const noexcept { return (n_ & kKeepTests) != 0; }

    /** @brief The single link of a one-link value. Precondition: `link_count() == 1`. */
    [[nodiscard]] const view::view_t& only() const noexcept {
        assert(count() == 1);
        return slots()[0];
    }

    /** @brief Total payload bytes across the chain. */
    [[nodiscard]] std::size_t total_length() const noexcept {
        std::size_t n = 0;
        for (const view::view_t& l : links()) n += l.length;
        return n;
    }

    /** @brief True iff every link is in HOST space (CPU-readable). */
    [[nodiscard]] bool all_host() const noexcept {
        for (const view::view_t& l : links()) {
            if (l.is_device()) return false;
        }
        return true;
    }

    /** @brief Visit each link's byte span in order. */
    template <class Fn>
    void walk(Fn&& fn) const {
        for (const view::view_t& l : links()) fn(l.bytes());
    }

    /**
     * @brief One contiguous view of the value: the link itself when there is one, else a
     *        flattened copy through @p backend.
     */
    [[nodiscard]] view::view_t materialize(
        mem::mem_backend_t& backend = mem::heap_backend()) const {
        if (count() == 1) return slots()[0];
        return rope().flatten(backend);
    }

    /** @brief The nothrow twin of @ref materialize — the flatten's refusal comes back by value. */
    [[nodiscard]] std::expected<view::view_t, view::flatten_err_t> try_materialize(
        mem::mem_backend_t& backend = mem::heap_backend()) const {
        if (count() == 1) return slots()[0];
        return rope().try_flatten(backend);
    }

    /** @brief One contiguous copy of the whole payload through @p backend (`rope_t::flatten`). */
    [[nodiscard]] view::view_t flatten(mem::mem_backend_t& backend = mem::heap_backend()) const {
        return rope().flatten(backend);
    }

    /** @brief The nothrow twin of @ref flatten — the refusal comes back by value. */
    [[nodiscard]] std::expected<view::view_t, view::flatten_err_t> try_flatten(
        mem::mem_backend_t& backend = mem::heap_backend()) const {
        return rope().try_flatten(backend);
    }

    /** @brief The links as byte spans, in order — the scatter-gather shape a link's `send`
     *         takes. Allocates the vector; @ref try_to_iovec is the nothrow spelling. */
    [[nodiscard]] std::vector<std::span<const std::byte>> to_iovec() const {
        std::vector<std::span<const std::byte>> iov;
        iov.reserve(count());
        for (const view::view_t& l : links()) iov.push_back(l.bytes());
        return iov;
    }

    /** @brief The links as byte spans into CALLER storage (#1781) — `rope_t::to_iovec`'s span
     *         form: fills `min(out.size(), n)` spans and returns the link count, allocating
     *         nothing. */
    [[nodiscard]] std::size_t to_iovec(std::span<std::span<const std::byte>> out) const noexcept {
        const std::span<const view::view_t> ls = links();
        const std::size_t n = ls.size() < out.size() ? ls.size() : out.size();
        for (std::size_t i = 0; i < n; ++i) out[i] = ls[i].bytes();
        return ls.size();
    }

    /** @brief Nothrow @ref to_iovec into @p out (cleared first).
     *  @retval false @p out could not be reserved; it is left empty. */
    [[nodiscard]] bool try_to_iovec(std::vector<std::span<const std::byte>>& out) const noexcept {
        out.clear();
        if (!tr::detail::try_reserve(out, count())) return false;
        for (const view::view_t& l : links())
            out.push_back(l.bytes());  // reserved — no reallocation
        return true;
    }

    /**
     * @brief A `rope_t` over this value's links — one refcount clone per link.
     *
     * The bridge to every seam that speaks `rope_t` (egress, decode, a sink that keeps the
     * value past the call). A chain longer than the rope's inline buffer allocates the rope's
     * spill.
     */
    [[nodiscard]] view::rope_t rope() const {
        view::rope_t r;
        for (const view::view_t& l : links()) r.append(l);
        return r;
    }

   private:
    friend class value_ref_t;  // %value_ref_t::reset names release_inline.

    /** @brief @ref release with its fast path (null test, decrement, branch) always inlined;
     *         the last reference's teardown stays one call. Reached through
     *         %value_ref_t::reset only (#2710); @ref release itself is left to the inliner. */
    [[gnu::always_inline]] static void release_inline(const value_t* v) noexcept {
        if (v == nullptr) return;
        if (v->refs_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        destroy(const_cast<value_t*>(v));
    }

    template <std::size_t N>
    friend class value_storage_t;
    friend class inline_value_backend_t;

    /** @brief The segment an inline value embeds, where the placement module put it after its
     *         one link (meaningful only when @ref is_inline). */
    [[nodiscard]] view::segment_t* embedded_segment() const noexcept {
        return reinterpret_cast<view::segment_t*>(
            const_cast<std::byte*>(reinterpret_cast<const std::byte*>(this)) +
            mem::inline_segment_offset(bytes_for(1)));
    }

    /**
     * @brief Take a reference only while one is still held — the weak-to-strong upgrade a
     *        rope over an inline value's bytes needs, since the rope pins the BLOCK (through
     *        the segment) but not the VALUE: once the last value reference is gone the value
     *        is dead, and resurrecting it would publish a link that was already torn down.
     */
    [[nodiscard]] bool try_retain() const noexcept {
        std::uint32_t n = refs_.load(std::memory_order_relaxed);
        while (n != 0) {
            if (refs_.compare_exchange_weak(n, n + 1, std::memory_order_acquire,
                                            std::memory_order_relaxed))
                return true;
        }
        return false;
    }

    /**
     * @brief The last reference's teardown: destroy the links, hand the block back.
     *
     * Out of line and cold on purpose. @ref release is inlined at every handle destructor —
     * a slot swap, a latch reset, a delivered edge snapshot — and the common outcome there is
     * "somebody else still holds it": one decrement and a branch. Inlining the teardown too
     * (the virtual `release`, the size arithmetic, the links' destructors) at each of those
     * sites re-partitioned the graph's inline budget by ~100 B per function on the symbol
     * ratchet, for a path that runs once per value. One call, in `.text.unlikely`.
     */
    [[gnu::noinline, gnu::cold]] static void destroy(value_t* self) noexcept {
        if (self->is_loaned()) {
            // The header lives INSIDE the block its one link references, so the link is the
            // last thing touched: moved out first, the view torn down, and the block returned
            // to its backend as the moved reference drops — possibly freeing this header.
            view::segment_ptr_t link = std::move(self->slots()[0].owner);
            self->slots()[0].~view_t();
            return;
        }
        if (self->is_inline()) {
            // The link's segment reference is the block's; move it OUT first, so the view's
            // own teardown writes nothing into a block its last reference may free. The block
            // goes back to its source when the segment's count reaches zero — now, or when the
            // last rope a sink cloned out of this value lets go.
            view::segment_ptr_t link = std::move(self->slots()[0].owner);
            self->slots()[0].~view_t();
            return;  // `link` drops here: inline_value_backend_t::destroy reclaims the block
        }
        mem::block_source_t* const source = self->source_;
        const std::size_t bytes = self->block_bytes();
        self->~value_t();
        if (source != nullptr) source->release(self, bytes, kAlign);
    }

    /**
     * @brief The ingress loan (RFC-0028 §6.9, #1626): place the value over @p links' one link
     *        IN the reserve of the receive block that link views, and move the link in.
     *
     * The block's `rx_loan` bit says the reserve exists (`view::alloc_rx` set it); the claim
     * word says nobody placed a value in it yet. A link that reaches into the reserve itself
     * is refused (no transport hands one out, and the header would overlay its bytes). Every
     * refusal returns `nullptr` and leaves @p links intact, so the caller draws its record
     * from its source exactly as it would for an ordinary block.
     *
     * The value holds one reference to the block it lives in, through its own link, so the
     * block outlives the header by construction; the last value reference's teardown
     * (`destroy()`) moves that link out before dropping it.
     */
    [[gnu::noinline, gnu::cold]] static value_t* make_loaned(view::rope_t& links) noexcept {
        view::view_t& link = links.links()[0];
        view::segment_t* const seg = link.owner.get();
        if (link.offset < mem::kRxLoanBytes || !view::claim_rx_loan(seg)) return nullptr;
        auto* const v =
            new (seg->bytes.data() + mem::kRxLoanValueOffset) value_t(1, &rx_loan_source());
        new (v->slots()) view::view_t(std::move(link));
        links = view::rope_t{};
        return v;
    }

    /** @brief Place the header; the links follow and are the caller's to construct. */
    value_t(std::uint32_t n, mem::block_source_t* source) noexcept
        : refs_(1), n_(n), source_(source) {}

    /** @brief Destroy the links. The block itself is the caller's (see @ref release). */
    ~value_t() {
        view::view_t* s = slots();
        const std::size_t n = count();  // read once: the link destructors may write memory
        for (std::size_t i = 0; i < n; ++i) s[i].~view_t();
    }

    /** @brief Draw and place a header for @p n links; the link slots are uninitialised. */
    [[nodiscard]] static value_t* place(std::size_t n, mem::block_source_t& source,
                                        std::uint32_t mark = 0) noexcept {
        if (n > kCountMask) return nullptr;  // a chain the header cannot count
        void* p = source.try_alloc(bytes_for(n), kAlign);
        if (p == nullptr) return nullptr;
        return new (p) value_t(static_cast<std::uint32_t>(n) | mark, &source);
    }

    /** @brief The link slots, which start right after the header. */
    [[nodiscard]] view::view_t* slots() noexcept {
        return reinterpret_cast<view::view_t*>(reinterpret_cast<std::byte*>(this) +
                                               sizeof(value_t));
    }
    /** @brief The link slots, read-only. */
    [[nodiscard]] const view::view_t* slots() const noexcept {
        return reinterpret_cast<const view::view_t*>(reinterpret_cast<const std::byte*>(this) +
                                                     sizeof(value_t));
    }

    /** The bit of `n_` that marks a delivery block (see keep_tests()). */
    static constexpr std::uint32_t kKeepTests = 1U << 31;
    /** The bit of `n_` that marks a settled block (see settled()); the rest is the count. */
    static constexpr std::uint32_t kSettled = 1U << 30;
    /** The link count's bits: a chain of more links is refused (`place`). */
    static constexpr std::uint32_t kCountMask = kSettled - 1;
    /** @brief The bytes a link may leave unread of its one-block segment and still pass the
     *         class test without its ceiling (@ref rule): a copy's fixed part minus the
     *         segment's header. A compile-time constant of the build's layout. */
    [[nodiscard]] static constexpr std::size_t fit_slack() noexcept {
        return inline_bytes_for(0) - mem::segment_block_bytes(0, alignof(std::max_align_t));
    }
    /** The link count, without the marks. */
    [[nodiscard]] std::uint32_t count() const noexcept { return n_ & kCountMask; }

    mutable std::atomic<std::uint32_t> refs_; /**< @brief Outstanding references. */
    std::uint32_t n_; /**< @brief Link count — the block's size — and the keep_tests() and
                           settled() marks. */
    mem::block_source_t* source_; /**< @brief Where the block is released to. */
};

#if defined(__riscv) && __riscv_xlen == 32
// The rv32 layout the MID counted-ledger rows derive their copy-or-share counts from (#3563,
// cpp/bench/ledger/copies.json `ws-server rx`, `udp rx default-stored`): a one-block segment's
// header and an inline value's fixed part. A layout change moves those rows; re-derive them.
static_assert(mem::segment_header_bytes(alignof(std::max_align_t)) == 32,
              "rv32 segment header: the MID copies ledger rows assume 32 B");
static_assert(value_t::inline_bytes_for(0) == 44,
              "rv32 inline value header: the MID copies ledger rows assume 44 B");
#endif

static_assert(value_t::inline_bytes_for(0) >=
                  mem::segment_block_bytes(0, alignof(std::max_align_t)),
              "a copy's fixed part holds a segment header, so the fit slack is never negative");
static_assert(sizeof(value_t) % alignof(view::view_t) == 0,
              "the links follow the header in the same block, so the header must end on a "
              "link boundary — pad the header explicitly if a member is added");
static_assert(mem::kRxLoanValueOffset % value_t::kAlign == 0 &&
                  mem::kRxLoanValueOffset >= sizeof(view::rx_loan_word_t) &&
                  mem::kRxLoanValueOffset + value_t::bytes_for(1) <= mem::kRxLoanBytes,
              "a loaned receive block's reserve must hold the claim word and a one-link value "
              "header, aligned (RFC-0028 §6.9)");

/**
 * @brief The last segment reference of an inline value: hand the whole block back.
 *
 * The header outlives the value on purpose — `refs`, the count and `source` are trivially
 * destructible and nothing tore them down — so the reclaimer reads `source` here.
 */
inline void inline_value_backend_t::destroy(view::segment_t* seg) noexcept {
    std::byte* const block = mem::inline_block_of(seg, value_t::bytes_for(1));
    const auto* const v = reinterpret_cast<const value_t*>(block);
    mem::block_source_t* const source = v->source_;
    const std::size_t bytes = value_t::inline_bytes_for(seg->bytes.size());
    seg->~segment_t();
    if (source != nullptr) source->release(block, bytes, value_t::kAlign);
}

/**
 * @brief An owning reference to a vertex's PUBLISHED value — what @ref graph_t::read and
 *        @ref graph_t::await hand back, and what every slot policy's `load()` returns.
 *
 * A read of a PUBLISHED value returns a reference to it; a read that COMPOSES a new value
 * (@ref graph_t::read_children_folded and its siblings, a field read) returns a reference to
 * a fresh composed block (@ref tr::graph::value_ref_t::composed) — every value read answers this
 * one type (RFC-0028 D11), a HANDLER's `on_read` included. Measured when the rule was drawn, both
 * arms alternating inside one binary on a 24-thread host: median 1.37x aggregate for the reference
 * over a rope copy, and p50 improving most where it hurts most — 2,104 ns to 1,193 ns at sixteen
 * readers on one shared vertex.
 *
 * Holding one keeps the value's block alive — and under an injected `block_source_t` that is a
 * real obligation: the block was drawn from the graph's source, so an outstanding reference
 * pins it (ADR-0069, deferred reclamation). **A `value_ref_t` must not outlive the graph it
 * was read from.**
 */
class value_ref_t {
   public:
    value_ref_t() = default;

    /** @brief Adopt a reference the caller already holds (a fresh @ref value_t::make, a
     *         slot's retained load). */
    [[nodiscard]] static value_ref_t adopt(value_t* v) noexcept { return value_ref_t{v}; }

    /** @brief Take a NEW reference on @p v (one `retain`). */
    [[nodiscard]] static value_ref_t share(const value_t* v) noexcept {
        if (v != nullptr) v->retain();
        return value_ref_t{const_cast<value_t*>(v)};
    }

    /**
     * @brief Take ownership of a freshly COMPOSED value, giving it a published value's shape.
     *
     * The composed branch read builds a rope no vertex published; this is what lets it answer
     * the same signature. It draws one block from @p source, which the published path does not
     * pay; measured neutral (1.00x over 30 paired samples), because a subtree walk dominates it.
     * The graph passes its own value source (#2052), so a graph given its own source takes
     * nothing from the default root for a composed read; the default is the host value
     * sub-pool (`mem::value_source()`, #1777).
     *
     * @return The reference, or an EMPTY one when @p source refused the block (#477).
     */
    [[nodiscard]] static value_ref_t composed(
        view::rope_t&& r, mem::block_source_t& source = mem::value_source()) noexcept {
        return value_ref_t{value_t::make(std::move(r), source)};
    }

    /**
     * @brief Mint a value over a COPY of @p bytes — the INLINE arm (@ref value_t::make_copy):
     *        one block from @p source, the bytes in it, no segment of their own.
     *
     * The spelling a HANDLER's `on_read` uses for a value it computes (RFC-0028 D11): a scalar
     * reading costs exactly this one block, where the rope it used to answer cost a segment for
     * the bytes and a block to wrap it.
     *
     * @return The reference, or an EMPTY one when @p source refused the block (#477).
     */
    [[nodiscard]] static value_ref_t copy(
        std::span<const std::byte> bytes,
        mem::block_source_t& source = mem::value_source()) noexcept {
        return value_ref_t{value_t::make_copy(bytes, source)};
    }

    /**
     * @brief Keep a BORROWED value past the call that lent it — the one way a seam that was
     *        handed `const value_t&` (a subscriber callback, `handlers_t::on_write`,
     *        `handlers_t::on_admit`) retains it (RFC-0028 D10).
     *
     * A value drawn from a source (a published block — what a subscription edge delivers) is
     * SHARED: one refcount bump, no allocation, unless a link is LENT, which is copied once
     * into a block from @p source (#3563). A value with no source is caller-owned storage
     * on the writer's stack (`value_storage_t`, the relay and local-handler shape), which dies
     * when the call returns, so it takes ONE block under the store rule with the build's default
     * hint (@ref value_t::make_stored, #3563): its links' references are cloned into the block
     * when every link passes the class test, and otherwise the bytes are copied once into it, as
     * they are when a link is LENT. So a keep that outlives the call (an app keep, a frame a link
     * queues) never holds a large receive block for a small value: the receiver pays one
     * right-sized block, and only when something keeps or queues the value.
     *
     * Storage the graph built carries the graph's value source, and that block is PROMOTED
     * once per storage: the first keep draws it from that source and records it in the
     * storage, and every later keep — from any thread, during the call — shares it with one
     * refcount bump. Two first keeps that race both draw; the one that records its block
     * wins, and the other gives its block back and shares the winner's. Storage given no
     * source draws a block per keep from @p source.
     *
     * Never keep the reference itself, or its address: a stack value's storage asserts, on the
     * way out, that nothing did.
     *
     * @return The reference, or an EMPTY one when the source refused the block and no other
     *         keep had recorded one (#477, exhaustion by value).
     */
    [[nodiscard]] static value_ref_t keep(
        const value_t& v, mem::block_source_t& source = mem::value_source()) noexcept {
        // One keep rule (#3563): a value a relay or handler delivers (its stack storage, or
        // the block `make_delivered` mints past the stack bound) takes the class test unless
        // the delivering vertex declared `SHARE`, so a slow keeper never pins whole receive
        // blocks behind a vertex that did not ask for it; a published block is shared. A LENT
        // link is copied whatever the hint: kept, it would outlive its lender.
        const share_hint_t hint = v.keep_tests() ? kDefaultShareHint : share_hint_t::SHARE;
        if (v.source() != nullptr) {
            // A delivery block records no keep: K keeps of one are K copies (each the size of
            // the value, each drawn only when something keeps).
            if (!value_t::copies(v.links(), hint)) return share(&v);
            return value_ref_t{value_t::make_stored(v.links(), hint, source)};
        }
        // The storage's promotion word sits right before its value (`value_storage_t`): the
        // source to draw from, or the promoted block tagged in bit 0, or 0 for no source.
        auto& word = *reinterpret_cast<std::atomic<std::uintptr_t>*>(
            reinterpret_cast<std::uintptr_t>(&v) - sizeof(std::atomic<std::uintptr_t>));
        std::uintptr_t w = word.load(std::memory_order_acquire);
        if (w == 0) return value_ref_t{value_t::make_stored(v.links(), hint, source)};
        if ((w & 1U) == 0) {
            value_t* const mine =
                value_t::make_stored(v.links(), hint, *reinterpret_cast<mem::block_source_t*>(w));
            if (mine == nullptr) {
                w = word.load(std::memory_order_acquire);  // refused: another keep may have won
            } else {
                mine->retain();  // the storage's reference, dropped as the storage dies
                if (word.compare_exchange_strong(w, reinterpret_cast<std::uintptr_t>(mine) | 1U,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire))
                    return value_ref_t{mine};
                value_t::release(mine);  // lost the race: both references, block given back
                value_t::release(mine);
            }
            if ((w & 1U) == 0) return value_ref_t{};
        }
        return share(reinterpret_cast<const value_t*>(w & ~std::uintptr_t{1}));
    }

    /** @brief A copy is one more reference to the same value. */
    value_ref_t(const value_ref_t& other) noexcept : p_(other.p_) {
        if (p_ != nullptr) p_->retain();
    }
    /** @brief A move takes @p other's reference and leaves it empty. */
    value_ref_t(value_ref_t&& other) noexcept : p_(other.p_) { other.p_ = nullptr; }
    /** @brief Copy-and-swap: the old reference is dropped as @p other dies. */
    value_ref_t& operator=(value_ref_t other) noexcept {
        std::swap(p_, other.p_);
        return *this;
    }
    ~value_ref_t() { value_t::release(p_); }

    /** @brief Drop the reference, leaving this empty. Always inlined, the decrement and its test
     *         included, so the size of a caller that drops a reference by name does not follow
     *         the inliner's choice for the destructor (#2710). */
    [[gnu::always_inline]] void reset() noexcept {
        value_t::release_inline(p_);
        p_ = nullptr;
    }

    /** @brief The referenced value. Undefined if this reference is empty. */
    [[nodiscard]] const value_t& operator*() const noexcept { return *p_; }
    /** @brief Member access on the referenced value. */
    [[nodiscard]] const value_t* operator->() const noexcept { return p_; }
    /** @brief The referenced value, or null. */
    [[nodiscard]] const value_t* get() const noexcept { return p_; }
    /** @brief Whether this reference names a value. */
    [[nodiscard]] explicit operator bool() const noexcept { return p_ != nullptr; }

    /** @brief Identity: two references to the same block. */
    [[nodiscard]] friend bool operator==(const value_ref_t& a, const value_ref_t& b) noexcept {
        return a.p_ == b.p_;
    }
    /** @brief Identity against a raw value pointer (`nullptr` tests emptiness). */
    [[nodiscard]] friend bool operator==(const value_ref_t& a, const value_t* b) noexcept {
        return a.p_ == b;
    }

   private:
    explicit value_ref_t(value_t* p) noexcept : p_(p) {}

    value_t* p_ = nullptr;
};

/**
 * @brief Caller-owned storage for a value of up to @p N links that is never published —
 *        the shape a branch write delivers a slice it did not store in (RFC-0005).
 *
 * The value lives in this object, so no source is drawn from and nothing is released: the
 * header's `source` is null. It holds the ONE reference the storage owns; a consumer must not
 * keep a reference past the storage's lifetime (asserted in debug builds).
 *
 * One word before the value is its PROMOTION word (@ref value_ref_t::keep): the source a keep
 * draws the value's one shared block from (the graph passes its value source), then that
 * block, tagged in bit 0, with the reference the storage drops as it dies. A storage nothing
 * keeps pays that word and nothing else.
 */
template <std::size_t N>
class value_storage_t {
   public:
    /** @brief Build over a copy of @p links (one refcount clone per link); a keep draws from
     *         @p source, or from its own argument when it is null, and runs the class test
     *         unless @p keep_shares (the delivering vertex declared `SHARE`, #3563).
     *         Precondition: `links.size() <= N`. */
    explicit value_storage_t(std::span<const view::view_t> links,
                             mem::block_source_t* source = nullptr,
                             bool keep_shares = false) noexcept
        : promotion_(reinterpret_cast<std::uintptr_t>(source)) {
        assert(links.size() <= N);
        auto* v = new (buf_) value_t(header(links.size(), keep_shares), nullptr);
        view::view_t* out = v->slots();
        for (std::size_t i = 0; i < links.size(); ++i) new (out + i) view::view_t(links[i]);
    }
    /** @brief Build over one link. */
    explicit value_storage_t(const view::view_t& link,
                             mem::block_source_t* source = nullptr) noexcept
        : value_storage_t(std::span<const view::view_t>(&link, 1), source) {}
    /** @brief Build over a rope's chain. Precondition: `r.link_count() <= N`. */
    explicit value_storage_t(const view::rope_t& r, mem::block_source_t* source = nullptr,
                             bool keep_shares = false) noexcept
        : value_storage_t(r.links(), source, keep_shares) {}
    /** @brief Build over a rope's chain by MOVING its links in — no refcount traffic; @p r is
     *         left empty. Precondition: `r.link_count() <= N`. */
    explicit value_storage_t(view::rope_t&& r, mem::block_source_t* source = nullptr,
                             bool keep_shares = false) noexcept
        : promotion_(reinterpret_cast<std::uintptr_t>(source)) {
        const std::span<view::view_t> in = r.links();
        assert(in.size() <= N);
        auto* v = new (buf_) value_t(header(in.size(), keep_shares), nullptr);
        view::view_t* out = v->slots();
        for (std::size_t i = 0; i < in.size(); ++i) new (out + i) view::view_t(std::move(in[i]));
        r = view::rope_t{};
    }

    value_storage_t(const value_storage_t&) = delete;
    value_storage_t& operator=(const value_storage_t&) = delete;

    ~value_storage_t() {
        static_assert(offsetof(value_storage_t, buf_) == sizeof(promotion_),
                      "value_ref_t::keep finds the promotion word right before the value");
        assert(get().use_count() == 1 && "a reference to a stack value outlived its storage");
        const std::uintptr_t w = promotion_.load(std::memory_order_acquire);
        if ((w & 1U) != 0) [[unlikely]]
            drop_promoted(w);
        value_t::release(&get());  // the last reference: destroys the links, frees nothing
    }

    /** @brief The value. */
    [[nodiscard]] const value_t& get() const noexcept {
        return *reinterpret_cast<const value_t*>(buf_);
    }
    /** @brief The value, by conversion. */
    [[nodiscard]] operator const value_t&() const noexcept { return get(); }

   private:
    static_assert(alignof(mem::block_source_t) > 1, "bit 0 of the promotion word is the tag");
    static_assert(value_t::kAlign > 1, "bit 0 of a promoted block is the tag");

    /** @brief The header word for @p n links: the count, and the keep mark unless the
     *         delivering vertex shares (`value_t::keep_tests`). */
    [[nodiscard]] static std::uint32_t header(std::size_t n, bool keep_shares) noexcept {
        return static_cast<std::uint32_t>(n) | (keep_shares ? 0U : value_t::kKeepTests);
    }

    /**
     * @brief Drop the storage's reference to the block a keep promoted it to.
     *
     * Out of line and cold, as `value_t::destroy` is: the storage is built on every
     * delivery from the stack, and a keep is the uncommon outcome, so the destructor at each
     * of those sites carries one test and a call, not an inlined release.
     */
    [[gnu::noinline, gnu::cold]] static void drop_promoted(std::uintptr_t w) noexcept {
        value_t::release(reinterpret_cast<const value_t*>(w - 1));
    }

    /** @brief The source a keep draws from, or the promoted block tagged in bit 0. Mutable:
     *         a keep records the block through a `const` storage's value, as a retain bumps
     *         a `const` value's count. */
    mutable std::atomic<std::uintptr_t> promotion_;
    alignas(value_t::kAlign) std::byte buf_[value_t::bytes_for(N)]; /**< @brief In-place block. */
};

}  // namespace tr::graph
