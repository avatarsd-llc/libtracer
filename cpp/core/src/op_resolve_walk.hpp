/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/*
 * The ONE templated terminus resolve walk (ADR-0053 §7): the node-reader concept
 * plus every helper the walk needs, shared by its two instantiation TUs so the
 * resolver is written once instead of forked (the drift class ADR-0048 §1
 * eliminated in the grammar). op_resolve.cpp instantiates the `arena_node` reader
 * (span tier: byte-identical, the MCU terminus + conformance oracle);
 * op_resolve_view.cpp instantiates the `tlv_view_t` reader (owning rope tier) in
 * ITS OWN TU, so a span-only target that never links the lazy tier never
 * instantiates the view walk (ADR-0048 §1 / ADR-0047 templating rule). The
 * helpers live in an anonymous namespace: each of the two includers gets its own
 * internal-linkage copy — never a public surface.
 *
 * The FWD{REPLY} byte grammar is the one thing that does NOT live here (#887). It
 * is declared in fwd_reply.hpp and defined ONCE, in fwd_reply.cpp: an
 * internal-linkage copy per includer meant the reply layout was compiled twice
 * over, and `fwd_router.cpp`'s bus-NAME-hop rejection hand-rolled a third that had
 * already drifted on trailer bits. The walk calls `assemble_reply` /
 * `assemble_error_reply` across that TU boundary.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "fwd_reply.hpp"
#include "graph_fields.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/error.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/pair.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/pin_instrument.hpp"
#include "libtracer/core/tlv_emit.hpp"

/**
 * @file
 * @brief The shared templated terminus resolve walk + node-reader concept (ADR-0053 §7).
 */

namespace tr::graph {

using view::rope_t;
using view::segment_ptr_t;
using view::view_t;
using wire::arena_tlv_t;
using wire::opt_t;
using wire::tlv_arena_t;
using wire::type_t;

namespace {

/** @brief What @ref held_block_of reads in place of a missing link on the slab build: no owner,
 *         no bytes. Constant-initialized, and a variable template, so it exists only where the
 *         slab arm instantiates it. */
template <class = void>
constinit const view_t kNoLink{};
/** @brief What @ref held_block_of reads in place of a missing owner's bytes: none. */
constexpr std::span<std::byte> kNoBytes{};

/**
 * @brief The block a stored value already sits in, for @ref tr::mem::share_fits: the one block
 *        of @p link's owning segment when @p link (null for none) is owned and covers @p need
 *        bytes, 0 (always fits) when it is owned and covers less, that is, the value spans more
 *        than one link, which `DEFAULT` shares on every build (#3563), and `SIZE_MAX` when
 *        there is no owner.
 *
 * On the slab build, where the class test is the store decision, it is branch-free so that
 * decision stays the one branch it was (#2143): a missing link or owner is replaced by a
 * sentinel through a select. The arena and heap-root builds only ask "owned?" (`share_fits`
 * reads no size there), so they answer 0 for yes with the plain tests.
 */
template <bool Slab = mem::kSlabPool>
[[nodiscard]] std::size_t held_block_of(const view_t* link, std::size_t need) noexcept {
    if constexpr (Slab) {
        const view_t& l = *(link != nullptr ? link : &kNoLink<>);
        const view::segment_t* const owner = l.owner.get();
        const std::size_t bytes = (owner != nullptr ? &owner->bytes : &kNoBytes)->size();
        const std::size_t one =
            l.length >= need ? mem::segment_block_bytes(bytes, alignof(std::max_align_t)) : 0;
        return owner != nullptr ? one : SIZE_MAX;
    } else {
        return link != nullptr && link->owner ? 0 : SIZE_MAX;
    }
}

/**
 * @brief The node-reader concept (ADR-0053 §7): the terminus resolves through ONE templated walk
 *        over a decoded-TLV node, so the span arena and the lazy rope view share the resolver
 *        instead of forking it (the drift class ADR-0048 §1 eliminated in the grammar).
 *
 * A node exposes its header facts, its
 * trailer-excluded whole-TLV `wire` bytes and its `body` bytes, and FORWARD
 * child iteration (`children().next()`) — never random sibling access, so the
 * same walk serves a forward-only rope view. A reader that has to BUILD its contiguous
 * spans (the rope tier flattens) also answers `spans_intact()`, so a reader that could not
 * build one is answered by value instead of read short (#766). `arena_node` is the span-tier
 * instantiation (byte-identical, still the MCU terminus + conformance oracle);
 * the `tlv_view_t` reader instantiation follows (3c).
 */
struct arena_node {
    const tlv_arena_t* a = nullptr;
    std::uint32_t i = 0;

    [[nodiscard]] const arena_tlv_t& node() const noexcept { return (*a)[i]; }
    [[nodiscard]] type_t type() const noexcept { return node().type; }
    [[nodiscard]] opt_t opt() const noexcept { return node().opt; }
    [[nodiscard]] bool structured() const noexcept { return node().opt.pl; }
    [[nodiscard]] std::span<const std::byte> wire() const noexcept { return node().wire; }
    [[nodiscard]] std::span<const std::byte> body() const noexcept { return node().body; }

    /**
     * @brief The decoded trailer timestamp — ROOT node only on this tier (#1109).
     *
     * The arena's node spans exclude the trailer (ADR-0041 §4), so the value is captured at
     * decode for index 0 alone — the one node the walk ever asks (the reply echo reads the
     * request's OUTER stamp). A non-root ask answers "none", honestly: the arena did not
     * keep it.
     */
    [[nodiscard]] std::optional<wire::timestamp_t> trailer_ts() const noexcept {
        return i == 0 ? a->root_trailer_ts() : std::nullopt;
    }

    /**
     * @brief Have this walk's contiguous spans all been produced successfully (#766)? Always
     *        true on the span tier — an arena span is BORROWED from the frame, so producing
     *        it cannot fail and nothing here can refuse.
     *
     * The rope tier answers `false` once its injected flatten backend refused, because a
     * refused flatten yields an EMPTY span where the frame had bytes. Constant here, so the
     * walk's two checks fold away entirely on the MCU terminus.
     *
     * It stays constant after #801 put @ref own_wire on the seam, and that is a statement
     * about spans, not about allocation. A refused ownership copy on this tier consumes no
     * span and shortens none: `wire()` still points into the frame and every value the walk
     * derived from it stays sound. The refusal is carried by the empty view `own_wire`
     * returns, through the by-value BACKPRESSURE channel `own_tlv`'s callers already read.
     * Flipping this flag instead would be strictly worse — it would condemn a walk whose
     * spans are provably intact.
     */
    [[nodiscard]] static bool spans_intact() noexcept { return true; }

    /**
     * @brief Whether a `body()` span outlives the node it came from (#2871). True here: it
     *        views the `tlv_arena_t` that `op_resolver_t::resolve` takes by reference, which
     *        its caller owns across the call (the `arena` local in `fwd_router_t::
     *        resolve_terminus`, released only after the reply is sent), and its bytes view
     *        that caller's frame, held as long. The field path built from the names is local
     *        to `resolve_node`, so every read of a NAME body happens inside that call, and
     *        @ref selector_to_field lets the step names view the arena and copies nothing.
     */
    static constexpr bool kBodyOutlivesNode = true;

    /**
     * @brief What a field write's caller holds to lend this tier's payload for the call
     *        (#3297): a segment over the arena span, which views a frame that may own nothing.
     */
    using lender_t = lent_bytes_t;
    /** @brief The trailer-excluded whole TLV lent for the call, through @p lent. One link, so
     *         no chain to spill. */
    [[nodiscard]] view::rope_t lend_wire(lender_t& lent) const {
        return view::rope_t(lent.lend(node().wire));
    }

    /**
     * @brief The trailer-excluded whole TLV as a fresh OWNED segment (the ADR-0041 §2 ownership
     *        copy of a borrowed arena span — the span tier always copies its bytes, since the arena
     *        outlives nothing).
     *
     * The lazy rope reader overrides this
     * to adopt a multi-link flatten instead of copying it twice (ADR-0053 ⑤).
     *
     * Through the INJECTED seam (#801). This is the arena tier's only allocating site, and
     * until #801 it was the last ownership copy in either tier still drawing from
     * `view::over_bytes`'s global heap — so a bounded node whose peer sent a CONTIGUOUS
     * terminus WRITE (the span-delivered shape a synchronous CAN/UART child hands up, and
     * the MCU terminus's ordinary case) allocated outside its own memory bound, peer-driven,
     * and an `abort()` under `-fno-exceptions`. #793 closed the same site one tier over.
     *
     * A refusal answers `std::nullopt` ⇒ the empty view, which is exactly what `own_tlv`'s
     * callers already read as BACKPRESSURE (`resolve_node`'s empty-value guards). A wire TLV
     * is never zero bytes, so `over_bytes`' engaged-empty "legitimately-empty input" outcome
     * is unreachable here and `nullopt` is unambiguously a refusal. Never an abort, never a
     * short span: see @ref spans_intact for why no flag is set.
     *
     * @section by_parameter Why the backend is a PARAMETER and not a member
     *
     * The obvious shape — give the node a pointer to the walk's seam, the way `view_node`
     * holds one — takes `arena_node` from 16 bytes to 24, and this node is copied BY VALUE
     * everywhere: `parsed_fwd_t` holds five of them and the child cursor makes one per step.
     * Passing the backend down as an argument keeps the node two words wide, so the reference
     * lives in one register for the whole walk instead of in every copy. It costs nothing to
     * choose, and it is the only one of the two shapes that cannot cost anything.
     *
     * That is a structural argument, deliberately not a measured one. `bench_terminus_tier`
     * cannot resolve either shape — one call taking one more register argument is below its
     * noise floor — so the evidence that the un-injected path is unchanged is the object-file
     * `cmp`, not a stopwatch.
     *
     * An earlier revision of this comment blamed that on BUILD LAYOUT ("identical source at
     * two build paths differs by +1.7 % to +6.7 %"). That attribution is withdrawn (#807):
     * the same commit built at two different paths produces byte-identical objects, archive
     * and executable, so there is no layout to be sensitive to. What the confounded A/B was
     * measuring was CPU placement on a heterogeneous host. The protocol that separates the two
     * lives in `docs/methodology.md`, "The A/B protocol"; do not re-derive it here.
     *
     * The rope tier keeps its seam POINTER regardless: it needs the sticky `refused` flag,
     * and its `ensure_cache` is reached from `wire()`/`body()`, which take no arguments.
     */
    [[nodiscard]] view::view_t own_wire(mem::mem_backend_t& flat) const {
        return view::over_bytes(wire(), flat).value_or(view::view_t{});
    }

    /**
     * @brief The trailer-excluded whole-TLV byte length — read WITHOUT materializing (the ADR-0042
     *        §3 store-decision size test; the rope reader answers it from its header + body_size
     *        without a flatten).
     */
    [[nodiscard]] std::size_t wire_size() const noexcept { return node().wire.size(); }

    /**
     * @brief The block this TLV already sits in, for @ref tr::mem::share_fits: the owning
     *        frame segment's one block, or `SIZE_MAX` when the frame is borrowed.
     *
     * Off the slab build no size is read, and a borrowed frame is the one case `pin_wire`
     * already refuses (falling back to the copy), so the answer there is a constant.
     */
    [[nodiscard]] std::size_t held_block(const view::view_t* frame_view) const noexcept {
        if constexpr (mem::kSlabPool) {
            return held_block_of(frame_view, 0);
        } else {
            (void)frame_view;
            return 0;
        }
    }

    /**
     * @brief Pin this TLV as a subrope of the owning delivery instead of copying it (ADR-0042 §3):
     *        the span tier pins a subview of the contiguous @p frame_view (a single link);
     *        `nullopt` when the frame is borrowed (no owning view to pin).
     *
     * The eligibility test
     * (size, trailer-less) is `share_or_copy_tlv`'s — this only produces the rope.
     */
    [[nodiscard]] std::optional<view::rope_t> pin_wire(const view::view_t* frame_view) const {
        // No OWNING segment — a borrowed, span-delivered frame — means nothing to share: a
        // subview of an owner-less view would store bytes whose lifetime nobody holds.
        if (frame_view == nullptr || !frame_view->owner) return std::nullopt;
        const std::span<const std::byte> w = node().wire;
        const std::size_t off = static_cast<std::size_t>(w.data() - frame_view->bytes().data());
        return view::rope_t(frame_view->subview(off, w.size()));
    }

    /**
     * @brief Copy the trailer-excluded whole TLV into @p out (exactly @ref wire_size bytes) —
     *        the copy arm's fill of an inline value (RFC-0028 §5.1). One `memcpy`: an arena
     *        span is contiguous and host-resident.
     * @retval true always on this tier.
     */
    [[nodiscard]] bool copy_wire_into(std::span<std::byte> out) const noexcept {
        const std::span<const std::byte> w = node().wire;
        std::memcpy(out.data(), w.data(), w.size());
        return true;
    }

    /** @brief Forward-only child cursor — the shared shape of `tlv_view_t::children_t`. */
    class children_cursor {
       public:
        children_cursor(const tlv_arena_t* a, std::uint32_t begin, std::uint32_t end) noexcept
            : a_(a), j_(begin), end_(end) {}
        [[nodiscard]] std::optional<arena_node> next() noexcept {
            if (j_ >= end_) return std::nullopt;
            const std::uint32_t cur = j_;
            j_ = a_->next_sibling(j_);
            return arena_node{a_, cur};
        }

       private:
        const tlv_arena_t* a_;
        std::uint32_t j_;
        std::uint32_t end_;
    };
    [[nodiscard]] children_cursor children() const noexcept {
        return children_cursor{a, tlv_arena_t::first_child(i), node().end};
    }
};

/**
 * @brief A parsed request FWD over node HANDLES — re-readable, no bytes owned until an ownership
 *        copy is taken (ADR-0041 §2).
 *
 * Templated over the node-reader @p N so
 * the arena and the lazy view produce the same parsed shape.
 */
template <class N>
struct parsed_fwd_t {
    fwd_op_t op{};
    /**
     * @brief The masked opcode is one of the four `fwd_op_t` values (#904).
     *
     * `kFwdOpcodeMask` admits 0–63 and only 0–3 are defined, so 60 values cast to an
     * `fwd_op_t` that names nothing. @ref op is meaningless when this is false — read it
     * FIRST. Kept as a flag rather than an `optional<fwd_op_t>` so the four defined arms
     * pay nothing: every switch on @ref op is already guarded by a check of this field.
     */
    bool op_defined = true;
    N dst{};                     /**< forward route (a PATH node — NAMEs and PAIRs, RFC-0029) */
    std::optional<N> selector{}; /**< optional :field (a FIELD node) */
    N src{};                     /**< accumulated return route (a PATH node) */
    std::optional<N> payload{};  /**< WRITE only (the value node) */
    /**
     * @brief The `PATH_REF_REVERSE` (`0x15`) child the forwarding hops of a subscribe request
     *        accumulated (RFC-0029 §7.1): a `PATH` body of path elements, nearest hop first,
     *        ending with the origin's own `src` — identified by its type, never its position.
     *
     * One element SHORT of the route by construction: the hop into this responder is the
     * one no peer can issue for it, so the responder completes the list with its own
     * reference before storing it (the remote-subscribe arm below).
     */
    std::optional<N> reverse{};
    /**
     * @brief The `src` PATH is present but ZERO-LENGTH — *no reply requested*
     *        (RFC-0004 Amendment 2, #1502/#1491).
     *
     * A reply is something the origin REQUESTS by wiring a return route; an empty route is
     * the request not made. The terminus applies the WRITE and emits nothing — success,
     * refusal and denial alike, because none of them has anywhere to go.
     *
     * NOT set by @ref parse_fwd: the grammar is unchanged (the child is required and is
     * still a `PATH`), and reading its LENGTH is a body read, which on the rope tier can be
     * refused. `resolve_node` sets it once, after the guard that makes a refused flatten
     * distinguishable from a genuinely empty route — an empty span read as "unacknowledged"
     * would turn this node's memory pressure into a silently swallowed operation.
     */
    bool no_reply = false;
};

/**
 * @brief Parse the FWD child sequence positionally (RFC-0004 §B order: op, dst, FIELD?, src,
 *        [payload | await_timeout]) by FORWARD iteration over @p root's children.
 *
 * Returns INVALID_PATH for a structurally malformed frame (the resolver turns
 * that into the error side, not a reply). The request is parsed straight into the returned
 * object, which every path returns by name: building it as a local and returning that cost a
 * 32-bit `-Os` build a `memcpy` of the whole request into the `result_t` on every write.
 */
template <class N>
[[nodiscard]] result_t<parsed_fwd_t<N>> parse_fwd(const N& root) {
    result_t<parsed_fwd_t<N>> out{std::in_place};
    parsed_fwd_t<N>& p = *out;
    if (root.type() != type_t::FWD || !root.structured()) {
        out = std::unexpected(status_t::INVALID_PATH);
        return out;
    }
    auto ch = root.children();

    const std::optional<N> op = ch.next();
    if (!op || op->type() != type_t::VALUE) {
        out = std::unexpected(status_t::INVALID_PATH);
        return out;
    }
    // The opcode is the whole byte: bits 7-6 are reserved and MUST be zero (RFC-0029 §5.3,
    // retiring RFC-0024's bit-7 flag), so a byte with either set names no operation. It is
    // recorded rather than rejected here: a FORWARDER must stay opcode-agnostic (an
    // intermediate hop routes on dst and never switches on op), so the reject belongs at the
    // TERMINUS, where a return route has been captured and the peer can be told —
    // `resolve_node` answers it with #904's addressed refusal.
    const auto op_byte = detail::load_le<std::uint8_t>(op->body());
    p.op = static_cast<fwd_op_t>(op_byte);
    p.op_defined = op_byte <= static_cast<std::uint8_t>(fwd_op_t::REPLY);

    std::optional<N> dst = ch.next();
    // ONE address form (RFC-0029 §4.2): a `PATH` whose packed body mixes NAME and PAIR
    // elements. The bare `PATH_REF` (`0x14`) array is retired as an address (§5.3) and refused
    // here like any other non-`PATH` `dst` — the router refuses it first, addressed, so this is
    // the terminus tier's own guard for a caller that is not the router.
    if (!dst || dst->type() != type_t::PATH) {
        out = std::unexpected(status_t::INVALID_PATH);
        return out;
    }
    p.dst = std::move(*dst);

    std::optional<N> next = ch.next();
    if (next && next->type() == type_t::FIELD) {
        p.selector = std::move(*next);
        next = ch.next();
    }
    if (!next || next->type() != type_t::PATH) {
        out = std::unexpected(status_t::INVALID_PATH);
        return out;
    }
    p.src = std::move(*next);

    std::optional<N> tail = ch.next();
    if (p.op == fwd_op_t::WRITE) {
        // A subscribe request's LAST child may be the reverse-direction list, and it is told
        // from the payload by its OWN TYPE — `PATH_REF_REVERSE` (`0x15`), never by position
        // (RFC-0029 §7.1). A WRITE's payload is whatever stands here as long as it is not
        // that type.
        if (tail && tail->type() != type_t::PATH_REF_REVERSE) {
            p.payload = std::move(*tail);
            tail = ch.next();
        }
        // Only a WRITE uses the list (the remote-subscribe arm). Its body is read HERE, ahead
        // of the walk's guards (the rope tier materializes it), so a refused flatten is
        // answered BACKPRESSURE before anything is installed rather than read later as an
        // empty list; a READ or AWAIT carrying the child neither keeps nor reads it.
        if (tail && tail->type() == type_t::PATH_REF_REVERSE) {
            p.reverse = std::move(*tail);
            static_cast<void>(p.reverse->body());
        }
    } else if (p.op == fwd_op_t::AWAIT && tail && tail->type() == type_t::VALUE) {
        // The `await_timeout` hint: the deadline is the requester's (RFC-0004 Amendment 3),
        // and a terminus reads no clock to run it (#2579), so it is skipped unread.
        tail = ch.next();
    }
    return out;
}

/** @brief FIELD index_mode (RFC-0004 §C, the optional u8 index_mode VALUE). */
enum class index_mode_t : std::uint8_t { SCALAR = 0, ELEMENT = 1, WILDCARD = 2 };

/**
 * @brief Decode a FIELD selector node into the caller's field_path_t @p fp, refusing a wildcard the
 *        terminus does not serve.
 *
 * Each level is a NAME followed by 0 to 3 VALUE children: 0 => SCALAR; 1 => index_mode only
 * (ELEMENT append "[]" or WILDCARD "[*]"); 2 => [index u32, index_mode u8] ("[N]"); 3 =>
 * [index u32, generation u32, index_mode u8], an ELEMENT `[N]` naming one entry by its
 * generation (RFC-0030 §9.7).
 *
 * The VALUEs are read in order, so the LAST one read is always the index_mode and the first
 * of two or three the index: zero VALUEs leave both at 0 (SCALAR, no index) and one leaves the
 * index at 0. One read loop then serves every shape instead of one arm per shape. A generation
 * is legal only between an index and an ELEMENT mode, and only once per selector: anything
 * else is INVALID_PATH.
 *
 * The `[*]` deferral lives here, with the decode that sees it: a WILDCARD level is served only
 * under a `:subscribers` head and answers INVALID_PATH anywhere else, as a malformed index_mode
 * does.
 */
/**
 * @brief Where @ref selector_to_field copies the step names for node type @p N: every step at
 *        its bound when a body dies with its node (the rope tier, #2286), nothing when it
 *        outlives it (the arena tier, #2871). The buffer sits on the in-call delivery path's
 *        stack, held across the write, so a tier that needs no copy does not pay its 512 B.
 */
template <class N>
using field_names_t =
    std::array<char, N::kBodyOutlivesNode ? 0 : kMaxFieldDepth * kMaxSegmentBytes>;

template <class N>
[[nodiscard]] result_t<void> selector_to_field(const N& field, field_names_t<N>& names,
                                               field_path_t& fp) {
    std::size_t gens = 0;   // levels that carried a generation
    std::uint32_t gen = 0;  // the generation, when exactly one did
    bool odd = false;       // a generation VALUE that is not 4 bytes
    bool wide = false;      // an index past the slot range
    [[maybe_unused]] char* at = names.data();
    auto ch = field.children();
    std::optional<N> cur = ch.next();
    while (cur) {  // one level per NAME + its 0/1/2 trailing VALUEs
        if (cur->type() != type_t::NAME) return std::unexpected(status_t::INVALID_PATH);
        // A level past kMaxFieldDepth, or a name past a segment's bound, is refused.
        const std::string_view name = detail::as_string_view(cur->body());
        if (name.size() > kMaxSegmentBytes || !fp.steps.push_back(field_step_t{.name = name}))
            return std::unexpected(status_t::INVALID_PATH);
        field_step_t& step = fp.steps[fp.steps.size() - 1];
        // The name views the request's body where that body outlives the resolve (the arena
        // tier). A rope-tier NAME node flattens into a cache of its own that dies with the
        // node, so there the name is copied into @p names, which the caller holds for the
        // resolve.
        if constexpr (!N::kBodyOutlivesNode) {
            step.name = {at, name.size()};
            at = std::ranges::copy(name, at).out;
        }
        // In wire order: the u32 index, then the u32 generation when there are three, and the
        // u8 index_mode last. The mode is the low byte of its u32 load (`load_le` is LE and
        // reads the absent bytes as zero), so one load width serves all of them. The mode is
        // the last VALUE read, `vals[2]` (still 0) when there was none, and the index the
        // first of two or three.
        // Each VALUE's width, 4 bits per position (15 standing for any wider), kept beside the
        // values: an index wider than its u32 names no slot, and a generation is exactly 4 bytes.
        std::array<std::uint32_t, 3> vals{};
        std::uint32_t widths = 0;
        std::size_t n_vals = 0;
        std::optional<N> next = ch.next();
        while (n_vals < vals.size() && next && next->type() == type_t::VALUE) {
            const std::span<const std::byte> body = next->body();
            widths |= static_cast<std::uint32_t>(std::min<std::size_t>(body.size(), 15))
                      << (4 * n_vals);
            vals[n_vals++] = detail::load_le<std::uint32_t>(body);
            next = ch.next();
        }
        const bool has_index = n_vals >= 2;
        const auto index = static_cast<std::uint16_t>(vals[0] * has_index);  // 0 when absent
        const auto mode = static_cast<std::uint8_t>(vals[(n_vals + 2) % vals.size()]);
        // A generation names one entry (RFC-0030 §9.7): it follows an ELEMENT index, so three
        // VALUEs with any other mode are malformed (the default arm below), and a selector
        // names at most one entry (tested once, after the last level).
        const bool carries = n_vals == 3;
        gens += carries;
        gen |= vals[1] * carries;
        // A generation is a u32: any other width is malformed. An index past the slot range
        // names no entry, rather than the lower slot its low bits would spell.
        odd |= carries & (((widths >> 4) & 0xFu) != 4);
        wide |= has_index & ((vals[0] > 0xFFFFu) | ((widths & 0xFu) > 4));
        const auto element = std::to_underlying(index_mode_t::ELEMENT);
        // The high bit takes a carrying non-ELEMENT level to the default arm, whatever its mode.
        switch (static_cast<index_mode_t>(mode | (0x80u * (carries & (mode != element))))) {
            case index_mode_t::ELEMENT:
                step.indexed = true;
                step.index = index;
                step.append = !has_index;
                break;
            case index_mode_t::WILDCARD:
                // Deferred everywhere but a `:subscribers` read: the first level names it.
                if (fp.steps[0].name != "subscribers")
                    return std::unexpected(status_t::INVALID_PATH);
                step.indexed = true;
                step.wildcard = true;
                break;
            case index_mode_t::SCALAR:
                step.indexed = has_index;
                step.index = index;
                break;
            default:
                // A wire index_mode byte outside {SCALAR,ELEMENT,WILDCARD} is malformed.
                // Without this the switch would fall through and silently DROP the decoded
                // index (step keeps its non-indexed defaults) — reject it, matching the
                // kMaxFieldDepth guard above and the sibling INVALID_PATH sites (#437).
                return std::unexpected(status_t::INVALID_PATH);
        }
        cur = std::move(next);  // the lookahead item is the next level's NAME (or end)
    }
    // One refusal, indexed: a malformed selector (two generations, or one of another width)
    // first, then an index that names no entry.
    const bool malformed = (gens > 1) | odd;
    const std::size_t refusal = malformed + 2u * (wide & !malformed);
    if (refusal != 0) {
        constexpr status_t kRefused[] = {status_t::INVALID_PATH /*unused*/, status_t::INVALID_PATH,
                                         status_t::NOT_FOUND};
        return std::unexpected(kRefused[refusal]);
    }
    if (gens == 1) fp.steps.set_generation(gen);
    return {};
}

/** @brief True for a whole-array ":subscribers[]" read (vs. a single "[N]" slot). */
[[nodiscard]] bool is_subscribers_array(const field_path_t& fp) noexcept {
    return fp.steps.size() == 1 && fp.steps[0].name == "subscribers" &&
           (fp.steps[0].append || (!fp.steps[0].indexed && !fp.steps[0].wildcard));
}

/**
 * @brief True for a write that can store a `:subscribers` entry: an append `[]` or a slot `[N]`.
 */
[[nodiscard]] bool names_subscriber_slot(const field_path_t& fp) noexcept {
    return fp.steps.size() == 1 && fp.steps[0].name == "subscribers" && fp.steps[0].indexed &&
           !fp.steps[0].wildcard;
}

/**
 * @brief Build what a `SUBSCRIBER` a link carried stores for the entry's life, as ONE segment of
 *        @p retained, the injected subscription-retained backend (#2875).
 *
 * The record first. One with no `PATH` means the writer (RFC-0021 Amendment 2 rule 2), and gets
 * the `PATH` this node spells it with: the arrival link's mount run, the peer segment on a
 * peer-named link, then the request's `src` as it arrived. Then, for that record alone, the
 * route its deliveries take (`src` itself) and the reverse chain, @p own completing the list
 * the request carried. Each byte is copied once per place it is kept, trailer-sliced, and every
 * later delivery clones a refcount (ADR-0041 §2).
 *
 * `noinline`: inlined, its locals sit in the frame of `resolve` for every op, and a value write
 * carries them down the deepest receive chain (128 B of the esp32c6 rx stack).
 *
 * @param back Filled with the windows that follow the record; @ref return_address_t::route stays
 *             empty for a record that names its own target.
 * @return The record, or an empty view when the source refused.
 */
template <class N>
[[nodiscard, gnu::noinline]] view::view_t keep_subscriber(
    const parsed_fwd_t<N>& req, std::string_view inbound, const graph::carried_link_t& carried,
    const std::optional<wire::path_ref_element_t>& own, bool composed, mem::mem_backend_t& retained,
    graph::return_address_t& back) {
    const N& record = *req.payload;
    const std::size_t record_n = record.wire_size();
    if (!composed) {
        const view::segment_ptr_t block = view::segment_alloc(retained, record_n);
        if (!block || !record.copy_wire_into(block->bytes)) return {};
        block->bytes[1] = struct_opt(block->bytes[1]);
        return view::view_t{block, 0, record_n};
    }
    // A link registered with no mount run is one segment, its name.
    const std::string_view seg = carried.mount.empty() ? inbound : carried.peer_segment();
    const std::size_t head_n = carried.mount.size() + (seg.empty() ? 0 : 1 + seg.size());
    const std::span<const std::byte> src = req.src.body();
    const std::size_t path_n = head_n + src.size();
    const opt_t path_opt{.ll = path_n > 0xFFFFu};
    const std::size_t rest_n = record_n - wire::header_bytes(record.opt());
    const std::size_t body_n = wire::header_bytes(path_opt) + path_n + rest_n;
    const opt_t sub_opt{.pl = true, .ll = body_n > 0xFFFFu};
    const std::size_t sub_n = wire::header_bytes(sub_opt) + body_n;
    const opt_t route_opt{.ll = src.size() > 0xFFFFu};
    const std::size_t route_n = wire::header_bytes(route_opt) + src.size();
    // The responder's COMPLETION of the reverse-direction list (RFC-0029 §7.1): the list arrives
    // one element short — the hop into this node is the one no peer can issue for it — so
    // element 0 becomes @p own. A `PATH` body of path elements, stored VERBATIM behind this
    // node's own record: every delivery consumes element 0 locally and puts the rest on the wire
    // as its `dst`, so no delivery re-spells anything.
    const std::span<const std::byte> chain =
        req.reverse ? req.reverse->body() : std::span<const std::byte>{};
    const std::size_t chain_n = wire::kPathPairRecordBytes + chain.size();
    const std::size_t rev_n = own ? 4 + chain_n : 0;
    const view::segment_ptr_t block = view::segment_alloc(retained, sub_n + route_n + rev_n);
    if (!block) return {};
    const std::span<std::byte> out = block->bytes;
    // The record's own children land behind the path with their header just before them, which
    // the path then overwrites.
    if (!record.copy_wire_into(out.subspan(sub_n - record_n, record_n))) return {};
    wire::store_header(out, type_t::SUBSCRIBER, sub_opt, body_n);
    std::size_t at = wire::header_bytes(sub_opt);
    wire::store_header(out.subspan(at), type_t::PATH, path_opt, path_n);
    at += wire::header_bytes(path_opt);
    const auto put = [&out, &at](const void* from, std::size_t n) {
        if (n != 0) std::memcpy(out.data() + at, from, n);
        at += n;
    };
    put(carried.mount.data(), carried.mount.size());
    if (!seg.empty()) {
        out[at++] = static_cast<std::byte>(seg.size());
        put(seg.data(), seg.size());
    }
    put(src.data(), src.size());
    at = sub_n;
    wire::store_header(out.subspan(at), type_t::PATH, route_opt, src.size());
    at += wire::header_bytes(route_opt);
    put(src.data(), src.size());
    back.route = view::view_t{block, sub_n, route_n};
    if (own) {
        wire::store_header(out.subspan(at), type_t::PATH, opt_t{}, chain_n);
        at += 4;
        wire::path_pair_store(out.subspan(at).first<wire::kPathPairRecordBytes>(), *own);
        at += wire::kPathPairRecordBytes;
        put(chain.data(), chain.size());
        back.reverse = view::view_t{block, sub_n + route_n, rev_n};
    }
    return view::view_t{block, 0, sub_n};
}

/**
 * @brief The one ADR-0041 §2 ownership copy of a whole TLV into a fresh owned segment: the reader's
 *        trailer-excluded `own_wire` (span tier copies its borrowed bytes; rope tier adopts a
 *        multi-link flatten, ADR-0053 ⑤) with the copied opt byte's trailer bits cleared (§4) — the
 *        stored TLV is trailer-less at rest and self-consistent.
 *
 * The opt patch lives here, ONE locus for both readers.
 */
template <class N>
[[nodiscard]] view::view_t own_tlv(const N& node, mem::mem_backend_t& flat) {
    view::view_t v = node.own_wire(flat);  // owned, trailer-excluded; empty view on alloc failure
    if (!v.empty()) v.owner->bytes[1] = struct_opt(v.owner->bytes[1]);
    return v;
}

/**
 * @brief True iff the node's opt byte carries NO trailer bits — the reference implementation's
 *        ADR-0042 §3 restriction: a referenced store cannot patch the opt byte in a shared frame,
 *        so only an already-trailer-less payload may be referenced; a CRC/TS-carrying payload falls
 *        back to the trailer-sliced copy.
 */
template <class N>
[[nodiscard]] bool trailer_less(const N& node) noexcept {
    const opt_t o = node.opt();
    return !o.ts && !o.cr && !o.cw && !o.tf;
}

/**
 * @brief A stored WRITE value as the terminus hands it to `graph_t::write`: the rope, and —
 *        on the copy arm — the reference that keeps the inline value it names alive until
 *        the store has adopted it.
 *
 * The rope over an inline value's bytes pins the BLOCK (through the embedded segment) but not
 * the VALUE; `value_t::make` adopts the value only while a reference is still held, so the
 * terminus holds one across the write. On the share arm @ref inline_value is empty.
 */
struct stored_tlv_t {
    view::rope_t rope;        /**< @brief What `graph_t::write` stores (empty ⇒ BACKPRESSURE). */
    value_ref_t inline_value; /**< @brief The copy arm's value, held across the write. */
};

/**
 * @brief The copy arm: the trailer-excluded whole TLV copied into ONE inline `value_t` block
 *        drawn from @p source (RFC-0028 §5.1), its opt byte's trailer bits cleared (§4 — the
 *        stored TLV is trailer-less at rest and self-consistent).
 *
 * A reader that cannot copy into a contiguous host span (a rope-tier payload with a DEVICE
 * link) takes the ADR-0041 §2 `own_tlv` copy through @p flat instead — the pre-slice-5 shape,
 * and a second block. Exhaustion is the empty rope either way.
 */
template <class N>
[[nodiscard]] stored_tlv_t copy_tlv(const N& node, mem::block_source_t& source,
                                    mem::mem_backend_t& flat) {
    instrument::tick_copy();
    const std::size_t n = node.wire_size();
    value_ref_t v = value_ref_t::adopt(value_t::make_inline(n, source));
    if (!v) return {};
    const std::span<std::byte> out = const_cast<value_t*>(v.get())->inline_bytes();
    if (!node.copy_wire_into(out)) return {view::rope_t(own_tlv(node, flat)), value_ref_t{}};
    out[1] = struct_opt(out[1]);
    view::rope_t r;
    r.append(v->only());  // a segment reference: the store adopts `v` itself through it
    return {std::move(r), std::move(v)};
}

/**
 * @brief The copy-or-share decision for a stored WRITE value (RFC-0022 Amendment 3): SHARE the
 *        payload as a subrope of the owning delivery (refcount, zero copy) when the vertex's
 *        @p hint and the build's block source allow it, the TLV is trailer-less, AND the reader
 *        can share (`pin_wire`) — the span tier shares a subview of the contiguous owning
 *        `frame_view`, the rope tier a subrope of its own scatter-gather segments. Otherwise
 *        the copy arm, @ref copy_tlv: one block.
 *
 * @param hint The target vertex's @ref share_hint_t (the build's `kDefaultShareHint` unless
 *             declared). `COPY` never
 *             shares; `SHARE` shares whatever can be shared; `DEFAULT` asks @ref
 *             tr::mem::share_fits whether a copy would draw a block no smaller than the one
 *             the value already sits in, which the arena and heap-root builds answer `true` at
 *             compile time.
 *
 * What sharing HOLDS — the whole receive block, for the value's lifetime — is the retention
 * hazard `COPY` exists for, and it is the owner's call (RFC-0022 Amendment 2).
 *
 * The test lives HERE, one locus for both readers; each reader only produces its shared rope or
 * its copy. Returns a rope so a multi-link shared payload keeps its segments.
 */
template <class N>
[[nodiscard]] stored_tlv_t share_or_copy_tlv(const N& node, const view::view_t* frame_view,
                                             share_hint_t hint, mem::block_source_t& source,
                                             mem::mem_backend_t& flat) {
    // One branch, as the threshold compare it replaces was: every operand is computed and
    // combined with `&` / `|`, so the hint and the trait add selects, not branches.
    const bool fits =
        mem::share_fits(node.held_block(frame_view), value_t::inline_bytes_for(node.wire_size()));
    if (trailer_less(node) & (hint != share_hint_t::COPY) &
        ((hint == share_hint_t::SHARE) | fits)) {
        if (std::optional<view::rope_t> shared = node.pin_wire(frame_view)) {
            instrument::tick_pin();
            return {std::move(*shared), value_ref_t{}};
        }
        instrument::tick_refused();
    }
    return copy_tlv(node, source, flat);
}

/**
 * @brief A kind=RESULT reply whose payload children are a stored rope value's links (ADR-0053 §6):
 *        a single-link value contributes one payload child (the trivial case, identical to a view
 *        read); a multi-link stored value ropes ALL its links into the reply zero-copy — no
 *        flatten.
 */
[[nodiscard]] view::rope_t assemble_result_rope(const reply_route_t& route, const value_t& payload,
                                                mem::mem_backend_t& egress) {
    // The links span feeds assemble directly — no heap copy of the link table. The
    // old std::vector staging copy was a per-reply transient that scaled with the
    // stored value's link count and ABORTED on heap exhaustion under -fno-exceptions
    // (the throwing std::allocator has no failure path on an MCU) — observed as an
    // OOM abort on a composed-root read's ~288-link reply. `payload` outlives the
    // call, so borrowing its span is safe.
    return assemble_reply(route, reply_kind_t::RESULT, {}, payload.links(), payload.total_length(),
                          egress);
}

/**
 * @brief An addressed ERROR reply, or BACKPRESSURE by value when its head cannot be drawn.
 *
 * The resolver's ONE out-of-memory signal (#2256). An empty rope from the walk means only
 * "nothing to send" (an unacknowledged WRITE, a deferred AWAIT); a reply that could not be
 * assembled is `unexpected(BACKPRESSURE)`, which the router counts as `assemble_dropped` and
 * answers from the stack. Before, both were the empty rope, so every unacknowledged stream
 * delivery was counted as a drop and ran the refusal arm.
 */
[[nodiscard]] result_t<view::rope_t> error_reply(const reply_route_t& route, status_t status,
                                                 mem::mem_backend_t& egress) {
    view::rope_t reply = assemble_error_reply(route, status, egress);
    if (reply.link_count() == 0) return std::unexpected(status_t::BACKPRESSURE);
    return reply;
}

/**
 * @brief Guard a built SUCCESS reply against a silent drop: an empty rope means the reply
 *        assembly hit OOM (the link-table reserve or the head segment) — turn it into an
 *        ADDRESSED kind=ERROR BACKPRESSURE reply instead, and into BACKPRESSURE by value when
 *        even that head is refused (@ref error_reply).
 *
 * The silent drop looked to a WS client like a dead session (no reply within its deadline)
 * and drove a teardown+redial churn — each redial re-primes the same large composed-root
 * snapshot and re-fails, so the page stays wedged. An addressed BACKPRESSURE lets the client
 * fall back on the SAME link (RFC-0004 §D — a reply shape it already handles). The error tail
 * is a 14-byte single-link frame whose only allocation is a tiny head segment (try_reserve(1)
 * is the inline fast path), so it succeeds on exactly the fragmented heap that could not
 * reserve the large snapshot's link table.
 */
[[nodiscard]] result_t<view::rope_t> or_backpressure(view::rope_t reply, const reply_route_t& route,
                                                     mem::mem_backend_t& egress) {
    if (reply.link_count() == 0) return error_reply(route, status_t::BACKPRESSURE, egress);
    return reply;
}

/**
 * @brief The vertex-map key for a decoded PATH: the body, span-aliased, ALWAYS (ADR-0041 §3 —
 *        the PATH body IS the key, zero materialization) — after the packed record framing is
 *        checked in **canonical / key** context (RFC-0018 §5.4).
 *
 * @par What RFC-0018 deleted here
 * This function used to have two arms. A `PATH` body was the key only when every child header
 * was exactly `02 00 <u16 len>`; otherwise the segments were RE-EMITTED into a caller-supplied
 * `fallback` vector, because a legal peer could spell the same address with `opt.LL = 1` or a
 * per-segment trailer and a raw byte key would then miss (ADR-0062 §"Considered options").
 * The re-emit arm is what carried #436: `wire::emit_name` ran over every child body regardless
 * of type, so an illegal `PATH{VALUE "sensor"}` was silently rewritten into the key of the
 * legal `PATH{NAME "sensor"}` and resolved `/sensor`, returning the stored value where an
 * error was owed — two byte-different PATHs addressing one vertex, against the injectivity
 * `reference/02` depends on. A packed body has no per-segment option byte and no per-segment
 * type byte, so there is exactly one spelling per address: **both** the fallback and the
 * mistype it enabled are structurally gone, and the span-alias is guaranteed rather than
 * tested. The `fallback` parameter went with them.
 *
 * @par What survives, and why it is here rather than at the frame gate
 * The `len == 0` ESCAPE (RFC-0018 §5.4 Amendment 1) is admissible in a frame path and
 * REJECTED in key context — an element is not canonical bytes, and admitting one would put a
 * non-string record inside a vertex-map key, where `key_view_t`'s
 * byte-prefix-implies-ancestor invariant is stated. So the check runs HERE, at the moment a
 * path becomes a key, not at the door: a forwarder that only relays the same frame steps over
 * the escape and never reaches this function.
 *
 * @retval INVALID_PATH The body does not tile into literal packed records — a ragged length,
 *         or an escape record in key context.
 */
template <class N>
[[nodiscard]] result_t<std::span<const std::byte>> path_lookup_key(const N& path) {
    const std::span<const std::byte> body = path.body();
    if (!wire::packed_path_valid_key(body)) return std::unexpected(status_t::INVALID_PATH);
    return body;
}

/**
 * @brief Apply a parsed request FWD's op at an ALREADY-RESOLVED vertex and build the reply.
 *
 * The one body both address forms reach (RFC-0024 §6.3): a canonical `dst` resolves to a
 * `vertex_handle_t` by key, a bound `dst` dereferences to one by element, and from here the
 * two are the SAME code — the same `graph_t` call, with the same right, the same caller
 * context, the same reply assembly. That is what makes the outcomes identical by
 * construction rather than by two policies kept in sync, and it is where the per-operation
 * ACL re-check RFC-0024 §6.2 requires actually happens: `graph_t::read` / `write` / `await`
 * evaluate `acl_allows` at @p v themselves, so neither spelling can skip a gate the other
 * takes and a generation match authorizes nothing.
 *
 * Also the one place a terminus seeds a reply's `src` with the target's PAIR (RFC-0029 §6.2).
 * The PAIR rides an operation that has already passed every gate on its way here, so a pair
 * is never produced for a destination the caller could not have reached canonically —
 * probing by PAIR yields exactly what probing by name yields (the anti-enumeration property).
 */
template <class N, class ReplyError>
[[nodiscard]] result_t<view::rope_t> apply_op(
    graph_t& graph, const parsed_fwd_t<N>& req, vertex_handle_t v, std::string_view inbound_link,
    std::string_view subject, const view::view_t* frame_view, mem::mem_backend_t& flat,
    mem::mem_backend_t& egress, mem::mem_backend_t& ack, mem::mem_backend_t& retained,
    const reply_route_t& route, const ReplyError& reply_error, const field_path_t& field,
    op_resolver_t::reverse_ref_fn_t reverse_ref_fn, void* reverse_ref_ctx,
    link_token_seam_t link_token, await_defer_seam_t await_defer) {
    // The success reply's `src` seed (RFC-0029 §6.2): this node's PAIR for the target vertex,
    // the last element of the forward route, which every relaying hop then prepends to. Errors
    // keep the residual NAMEs (`route`), which is the anti-enumeration property in code: a
    // denied operation answers denied and nothing else, never "denied, and here is a handle
    // to the thing you may not have".
    //
    // `vertex_slot` declining is not an error either: a saturated generation makes a vertex
    // permanently unbindable, and the answer to that is the residual NAMEs, which always work.
    // It returns the index and the generation TOGETHER, from one lock hold: read as two calls
    // they could straddle a retire and name the vertex's SUCCESSOR.
    //
    // Written STRAIGHT into a stack buffer of the fixed 15-byte shape (a 4-byte `PATH` header
    // and one record), so nothing on this path can allocate for it.
    //
    // An unacknowledged write (empty `src`) emits no reply, so it asks for no slot either: the
    // lookup takes the graph's shared lock, which a delivery that answers nothing never needs.
    std::array<std::byte, 4 + wire::kPathPairRecordBytes> seed;  // written whole before it is read
    reply_route_t ok = route;
    if (const std::optional<vertex_slot_t> slot =
            req.no_reply ? std::nullopt : graph.vertex_slot(v)) {
        wire::store_header(seed, type_t::PATH, wire::opt_t{}, wire::kPathPairRecordBytes);
        wire::path_pair_store(
            std::span<std::byte>(seed).subspan<4, wire::kPathPairRecordBytes>(),
            wire::path_pair_t{.index = slot->index, .generation = slot->generation});
        ok.src_wire = seed;
    }

    // `resolve_node` refused REPLY and every undefined opcode before the call, so `op` is one
    // of the three request opcodes: READ, then WRITE, and AWAIT is what is left.
    if (req.op == fwd_op_t::READ) {
        if (is_subscribers_array(field)) {
            // The slot table is a stack frame first, spilling to the table source
            // (#1778, #1781): a short listing allocates nothing.
            alignas(view::view_t) std::array<std::byte, 8 * sizeof(view::view_t)> table_bytes;
            mem::bump_source_t table_frame(table_bytes, graph.table_source());
            mem::block_array_t<view::view_t> subs(table_frame);
            (void)subs.reserve(8);  // the frame's room up front: a short listing locks once
            if (const result_t<std::size_t> n = graph.read_subscribers(v, subs, subject); !n)
                return error_reply(route, n.error(), egress);
            std::size_t sub_len = 0;
            for (const view::view_t& s : subs) sub_len += s.length;
            // PL=1 wrapper (POINT) whose children are the slot SUBSCRIBER views,
            // roped on zero-copy. POINT is the structured introspection-result
            // container already used for :schema and vertex enumeration.
            std::array<std::byte, 6> wrapper;
            const bool wll = sub_len > 0xFFFFu;
            emit_cursor_t wout{wrapper.data()};
            wout.struct_header(type_t::POINT, wll, sub_len);
            return or_backpressure(
                assemble_reply(
                    ok, reply_kind_t::RESULT, std::span<const std::byte>(wrapper.data(), wout.p),
                    std::span<const view::view_t>(subs.data(), subs.size()), sub_len, egress),
                route, egress);
        }
        // One read type (RFC-0028 D11): a `:field` read composes a value, a plain value
        // read hands back a REFERENCE to the published one, and both arrive as a
        // `value_ref_t` the reply assembly reads without copying.
        // A walk's tables draw from the receiving link's source (#2872), read off the inbound
        // the token seam already carries (a new parameter cost the client rx stack 16 B).
        result_t<value_ref_t> r =
            graph.read(v, field, subject, link_token.inbound->walk);  // empty field: the value
        if (!r) return error_reply(route, r.error(), egress);
        // The composed-root case: graph.read may SUCCEED (a folded ~hundreds-of-links
        // snapshot) yet the reply's own link-table reserve fail on the fragmented heap.
        // or_backpressure keeps that from becoming a silent drop (the dead-web-ui bug).
        return or_backpressure(assemble_result_rope(ok, **r, egress), route, egress);
    }
    if (req.op == fwd_op_t::WRITE) {
        // The WRITE arm's refusals go through @p reply_error, `resolve_node`'s one refusal
        // channel, which is silent when no reply was requested. RFC-0004 Amendment 2 (#1502):
        // an unacknowledged write's failures are DROPPED, not answered (the #974 ruling: *"a
        // denied delivery is dropped like any other unwritable one"*). One channel, so no arm
        // can answer a route that is not there.
        if (!req.payload.has_value()) return reply_error(status_t::TYPE_MISMATCH);
        const N& payload_node = *req.payload;

        // The writer's session, asked once for a field write, the one write that can store it (a
        // value write asks nothing). The carried link token (#1417) is asked for HERE and only
        // here — lazily, at the one branch that can use it. `subject_for` is resolved once per
        // resolve because every op needs a subject; a token is needed by these writes alone, and
        // a control-plane saving charged to every terminus frame is the mistake #1290's
        // prototype was killed for.
        const graph::carried_link_t carried = link_token.ask(!field.empty());
        result_t<void> w{};
        // The result of a write that installs a `:subscribers` entry, an append or an `[N]`
        // replace: the entry's identity as ONE `VALUE` of 8 bytes, the u32 slot then the u32
        // generation, little-endian (RFC-0030 §9.7 items 1 and 3). No entry is minted
        // generation 0, so a 0 here (every other write, a clear, an owner's edge) answers the
        // empty result.
        graph::subscriber_entry_t id{};
        // A `SUBSCRIBER` a link carried, whoever's target it names, goes through the field door
        // every other field write does (RFC-0021 Amendment 2 rule 1). What this end adds is what
        // only it holds: the bytes the entry keeps, in the retained backend, and the return
        // address a record with no `PATH` takes its target from.
        const bool subscribe = !inbound_link.empty() & names_subscriber_slot(field) &&
                               payload_node.type() == type_t::SUBSCRIBER;
        // A value write stores what it is handed, by the vertex's copy-or-share hint and the
        // build's block source (RFC-0022 Amendment 3): copied, ONE inline block holding a
        // trailer-sliced copy (RFC-0028 §4 — an arriving CRC/TS trailer is NOT stored;
        // stored TLVs are trailer-less at rest, ADR-0035); shared, an ADR-0042 §3 subrope
        // of the frame (refcount, zero copy; multi-link on the rope tier). An empty rope is
        // an allocation failure.
        //
        // Any other field write stores no value: the field surface copies what it keeps, so it is
        // lent the payload's own wire bytes for the call (#3297), with nothing drawn and
        // nothing copied here. A payload whose opt byte carries trailer bits cannot be
        // lent, since what a door stores must be trailer-less and the frame's opt byte is
        // not ours to patch; it takes the copy below, which clears them.
        //
        // The rope is MOVED in: `write` takes it by value, and copying a chain split across many
        // links would grow it again with no way to refuse. The arrival link's catalog identity
        // (#1650) rides the token seam the walk already carries into this frame: no parameter
        // of its own, no lookup, no branch. (A field write interns its link's token as a
        // subscribe would; the link's departure releases it.)
        if (subscribe) {
            // A SUBSCRIBE is a standing request for future frames, so "no reply requested" and
            // "subscribe" are contradictory asks on one frame. It is MALFORMED for the same
            // reason an empty-src READ is (RFC-0004 Amendment 2), and takes the same terminus
            // drop.
            if (req.no_reply & field.steps[0].append)
                return std::unexpected(status_t::INVALID_PATH);
            // With no return address there is nothing to take a target from, and the door
            // refuses a record that names none.
            bool composed = !req.no_reply;
            auto children = payload_node.children();
            while (const auto child = children.next()) composed &= child->type() != type_t::PATH;
            // Element 0 of the reverse chain, asked of the injected transport-plane seam. No
            // answer, an empty list, or one a 16-bit length cannot carry with one more record
            // degrades to the canonical-only subscription (no reverse window), never to an
            // error. A REFUSED body is not empty: `parse_fwd` reads it up front, so a refusal is
            // answered BACKPRESSURE by the guards before anything is installed. One range test:
            // an empty body wraps to the top of `size_t` and fails it too.
            const std::size_t chain = req.reverse ? req.reverse->body().size() : 0;
            const std::optional<wire::path_ref_element_t> own =
                composed && chain - 1u < 0xFFFFu - wire::kPathPairRecordBytes
                    ? reverse_ref_fn(reverse_ref_ctx, inbound_link)
                    : std::nullopt;
            graph::return_address_t back{.link = carried.link,
                                         .token = carried.token,
                                         .unnamed_peer = (composed & carried.unnamed_peers) != 0};
            view::view_t kept =
                keep_subscriber(req, inbound_link, carried, own, composed, retained, back);
            if (kept.empty()) return reply_error(status_t::BACKPRESSURE);
            w = graph.write(v, field, view::rope_t{std::move(kept)}, subject, link_token.link_kind,
                            inbound_link, &back, &id);
        } else {
            typename N::lender_t lent;  // empty on the rope tier
            stored_tlv_t value =
                !field.empty() && trailer_less(payload_node)
                    ? stored_tlv_t{payload_node.lend_wire(lent), value_ref_t{}}
                    : share_or_copy_tlv(payload_node, frame_view, graph.share_hint(v),
                                        graph.value_source(), flat);
            if (value.rope.total_length() == 0) return reply_error(status_t::BACKPRESSURE);
            w = graph.write(v, field, std::move(value.rope), subject, link_token.link_kind,
                            inbound_link, nullptr, &id);
        }
        std::array<std::byte, 4 + wire::kPairBytes> identity;  // written whole just below
        wire::store_header(identity, type_t::VALUE, wire::opt_t{}, wire::kPairBytes);
        wire::pair_store_le(std::span<std::byte>(identity).subspan(4),
                            {.index = id.slot, .generation = id.generation});
        const std::span<const std::byte> result_tail =
            std::span<const std::byte>(identity).first(identity.size() * (id.generation != 0));
        // The session is asked again now that the write has landed: a departure that ran while
        // a `:subscribers` write was admitted may have found nothing to
        // evict yet, and an edge left behind it would be held for a session that no longer
        // exists. The answer is no pair exactly when that session has left, and the edges it
        // still holds then go the way its departure takes them, this vertex's included. A
        // write that carried no pair asked nothing to re-test.
        if (carried.link.valid() && !link_token.ask().link.valid())
            (void)graph.evict_link_edges(inbound_link, carried.link, v);
        // RFC-0004 Amendment 2's whole effect, in one line: the write ran (or was
        // refused by the ACL, or failed) and the terminus stays silent either way. The
        // origin loses per-write backpressure feedback — `or_backpressure` never runs on
        // this path — which is inherent to an unacknowledged flow and opt-in by wiring an
        // empty `src`; the application's own sequence counter is its loss detector.
        if (req.no_reply) return view::rope_t{};
        if (!w) return error_reply(route, w.error(), egress);
        // The acknowledgement is built through `ack` (#1658): the caller's reply store when it
        // passed one, so an acked write allocates no reply head; `egress` otherwise.
        return or_backpressure(assemble_reply(ok, reply_kind_t::RESULT, result_tail, {}, 0, ack),
                               route, egress);  // OK: empty, or the installed entry's identity
    }
    // A FIELD selector has no await surface, and silently dropping it was a lie
    // (#585). The selector is decoded and validated above and was then discarded,
    // so `await <v>:<anything>` behaved exactly like `await <v>` — a peer asking
    // to be woken on one facet was instead woken on the whole vertex, or told
    // `tr::flow::timeout`, which is indistinguishable from a quiet link.
    //
    // RFC-0010 §C settles the direction rather than leaving it open: a field write
    // "does NOT wake `await` on the vertex and does not propagate ... `await` on a
    // single field is
    // deliberately unsupported." Nothing can ever fire such a wait, so answering
    // it is the ENOTTY of an unsupported ioctl -- SCHEMA_NOT_FOUND, the same code
    // READ and WRITE already return for a facet they do not serve (CONTEXT.md
    // §Field-write). This holds for EVERY selector, including `:subscribers` and
    // `:acl`, which read and write fine: the field exists, the await does not.
    //
    // The local path-taking `graph_t::await` and `graph_t::subscribe` answer a
    // `:field` path with the same SCHEMA_NOT_FOUND (#2113).
    //
    // The test is the selector's PRESENCE, not `field.empty()`: a zero-level `FIELD`
    // decodes to an empty path, and answering that as a plain await would be a change
    // of behaviour this refactor does not make.
    if (req.selector.has_value()) return error_reply(route, status_t::SCHEMA_NOT_FOUND, egress);
    // ADR-0084: with a deferral sink and a caller that can send a later reply, the
    // wait leaves this thread. Blocking here held the receive context of the link the
    // request arrived on, and every frame queued behind it. The READ gate answers first,
    // as on the synchronous arm below.
    // Two pointer tests, combined with `&` rather than branched on.
    if ((await_defer.fn != nullptr) & (await_defer.deferred != nullptr)) {
        if (!graph.allows(v, subject, acl_right_t::READ))
            return error_reply(route, status_t::PERMISSION_DENIED, egress);
        const deferred_await_t d{.vertex = v,
                                 .subject = subject,
                                 .inbound = link_token.inbound,
                                 .dst = route.dst_wire,
                                 .src = ok.src_wire,
                                 .echo_ts = route.echo_ts};
        const result_t<void> taken = await_defer.fn(await_defer.ctx, d);
        if (!taken) return error_reply(route, taken.error(), egress);
        *await_defer.deferred = true;
        return rope_t{};
    }
    // The synchronous arm runs no deadline either (#2579): the wait ends on the next change,
    // or with `TIMEOUT` when the application's `graph_t::expire_awaits` ends it. On a
    // single-executor build (#2596) `graph_t::await` does not wait: an unchanged vertex answers
    // `TIMEOUT` at once.
    result_t<value_ref_t> r = graph.await(v, 0, kNoDeadline, subject);
    if (!r) return error_reply(route, r.error(),
                               egress);  // TIMEOUT => tr::flow::timeout
    return or_backpressure(assemble_result_rope(ok, **r, egress), route, egress);
}

/**
 * @brief Resolve a canonical `dst` (RFC-0030 §7): a hit is the vertex; a miss is `NOT_FOUND`
 *        unless the request is a fieldless data write, the only kind that may create; then
 *        the graph's creation walk, shown the written TLV.
 *
 * A read, a `:field` write or any payload-less op that misses answers `NOT_FOUND` here without
 * reaching a hook or the creation `WRITE` gate (§7.1). For a data write the TLV is shared from the
 * frame (zero copy) where the frame has an owner, and copied from the graph's value source where it
 * is borrowed, once per write however many hooked levels ask. The graph asks only after the
 * parent's `WRITE` gate admitted the writer, so a denied writer provokes no copy. An empty
 * rope is a refused copy (`BACKPRESSURE`).
 */
template <class N>
[[nodiscard]] result_t<vertex_handle_t> find_dst(const parsed_fwd_t<N>& req,
                                                 const field_path_t& field,
                                                 std::span<const std::byte> key,
                                                 std::string_view subject,
                                                 const view::view_t* frame_view, graph_t& graph,
                                                 mem::mem_backend_t& flat) {
    if (const std::optional<vertex_handle_t> hit = graph.find(key)) return *hit;
    if (!field.empty() || !req.payload) return std::unexpected(status_t::NOT_FOUND);
    std::optional<stored_tlv_t> held;
    return graph.find_or_create(key, subject, [&]() -> const view::rope_t& {
        if (!held)
            held = share_or_copy_tlv(*req.payload, frame_view, share_hint_t::SHARE,
                                     graph.value_source(), flat);
        return held->rope;
    });
}

/**
 * @brief The ONE templated resolve walk (ADR-0053 §7): apply an @p N-read request FWD against @p
 *        graph and build the FWD{REPLY} rope.
 *
 * Instantiated with `arena_node`
 * (span tier, byte-identical) and — 3c — the `tlv_view_t` reader (owning rope
 * tier). Every frame read goes through the node-reader concept; nothing here
 * names a specific decode representation.
 *
 * Always inlined: each tier calls it from exactly one place (`op_resolver_t::resolve`), so the
 * attribute costs no flash. Left to the inliner, a larger walk stops being inlined into that
 * caller and the receive path pays two frames where it paid one (#2875: +176 B on the esp32c6
 * WebSocket client rx stack row).
 */
template <class N>
[[nodiscard, gnu::always_inline]] inline result_t<view::rope_t> resolve_node(
    graph_t& graph, const N& root, std::string_view inbound_link, std::string_view subject,
    const view::view_t* frame_view, mem::mem_backend_t& flat, mem::mem_backend_t& egress,
    mem::mem_backend_t& ack, mem::mem_backend_t& retained,
    op_resolver_t::reverse_ref_fn_t reverse_ref_fn, void* reverse_ref_ctx,
    const wire::path_ref_element_t* dst_target, link_token_seam_t link_token,
    await_defer_seam_t await_defer) {
    result_t<parsed_fwd_t<N>> parsed = parse_fwd(root);
    if (!parsed) return std::unexpected(parsed.error());
    parsed_fwd_t<N>& req = *parsed;
    if (req.op == fwd_op_t::REPLY) return std::unexpected(status_t::INVALID_PATH);

    // The reply's route is the request's routes swapped: reply dst = request src (the
    // accumulated return route), reply src = request dst (this node's responder
    // endpoint). Their trailer-excluded whole-TLV `wire` bytes feed every assemble
    // below — read once here so the reply builder never reaches back into a specific
    // node model (ADR-0053 §7 node-reader seam). parse_fwd guarantees both PATH nodes.
    reply_route_t route{.dst_wire = req.src.wire(), .src_wire = req.dst.wire()};
    // The wire-time ECHO (#1109): a request whose OUTER FWD carries an absolute (TF=0)
    // stamp gets it echoed verbatim on the reply's own trailer — every reply below, error
    // replies included, so an origin measuring RTT gets its answer whatever the outcome.
    // This REPLACES the old behaviour of clearing every arriving trailer bit: the ADR-0041
    // §4 trailer-slice still governs the route/payload COPIES (their bytes exclude the
    // trailer, so their opt must too — `struct_opt` is unchanged), but the reply frame
    // itself now answers a stamp with a stamp. TF=1 is deliberately not echoed: a root
    // stamp has no ancestor, so a relative form there is the spec's own anchorless
    // MUST-reject case, and echoing it would propagate a meaningless value.
    if (const opt_t root_opt = root.opt(); root_opt.ts && !root_opt.tf)
        route.echo_ts = root.trailer_ts();
    // #766, guard 1 of 2 — the reply's OWN route bytes. On the rope tier these two spans are
    // materialized (a multi-link PATH pays one flatten from the injected backend), so a
    // refusal here leaves the walk no route to build on: an assemble_error over a short `src`
    // would put a truncated route on the wire. Answer BACKPRESSURE by value instead. The router
    // answers it from the stack, reading `src` from the request's own bytes rather than from
    // the refused flatten, so the requester still gets an intact route back (#2256). This is
    // also the only guard that can fire before `parse_fwd`'s op byte is acted on, so it comes
    // first.
    if (!req.src.spans_intact()) return std::unexpected(status_t::BACKPRESSURE);

    // RFC-0004 Amendment 2 (#1502, ruling on #1491) — THE EMPTY RETURN ROUTE. A `src` whose
    // body is zero bytes is not a route: it is the origin declining to ask for a reply. The
    // encoding is the EMPTY child and never an omitted one, because this grammar is
    // positional and a WRITE payload may itself be `PATH`-typed (`parse_fwd` above) — the
    // frame shape is therefore untouched and every existing parser still reads it.
    //
    // The read is a body LENGTH, and it cannot be a refused flatten read as "no reply
    // requested" (which would apply the operation in silence, the one outcome an origin cannot
    // detect): `src` was materialized whole for the route above, and guard 1 has just vouched
    // for it.
    req.no_reply = req.src.body().empty();
    // Only a WRITE may go unacknowledged. A READ or an AWAIT produces a RESULT that has
    // nowhere to go — a request for an answer paired with a refusal to receive one, so it is
    // MALFORMED. It is dropped at the TERMINUS and not
    // NACKed, for the reason the whole clause exists: there is no route to carry a NACK.
    // An undefined opcode joins them — #904's addressed `TYPE_MISMATCH` needs an address — and
    // needs no term of its own: an opcode outside the four defined values never equals WRITE.
    if (req.no_reply && req.op != fwd_op_t::WRITE) return std::unexpected(status_t::INVALID_PATH);

    // The pre-dispatch error reply. It never re-labels: guard 2 below answers a refused flatten
    // BACKPRESSURE before any verdict derived from a span read can be given, so an
    // INVALID_PATH from here always blames the peer's frame and never this node's memory
    // state (#766).
    //
    // An unacknowledged request (@ref parsed_fwd_t::no_reply) short-circuits it to the empty
    // rope the router does not send (RFC-0004 Amendment 2's drop policy): the alternative — an
    // addressed error on a zero-length route — is precisely the garbage frame the amendment
    // exists to stop.
    const auto reply_error = [&](status_t s) -> result_t<rope_t> {
        if (req.no_reply) return view::rope_t{};
        return error_reply(route, s, egress);
    };

    // An opcode outside the four defined values gets an ADDRESSED error, not a drop (#904).
    //
    // `kFwdOpcodeMask` admits 0-63; RFC-0004 §B defines 0-3. Values 4-63 used to fall through
    // `apply_op`'s caseless switch to its trailing by-value INVALID_PATH, which the router
    // turns into a silent drop (`fwd_router.cpp`, the by-value error arm) — so a peer sending
    // an opcode this build does not implement got NOTHING back, while a malformed selector, a
    // bad path or an unknown vertex all got an addressed ERROR. Silence is the one answer the
    // origin cannot act on: it is indistinguishable from a dead link, so the origin retries
    // the frame this node will never serve instead of falling back.
    //
    // RFC-0024's compatibility note already reads the intended behaviour off as a reject —
    // "a pre-amendment peer sees an unknown opcode and rejects — a clean ERROR, not a
    // mis-execution" — and §9.3's masking rule exists precisely so an unrecognised FLAG
    // degrades to the plain opcode INSTEAD of reaching this reject. Flags stay additive; a
    // genuinely unknown opcode does not.
    //
    // `TYPE_MISMATCH` (wire `tr::schema::type_mismatch`) is the code the format's own
    // forward-extension rule prescribes for the same situation one level up:
    // docs/reference/01-data-format.md §"Handling unknown type codes" — an unimplemented
    // core-range code on the outer addressed TLV answers `ERROR{tr::schema::type_mismatch}`
    // WHEN A RETURN PATH EXISTS. Guard 1 above is exactly that precondition, so the same
    // verdict is spelled the same way here. No new status code, no wire surface added.
    if (!req.op_defined) return reply_error(status_t::TYPE_MISMATCH);

    // Decode the optional :field selector (its `[*]` deferral included). A request without
    // one decodes to the empty path, which is the vertex value itself.
    field_names_t<N> names;   // the selector's step names, held for the resolve
    field_path_t field_path;  // decoded in place: the selector's levels, or none
    const result_t<void> decoded =
        req.selector ? selector_to_field(*req.selector, names, field_path) : result_t<void>{};
    const field_path_t& field = field_path;

    // #766, guard 2 of 2 — the ONE check of everything the walk read before it touches the
    // graph. The selector's names and indices are the last span reads the walk makes (the
    // `dst` body was materialized whole with the route, and guard 1 vouched for it), and on
    // the rope tier a refused flatten answers them EMPTY: an empty selector name addresses the
    // wrong field, and an empty read reported as INVALID_PATH would blame the peer's frame for
    // this node's memory state. So the refusal is answered here, once, for every `dst`
    // spelling, and no later read can be refused. The reply route bytes are known good by
    // guard 1, so this refusal is ADDRESSABLE and answers as the same kind=ERROR BACKPRESSURE
    // an OOM'd reply assembly does (the client falls back on the same link rather than
    // presuming the node dead).
    if (!req.dst.spans_intact()) return reply_error(status_t::BACKPRESSURE);
    if (!decoded) return reply_error(decoded.error());

    // The ELEMENT-spelled terminus: an RFC-0029 PAIR that the router already dereferenced as
    // the `dst`'s last element and hands in as @p dst_target. An element is not a key and is not
    // looked up — it is DEREFERENCED, and the op's own per-operation ACL then runs at the
    // dereferenced vertex inside `graph_t::read` / `write` / `await`, on the identical `apply_op`
    // the NAME spelling reaches (RFC-0029 §6.4: the gate at the vertex is one implementation, not
    // two). What is NOT here is the router's half — a table lookup, a link, a hop: this walk is
    // instantiated for a graph with no transports at all, so `fwd_router_t::route_pair_forward`
    // decides HOP or TERMINUS and this arm applies.
    //
    // Placed AHEAD of `path_lookup_key`, because an element-headed `dst` is a `PATH` whose body
    // would be refused as a lookup key — an escape record in key context, which RFC-0018
    // rejects and RFC-0029 §5.1 keeps ("a chain is a frame path and never a key").
    //
    // **Failure is a DROP, never a mis-route.** The router answered its own refusals already
    // (`NOT_FOUND`, addressed); a vertex that retired between that deref and this one is
    // refused by value — no re-resolution, no nearest match, no fall-through to the canonical
    // walk, because the element REPLACED the name. No creation either: a creation hook decides
    // a missing child by NAME (RFC-0030 §7.2), and an element is not one.
    //
    std::optional<vertex_handle_t> v;
    if (dst_target != nullptr) {
        v = graph.deref_vertex_slot(dst_target->index, dst_target->generation);
        if (!v) return std::unexpected(status_t::NOT_FOUND);  // stale: retired since it was learned
    } else {
        // The canonical `dst`: the router's PATH-keyed dispatch, span-aliased (ADR-0041 §3:
        // the frame IS the key). Local-only: a dst naming a transport child or an unknown path
        // is not local => ERROR(NOT_FOUND).
        //
        // A body that does not tile into literal packed records makes the dst unaddressable,
        // not merely unknown: it is a malformed address, so it answers INVALID_PATH rather than
        // NOT_FOUND (#436, and RFC-0018's escape-in-key-context rule). The distinction outlives
        // the write-creates arm this once guarded (#1139): the two refusals carry different
        // dispositions, and a malformed address must not be reported as an address that merely
        // does not exist yet and might on the next retry.
        const result_t<std::span<const std::byte>> dst_key = path_lookup_key(req.dst);
        if (!dst_key) return reply_error(dst_key.error());
        // An unresolved dst answers NOT_FOUND for every op (RFC-0030 §7.1). The one exception is
        // the one RFC-0030 §7.2 makes for every origin alike: a fieldless data WRITE below a
        // parent whose creation hook creates the target. With the hook policy closed (the
        // default) the graph answers NOT_FOUND without asking for the payload, so a refusal
        // draws nothing.
        const result_t<vertex_handle_t> found =
            find_dst(req, field, *dst_key, subject, frame_view, graph, flat);
        if (!found) return reply_error(found.error());
        v = *found;
    }
    return apply_op(graph, req, *v, inbound_link, subject, frame_view, flat, egress, ack, retained,
                    route, reply_error, field, reverse_ref_fn, reverse_ref_ctx, link_token,
                    await_defer);
}

}  // namespace

}  // namespace tr::graph
