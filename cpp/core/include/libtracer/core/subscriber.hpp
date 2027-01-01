/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A vertex's SUBSCRIPTION edges (M3b) — the whole fan-out data plane below `vertex_t`:
 * the per-subscription delivery policy, the hot/cold subscriber record split (#380 §3),
 * the minted local target binding (#830), the dispatch snapshot types, and the published,
 * immutable-after-publish edge array with its edge-pin retire machinery (#635).
 *
 * Extracted from `vertex.hpp` (#868). The split follows the one seam that already existed
 * in that header: everything here is edge state, reachable from `edge_block_t`, and
 * `vertex_t` owns exactly one lazily-allocated block of it. The types are ordered
 * SLOT-SIDE first (what a subscribe writes under the stripe lock) then PUBLISH-SIDE (what
 * a delivery reads under an edge pin), because that is the direction the data flows.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "libtracer/core/config.hpp"
#include "libtracer/core/edge_pin.hpp"
#include "libtracer/core/link_id.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_string.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/segment.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/core/view.hpp"

/**
 * @file
 * @brief `tr::graph` subscription edges: slot table, dispatch snapshots and the
 *        published edge array (M3b, #380 §3, #635).
 */

namespace tr::graph {

class graph_t;       // fwd-decl: an edge record names the graph whose delivery step reads it
struct link_send_t;  // fwd-decl (graph.hpp): a routed edge names its link's send

/**
 * @brief The per-subscription DELIVERY CLASS — bits 6–7 of the packed `delivery_policy` word
 *        (RFC-0025 §4.1, as amended).
 *
 * The class says how a producer's fan-out edge treats this ONE subscriber's deliveries. It is
 * a subscription property, never a vertex flag: the signal plane is demand-driven and
 * init-free, so no vertex ever declares "I am a stream" (RFC-0025 §3, claim 5).
 */
enum class delivery_class_t : std::uint8_t {
    /** @brief `0` — last-wins. Delivery MAY coalesce to the newest value. The LKV contract,
     *         today's behaviour, and the default an absent word decodes to. */
    CONFLATE = 0,
    /** @brief `1` — every write delivered as its own event; order-preserving, never
     *         conflated, no producer-side accumulation. */
    IMMEDIATE = 1,
    /** @brief `2` — the wire encoding of RFC-0008's `assign`/`propagate` flush (RFC-0025
     *         §4.1.2): a flush emits the SNAPSHOT on a plain value and the FULL since-flush
     *         LIST on a STREAM, as one BATCH record (`batch.hpp`). Accumulation is the source
     *         vertex's own state — never a per-subscriber buffer at the fan-out edge. */
    BATCH = 2,
    /** @brief `3` — append-preserving: every write delivered in order, none conflated, with
     *         the §4.4 pressure contract binding at the RECEIVING vertex's ring. */
    STREAM = 3,
};

/**
 * @brief One subscription's DELIVERY policy — a packed 16-bit field carried in the
 *        `SUBSCRIBER` TLV's `SETTINGS` child (RFC-0022 §3.A).
 *
 * Delivery policy describes **one producer→subscriber relationship**, not the producer: a
 * vertex that fans out to a CAN peer and a WebSocket peer at once has no single
 * `reliability` or `priority` to hold, which is why these lived on the vertex for a year
 * without anything ever consuming them. DDS puts the same three on the reader/writer pair
 * for the same reason.
 *
 * | bits | field | values |
 * | ---: | --- | --- |
 * | 0–1 | reliability | 0 = best-effort, 1 = reliable; 2–3 reserved |
 * | 2–4 | priority | 0–7, 0 = default |
 * | 5 | durability_request | 1 = deliver the latched last value on join |
 * | 6–7 | delivery_class | 0 = conflate (default), 1 = immediate, 2 = batch, 3 = stream |
 * | 8 | one_shot | assigned by RFC-0030, not honoured yet |
 * | 9 | suspended | assigned by RFC-0035, not honoured yet |
 * | 10 | permanent | 1 = the entry outlives the connection in its target path (RFC-0021 Amd. 3) |
 * | 11–15 | reserved | MUST be written 0, MUST be ignored on read |
 *
 * Absent from the wire ⇒ all-zero ⇒ today's default behaviour, byte-identically — and the
 * class field costs no wire byte for the same reason: `0` is conflate, which is what every
 * pre-RFC-0025 subscriber wrote into those bits when they were reserved. Old subscribers are
 * conflate-class BY CONSTRUCTION.
 *
 * @ref durability_request (the transient-local latch at `graph_t::admit_subscriber`) and
 * @ref permanent (the entry's lifetime) are consumed today. @ref priority and @ref delivery_class
 * are stored and read back, awaiting the work that honours them — the honest shape RFC-0022 §3.E
 * chose over moving dead per-vertex fields. @ref reliability is **not** awaiting anything:
 * RFC-0025's 2026-08-24 §4.4 selector erratum (#1204) rules the pressure arm to be the RECEIVING
 * vertex's own declaration (`vertex_policy_t::ring_source`), so these two bits are **carried
 * verbatim and read by nothing** — decoded, stored, read back from `:subscribers[]` and
 * re-emitted unchanged, with no behaviour behind them and none promised.
 *
 * **Flags only, never a magnitude.** A deadline or a queue bound added later is a magnitude
 * and belongs in the subscription's cold half as a full-width field, never in these bits.
 */
struct delivery_policy_t {
    std::uint16_t bits = 0; /**< @brief The packed field, as it arrived off the wire. */

    static constexpr std::uint16_t kReliabilityMask = 0x0003;   /**< @brief Bits 0–1. */
    static constexpr std::uint16_t kPriorityMask = 0x001C;      /**< @brief Bits 2–4. */
    static constexpr int kPriorityShift = 2;                    /**< @brief Bits 2–4 offset. */
    static constexpr std::uint16_t kDurabilityRequest = 0x0020; /**< @brief Bit 5. */
    static constexpr std::uint16_t kDeliveryClassMask = 0x00C0; /**< @brief Bits 6–7. */
    static constexpr int kDeliveryClassShift = 6;               /**< @brief Bits 6–7 offset. */
    static constexpr std::uint16_t kSuspended = 0x0200;         /**< @brief Bit 9. */
    static constexpr std::uint16_t kPermanent = 0x0400;         /**< @brief Bit 10. */

    /** @brief 0 = best-effort, 1 = reliable (2–3 reserved; stored, never interpreted). */
    [[nodiscard]] constexpr std::uint8_t reliability() const noexcept {
        return static_cast<std::uint8_t>(bits & kReliabilityMask);
    }
    /** @brief 0–7, 0 = default. */
    [[nodiscard]] constexpr std::uint8_t priority() const noexcept {
        return static_cast<std::uint8_t>((bits & kPriorityMask) >> kPriorityShift);
    }
    /** @brief True iff THIS subscriber asked for the latched last value on join. */
    [[nodiscard]] constexpr bool durability_request() const noexcept {
        return (bits & kDurabilityRequest) != 0;
    }
    /** @brief True iff the entry stays when the connection its target routes through closes,
     *         and delivers again once it is back (RFC-0021 Amendment 3). */
    [[nodiscard]] constexpr bool permanent() const noexcept { return (bits & kPermanent) != 0; }
    /** @brief Whether an append of @p o over an entry with this policy changes nothing: every
     *         bit but `suspended` (RFC-0021 Amendment 3 rule 7). */
    [[nodiscard]] constexpr bool same_subscription(delivery_policy_t o) const noexcept {
        return ((bits ^ o.bits) & ~std::uint32_t{kSuspended}) == 0;
    }
    /**
     * @brief Bits 6–7 — how the fan-out edge treats this subscriber's deliveries
     *        (RFC-0025 §4.1).
     *
     * Every two-bit pattern is an assigned class, so this accessor is total: there is no
     * "unknown class" to reject, and a word from a future sender still decodes to one of the
     * four. Reading the field is not honouring it — the classes beyond `CONFLATE` land with
     * the fan-out-edge mechanics and the receiving vertex's ring.
     */
    [[nodiscard]] constexpr delivery_class_t delivery_class() const noexcept {
        return static_cast<delivery_class_t>((bits & kDeliveryClassMask) >> kDeliveryClassShift);
    }

    /** @brief Memberwise equality on the raw bits (reserved bits included — they are
     *         carried verbatim, so two policies differing only there are not the same
     *         bytes). */
    bool operator==(const delivery_policy_t&) const = default;
};

/**
 * @brief The in-process per-edge delivery sink: a plain `{fn, ctx}` pair (the ADR-0047
 *        hot-path shape, same doctrine as `tr::net::receiver_slot_t`).
 *
 * Snapshotting one under the fan-out lock is a trivial copy — no per-publish
 * `std::function` copy (which heap-allocates once captures exceed the SBO). The value
 * crosses as the published block it is (`value_t`, RFC-0028 §5.1) — no wrapper, no copy;
 * the sink reads its links in place and may clone them (`value_t::rope`, refcount bumps)
 * if it keeps them past the call.
 */
using subscriber_fn_t = void (*)(void* ctx, const value_t& value);

/**
 * @brief The sentinel slot index meaning "this edge carries no binding" (#830).
 *
 * Not `0`: slot 0 is the graph root, a real index. A separate `bool` would cost the same
 * word after padding and admits the state "bound, but to nothing". It is also
 * `link_pair_t::kNoConn`, so a routed edge whose link names no connection vertex reads unbound.
 */
inline constexpr std::uint32_t kUnboundTargetSlot = 0xFFFFFFFFu;
static_assert(kUnboundTargetSlot == link_pair_t::kNoConn,
              "element 0 of a routed edge is its link's connection slot: one sentinel for both");

/**
 * @brief A vertex pair minted at admission (#830, RFC-0024 machinery used node-locally): the
 *        element 0 a delivery dereferences.
 *
 * A local target's canonical walk is `find_ptr`, linear in address depth (+5.75 ns/segment
 * measured); a slot deref is flat at ~11 ns. So the edge carries the pair minted at admission
 * and the canonical walk becomes the FALLBACK, taken whenever the binding is absent (the target
 * did not exist yet, or was unmintable) or stale (`bound_generation_matches` refuses it after a
 * retire). A routed edge's element 0 is the connection vertex its link is (RFC-0029 §6).
 *
 * This is a cache of an ANSWER, never of a permission: the deref revalidates the generation
 * and the registered bit, and the delivery still evaluates `acl_allows` at the deref'd vertex
 * per delivery — the RFC-0024 §6.2 hot-path rule. Mismatch drops to canonical resolution
 * rather than delivering, so the edge can never misroute into a successor tenant.
 */
struct target_binding_t {
    std::uint32_t index = kUnboundTargetSlot; /**< @brief Node-scoped vertex slot index. */
    std::uint32_t generation = 0;             /**< @brief The slot generation at mint time. */

    /** @brief True iff a mint succeeded for this edge. */
    [[nodiscard]] constexpr bool bound() const noexcept { return index != kUnboundTargetSlot; }
};

/**
 * @brief The route half of a ROUTED edge's record (RFC-0004 §D): who below the connection the
 *        delivery goes to, and the two routes it carries there.
 *
 * Only a routed edge's record has one, right after the record itself, so an edge into a vertex
 * of this node pays none of it.
 */
struct edge_route_t {
    /**
     * @brief The bus peer under the connection, or on a flat link the epoch the edge was made in
     *        (`tr::net::link_epoch_t`); not valid ⇒ the link itself. The connection is the
     *        record's element 0, so the two together are the edge's link pair (#1941).
     */
    net::peer_handle_t peer{};
    /**
     * @brief The consumer's accumulated return route (a complete PATH TLV's bytes — the FWD
     *        `src` the subscribe arrived with), copied ONCE at subscribe into a refcounted
     *        segment (ADR-0041 §2), so a delivery copies nothing and an in-flight delivery keeps
     *        the route alive across a concurrent unsubscribe.
     */
    view::view_t return_route{};
    /**
     * @brief The COMPLETED reverse-direction bound route (RFC-0024 §7.1 amendment 1) — a
     *        `PATH_REF` TLV whose element 0 is THIS node's own reference to the connection
     *        vertex the subscribe arrived on; empty ⇒ the subscription is canonical-only.
     *
     * On every delivery the producer consumes element 0 locally and puts elements `1..` on the
     * wire as the delivery's bound `dst`. A failed local validation falls back to the canonical
     * @ref return_route, which is always stored alongside.
     */
    view::view_t reverse_route{};
    /**
     * @brief The send of the link the edge delivers over (RFC-0029 §6, #3564), learned once at
     *        admission (`graph_hooks_t::link_send`); null when no transport plane served it, and
     *        the edge then never delivers.
     *
     * The record's one mutable word: the send's owner DISARMS the edge in place before the send
     * goes (`graph_t::disarm_link_sends`), storing null, and a delivery loads it (acquire) before
     * it calls it. Atomic, so a disarm races a delivery with no lock and no memory drawn.
     */
    mutable std::atomic<const link_send_t*> send{nullptr};
};

/**
 * @brief The per-edge record of every edge that is not an in-process callback: what its one
 *        bound call needs (#3564), **refcount-shared and immutable after
 *        admission** (#1442).
 *
 * A published edge is ONE bound call, `{deliver, ctx}` (`%pub_edge_t`). For a callback edge
 * that is the user's own pair and there is no record. For every other edge `ctx` is this
 * record and `deliver` is `graph_t`'s one delivery step, which dereferences its @ref element0,
 * where an ordinary vertex takes the local effects of a write (ADR-0051), a connection vertex sends
 * with the rest of the chain (RFC-0029 §6). A local target and a link are the same edge.
 *
 * One block from the graph's table source, drawn at admission and never on delivery: this
 * record, then the route half (@ref edge_route_t, a routed edge only), then the caller's bytes,
 * then a local target's key bytes.
 *
 * **Build then freeze.** An admission door fills one through @ref subscriber_t::make_record
 * while the record is still private to its stack-local `subscriber_t`; from the first
 * `%vertex_t::try_publish_edges` onward it is READ-ONLY, which is what makes sharing it correct
 * rather than merely cheap.
 */
struct edge_record_t {
    /**
     * @brief A record for @p g drawn from @p src: @p routed says whether it carries the route
     *        half, and the caller and key bytes that follow it are @p caller_len and
     *        @p key_len long. Built only by @ref subscriber_t::make_record.
     */
    edge_record_t(graph_t* g, mem::block_source_t& src, bool routed, std::uint32_t caller_len,
                  std::uint32_t key_len) noexcept
        : graph(g), source(&src), caller_len(caller_len), key_len(key_len), routed_(routed) {
        if (routed) ::new (static_cast<void*>(this + 1)) edge_route_t();
    }
    /** @brief Releases the route half's two views, on a routed record. */
    ~edge_record_t() {
        if (routed_) route().~edge_route_t();
    }
    /** @brief Not copyable: a record is one block, shared by count, never duplicated. */
    edge_record_t(const edge_record_t&) = delete;
    /** @brief Not copy-assignable — see the copy constructor. */
    edge_record_t& operator=(const edge_record_t&) = delete;

    /** @brief The graph whose delivery step reads this record. */
    graph_t* graph;
    /** @brief The source the record (and its tail) came from, and is returned to. */
    mem::block_source_t* source;
    /**
     * @brief The pair a delivery dereferences: a local target's minted slot (unbound ⇒ the
     *        canonical walk by @ref key), or a routed edge's connection vertex (RFC-0029 §6).
     *
     * Written at admission, before the record is published; never after.
     */
    target_binding_t element0{};
    /**
     * @brief Intrusive refcount (#1442): the slot, plus one per PUBLISHED edge array and per
     *        dispatch snapshot that names this record.
     *
     * Not a synchronization primitive for the PAYLOAD: the payload is written once, before the
     * record is ever named by a published array, and the seq_cst exchange that publishes that
     * array is what makes those bytes visible to a pinned reader.
     */
    view::detail::ref_count_t refs{1};
    /** @brief The length of @ref caller. */
    std::uint32_t caller_len = 0;
    /** @brief The length of @ref key. */
    std::uint32_t key_len = 0;
    /**
     * @brief The local vertex's retention depth when this edge was admitted, saturated at
     *        65535 — the depth of the per-peer ring a routed edge's deliveries wait in (ADR-0087
     *        §2, #2144; @ref delivery_lane_t). `1` is a SAMPLE.
     */
    std::uint16_t lane_depth = 1;
    /** @brief The local vertex's §4.4 arm when this edge was admitted (see @ref lane_depth). */
    bool lane_reliable : 1 = false;
    /** @brief The record's `permanent` bit (RFC-0021 Amendment 3): no departure of @ref link
     *         ends the edge, only the removal of the link itself. */
    bool permanent : 1 = false;
    /** @brief The edge was made on a listener whose peers have no names, so its target path
     *         does not tell them apart and @ref caller is part of its identity. */
    bool unnamed_peer : 1 = false;

    /** @brief True iff the edge delivers over a link: it carries a route half. */
    [[nodiscard]] bool routed() const noexcept { return routed_; }
    /** @brief True iff the admission was offered to the session seam (#1841): a routed edge, and
     *         any edge a subject made. An owner's edge into a vertex of this node never is. */
    [[nodiscard]] bool offered() const noexcept { return routed_ || caller_len != 0; }
    /** @brief The bytes a record of this shape takes, tail included. */
    [[nodiscard]] static std::size_t bytes(bool routed, std::size_t caller_len,
                                           std::size_t key_len) noexcept {
        return sizeof(edge_record_t) + (routed ? sizeof(edge_route_t) : 0) + caller_len + key_len;
    }
    /** @brief The bytes this record takes, tail included. */
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes(routed_, caller_len, key_len); }
    /** @brief The route half; call only on a @ref routed record. */
    [[nodiscard]] const edge_route_t& route() const noexcept {
        return *std::launder(reinterpret_cast<const edge_route_t*>(this + 1));
    }
    /** @brief The route half, mutable — the admission door's BUILD phase only; call only on a
     *         @ref routed record. */
    [[nodiscard]] edge_route_t& route() noexcept {
        return *std::launder(reinterpret_cast<edge_route_t*>(this + 1));
    }
    /**
     * @brief The caller context this edge was created under (#81, ADR-0026 fan-in gate): the
     *        subject of the write that made it, empty for the owner's own edge.
     *
     * A delivery into a LOCAL target vertex is gated by the TARGET's `:acl` WRITE right under
     * this context. A REMOTE subscriber's fan-in gate runs on the peer instead.
     */
    [[nodiscard]] std::string_view caller() const noexcept {
        return {reinterpret_cast<const char*>(tail()), caller_len};
    }
    /** @brief A local target's canonical PATH key; empty for a routed edge. */
    [[nodiscard]] std::span<const std::byte> key() const noexcept {
        return {tail() + caller_len, key_len};
    }
    /**
     * @brief The link the edge DELIVERS over, as a pair (`%link_pair_t`: its connection vertex's
     *        slot, and the bus peer under it) — the key that connection's departure evicts it by
     *        (#1941). Not valid for an edge into a vertex of this node.
     */
    [[nodiscard]] link_pair_t link() const noexcept {
        return routed_ ? link_pair_t{.conn = element0.index, .peer = route().peer} : link_pair_t{};
    }
    /** @brief True iff this and @p o, both @ref routed, deliver to one target (RFC-0021
     *         Amendment 3 rule 7): one link address and one route below it. On a listener whose
     *         peers have no names those do not tell the peers apart, so there the callers are
     *         compared as well. */
    [[nodiscard]] bool same_target(const edge_record_t& o) const noexcept {
        return link().same_address(o.link()) && (!unnamed_peer || caller() == o.caller()) &&
               std::ranges::equal(route().return_route.bytes(), o.route().return_route.bytes());
    }

   private:
    friend struct subscriber_t;

    /** @brief True iff this record carries the route half. */
    bool routed_ : 1 = false;

    /** @brief The byte tail after the record and its route half: the caller, then the key. */
    [[nodiscard]] const std::byte* tail() const noexcept {
        return reinterpret_cast<const std::byte*>(this + 1) + (routed_ ? sizeof(edge_route_t) : 0);
    }
};

static_assert(sizeof(edge_record_t) % alignof(edge_route_t) == 0,
              "the route half starts aligned right after the record");

/**
 * @brief Intrusive owning handle for an @ref edge_record_t — ONE pointer, copy = clone.
 *
 * The `%tr::view::segment_ptr_t` shape (#1442): copy is a relaxed increment, destruction is an
 * acq_rel decrement, and the last holder out frees the record.
 *
 * Const by default. `operator->` yields a `const` record because every holder except the
 * admitting door is a reader; the one mutable escape (@ref mutable_get) is named so that a
 * write to a published record cannot be typed by accident.
 */
class edge_record_ptr_t {
   public:
    /** @brief An empty handle — the in-process callback edge's record (none). */
    edge_record_ptr_t() noexcept = default;

    /** @brief Adopt a freshly built record's INITIAL reference without bumping (`refs == 1`).
     *  @param p The record, or null (which yields an empty handle). */
    [[nodiscard]] static edge_record_ptr_t adopt(edge_record_t* p) noexcept {
        edge_record_ptr_t h;
        h.p_ = p;
        return h;
    }

    /** @brief Clone — one more reference to the same immutable record (relaxed increment). */
    edge_record_ptr_t(const edge_record_ptr_t& other) noexcept : p_(other.p_) {
        if (p_ != nullptr) p_->refs.inc_relaxed();
    }
    /** @brief Transfer @p other's reference, leaving it empty. */
    edge_record_ptr_t(edge_record_ptr_t&& other) noexcept : p_(other.p_) { other.p_ = nullptr; }
    /** @brief Copy-and-swap assignment — one operator covers copy- and move-assign. */
    edge_record_ptr_t& operator=(edge_record_ptr_t other) noexcept {
        std::swap(p_, other.p_);
        return *this;
    }
    /**
     * @brief Release this reference; the last one out frees the record.
     *
     * Always inlined for the reason @ref reset is: the fan-out destroys one handle per edge per
     * delivery (+10 % p50 at `inproc/64/1024/1` when GCC outlined it, #1951).
     */
    [[gnu::always_inline]] ~edge_record_ptr_t() { reset(); }

    /**
     * @brief Drop this reference (acq_rel) and empty the handle; frees the record at zero.
     *
     * Always inlined, and small enough for that to be free: the null test and the decrement
     * only, with the record's destructor out of line in `%free_record` (#1816).
     */
    [[gnu::always_inline]] void reset() noexcept {
        if (p_ != nullptr && p_->refs.dec_acq_rel() == 1) free_record(p_);
        p_ = nullptr;
    }

    /** @brief The shared record, read-only; null for a callback edge. */
    [[nodiscard]] const edge_record_t* get() const noexcept { return p_; }
    /** @brief Member access on the shared record (read-only). */
    [[nodiscard]] const edge_record_t* operator->() const noexcept { return p_; }
    /** @brief The shared record (read-only); the handle must name one. */
    [[nodiscard]] const edge_record_t& operator*() const noexcept { return *p_; }
    /** @brief True iff this handle names a record. */
    [[nodiscard]] explicit operator bool() const noexcept { return p_ != nullptr; }
    /** @brief Null test. */
    [[nodiscard]] friend bool operator==(const edge_record_ptr_t& h, std::nullptr_t) noexcept {
        return h.p_ == nullptr;
    }
    /** @brief True iff this handle names a record whose admission was offered to the session
     *         seam (@ref edge_record_t::offered). */
    [[nodiscard]] bool offered() const noexcept { return p_ != nullptr && p_->offered(); }
    /** @brief The record when it is a ROUTED one, else null. */
    [[nodiscard]] const edge_record_t* routed() const noexcept {
        return p_ != nullptr && p_->routed() ? p_ : nullptr;
    }
    /** @brief Holder count — the build-then-freeze assertion and diagnostics ONLY, never a
     *         synchronization primitive. */
    [[nodiscard]] std::uint_least32_t use_count() const noexcept {
        return p_ != nullptr ? p_->refs.load_acquire() : 0;
    }

    /**
     * @brief The shared record, MUTABLE — the admission door's BUILD phase and nothing else.
     *
     * Legal only while the caller is the record's sole holder, which is what
     * @ref subscriber_t::make_record asserts.
     */
    [[nodiscard]] edge_record_t* mutable_get() const noexcept { return p_; }

   private:
    /** @brief The last holder's free, out of line and cold: once per record lifetime. */
    [[gnu::noinline, gnu::cold]] static void free_record(edge_record_t* p) noexcept {
        mem::block_source_t* const src = p->source;
        const std::size_t bytes = p->bytes();
        p->~edge_record_t();
        src->release(p, bytes, alignof(edge_record_t));
    }

    edge_record_t* p_ = nullptr; /**< @brief The shared record, or null. */
};
/**
 * @brief One subscription edge as an admission door builds it (M3b) — a stack record, never
 *        stored whole (#1622).
 *
 * The edge is ONE bound call (#3564): @ref deliver with @ref ctx. An in-process callback door
 * sets them to the user's pair and builds no record. Every other door parses the target into
 * @ref target_key and builds the edge's @ref record (@ref make_record), and the admission binds
 * the call to `graph_t`'s delivery step with the record as its context.
 *
 * `vertex_t::add_edge` and `replace_edge` take one into the vertex's published edge array,
 * so each field is kept exactly once: the bound call and the record go into the slot's
 * @ref pub_edge_t, which the fan-out reads, and @ref source_view into the array's view tail
 * beside it (`%edge_pub_t::views`). @ref policy is read at admission only (the durability
 * latch) and kept nowhere.
 */
struct subscriber_t {
    /**
     * @brief The door's parse of the target PATH key, borrowed from the record it was written
     *        in for the door's call; once the admission has built @ref record, the record's own
     *        copy (empty for a routed edge). Empty ⇒ callback-only, or routed. Never published.
     */
    std::span<const std::byte> target_key{};
    /** @brief The bound call (ADR-0053 §6 rope value): the user's callback, or the graph's
     *         delivery step for an edge with a @ref record. Null ⇒ not bound yet. */
    subscriber_fn_t deliver = nullptr;
    /** @brief @ref deliver's context: the user's (must outlive every delivery), or the
     *         @ref record itself. */
    void* ctx = nullptr;
    /**
     * @brief The original SUBSCRIBER TLV this slot was written from: the field-write door's
     *        own copy of the payload it was lent (#3297), or the block a wire subscribe
     *        already holds it in.
     *
     * Empty for in-process callback sugar that carries no TLV (the local target sugar DOES
     * carry one — ADR-0049 encodes through the field-write door). A `:subscribers[]` read
     * ropes these slot views into the `FWD{REPLY}` with no byte copy (RFC-0004 §D /
     * ADR-0035 slice 2 zero-copy reply rule).
     */
    view::view_t source_view{};
    /** @brief The edge's record (@ref edge_record_t) — null for the in-process callback edge.
     *         SHARED with every published entry that names this slot (#1442), never copied
     *         into one. */
    edge_record_ptr_t record;
    /** @brief This subscription's DELIVERY policy (RFC-0022 §3.A) — the packed 16 bits its
     *         `SUBSCRIBER.SETTINGS{ NAME "delivery_policy" }` carried, or all-zero when it
     *         carried none. Read under the same lock hold that appends the slot. */
    delivery_policy_t policy{};
    /**
     * @brief The entry's generation, the second half of its `(slot, generation)` identity
     *        (RFC-0030 §9.7, #3429): minted from the graph's counter when the edge is admitted,
     *        for every edge, an owner's local one included, never 0, and never written after.
     *
     * The admission copies it into the published entry (@ref pub_edge_t::generation), which is
     * where every check reads it. The graph's counter is 32 bits and skips 0, so after 2^32
     * admissions a value comes round again: that is the bound a 4 B identity buys.
     */
    std::uint32_t generation = 0;

    /** @brief A blank edge (a door's scratch record). */
    subscriber_t() = default;
    /** @brief NOT copyable: a copied slot would share a record that @ref make_record is then
     *         entitled to write. */
    subscriber_t(const subscriber_t&) = delete;
    /** @brief NOT copy-assignable — see the copy constructor. */
    subscriber_t& operator=(const subscriber_t&) = delete;
    /** @brief Movable: a door hands its record to the edge verb by value. */
    subscriber_t(subscriber_t&&) = default;
    /** @brief Move-assignable, for symmetry with the move constructor. */
    subscriber_t& operator=(subscriber_t&&) = default;
    /** @brief Releases this record's references. */
    ~subscriber_t() = default;

    /**
     * @brief Build the edge's record for @p g (null only in a test that never delivers) with
     *        @p caller as its context and @p key as its
     *        local target (admission-time only — never on a dispatch path), and hand it back
     *        MUTABLE because the caller is its sole holder.
     *
     * The build phase of build-then-freeze (#1442): every in-tree door fills a stack-local
     * @ref subscriber_t and only then hands it to `vertex_t::add_edge` / `replace_edge`, so
     * nothing has cloned the handle yet. ONE block from @p src, the graph's table source
     * (#1885): the record, its route half when @p routed, the caller's bytes and the key's.
     * A record already held is replaced.
     * @retval nullptr @p src refused the record; the slot holds none (BACKPRESSURE).
     */
    [[nodiscard]] edge_record_t* make_record(mem::block_source_t& src, graph_t* g,
                                             std::string_view caller, bool routed,
                                             std::span<const std::byte> key) noexcept {
        assert(record.use_count() <= 1 && "an edge record is immutable once published (#1442)");
        record = {};
        void* const raw = src.try_alloc(edge_record_t::bytes(routed, caller.size(), key.size()),
                                        alignof(edge_record_t));
        if (raw == nullptr) return nullptr;
        edge_record_t* const r =
            ::new (raw) edge_record_t(g, src, routed, static_cast<std::uint32_t>(caller.size()),
                                      static_cast<std::uint32_t>(key.size()));
        auto* const tail = const_cast<std::byte*>(r->tail());  // the sole holder's build
        std::copy_n(reinterpret_cast<const std::byte*>(caller.data()), caller.size(), tail);
        std::copy_n(key.data(), key.size(), tail + caller.size());
        record = edge_record_ptr_t::adopt(r);
        return r;
    }
};

/**
 * @brief The edge records' WIDTHS, pinned (#1266, #1622).
 *
 * Every one of these is per-edge storage on a node whose subscriber arena is measured in
 * kilobytes, so they are stated where a change to any of them has to walk past them.
 * @ref subscriber_t is a door's stack record, so its pin prices the admission frame, not a
 * table. #3564 made the edge one bound call with one record, and the door's key a borrowed span:
 * `subscriber_t` stays 72 B on LP64, and the record is 40 B on LP64 (32 on ILP32) plus a routed
 * edge's 64 B route half (36 on ILP32), plus the caller's and a local target's key bytes. The cold
 * half it replaces was 88 B (52 on ILP32) plus the caller, and a local target's key block another
 * 16 B (12) plus the key.
 */
static_assert(sizeof(void*) != 8 || sizeof(subscriber_t) == 72,
              "the door's edge record is 72 B — move new members to the edge record");
static_assert(sizeof(void*) != 8 || sizeof(edge_record_t) == 40,
              "the edge record is 40 B on LP64 plus its tail — price any growth against the "
              "per-edge RAM");
static_assert(sizeof(void*) != 4 || sizeof(edge_record_t) == 32,
              "the edge record is 32 B on ILP32 plus its tail — price any growth against the "
              "per-edge RAM");
static_assert(sizeof(void*) != 8 || sizeof(edge_route_t) == 64,
              "a routed edge's route half is 64 B on LP64");
static_assert(sizeof(void*) != 4 || sizeof(edge_route_t) == 36,
              "a routed edge's route half is 36 B on ILP32");
static_assert(alignof(edge_record_t) >= 4, "delivery_lane_t::key must be 4-aligned");
static_assert(sizeof(edge_record_ptr_t) == sizeof(void*),
              "the record handle is ONE pointer — a wider one is paid for out of pub_edge_t, on "
              "the delivery path");

/**
 * @brief The dispatch snapshot of one ACTIVE subscription edge — **the bound call and one
 *        refcount**, no byte copy of anything (#1448, #3564).
 *
 * What @ref vertex_t::snapshot_edges copies out under an edge pin so the graph can dispatch
 * with the pin released (callbacks and deliveries re-enter the graph): the `{deliver, ctx}`
 * pair and a refcount SHARE of the edge's record, which keeps the record (and so `ctx`) alive
 * across a concurrent unsubscribe. A callback edge has no record, so its copy takes no count.
 *
 * The fan-out makes ONE indirect call per edge, `deliver(ctx, value)`: there is no leg test.
 */
struct edge_view_t {
    subscriber_fn_t deliver = nullptr; /**< @brief The bound call (null ⇒ no edge). */
    void* ctx = nullptr;               /**< @brief Its context: the user's, or the record. */
    /** @brief The edge's record (refcount share) — null for the in-process callback edge. */
    edge_record_ptr_t record;

    /** @brief The link this edge delivers over; not valid for an edge that stays on this
     *         node. */
    [[nodiscard]] link_pair_t link() const noexcept {
        return record ? record->link() : link_pair_t{};
    }
    /** @brief The edge's stored ACL fan-in context (#81), borrowed from the held record;
     *         empty for the owner's own edge. */
    [[nodiscard]] std::string_view caller() const noexcept {
        return record ? record->caller() : std::string_view{};
    }
    /** @brief True iff this is an in-process callback edge: a bound call with no record. */
    [[nodiscard]] bool callback() const noexcept { return deliver != nullptr && !record; }
    /** @brief Does this view name no edge? What a cleared slot or one past the end reads as. */
    [[nodiscard]] bool empty() const noexcept { return deliver == nullptr; }
};

/**
 * @brief The dispatch snapshot's WIDTH, pinned — the delivery path's bandwidth (#1448).
 *
 * `snapshot_edges` writes one of these per active edge on every fan-out, `kInlineFanout` of
 * them live on the publishing thread's stack, and a wide fan-out streams `F` through the
 * overflow vector. 160 B before #1448, 48 B after, 40 B once the target key became one pointer
 * (#3429), 24 B once the edge became one bound call (#3564).
 */
static_assert(sizeof(void*) != 8 || sizeof(edge_view_t) == 24,
              "the dispatch snapshot is 24 B — it is written once per edge per DELIVERY; "
              "put new per-edge state in the edge record, not here");

/**
 * @brief A transient-local durability latch (RFC-0004 §D / Q4): the LKV plus the freshly
 *        admitted edge's dispatch view, both snapshotted atomically with the append.
 *
 * @ref value stays null when no latch fired (the subscriber requested no durability —
 * RFC-0022 §3.A — or the producer holds no LKV yet).
 */
struct edge_latch_t {
    value_ref_t value; /**< @brief The latched LKV; empty ⇒ no latch. */
    edge_view_t edge;  /**< @brief The admitted edge's dispatch view. */
};

/**
 * @brief The fixed-capacity stack buffer of @ref edge_view_t dispatch views — the
 *        no-heap small-fan-out half of @ref vertex_t::snapshot_edges.
 *
 * The element storage is RAW (uninitialized) bytes: declaring one on the publish hot
 * path costs nothing, and only the views actually snapshotted are placement-constructed
 * (and destroyed). A default-constructed `std::array<edge_view_t, 8>` here instead
 * zeroed ~900 bytes of stack per publish — GCC lowers that to eight `rep stos` blocks
 * whose microcode startup latency dominated single-subscriber fan-out (the post-v0.3.0
 * fan1 delivery regression). Non-copyable; reused via @ref clear.
 */
class edge_snapshot_t {
   public:
    /** @brief The snapshot width: the build's `%tr::graph::kInlineFanout` (mirrored as
     *         `vertex_t::kInlineFanout`). */
    static constexpr std::size_t kCapacity = kInlineFanout;

    /** @brief An empty snapshot; the element storage stays uninitialized (the point). */
    edge_snapshot_t() noexcept = default;
    /** @brief Non-copyable — a transient dispatch buffer, never a value. */
    edge_snapshot_t(const edge_snapshot_t&) = delete;
    /** @brief Non-assignable — a transient dispatch buffer, never a value. */
    edge_snapshot_t& operator=(const edge_snapshot_t&) = delete;
    /** @brief Destroy the constructed views (only those actually snapshotted). */
    ~edge_snapshot_t() { clear(); }

    /** @brief Placement-construct @p v as the next view; the caller (the snapshot loop)
     *         keeps the count ≤ @ref kCapacity. */
    void push_back(edge_view_t v) {
        ::new (static_cast<void*>(raw_ + n_ * sizeof(edge_view_t))) edge_view_t(std::move(v));
        ++n_;
    }
    /** @brief Destroy every constructed view; the buffer is reusable afterwards.
     *
     *  Out of line, so the fan-out's frame keeps one call for the whole teardown and the
     *  inliner's choice for this loop cannot move `graph_t::fan_out`'s code (#1622). */
    [[gnu::noinline]] void clear() noexcept {
        for (std::size_t i = 0; i < n_; ++i) (*this)[i].~edge_view_t();
        n_ = 0;
    }
    /** @brief The number of views constructed. */
    [[nodiscard]] std::size_t size() const noexcept { return n_; }
    /** @brief The @p i-th snapshotted view (@p i < @ref size). */
    [[nodiscard]] edge_view_t& operator[](std::size_t i) noexcept {
        return *std::launder(reinterpret_cast<edge_view_t*>(raw_ + i * sizeof(edge_view_t)));
    }
    /** @brief The snapshotted views, contiguous from the front (@ref size of them). */
    [[nodiscard]] const edge_view_t* data() const noexcept {
        return std::launder(reinterpret_cast<const edge_view_t*>(raw_));
    }
    /** @brief The @p i-th snapshotted view (@p i < @ref size), const. */
    [[nodiscard]] const edge_view_t& operator[](std::size_t i) const noexcept {
        return *std::launder(reinterpret_cast<const edge_view_t*>(raw_ + i * sizeof(edge_view_t)));
    }

   private:
    /** @brief Uninitialized element storage (constructed views live at the front). */
    alignas(edge_view_t) std::byte raw_[kCapacity * sizeof(edge_view_t)];
    std::size_t n_ = 0; /**< @brief Constructed-view count. */
};

/**
 * @brief One entry of a PUBLISHED edge array: the hot dispatch fields, a liveness bit and the
 *        slot index the entry mirrors.
 *
 * **The ONE copy of the slot's dispatch fields (#1622), and since #2737 the ONE record of the
 * slot at all.** There is no slot table: a republish copies the surviving entries out of the
 * array it displaces, plus the one edge an add or a replace brings, so no second copy of these
 * fields exists anywhere to fall out of step with this one. A slot is occupied exactly when the
 * current array holds an entry naming it whose @ref cleared is false.
 *
 * Written once, before the array is published, and never touched again — that is what lets a
 * reader copy it out with no lock. The `active` bit is the ONE mutable word. For a removed
 * edge it is MONOTONE: an unsubscribe or an eviction (@ref vertex_t::clear_edge,
 * @ref vertex_t::evict_link_edges) flips it to false under the stripe lock and nothing sets it
 * again. A suspend and a resume (@ref vertex_t::set_edge_suspended, #1533) flip it both ways,
 * also under that lock, and that is sound because the entry still names a LIVE edge: its
 * fields are immutable, nothing is released while it is suspended, and an occupied slot's entry
 * is always its current occupant's, because an add or a replace either publishes or changes
 * nothing. A reader loads the bit and skips the entry when it is clear.
 *
 * That single mutable bit is not a hedge on immutability, it removes a failure mode. Without
 * it every unsubscribe would have to BUILD a smaller array, and an unsubscribe that cannot
 * allocate would be left publishing an edge the caller has already torn its callback `ctx`
 * down behind. With it, dropping an edge is allocation-free and therefore infallible; the
 * compaction that actually reclaims the dropped entry's refcount clones rides the next
 * successful publish, where a failure costs nothing but a delayed release.
 *
 * **The array carries only ACTIVE slots (#1533).** A cleared slot contributes no entry once the
 * next republish compacts it out, so the copy loop walks a dead one only in the window an
 * unsubscribe's refused compaction leaves open. A suspended slot KEEPS its entry, with the bit
 * clear: that
 * is what makes a toggle a flip — no republish, no allocation, no failure — at the price of one
 * skipped entry per write for each suspended edge (the load-and-skip the loop already does).
 * That is why the entry names its slot: the flip finds its entry by @ref slot (entries are in
 * slot order). The two flags, the 16-bit index and the entry generation (#3429) fill the last
 * 8 bytes with no padding (#3509). The edge is one bound call and its record (#3564), so an
 * entry is 32 B on LP64 and 20 B on ILP32.
 */
struct pub_edge_t {
    /**
     * @brief The slot-index width: 16 bits on every target (#3509).
     *
     * So a vertex holds at most @ref kMaxSlot + 1 = 65,536 subscriber slots, the same on every
     * width, and `add_edge` refuses the slot past it. No `:subscribers[N]` address names a
     * higher one (docs/reference/03-addressing.md), and a wider index would grow every entry the
     * copy loop walks by 8 B on LP64 and 4 B on ILP32.
     */
    using slot_index_t = std::uint16_t;
    /** @brief The highest slot index an entry can name. */
    static constexpr std::size_t kMaxSlot = std::numeric_limits<slot_index_t>::max();

    subscriber_fn_t deliver = nullptr; /**< @brief The bound call (@ref subscriber_t::deliver). */
    void* ctx = nullptr;               /**< @brief Its context: the user's, or @ref record. */
    /**
     * @brief The edge's record (null for a callback edge) — a refcount SHARE of the admitting
     *        slot's @ref edge_record_t, never a copy of it (#1442).
     *
     * The entry's WIDTH is the fan-out copy loop's bandwidth, which is why the record is out of
     * line at all: inlining the cold members made an entry 136 B and cost **+23 % on the
     * fan-out-1024 publish** — measured, not predicted.
     */
    edge_record_ptr_t record;
    std::atomic<bool> active{true}; /**< @brief Monotone true -> false liveness bit. */
    /**
     * @brief The slot was cleared (an unsubscribe or an eviction) and this is its DEAD entry,
     *        waiting for the next republish to drop it (#2737: the slot table's occupied flag).
     *
     * Written and read only under the stripe lock, never by the pinned copy loop, which reads
     * @ref active alone: a cleared entry's @ref active is already false. Rides the padding
     * after @ref active, so the entry keeps its width.
     */
    bool cleared = false;
    /** @brief The slot index this entry mirrors (#1533). Written before publish, never after;
     *         read only by the liveness flip, under the stripe lock. */
    slot_index_t slot = 0;
    /** @brief The entry's generation (@ref subscriber_t::generation, #3429): the one identity
     *         every guarded slot verb (an unsubscribe, a `:subscribers[N]` clear or replace, a
     *         suspend) compares under the stripe lock. Written before publish, never after. */
    std::uint32_t generation = 0;
};

static_assert(sizeof(void*) != 8 || sizeof(pub_edge_t) == 32,
              "a published entry is 32 B on LP64: the bound call and the record, then the flags, "
              "the 16-bit slot index and the entry generation in one more word (#3564)");
static_assert(sizeof(void*) != 4 || sizeof(pub_edge_t) == 20,
              "a published entry is 20 B on ILP32: the bound call and the record, then the flags, "
              "the 16-bit slot index and the entry generation in two more words (#3564)");

/**
 * @brief A vertex's published, immutable-after-publish edge array (#635) — what
 *        @ref vertex_t::snapshot_edges copies out under an edge pin instead of the stripe
 *        mutex.
 *
 * One allocation: this header immediately followed by `capacity` inline @ref pub_edge_t, in
 * slot order, at most one per slot index: one per occupied slot (its bit clear while suspended),
 * plus a dead entry for any slot cleared since the last successful republish; then `capacity`
 * views, @ref views, the entries' retained SUBSCRIBER records (#2737). The views sit AFTER the
 * entries rather than in them so the copy loop's stride stays the entry's width. The
 * array is never resized, never reordered and never freed while any participant announces it
 * (`%edge_pin.hpp`); a control-plane mutation publishes a NEW array and pushes this one onto
 * the owning block's retire list. `retire_next` is touched only once the array is off the
 * slot, so it never races the readers.
 */
struct alignas(pub_edge_t) edge_pub_t {
    edge_pub_t* retire_next = nullptr; /**< @brief Retire-list link (off-slot only). */
    std::uint32_t count = 0;           /**< @brief Constructed entries following this header. */
    std::uint32_t capacity = 0; /**< @brief Entries the block was sized for — what the sized
                                     release returns (#1778); rides the header's padding. */

    /** @brief The inline entry storage. */
    [[nodiscard]] pub_edge_t* entries() noexcept {
        return std::launder(reinterpret_cast<pub_edge_t*>(this + 1));
    }
    /** @brief The inline entry storage, const. */
    [[nodiscard]] const pub_edge_t* entries() const noexcept {
        return std::launder(reinterpret_cast<const pub_edge_t*>(this + 1));
    }
    /**
     * @brief The retained SUBSCRIBER view of entry `i`, at `views()[i]` (#2737): the record a
     *        `:subscribers[N]` read hands back, empty for in-process sugar that carries none.
     *
     * Constructed with its entry and destroyed with it. Read and written only under the stripe
     * lock, never by the pinned copy loop: a clear releases it in place, so an unsubscribed
     * edge keeps no frame segment alive while its dead entry waits for the next republish.
     */
    [[nodiscard]] view::view_t* views() noexcept {
        return std::launder(reinterpret_cast<view::view_t*>(entries() + capacity));
    }
    /** @brief The retained views, const. */
    [[nodiscard]] const view::view_t* views() const noexcept {
        return std::launder(reinterpret_cast<const view::view_t*>(entries() + capacity));
    }
};

static_assert(alignof(view::view_t) <= alignof(pub_edge_t) &&
                  sizeof(pub_edge_t) % alignof(view::view_t) == 0,
              "the view tail starts aligned right after the entries");

/** @brief The bytes an edge array of @p n entries takes: header, entries, views (#2737). */
[[nodiscard]] constexpr std::size_t edge_pub_bytes(std::size_t n) noexcept {
    return sizeof(edge_pub_t) + n * (sizeof(pub_edge_t) + sizeof(view::view_t));
}

/**
 * @brief Allocate an UNFILLED edge array of @p n entries, NOTHROW.
 *
 * The caller placement-constructs the entries and bumps `count` as it goes, so a partially
 * filled array is always destroyable by `destroy_edge_pub`.
 * @return Null on OOM (#477 — the control-plane verb soft-fails; nothing is published).
 */
[[nodiscard]] inline edge_pub_t* alloc_edge_pub(mem::block_source_t& src, std::size_t n) noexcept {
    void* raw = src.try_alloc(edge_pub_bytes(n), alignof(edge_pub_t));
    if (raw == nullptr) return nullptr;
    edge_pub_t* const p = ::new (raw) edge_pub_t{};
    p->capacity = static_cast<std::uint32_t>(n);
    return p;
}

/** @brief Destroy an edge array's constructed entries and return it to @p src, which served
 *         it. Null-safe. */
inline void destroy_edge_pub(mem::block_source_t& src, edge_pub_t* p) noexcept {
    if (p == nullptr) return;
    pub_edge_t* e = p->entries();
    view::view_t* v = p->views();
    for (std::uint32_t i = p->count; i-- > 0;) {
        v[i].~view_t();
        e[i].~pub_edge_t();
    }
    const std::size_t bytes = edge_pub_bytes(p->capacity);
    p->~edge_pub_t();
    src.release(p, bytes, alignof(edge_pub_t));
}

/**
 * @brief A vertex's edge state, allocated on FIRST subscribe and freed with the vertex.
 *
 * Pay-for-what-you-use, the #361 §1 discipline: an edgeless vertex — the overwhelming
 * majority on an MCU node — owns a single null pointer, where it used to own an empty
 * `std::vector` (24 B on a host, 12 on rv32) and, until #2673, its own subscriber count. The block
 * itself is never displaced or reclaimed, only its published arrays are, which is why
 * `snapshot_edges` may load it with a plain acquire and no pin at all.
 *
 * Each slot field is stored ONCE (#1622). @ref pub holds every occupied slot's dispatch fields
 * and retained view, and is what publishers read without any lock. Since #2737 there is no
 * separate slot table: the `:subscribers[N]` table is @ref slot_count slots long (index-stable
 * per RFC-0009 §D.2, mutated only under the vertex stripe mutex), and a slot below it is
 * occupied exactly when @ref pub holds a live entry naming it. The table's first growth alone
 * used to draw 8 slots, 256 B on LP64, for a vertex's first subscriber.
 */
struct edge_block_t {
    /** @brief The source that served this block and serves every published array (#1778).
     *         Never written after construction: `scan_retired_edges` reads it outside the
     *         stripe lock (#1919). */
    mem::block_source_t* const src;
    std::atomic<edge_pub_t*> pub{nullptr}; /**< @brief The published array (null ⇒ no edges). */
    std::atomic<edge_pub_t*> retired{nullptr}; /**< @brief Displaced arrays awaiting a scan. */
    /**
     * @brief The vertex's own DELIVERING-slot count (active and not suspended, #1533), read
     *        through `vertex_t::own_subs` and `vertex_t::own_subs_ordered`.
     *
     * It lives here and not in `vertex_t` (#2673): a vertex that was never subscribed to has
     * no block and so no count, and the fan-out's zero-subscriber gate reads the null block
     * pointer first. The block is reserved before the count is first raised
     * (`vertex_t::reserve_edges`), so a raise always finds it.
     */
    std::atomic<std::uint32_t> own_subs{0};
    /**
     * @brief How many `:subscribers[N]` slots the table has: one past the highest slot ever
     *        occupied since the vertex last retired (stripe-locked).
     *
     * The table never shrinks (RFC-0009 §D.2), so a slot cleared below this stays an empty
     * slot an indexed write may FILL, and an index at or past it names no slot at all. It
     * rides the padding after @ref own_subs.
     */
    std::uint32_t slot_count = 0;

    /** @brief The source every block of this edge state comes from. */
    [[nodiscard]] mem::block_source_t& source() const noexcept { return *src; }

    /** @brief The current array's entries, in slot order; empty when nothing is published.
     *         Call with the stripe lock held. */
    [[nodiscard]] std::span<pub_edge_t> published() const noexcept {
        edge_pub_t* const p = pub.load(std::memory_order_relaxed);
        return p == nullptr ? std::span<pub_edge_t>{}
                            : std::span<pub_edge_t>(p->entries(), p->count);
    }
    /** @brief The published array's retained views, parallel to @ref published (#2737); null
     *         with no array. Read under the stripe lock, like @ref published. */
    [[nodiscard]] view::view_t* published_views() const noexcept {
        edge_pub_t* const p = pub.load(std::memory_order_relaxed);
        return p == nullptr ? nullptr : p->views();
    }

    /** @brief An empty block drawing from @p src. */
    explicit edge_block_t(mem::block_source_t& from) noexcept : src(&from) {}
    edge_block_t(const edge_block_t&) = delete;
    edge_block_t& operator=(const edge_block_t&) = delete;

    /**
     * @brief The teardown flush: free the published array AND everything still parked.
     *
     * The contract this states, in the same shape ADR-0069 §6 states for the LKV domain: the
     * graph — and therefore every vertex — must OUTLIVE the threads that published through
     * it. A thread still inside `snapshot_edges` when its vertex is destroyed is a
     * use-after-free with or without this mechanism, and the ASan/LSan legs exercise the flush
     * on the joined-threads side of that line.
     */
    ~edge_block_t() {
        destroy_edge_pub(*src, pub.exchange(nullptr, std::memory_order_acq_rel));
        for (edge_pub_t* p = retired.exchange(nullptr, std::memory_order_acq_rel); p != nullptr;) {
            edge_pub_t* next = p->retire_next;
            destroy_edge_pub(*src, p);
            p = next;
        }
    }
};
static_assert(sizeof(void*) != 8 || sizeof(edge_block_t) == 32,
              "the edge block is 32 B on LP64 (#2737: it no longer carries a slot table)");
static_assert(sizeof(void*) != 4 || sizeof(edge_block_t) == 20,
              "the edge block is 20 B on ILP32 (#2737: it no longer carries a slot table)");

/** @brief Push @p p onto @p head — a wait-free-on-x86 Treiber push; the mutator's thread
 *         runs it OUTSIDE every lock, so no free ever happens under the stripe mutex. */
inline void retire_push(std::atomic<edge_pub_t*>& head, edge_pub_t* p) noexcept {
    edge_pub_t* old = head.load(std::memory_order_relaxed);
    do {
        p->retire_next = old;
    } while (
        !head.compare_exchange_weak(old, p, std::memory_order_acq_rel, std::memory_order_relaxed));
}

/**
 * @brief Free every parked array no participant announces; park the rest again.
 *
 * NEVER waits. An array still pinned stays parked until the next mutation's scan or the
 * block's teardown flush, so parked memory is bounded by (arrays displaced while some reader
 * is mid-copy) — a control-plane rate times a sub-microsecond window. Run by the MUTATOR, on
 * its own thread, after the stripe lock is released: the destructors that run here belong to
 * library types only (an entry owns a @ref edge_record_ptr_t share — a callback edge's
 * `subscriber_t::ctx` is caller-owned and never destroyed by us), so no embedder code
 * can execute inside this machinery.
 *
 * TWO mutators can be in here at once — each `exchange`s the whole retire list, so they hold
 * disjoint arrays, but those arrays may share a record with each other and with the live
 * slot. That is precisely what @ref edge_record_t::refs is atomic for; the free happens
 * once, on whichever thread drops the last reference.
 */
inline void scan_retired_edges(edge_block_t& b) noexcept {
    edge_pub_t* p = b.retired.exchange(nullptr, std::memory_order_acq_rel);
    edge_pub_t* keep = nullptr;
    while (p != nullptr) {
        edge_pub_t* next = p->retire_next;
        if (detail_ep::is_pinned(p)) {
            p->retire_next = keep;
            keep = p;
        } else {
            destroy_edge_pub(b.source(), p);
        }
        p = next;
    }
    while (keep != nullptr) {
        edge_pub_t* next = keep->retire_next;
        retire_push(b.retired, keep);
        keep = next;
    }
}

/**
 * @brief A retired vertex's edges, detached whole: the published array that holds the edges'
 *        dispatch fields (#1816, #1622, #2737).
 *
 * `vertex_t::revert_to_placeholder` MOVES it out under the stripe lock, which cannot fail and
 * releases nothing there; `graph_t::retire` then reads the routed edges' links with every graph
 * lock released, to give their holds back. The array is off the vertex but not yet on its retire
 * list, so nothing frees it while it is read here; a reader may still be copying it under a pin,
 * which is why the destructor retires it through the block's list instead of freeing it.
 */
class detached_edges_t {
   public:
    /** @brief Two pointers, none into the object, so the retire batch grows by `memcpy` and
     *         its growth reaches no destructor (`%mem::bitwise_relocatable`). */
    using bitwise_relocatable_t = void;
    /** @brief Nothing detached. */
    detached_edges_t() noexcept = default;
    detached_edges_t(const detached_edges_t&) = delete;
    detached_edges_t& operator=(const detached_edges_t&) = delete;
    /** @brief Take @p other's edges, leaving it with none. */
    detached_edges_t(detached_edges_t&& other) noexcept
        : block_(std::exchange(other.block_, nullptr)), pub_(std::exchange(other.pub_, nullptr)) {}
    detached_edges_t& operator=(detached_edges_t&&) = delete;
    /** @brief Hand the array back to its block's retire list and scan it. */
    ~detached_edges_t() {
        if (pub_ == nullptr) return;
        retire_push(block_->retired, pub_);
        scan_retired_edges(*block_);
    }

    /** @brief Detach @p b's array into this (empty) record and empty its slot table. Call with
     *         the stripe lock held. */
    void take(edge_block_t& b) noexcept {
        block_ = &b;
        // seq_cst, as every exchange of the slot is (see `pin_t::acquire`).
        pub_ = b.pub.exchange(nullptr, std::memory_order_seq_cst);
        // The table goes with its edges; b's source is untouched: `scan_retired_edges` reads it
        // outside the stripe lock, so nothing here may write it (#1919).
        b.slot_count = 0;
    }
    /** @brief Call @p fn once per edge that was occupying a slot (suspended ones included),
     *         skipping a cleared slot's dead entry. */
    template <typename F>
    void for_each_edge(F fn) const {
        if (pub_ == nullptr) return;
        for (const pub_edge_t& e : std::span<const pub_edge_t>(pub_->entries(), pub_->count))
            if (!e.cleared) fn(e);
    }

   private:
    edge_block_t* block_ = nullptr; /**< @brief The block the array came from. */
    edge_pub_t* pub_ = nullptr;     /**< @brief The detached array, or null. */
};

}  // namespace tr::graph
