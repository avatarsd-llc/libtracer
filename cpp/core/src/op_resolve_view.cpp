/**
 * @file
 * @brief The OWNING rope-tier instantiation of the ONE templated terminus resolve walk (ADR-0053
 *        §7): the `view_node` reader over `wire::tlv_view_t` (the lazy rope-backed decode node,
 *        ADR-0053 §1).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Its own translation unit so a span-only
 * MCU target that never links the lazy tier never instantiates this walk
 * (ADR-0048 §1 / ADR-0047 templating rule) — exactly as `op_resolve.cpp`
 * instantiates the span-tier `arena_node` reader and NOTHING else.
 *
 * The reader adapts a forward-only `tlv_view_t` to the node-reader concept
 * (op_resolve_walk.hpp): header facts delegate to the view; the small contiguous
 * `wire`/`body` spans the walk reads for parsing are materialized once per node
 * into a refcounted segment (a single-link rope is adopted zero-copy, ADR-0053 §6;
 * a multi-link one pays one flatten). The OWNERSHIP path is scatter-gather (ADR-0053
 * ⑤): `own_wire` adopts a multi-link flatten instead of copying it twice, and
 * `pin_wire` stores an opted-in payload as a zero-copy subrope of the delivery
 * (ADR-0042 §3 on the rope tier). There is no `canonical_path()` any more: under
 * RFC-0018 a `PATH` body is packed records with one spelling per address, so
 * `path_lookup_key` reads `body()` on BOTH tiers — here that is the node's own
 * materialized span, which the rope tier had to build regardless.
 */

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/tlv_view.hpp"
#include "op_resolve_walk.hpp"

namespace tr::graph {
namespace {

/**
 * @brief The per-resolve flatten seam (#766): the injected byte backend every rope-tier
 *        flatten of ONE resolve draws from, plus the sticky "a flatten was refused" flag
 *        that makes the refusal answerable by value.
 *
 * One instance lives on `op_resolver_t::resolve`'s stack and every `view_node` of that walk
 * points at it — nodes are copied by value (`parsed_fwd_t` holds them so), and each node
 * caches its own materialize, so the failure signal cannot live in a node: a refusal seen
 * while reading the `dst` PATH's third NAME must still be visible at the walk's decision
 * point. The flag is sticky by construction — nothing clears it inside a resolve.
 *
 * This stays rope-tier-local. The SPAN tier takes its backend as a `resolve_node` ARGUMENT
 * instead (#801): it has no flag to carry (a borrowed arena span cannot be shortened by a
 * refusal), and `arena_node` is copied by value on a hot walk, so it is kept two words wide.
 * A `view_node` needs the pointer regardless, because `ensure_cache` is reached from
 * `wire()`/`body()`, which take no arguments — and it is already a heavyweight node.
 */
struct flatten_seam_t {
    mem::mem_backend_t* backend =
        nullptr;          /**< @brief Injected byte backend; null ⇒ `heap_backend()`. */
    bool refused = false; /**< @brief A flatten was refused during this walk. */
};

/**
 * @brief The owning rope-tier node-reader (ADR-0053 §7): one lazy `tlv_view_t` adapted to the node-
 *        reader concept the templated `resolve_node` walks.
 *
 * Default- and
 * copy-constructible (parsed_fwd_t holds nodes by value); a copy bumps segment
 * refcounts, never bytes. A copy shares the walk's @ref flatten_seam_t — the backend
 * injection and the refusal flag are per-RESOLVE, not per-node.
 */
class view_node {
   public:
    view_node() = default;
    explicit view_node(wire::tlv_view_t v, flatten_seam_t* seam = nullptr) noexcept
        : v_(std::move(v)), seam_(seam) {}
    /** @brief A root node over a copy of @p v whose chain draws from @p src (null: @p v's
     *         own source), made in place; @ref copied says whether the source served it. */
    view_node(const wire::tlv_view_t& v, mem::block_source_t* src, flatten_seam_t* seam)
        : v_(v.try_copy(src)), seam_(seam) {}
    /** @brief Whether the root's copy was served (see the copying constructor). */
    [[nodiscard]] bool copied() const noexcept { return v_.has_value(); }

    [[nodiscard]] type_t type() const noexcept { return v_->type(); }
    [[nodiscard]] opt_t opt() const noexcept { return v_->opt(); }
    [[nodiscard]] bool structured() const noexcept { return v_->structured(); }

    /** @brief The decoded trailer timestamp, if `opt.TS` — the view's own bounded stitched
     *         read (#1109; the reply echo asks this of the request's root). */
    [[nodiscard]] std::optional<wire::timestamp_t> trailer_ts() const { return v_->timestamp(); }

    /**
     * @brief The trailer-excluded whole-TLV bytes: header + body, dropping any CRC/TS trailer
     *        exactly as the arena's `wire` span does (byte-identical to the span tier for the reply
     *        builder and the ownership copy).
     */
    [[nodiscard]] std::span<const std::byte> wire() const {
        if (!ensure_cache()) return {};
        return cache_.bytes().first(header_size() + v_->body_size());
    }
    /** @brief The body (payload / children) region. */
    [[nodiscard]] std::span<const std::byte> body() const {
        if (!ensure_cache()) return {};
        return cache_.bytes().subspan(header_size(), v_->body_size());
    }

    /**
     * @brief Has every contiguous span this walk produced been materialized successfully
     *        (#766)?
     *
     * `false` once ANY node of this resolve had its flatten refused by the injected backend:
     * that node's `wire()`/`body()` answered an EMPTY span rather than reading a short one,
     * so every value the walk derived from it downstream (the op discriminant, a lookup key,
     * a field name) is unsound. The walk checks this at its two decision points and answers
     * `BACKPRESSURE` — it never sends a reply built on a refused flatten. The span tier's
     * `arena_node` answers a constant `true` and the checks fold away: it draws from the
     * same seam for its ownership copy (#801), but its SPANS are borrowed from the frame and
     * a refusal cannot shorten one, so there is nothing here for it to condemn.
     */
    [[nodiscard]] bool spans_intact() const noexcept { return seam_ == nullptr || !seam_->refused; }

    /**
     * @brief Whether a `body()` span outlives the node it came from (#2871). False here: it
     *        views this node's flatten cache, which dies with the node, so @ref
     *        selector_to_field copies the step names into the resolve's own buffer (#2286).
     */
    static constexpr bool kBodyOutlivesNode = false;

    /**
     * @brief Nothing to hold to lend this tier's payload (#3297): its links already reference
     *        the delivery's own segments, so lending costs the caller's frame no storage.
     */
    struct lender_t {};
    /** @brief The trailer-excluded whole TLV lent for the call: a subrope of the delivery's
     *         own links (refcount, zero copy, no flatten). A payload split across more links
     *         than a rope holds inline spills its chain into the frame's source, which
     *         `op_resolver_t::resolve` made the receiving link's own, so the peer that split it
     *         pays from its own link's budget. A refused chain is the empty rope, which the
     *         walk answers `BACKPRESSURE`, recorded so the resolve counts it as a drop. */
    [[nodiscard]] view::rope_t lend_wire(lender_t& /*lent*/) const {
        std::optional<view::rope_t> sub = v_->wire().subrope(0, wire_size());
        if (sub) return std::move(*sub);
        note_refusal();
        return view::rope_t{};
    }

    /**
     * @brief The trailer-excluded whole TLV as a fresh OWNED segment (ADR-0053 ⑤): a multi-link
     *        value is flattened ONCE and adopted — not materialized into the node cache and then
     *        copied a second time by the shared `own_tlv`.
     *
     * A
     * single-link value aliases the frame, so it is copied once into an owned
     * segment (the required ADR-0041 §2 ownership copy). The shared `own_tlv`
     * clears the trailer bits on the owned opt byte; both branches yield an
     * exclusively-owned segment safe to patch.
     *
     * BOTH branches draw from the injected seam. Until #793 only the multi-link one did
     * (#766) and the single-link one copied through `view::over_bytes`'s global heap — so
     * one function allocated from two different allocators depending on how the PEER
     * happened to fragment the frame, and the fragmentation that took the *cheaper* branch
     * was the one that escaped the node's memory bound. A whole terminus WRITE whose payload
     * TLV lands inside one RX segment is exactly that case, and it is the common one.
     */
    [[nodiscard]] view::view_t own_wire(mem::mem_backend_t& flat) const {
        const std::optional<view::rope_t> sub = v_->wire().subrope(0, wire_size());  // no trailer
        if (!sub) {  // the chain was refused: the walk's empty-value BACKPRESSURE, recorded
            note_refusal();
            return view::view_t{};
        }
        if (sub->link_count() > 1) {  // one flatten, adopt (no 2nd copy)
            // Through the injected seam (#766): the ADR-0053 ⑤ ownership flatten of a
            // fragmented WRITE payload is peer-provoked and must stay inside the node's
            // memory bound. An empty result is already the walk's BACKPRESSURE signal
            // (`own_tlv` → the empty-value guards in `resolve_node`), so the refusal needs
            // no second channel here — but it is recorded so a LATER span read on the same
            // walk cannot be believed either.
            view::view_t owned = sub->flatten(flat);
            if (owned.empty()) note_refusal();
            return owned;
        }
        // Single link: the ADR-0041 §2 ownership COPY, through the same seam (#793). A wire
        // TLV is never zero bytes, so `over_bytes` cannot answer its engaged-empty
        // "legitimately-empty input" here — `nullopt` is exactly a refusal, and it maps to
        // the empty view the walk's empty-value guards already read as BACKPRESSURE. It is
        // recorded for the same reason the flatten branch records its own: a LATER span read
        // on this walk must not be believed either.
        std::optional<view::view_t> owned = view::over_bytes(sub->only().bytes(), flat);
        if (!owned) {
            note_refusal();
            return view::view_t{};
        }
        return std::move(*owned);
    }

    /**
     * @brief The trailer-excluded whole-TLV length — from the header + body, NO materialize (the
     *        ADR-0042 §3 store-size test must not flatten just to measure).
     */
    [[nodiscard]] std::size_t wire_size() const noexcept { return header_size() + v_->body_size(); }

    /**
     * @brief The block this TLV already sits in, for @ref tr::mem::share_fits: its one link's
     *        segment block, or 0 (shares on `DEFAULT`) when it spans more than one (#3563).
     */
    [[nodiscard]] std::size_t held_block(const view::view_t*) const noexcept {
        const std::span<const view::view_t> links = v_->wire().links();
        return held_block_of(links.empty() ? nullptr : links.data(), wire_size());
    }

    /**
     * @brief Pin this TLV as a subrope of the delivery's own scatter-gather segments (ADR-0042 §3
     *        on the rope tier, ADR-0053 ⑤): the stored value refcounts the frame's links — a multi-
     *        link payload is stored with ZERO copy.
     *
     * `frame_view` is unused (the rope IS
     * the owning delivery here). Eligibility (opt-in / size / trailer-less) is the
     * caller's. A payload over more links than a rope holds inline draws its chain from the
     * frame's source (the receiving link's); a refusal is `std::nullopt`, and the caller
     * takes the copy arm instead.
     */
    [[nodiscard]] std::optional<view::rope_t> pin_wire(const view::view_t*) const {
        return v_->wire().subrope(0, wire_size());
    }

    /**
     * @brief Gather the trailer-excluded whole TLV into @p out (exactly @ref wire_size bytes) —
     *        the copy arm's fill of an inline value (RFC-0028 §5.1): one copy per link span, no
     *        flatten block.
     * @retval false A link is not CPU-readable (DEVICE space): the caller takes the
     *         `own_wire` flatten, which moves device bytes through the backend's transfer.
     */
    [[nodiscard]] bool copy_wire_into(std::span<std::byte> out) const {
        // Read straight off the frame's links: no subrope, so no chain to draw.
        const view::rope_t& w = v_->wire();
        if (!w.all_host()) return false;
        std::byte* at = out.data();
        wire::grammar::rope_cursor_t{w}.for_each_span(
            0, wire_size(),
            [&at](std::span<const std::byte> b) { at = std::ranges::copy(b, at).out; });
        return true;
    }

    /**
     * @brief Forward-only child cursor — the shared shape of `arena_node::children_cursor` and
     *        `tlv_view_t::children_t`.
     *
     * A grammar error in a child ends iteration (the
     * interim slice builds well-formed, trailer-less frames; 3c-iii wires the
     * per-TLV verify-at-access, ADR-0053 §4).
     */
    class children_cursor {
       public:
        explicit children_cursor(wire::tlv_view_t::children_t ch, flatten_seam_t* seam) noexcept
            : ch_(std::move(ch)), seam_(seam) {}
        [[nodiscard]] std::optional<view_node> next() {
            std::expected<std::optional<wire::tlv_view_t>, wire::err_t> n = ch_.next();
            // A child whose chain the frame's source refused ends the sweep like a grammar
            // error, but it is this node's memory state: recorded, so the walk answers
            // BACKPRESSURE rather than blaming the peer's frame for the missing children.
            if (!n && n.error() == wire::err_t::FLOW_BACKPRESSURE && seam_ != nullptr)
                seam_->refused = true;
            if (!n || !n->has_value()) return std::nullopt;
            return view_node{std::move(**n), seam_};
        }

       private:
        wire::tlv_view_t::children_t ch_;
        flatten_seam_t* seam_;
    };
    [[nodiscard]] children_cursor children() const {
        return children_cursor{v_->children(), seam_};
    }

    /**
     * @brief The walk's injected byte backend, or `heap_backend()` when none was injected —
     *        public because `op_resolver_t::resolve` hands the SAME backend to `resolve_node`
     *        as its `flat` argument (#801), so the two tiers' walks take one shape.
     */
    [[nodiscard]] mem::mem_backend_t& backend() const noexcept {
        return (seam_ != nullptr && seam_->backend != nullptr) ? *seam_->backend
                                                               : mem::heap_backend();
    }

   private:
    /**
     * @brief A TLV header is type(1) + opt(1) + length(2, or 4 when opt.LL) — the width the
     *        trailer-excluded span is offset by.
     */
    [[nodiscard]] std::size_t header_size() const noexcept { return 2u + (v_->opt().ll ? 4u : 2u); }

    /**
     * @brief Materialize this TLV's wire rope into ONE contiguous refcounted segment the spans
     *        point into: zero-copy for a single-link rope (a refcount adopt), one flatten for a
     *        multi-link one (ADR-0053 §6).
     *
     * Cached so each node flattens at
     * most once; shared across copies via the segment refcount.
     */
    [[nodiscard]] bool ensure_cache() const {
        if (!cached_) {
            // Through the injected seam (#766): a multi-link materialize is the flatten a
            // FRAGMENTED terminus request provokes, so it is bounded by the same backend the
            // router's own four sites draw from. Single-link is a refcount adopt and never
            // reaches the backend at all.
            cache_ = v_->wire().materialize(backend());
            cached_ = true;
            // A wire TLV is never zero bytes, so an empty cache is exactly a refused
            // flatten. Record it: the spans this node would hand out are SHORT, and a short
            // span read as an op byte / a lookup key / a name silently changes the answer.
            if (cache_.empty()) note_refusal();
        }
        return cache_.length >= header_size() + v_->body_size();
    }

    /** @brief Mark this resolve's spans untrustworthy (sticky; see @ref spans_intact). */
    void note_refusal() const noexcept {
        if (seam_ != nullptr) seam_->refused = true;
    }

    std::optional<wire::tlv_view_t> v_{};
    flatten_seam_t* seam_ = nullptr;
    mutable view::view_t cache_{};
    mutable bool cached_ = false;
};

// The rope tier's NAME bodies view each node's own flatten cache, which dies with the node, so
// its selector names MUST be copied for the resolve (#2286). op_resolve_view_test's field
// selectors, swept across every link split, read them after their nodes are gone: borrowing
// here is a use-after-free that its ASan run reports (#2871).
static_assert(!view_node::kBodyOutlivesNode, "rope-tier NAME bodies die with their node");

}  // namespace

result_t<view::rope_t> op_resolver_t::resolve(const wire::tlv_view_t& fwd,
                                              const inbound_ref_t& inbound,
                                              const view::view_t* frame_view,
                                              const wire::path_ref_element_t* dst_target,
                                              bool* deferred, std::span<std::byte> reply_store) {
    // The terminus subject derivation, identical to the arena tier's — one helper, so the
    // two tiers cannot answer one logical request under two different principals.
    std::array<char, net::kPeerNameChars> subject_scratch;  // uninitialised, as the arena tier's
    const std::string_view subject = subject_for(inbound, subject_scratch);
    // The owning rope-tier instantiation: the lazy view root read through the
    // node-reader concept. Same walk as the arena tier — nothing here names a
    // decode representation (ADR-0053 §7).
    //
    // The seam is per-CALL and lives on this stack frame (#766): every node of the walk
    // points at it, so the injected backend reaches the flattens one call below the router
    // AND a refusal anywhere in the walk is visible at the walk's decision points. Its
    // lifetime covers the nodes', which never outlive `resolve_node`.
    flatten_seam_t seam{.backend = flat_, .refused = false};
    // The walk's root is a copy of the request's view onto the receiving link's own source
    // (`inbound.walk`), so every subrope the walk carves from it (the body, each child, the
    // pinned or lent payload) is paid for by that link. A frame split across more links than a
    // rope holds inline needs a chain for the copy; a refusal drops the request as
    // BACKPRESSURE, which the router counts and answers.
    // The copy is made straight into the root node, with no second view on this frame.
    const view_node root{fwd, inbound.walk, &seam};
    // `egress` is the reply head + mint seam (#795, ADR-0074), separate from the flatten seam
    // the walk's nodes carry: it is passed straight to `resolve_node` because only the reply
    // builders draw from it, never a node's `wire()`/`body()`. Default `heap_backend()` when
    // un-injected. …and `retained` (#1610) falls back to the SAME backend this tier flattens from.
    // The acknowledgement's egress (#1658): the caller's storage first, `egress` past it. An
    // empty store places nothing, so a caller that passes none is byte-unchanged.
    mem::mem_backend_t& egress = egress_ != nullptr ? *egress_ : mem::heap_backend();
    reply_store_t ack(reply_store, egress);
    // ONE returned object, built in place, so the result costs this frame no second copy.
    result_t<view::rope_t> reply =
        root.copied()
            ? resolve_node(graph_, root, inbound.link, subject, frame_view, root.backend(), egress,
                           ack, retained_backend(root.backend()), reverse_ref_fn_, reverse_ref_ctx_,
                           dst_target, link_token_seam(inbound), await_defer_seam(deferred))
            : result_t<view::rope_t>(std::unexpect, status_t::BACKPRESSURE);
    // A refusal anywhere in the walk (a flatten, a child it could not carve, a payload chain)
    // answers BACKPRESSURE by value, whatever the walk built: the router counts it as a drop and
    // answers from the stack. A request parsed short of a refused child would otherwise read as
    // malformed, and an unacknowledged WRITE refused this way would go uncounted. No refusal
    // the seam records lets the walk reach the graph, so nothing was applied.
    if (seam.refused) reply = std::unexpected(status_t::BACKPRESSURE);
    return reply;
}

}  // namespace tr::graph
