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
 * @brief The COLD wire/gate half of a subscription edge (#380 §3), lazily allocated and
 *        **refcount-shared, immutable after admission** (#1442): the in-process edge — the
 *        common MCU wiring shape (callback or local target, empty caller) — keeps
 *        `subscriber_t::remote` null and pays one pointer instead of ~90 B of route/link/
 *        caller state per edge.
 *
 * **Build then freeze.** An admission door fills one of these through
 * @ref subscriber_t::make_remote while the record is still private to its stack-local
 * `subscriber_t`; the slot verb then moves it in, and from the first
 * `%vertex_t::try_publish_edges` onward the record is READ-ONLY. Nothing in the tree
 * writes it after admission — `index_link_vertex`'s key choice, `evict_link_edges`' link
 * compare, `evict_route_edges`' route compare, `edge_view_of` and the dispatch snapshot
 * (`%vertex_t::copy_published`, #1448) are all reads — which is what makes sharing it
 * correct rather than merely cheap.
 *
 * That immutability is the whole fix for #1442. Before it, a republish DEEP-COPIED this
 * record into a fresh `pub_remote_t` per pre-existing entry, per admission — one nothrow
 * `operator new` plus up to two `std::string` heap copies each — and `%scan_retired_edges`
 * freed them all again on the next pass. Measured at ~940 instructions per pre-existing edge
 * against a ~158 inherent floor at 65 links (`cpp/bench/README.md`, *Where the whole-subscribe
 * growth goes*), i.e. ~83 % of the constant spent reproducing bytes byte-identical to the
 * ones being retired. A republish now copies a pointer and increments @ref refs.
 */
struct subscriber_remote_t {
    /** @brief A record drawn from @p src whose @ref caller is the @p caller_len bytes that
     *         follow it in the same block (#2737). Built only by @ref subscriber_t::make_remote. */
    subscriber_remote_t(mem::block_source_t& src, std::uint32_t caller_len) noexcept
        : source(&src), caller_len(caller_len) {}

    /**
     * @brief The caller context this edge was created under (#81, ADR-0026 fan-in gate).
     *
     * The subject of the write that made it, empty for the owner's own edge. A
     * fan-out re-dispatch into a LOCAL target vertex is gated by the TARGET's `:acl` WRITE
     * right under this context — the subscription's creator is the "writer" the target
     * authorizes. It is not who may clear the edge: any party with READ on the producer and
     * WRITE on a local target may (RFC-0036 Amendment 1), or READ on the connection vertex a
     * remote target delivers through (RFC-0014 Amendment 6). A REMOTE subscriber's fan-in gate
     * runs on the peer instead (its `FWD{WRITE}` terminus checks WRITE on its own target).
     *
     * The bytes sit in the record's own block, right after it (#2737): until then they were a
     * `mem::string_t` with a block of its own, the remote subscription's fifth.
     */
    [[nodiscard]] std::string_view caller() const noexcept {
        return {reinterpret_cast<const char*>(this + 1), caller_len};
    }

    /**
     * @brief The link the edge DELIVERS over, as a pair (`%link_pair_t`: its connection
     *        vertex's slot, and the bus peer under it) — the connection in its target's path,
     *        and the key that connection's departure evicts it by (#1941, #1622 L6).
     *
     * Exactly the routed edges store it, whichever door made them. An edge into a vertex of
     * this node has no connection in its path, so it stores none and no departure ends it,
     * whoever wrote it (RFC-0021 Amendment 3 rule 5). A @ref permanent edge stores the link
     * itself and no epoch, so each connection of that link carries its deliveries in turn.
     *
     * It used to be this node's NAME for the link, a `mem::string_t` the delivery sink then
     * resolved by scanning the registry's names and, for a bus peer, every bus's peers. It is
     * now what that scan was looking for: twelve bytes, no block of their own, and a pair
     * deref at the sink. The NAME is asked of the link object when it is needed, which is
     * never on the delivery path: by the session seam's per-edge `RELEASE`
     * (`graph_hooks_t::link_name`), and by the departure index, which the admitting door keys
     * by the name it was handed.
     *
     * FIRST, where the retired `pub_remote_t` put its link, so the DELIVERY path
     * (`graph_t::dispatch_edge_remote`) reads its first word where it always did.
     */
    link_pair_t link{};
    /**
     * @brief The consumer's accumulated return route (a complete PATH TLV's bytes — the FWD
     *        `src` the subscribe arrived with).
     *
     * A write hands (@ref link, this route, value) to the graph's injected remote-delivery
     * sink, which emits the `FWD{WRITE}` back over the link (RFC-0004 §D, #136).
     *
     * THIS field is the remote-leg discriminator (#2135): `graph_t::dispatch_edge` takes its
     * remote leg on a non-empty route, and only then reads @ref link to deliver over.
     * A route and a link are stored together or not at all. Held as a view
     * over a REFCOUNTED segment (ADR-0041 §2): copied once at subscribe, then every delivery
     * snapshot is a refcount clone — O(1) copies over the subscription's life, and an in-flight
     * delivery keeps the route alive across a concurrent unsubscribe. An opaque view, so L4 never
     * depends on tr::net.
     */
    view::view_t return_route{};
    /**
     * @brief The COMPLETED reverse-direction bound route (RFC-0024 §7.1 amendment 1) — a
     *        `PATH_REF` TLV whose element 0 is THIS node's own reference to the connection
     *        vertex the subscribe arrived on; empty ⇒ the subscription is canonical-only.
     *
     * Stored at admission by `graph_t::subscribe_wire` when the mint-flagged subscribe
     * carried a reverse list the responder could complete. On every delivery the producer
     * consumes element 0 locally — validates it against its OWN vertex map (§6.2's re-check)
     * and egresses through the vertex it dereferences to — and puts elements `1..` on the
     * wire as the delivery's bound `dst`. A failed local validation (the link re-dialled;
     * the generation moved) falls back to the canonical @ref return_route, which is always
     * stored alongside — the reverse binding is an optimisation plus a liveness check, never
     * the only route. Same ownership shape as @ref return_route — one refcounted copy at
     * subscribe, refcount clones per delivery snapshot.
     */
    view::view_t reverse_route{};
    /** @brief The source the record (and its @ref caller bytes) came from, and is returned to. */
    mem::block_source_t* source;
    /**
     * @brief Intrusive refcount (#1442): how many holders name this record — the slot, plus
     *        one per PUBLISHED edge array whose entry points at it.
     *
     * **Rides the padding after @ref source and therefore costs zero bytes.** That is why
     * the shape is an
     * intrusive count and not a `std::shared_ptr`: a 16-byte handle would have widened
     * @ref subscriber_t (pinned at 80 B then) AND @ref pub_edge_t, whose width was measured at
     * **+23 %** on the fan-out-1024 publish the last time it grew — the fix would have been
     * paid for out of the delivery path.
     *
     * Not a synchronization primitive for the PAYLOAD. The payload is written once, before
     * the record is ever named by a published array, and the seq_cst exchange that publishes
     * that array is what makes those bytes visible to a pinned reader — exactly the ordering
     * the deep copy relied on. The COUNT is atomic because it is genuinely contended: two
     * mutators can be inside `%scan_retired_edges` at the same time (each pops a disjoint
     * retire list after releasing the stripe lock) and both may drop the last reference to
     * the same record — and since #1448 the pinned reader touches it too: the dispatch
     * snapshot (`%vertex_t::copy_published`) CLONES the handle, a relaxed increment taken
     * while the pin guarantees the entry's own reference still holds the count above zero.
     *
     * `%tr::view::detail::ref_count_t` is the in-tree primitive @ref tr::view::segment_ptr_t
     * already uses, guarded binding included (a core with no atomic RMW, #1722).
     */
    view::detail::ref_count_t refs{1};
    /** @brief The length of @ref caller, whose bytes follow the record (#2737). */
    std::uint32_t caller_len = 0;
    /**
     * @brief The local vertex's retention depth when this edge was admitted, saturated at
     *        65535 — the depth of the per-peer ring its deliveries wait in (ADR-0087 §2,
     *        #2144; @ref delivery_lane_t). `1` is a SAMPLE.
     *
     * Rides the tail padding with @ref lane_reliable. Written once at admission, like every
     * other field here.
     */
    std::uint16_t lane_depth = 1;
    /** @brief The local vertex's §4.4 arm when this edge was admitted (see @ref lane_depth). One
     *         bit, like the two below: together they fill the tail padding and add no word. */
    bool lane_reliable : 1 = false;
    /** @brief The record's `permanent` bit (RFC-0021 Amendment 3): no departure of @ref link
     *         ends the edge, only the removal of the link itself. */
    bool permanent : 1 = false;
    /** @brief The edge was made on a listener whose peers have no names, so its target path
     *         does not tell them apart and @ref caller is part of its identity. */
    bool unnamed_peer : 1 = false;

    /** @brief True iff this and @p o deliver to one target (RFC-0021 Amendment 3 rule 7): one
     *         link address and one route below it. On a listener whose peers have no names those
     *         do not tell the peers apart, so there the callers are compared as well. */
    [[nodiscard]] bool same_target(const subscriber_remote_t& o) const noexcept {
        return link.same_address(o.link) && (!unnamed_peer || caller() == o.caller()) &&
               std::ranges::equal(return_route.bytes(), o.return_route.bytes());
    }
};

/**
 * @brief Intrusive owning handle for a @ref subscriber_remote_t — ONE pointer, copy = clone.
 *
 * The `%tr::view::segment_ptr_t` shape, applied to the subscription cold half (#1442): copy is
 * a relaxed increment, destruction is an acq_rel decrement, and the last holder out frees the
 * record. Eight bytes, so it drops into @ref subscriber_t and @ref pub_edge_t exactly where
 * the `std::unique_ptr` it replaces sat and neither pinned width moves.
 *
 * Const by default. `operator->` yields a `const` record because every holder except the
 * admitting door is a reader; the one mutable escape (@ref mutable_get) is named so that a
 * write to a published record cannot be typed by accident.
 */
class remote_ptr_t {
   public:
    /** @brief An empty handle — the plain in-process edge's cold half (none). */
    remote_ptr_t() noexcept = default;

    /** @brief Adopt a freshly built record's INITIAL reference without bumping (`refs == 1`).
     *  @param p The record, or null (which yields an empty handle). */
    [[nodiscard]] static remote_ptr_t adopt(subscriber_remote_t* p) noexcept {
        remote_ptr_t h;
        h.p_ = p;
        return h;
    }

    /** @brief Clone — one more reference to the same immutable record (relaxed increment). */
    remote_ptr_t(const remote_ptr_t& other) noexcept : p_(other.p_) {
        if (p_ != nullptr) p_->refs.inc_relaxed();
    }
    /** @brief Transfer @p other's reference, leaving it empty. */
    remote_ptr_t(remote_ptr_t&& other) noexcept : p_(other.p_) { other.p_ = nullptr; }
    /** @brief Copy-and-swap assignment — one operator covers copy- and move-assign. */
    remote_ptr_t& operator=(remote_ptr_t other) noexcept {
        std::swap(p_, other.p_);
        return *this;
    }
    /**
     * @brief Release this reference; the last one out frees the record.
     *
     * Always inlined for the same reason @ref reset is: the fan-out destroys one handle per
     * edge per delivery. With only `reset` pinned, GCC 13.3 still outlined the destructor
     * itself when graph.cpp's inline budget moved, which put a call back on every edge of the
     * wide-fan-out teardown loop (+10 % p50 at `inproc/64/1024/1`, #1951).
     */
    [[gnu::always_inline]] ~remote_ptr_t() { reset(); }

    /**
     * @brief Drop this reference (acq_rel) and empty the handle; frees the record at zero.
     *
     * Always inlined, and small enough for that to be free: the null test and the decrement
     * only, with the record's destructor out of line in `%free_record`. Every `edge_view_t`
     * the fan-out copies and destroys runs this once per edge per DELIVERY, mostly on an
     * empty handle (a local edge, or a moved-from temporary). Left to the inliner, with the
     * `delete` inline, GCC outlined `reset()` whenever graph.cpp's inline budget moved, and
     * that put a call on every edge of the copy and teardown loops (+78 % p50 at fan-out
     * 1024 on `inproc/64/1024/1`, #1816).
     */
    [[gnu::always_inline]] void reset() noexcept {
        if (p_ != nullptr && p_->refs.dec_acq_rel() == 1) free_record(p_);
        p_ = nullptr;
    }

    /** @brief The shared record, read-only; null when this edge carries no cold half. */
    [[nodiscard]] const subscriber_remote_t* get() const noexcept { return p_; }
    /** @brief Member access on the shared record (read-only). */
    [[nodiscard]] const subscriber_remote_t* operator->() const noexcept { return p_; }
    /** @brief True iff this handle names a record. */
    [[nodiscard]] explicit operator bool() const noexcept { return p_ != nullptr; }
    /** @brief Null test, so `remote == nullptr` reads exactly as it did under
     *         `std::unique_ptr` at every call site that tests for the in-process edge. */
    [[nodiscard]] friend bool operator==(const remote_ptr_t& h, std::nullptr_t) noexcept {
        return h.p_ == nullptr;
    }
    /** @brief Holder count — the build-then-freeze assertion and diagnostics ONLY, never a
     *         synchronization primitive (an acquire load of a value another thread may be
     *         changing). */
    [[nodiscard]] std::uint_least32_t use_count() const noexcept {
        return p_ != nullptr ? p_->refs.load_acquire() : 0;
    }

    /**
     * @brief The shared record, MUTABLE — the admission door's BUILD phase and nothing else.
     *
     * Legal only while the caller is the record's sole holder, which is what
     * @ref subscriber_t::make_remote asserts. Once a publish has cloned the handle, the
     * record is bytes a pinned reader may be copying with no lock and no pin on the record
     * itself — a write here would be a data race the deep copy used to make impossible.
     */
    [[nodiscard]] subscriber_remote_t* mutable_get() const noexcept { return p_; }

   private:
    /** @brief The last holder's free, out of line and cold: it runs once per record
     *         lifetime (an unsubscribe), never per delivery, so its body stays off the
     *         per-edge path that inlines @ref reset. */
    [[gnu::noinline, gnu::cold]] static void free_record(subscriber_remote_t* p) noexcept {
        // The record and its caller bytes are one block (#2737).
        mem::block_source_t* const src = p->source;
        const std::size_t bytes = sizeof(subscriber_remote_t) + p->caller_len;
        p->~subscriber_remote_t();
        src->release(p, bytes, alignof(subscriber_remote_t));
    }

    subscriber_remote_t* p_ = nullptr; /**< @brief The shared record, or null. */
};

/**
 * @brief A subscription edge's canonical PATH key — **immutable and refcount-shared**, held
 *        in one block of the graph's table source (#1912).
 *
 * Shared rather than owned because the dispatch snapshot must outlive a concurrent
 * unsubscribe: @ref vertex_t::snapshot_edges copies each active slot out under an edge pin
 * so the graph can dispatch after releasing it, and the slot may be cleared in between. A
 * deep copy satisfied that and cost a **malloc + free per edge per delivery**. Refcounting
 * satisfies it for one count update instead, exactly as @ref edge_view_t::remote does one
 * field over for the same hazard (#1448).
 *
 * The `%remote_ptr_t` shape: the count, the key's length and the owning source head the block
 * and the key bytes follow them, so admission is ONE draw from the source the edge's other
 * state uses, and a refused draw is a value (null), never an abort. Until #1912 this was a
 * `std::shared_ptr` around a `std::vector`: two platform-heap draws per admission, outside the
 * seam. The handle is one pointer (#3429, maintainer decision 2026-12-28): the length lives
 * in the head, in the padding after the count on a 64-bit host (+0 B there) and as one more
 * word on rv32 (+4 B per key block, which every edge holding the key shares). That frees the
 * word @ref pub_edge_t::generation takes. The count is `%tr::view::detail::ref_count_t`, which
 * skips the locked RMW while the process is single-threaded, as `std::shared_ptr` does.
 *
 * Null ⇒ no local re-dispatch target (the callback-only or remote-only edge). The key is
 * built once at admission and never mutated, so sharing it needs no synchronization beyond
 * the count.
 */
class target_key_t {
   public:
    /** @brief An empty handle — no local target. */
    target_key_t() noexcept = default;
    /** @brief An empty handle, spelled as the null it tests equal to. */
    target_key_t(std::nullptr_t) noexcept {}  // NOLINT(google-explicit-constructor)

    /** @brief The one way to make a key: @ref try_make_target_key. */
    friend target_key_t try_make_target_key(mem::block_source_t& src,
                                            std::span<const std::byte> key) noexcept;

    /** @brief Clone — one more reference to the same immutable key. */
    target_key_t(const target_key_t& other) noexcept : p_(other.p_) {
        if (p_ != nullptr) p_->refs.inc_relaxed();
    }
    /** @brief Transfer @p other's reference, leaving it empty. */
    target_key_t(target_key_t&& other) noexcept : p_(std::exchange(other.p_, nullptr)) {}
    /** @brief Copy-and-swap assignment — one operator covers copy- and move-assign. */
    target_key_t& operator=(target_key_t other) noexcept {
        std::swap(p_, other.p_);
        return *this;
    }
    /** @brief Release this reference; the last one out returns the block. */
    ~target_key_t() { reset(); }

    /** @brief Drop this reference and empty the handle. Always inlined for the reason
     *         `%remote_ptr_t::reset` gives: the fan-out runs it once per edge per delivery. */
    [[gnu::always_inline]] void reset() noexcept {
        if (p_ != nullptr && p_->refs.dec_acq_rel() == 1) free_block(p_);
        p_ = nullptr;
    }

    /** @brief The key bytes; empty for a null handle. */
    [[nodiscard]] std::span<const std::byte> operator*() const noexcept {
        if (p_ == nullptr) return {};
        return {reinterpret_cast<const std::byte*>(p_ + 1), p_->size};
    }
    /** @brief True iff this handle names a key. */
    [[nodiscard]] explicit operator bool() const noexcept { return p_ != nullptr; }
    /** @brief Null test. */
    [[nodiscard]] friend bool operator==(const target_key_t& h, std::nullptr_t) noexcept {
        return h.p_ == nullptr;
    }

   private:
    /** @brief The block's head: the count, the key's length (in the padding after the count
     *         on a 64-bit host) and the source the block returns to. */
    struct head_t {
        view::detail::ref_count_t refs; /**< @brief Holders of this key. */
        std::uint32_t size;             /**< @brief The key's length in bytes. */
        mem::block_source_t* source;    /**< @brief Where the block came from. */
    };

    /** @brief The last holder's release, out of line and cold (once per key lifetime). The
     *         length is read from the head before the head is destroyed. */
    [[gnu::noinline, gnu::cold]] static void free_block(head_t* p) noexcept {
        mem::block_source_t* const src = p->source;
        const std::size_t bytes = sizeof(head_t) + p->size;
        p->~head_t();
        src->release(p, bytes, alignof(head_t));
    }

    head_t* p_ = nullptr; /**< @brief The shared block, or null. */
};

static_assert(sizeof(target_key_t) == sizeof(void*), "a target key handle is one pointer");

/**
 * @brief The sentinel slot index meaning "this edge carries no binding" (#830).
 *
 * Not `0`: slot 0 is the graph root, a real index. A separate `bool` would cost the same
 * word after padding and admits the state "bound, but to nothing".
 */
inline constexpr std::uint32_t kUnboundTargetSlot = 0xFFFFFFFFu;

/**
 * @brief A subscription edge's minted binding to its local target vertex (#830, RFC-0024
 *        machinery used node-locally).
 *
 * `dispatch_edge_target` re-resolved `target_key` from the root on EVERY delivery, and
 * `find_ptr` is linear in address depth (+5.75 ns/segment measured; the full terminus leg
 * +21.3 ns/segment, because a deep dst also scales the arena decode, the mount peek and the
 * descent). A slot deref is flat at ~11 ns. So the edge carries the pair minted at admission
 * and the canonical walk becomes the FALLBACK, taken whenever the binding is absent (the
 * target did not exist yet, or was unmintable) or stale (`bound_generation_matches` refuses
 * it after a retire).
 *
 * This is a cache of an ANSWER, never of a permission: the deref revalidates the generation
 * and the registered bit, and `dispatch_edge_target` still evaluates `acl_allows` at the
 * deref'd vertex per delivery — the RFC-0024 §6.2 hot-path rule. Mismatch drops to canonical
 * resolution rather than delivering, so the edge can never misroute into a successor tenant.
 */
struct target_binding_t {
    std::uint32_t index = kUnboundTargetSlot; /**< @brief Node-scoped vertex slot index. */
    std::uint32_t generation = 0;             /**< @brief The slot generation at mint time. */

    /** @brief True iff a mint succeeded for this edge. */
    [[nodiscard]] constexpr bool bound() const noexcept { return index != kUnboundTargetSlot; }
};

/**
 * @brief Copy @p key into one block of @p src as a shared `target_key_t`, NOTHROW — null on
 *        refusal or empty input (#1912).
 *
 * Admission is reachable from a peer's bytes (RFC-0014 made registration wire-driven), so a
 * refused draw answers by value and the caller refuses the admission as BACKPRESSURE.
 * @param src The graph's table source; the block returns to it when the last holder drops.
 * @param key The canonical PATH key bytes; an empty span yields null (no target).
 */
[[nodiscard]] inline target_key_t try_make_target_key(mem::block_source_t& src,
                                                      std::span<const std::byte> key) noexcept {
    target_key_t h;
    if (key.empty()) return h;
    void* const raw =
        src.try_alloc(sizeof(target_key_t::head_t) + key.size(), alignof(target_key_t::head_t));
    if (raw == nullptr) return h;
    h.p_ = ::new (raw) target_key_t::head_t{view::detail::ref_count_t{1},
                                            static_cast<std::uint32_t>(key.size()), &src};
    std::memcpy(reinterpret_cast<std::byte*>(h.p_ + 1), key.data(), key.size());
    return h;
}

/**
 * @brief One subscription edge as an admission door builds it (M3b) — a stack record, never
 *        stored whole (#1622).
 *
 * A write to the owning vertex fans out to a target vertex (@ref target_key —
 * spec-faithful re-dispatch) and/or an in-process @ref callback (sugar), per
 * docs/reference/02 §dispatch + 04 §write fanout. The wire/gate members live in the
 * lazily-allocated @ref remote half (#380 §3).
 *
 * `vertex_t::add_edge` and `replace_edge` take one into the vertex's published edge array,
 * so each field is kept exactly once: the dispatch fields (callback pair, target key, binding,
 * cold half) go into the slot's @ref pub_edge_t, which the fan-out reads, and @ref source_view
 * into the array's view tail beside it (`%edge_pub_t::views`). @ref policy is read at
 * admission only (the durability latch) and kept nowhere. Until #1622 a slot table kept this
 * whole record as well, and until #2737 it kept the view, the policy and an occupied flag.
 */
struct subscriber_t {
    target_key_t target_key;            /**< @brief Canonical PATH key (null ⇒ callback-only). */
    target_binding_t binding{};         /**< @brief Minted slot for @ref target_key (#830). */
    subscriber_fn_t callback = nullptr; /**< @brief In-process sink fn; null ⇒ target-only
                                             (ADR-0053 §6 rope value). */
    void* callback_ctx = nullptr;       /**< @brief Caller-owned context passed back to
                                             @ref callback; must outlive every delivery. */
    /**
     * @brief The original SUBSCRIBER TLV this slot was written from: the field-write door's
     *        own copy of the payload it was lent (#3297), or the block a wire subscribe
     *        already holds it in.
     *
     * Empty for in-process callback sugar that carries no TLV (the local target sugar DOES
     * carry one — ADR-0049 encodes through the field-write door). A `:subscribers[]` read
     * ropes these slot views into the `FWD{REPLY}` with no byte copy (RFC-0004 §D /
     * ADR-0035 slice 2 zero-copy reply rule). Stays HOT (outside @ref remote) precisely
     * because local field-write-door edges carry it.
     */
    view::view_t source_view{};
    /** @brief The cold wire/gate half (#380 §3) — null for the plain in-process edge;
     *         allocated by @ref make_remote when a route/link/caller is
     *         stored (pay-for-what-you-use, ADR-0021). SHARED with every published entry
     *         that names this slot (#1442), never copied into one. */
    remote_ptr_t remote;
    /** @brief This subscription's DELIVERY policy (RFC-0022 §3.A) — the packed 16 bits its
     *         `SUBSCRIBER.SETTINGS{ NAME "delivery_policy" }` carried, or all-zero when it
     *         carried none. HOT, not in the cold `remote` half: `durability_request` is read
     *         under the same lock hold that appends the slot, and it rides free in the
     *         record's tail padding. */
    delivery_policy_t policy{};
    /**
     * @brief The entry's generation, the second half of its `(slot, generation)` identity
     *        (RFC-0030 §9.7, #3429): minted from the graph's counter when the edge is admitted,
     *        for every edge, an owner's local one included, never 0, and never written after.
     *
     * The admission copies it into the published entry (@ref pub_edge_t::generation), which is
     * where every check reads it; this record is a door's stack scratch, so here it costs no
     * stored byte.
     *
     * The graph's counter is 32 bits and skips 0, so after 2^32 admissions a value comes round
     * again: a handle kept across that many admissions could name a later edge in its own slot
     * that drew the same value. That is the bound a 4 B identity buys.
     */
    std::uint32_t generation = 0;

    /** @brief A blank edge (a door's scratch record). */
    subscriber_t() = default;
    /** @brief NOT copyable, exactly as it was while the cold half was a `std::unique_ptr`
     *         (#380 §3). The handle that replaced it IS copyable — that is the point — so
     *         the ban is stated rather than inherited: a copied slot would share a cold half
     *         that @ref make_remote is then entitled to write. */
    subscriber_t(const subscriber_t&) = delete;
    /** @brief NOT copy-assignable — see the copy constructor. */
    subscriber_t& operator=(const subscriber_t&) = delete;
    /** @brief Movable: a door hands its record to the edge verb by value. */
    subscriber_t(subscriber_t&&) = default;
    /** @brief Move-assignable, for symmetry with the move constructor. */
    subscriber_t& operator=(subscriber_t&&) = default;
    /** @brief Releases this record's reference to the shared cold half. */
    ~subscriber_t() = default;

    /**
     * @brief Build the cold half with @p caller as its context (admission-time only — never on
     *        a dispatch path), and hand it back MUTABLE because the caller is its sole holder.
     *
     * The build phase of build-then-freeze (#1442). Every in-tree door fills a stack-local
     * @ref subscriber_t and only then hands it to `vertex_t::add_edge` / `replace_edge`, so
     * nothing has cloned the handle yet; the assertion states that rather than trusting it,
     * because a write reached after a publish would mutate bytes a pinned reader may be
     * copying under no lock. A record already held is replaced.
     *
     * ONE block from @p src, the graph's table source (#1885): the record and the caller's
     * bytes after it (#2737).
     * @retval nullptr @p src refused the record; the slot holds no cold half (BACKPRESSURE).
     */
    [[nodiscard]] subscriber_remote_t* make_remote(mem::block_source_t& src,
                                                   std::string_view caller) noexcept {
        assert(remote.use_count() <= 1 &&
               "the subscription cold half is immutable once published (#1442)");
        void* const raw = src.try_alloc(sizeof(subscriber_remote_t) + caller.size(),
                                        alignof(subscriber_remote_t));
        remote = {};
        if (raw == nullptr) return nullptr;
        remote = remote_ptr_t::adopt(
            ::new (raw) subscriber_remote_t(src, static_cast<std::uint32_t>(caller.size())));
        std::copy_n(caller.data(), caller.size(),
                    static_cast<char*>(raw) + sizeof(subscriber_remote_t));
        return remote.mutable_get();
    }
};

/**
 * @brief The edge records' WIDTHS, pinned (#1266, #1622).
 *
 * Every one of these is per-edge storage on a node whose subscriber arena is measured in
 * kilobytes. These numbers moved silently more than once (a member added to the wrong record
 * costs nothing a test can see until the RAM census runs), so they are stated where a change to
 * any of them has to walk past them. @ref subscriber_t is a door's stack record now, so its pin
 * prices the admission frame, not a table.
 *
 * #1442 moved the cold half from owned-per-holder to refcount-shared and left both of its
 * numbers unchanged: the handle is one pointer, as the `std::unique_ptr` was, and the intrusive
 * count fits the cold record's pre-existing padding. #2737 replaced the caller's
 * `mem::string_t` (32 B and a block of its own) with a source pointer and a length, the bytes
 * riding the record's own block: 104 -> 88 B plus the caller. A member that does not fit the
 * remaining 5 B of tail padding costs 8 — that is the growth this pin is here to price. #1932
 * (subscriber entry identity) put the entry's generation in the padding after `link`: +0 B on
 * LP64, 52 -> 56 B on ILP32. #3429 moved it to the hot record, so every edge has one: back to
 * 52 B on ILP32. The same change made @ref target_key_t one pointer, its length moved into the
 * key block (maintainer decision 2026-12-28, #3429): `subscriber_t` 80 -> 72 B on LP64, the
 * generation in its tail padding.
 */
static_assert(sizeof(void*) != 8 || sizeof(subscriber_t) == 72,
              "the door's edge record is 72 B — see #380 §3; move new members to the cold half");
static_assert(sizeof(void*) != 8 || sizeof(subscriber_remote_t) == 88,
              "the COLD edge half is 88 B plus its caller bytes since the caller rides its tail "
              "(#2737) — price any growth against the per-edge RAM");
static_assert(sizeof(void*) != 8 || alignof(subscriber_remote_t) == 8,
              "the COLD edge half is 8-aligned; it is refcount-owned off to the side, so its "
              "address is stable across a slot-vector reallocation");
static_assert(
    sizeof(void*) != 4 || sizeof(subscriber_remote_t) == 52,
    "the COLD edge half is 52 B on ILP32 plus its caller bytes (#2737; #3429 moved the entry "
    "generation to the hot record) — price any growth against the per-edge RAM");
static_assert(sizeof(void*) != 8 || sizeof(remote_ptr_t) == 8,
              "the cold-half handle is ONE pointer — a wider one (a std::shared_ptr) is paid "
              "for out of pub_edge_t, on the delivery path");

/**
 * @brief The dispatch-relevant snapshot of one ACTIVE subscription edge — **four words and
 *        two refcounts**, no byte copy of anything (#1448).
 *
 * What @ref vertex_t::snapshot_edges copies out under an edge pin so the graph can dispatch
 * with the pin released (callbacks / re-dispatch re-enter the graph): the `{fn, ctx}`
 * callback pair, the minted binding, and refcount SHARES of the two owned records — the
 * target key and the whole cold half.
 *
 * **Why the cold half is shared here and not copied (#1448).** #1442 made
 * @ref subscriber_remote_t refcount-shared and immutable after admission, and #1447 spent
 * that on the SUBSCRIBE path (`%vertex_t::try_publish_edges`). This snapshot is the same
 * copy on the DELIVERY path, where it is paid once per edge **per write** rather than once
 * per admission: it used to own `std::string` copies of the link and the caller plus
 * refcount clones of the two routes, i.e. two probe-guarded assignments and two atomics for
 * every remote edge of every fan-out. It is now ONE relaxed increment, and the record it
 * names is exactly the bytes the copy used to reproduce. The lifetime guarantee the copies
 * bought — the slot may be cleared while dispatch runs outside the pin — is bought instead
 * by the share itself: this handle is a holder, so the record outlives the unsubscribe that
 * drops the slot's.
 *
 * That also makes the whole snapshot INFALLIBLE. Nothing in it can allocate (a `shared_ptr`
 * clone and an intrusive increment do not), so `%vertex_t::copy_published` no longer has a
 * per-edge OOM leg at all and @ref vertex_t::snapshot_drops_t no longer carries an
 * `out_of_memory` count — the shed it used to describe cannot happen.
 *
 * ADR-0041 §2 is satisfied more strongly than before, not stretched: its remote-subscriber
 * row asks for **one copy at subscribe into a refcounted segment** with every later delivery
 * *roping* the stored route rather than copying it. The routes already complied as `view_t`
 * clones; now the delivery does not even clone them, and nothing here is a borrowed span —
 * the handle owns.
 *
 * The width matters on its own: 160 B → 48 B. @ref edge_snapshot_t is
 * `kCapacity` of these on the publishing thread's stack, and a wide fan-out streams `F` of them
 * through the overflow vector, which is the `F * sizeof(edge_view_t)` term
 * `cpp/bench/bench_common.hpp` names as the reason the mid fan-out ladder exists.
 */
struct edge_view_t {
    subscriber_fn_t callback = nullptr; /**< @brief The in-process sink fn (null ⇒ none). */
    void* callback_ctx = nullptr;       /**< @brief The sink's caller-owned context. */
    target_key_t target_key; /**< @brief Local re-dispatch target (refcount share, not a copy). */
    target_binding_t binding{}; /**< @brief The minted slot for that target, or unbound (#830). */
    /** @brief The shared, immutable cold half (#1442) — null for the plain in-process edge.
     *         A HOLDER, not a borrow: it keeps the record alive for the whole dispatch, which
     *         is what the owning string copies used to do. */
    remote_ptr_t remote;

    /**
     * @brief The link this edge delivers over (@ref subscriber_remote_t::link); not valid for
     *        an edge that stays on this node.
     */
    [[nodiscard]] link_pair_t link() const noexcept {
        const subscriber_remote_t* r = remote.get();
        return r != nullptr ? r->link : link_pair_t{};
    }
    /** @brief The edge's stored ACL fan-in context (#81), borrowed from the held record;
     *         empty for a locally-wired edge. */
    [[nodiscard]] std::string_view caller() const noexcept {
        const subscriber_remote_t* r = remote.get();
        return r != nullptr ? r->caller() : std::string_view{};
    }
    /**
     * @brief Does this edge have a REMOTE-delivery leg — i.e. a stored return route?
     *
     * The gate `graph_t::dispatch_edge` takes per edge, kept as one named test because it is
     * on the always-inlined per-edge body of the wide fan-out loop. The null check
     * short-circuits, so the in-process edge — the bulk of any fan-out — pays one load and
     * one branch, exactly what `link.empty()` cost when the link was an inline string.
     */
    [[nodiscard]] bool has_remote_leg() const noexcept {
        const subscriber_remote_t* r = remote.get();
        return r != nullptr && !r->return_route.empty();
    }
    /** @brief Does this view name no edge? What a cleared slot or one past the end reads as:
     *         every edge delivers somewhere, through a callback, a local target or a cold half. */
    [[nodiscard]] bool empty() const noexcept {
        return callback == nullptr && !target_key && remote.get() == nullptr;
    }
};

/**
 * @brief The dispatch snapshot's WIDTH, pinned — the delivery path's bandwidth (#1448).
 *
 * `snapshot_edges` writes one of these per active edge on every fan-out, `kInlineFanout` of
 * them live on the publishing thread's stack, and a wide fan-out streams `F` through the
 * overflow vector. #844's mid ladder exists because that array outgrows L1 somewhere in the
 * 128→1024 gap, so the width is a measured hot-path quantity and not a housekeeping detail.
 * 160 B before #1448 (two `std::string`s and two `view_t`s inline), 48 B after, 40 B once
 * @ref target_key_t became one pointer (#3429).
 */
static_assert(sizeof(void*) != 8 || sizeof(edge_view_t) == 40,
              "the dispatch snapshot is 40 B — it is written once per edge per DELIVERY; "
              "put new per-edge state in the shared cold half, not here");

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
 * allocate would be left publishing an edge the caller has already torn its `callback_ctx`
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
 * 8 bytes with no padding, so an entry is 48 B on LP64 and 32 B on ILP32 (#3509). The one-pointer
 * @ref target_key_t (maintainer decision 2026-12-28, #3429) keeps its length in the key block,
 * +4 B per block on ILP32.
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

    subscriber_fn_t callback = nullptr; /**< @brief In-process sink fn (null ⇒ target-only). */
    void* callback_ctx = nullptr;       /**< @brief The sink's caller-owned context. */
    target_key_t target_key;            /**< @brief Local re-dispatch target (refcount share). */
    target_binding_t binding{};         /**< @brief The minted slot for that target (#830). */
    /**
     * @brief The cold wire half (null for a local edge) — a refcount SHARE of the admitting
     *        slot's @ref subscriber_remote_t, never a copy of it (#1442).
     *
     * The entry's WIDTH is the fan-out copy loop's bandwidth, which is why this half is out of
     * line at all: inlining its members made an entry 136 B against `subscriber_t`'s 72 and
     * cost **+23 % on the fan-out-1024 publish** — measured, not predicted. Sharing keeps that
     * width exactly where it was (one pointer, as the `std::unique_ptr` here was) while making
     * a republish's per-entry cost a pointer copy and an increment instead of a heap
     * allocation and two `std::string` copies.
     */
    remote_ptr_t remote;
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

static_assert(sizeof(void*) != 8 || sizeof(pub_edge_t) == 48,
              "a published entry is 48 B on LP64: five words, then the flags, the 16-bit slot "
              "index and the entry generation (#3429) in one more, with no padding (#3509)");
static_assert(sizeof(void*) != 4 || sizeof(pub_edge_t) == 32,
              "a published entry is 32 B on ILP32: six words, then the flags, the 16-bit slot "
              "index and the entry generation (#3429) in two more, with no padding (#3509)");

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
 * @brief The head of a vertex's two lazy blocks, @ref edge_block_t and `%vertex_ext_t`: one word
 *        that lets both hang off ONE pointer of the vertex (#2675).
 *
 * A vertex draws each kind at most once and keeps both until it is destroyed. The block drawn
 * first holds the source it came from. The one drawn second comes from that same source, so it
 * holds the older block instead: neither block grows, and a vertex that has neither pays one null
 * pointer. The word is set before the block is published and never written again, so a
 * lock-free reader follows it with no further ordering.
 */
class cold_block_t {
   public:
    cold_block_t(const cold_block_t&) = delete;
    cold_block_t& operator=(const cold_block_t&) = delete;

    /** @brief The block of the other kind this vertex drew earlier, or null. */
    [[nodiscard, gnu::always_inline]] cold_block_t* older() const noexcept {
        return (link_ & kOlder) != 0 ? reinterpret_cast<cold_block_t*>(link_ - kOlder) : nullptr;
    }
    /** @brief The source this block came from, and the one everything it owns is drawn from
     *         (#1778). Valid while the older block lives, so a teardown destroys the newer
     *         block first. */
    [[nodiscard]] mem::block_source_t& source() const noexcept {
        const cold_block_t* const first = older();
        return *reinterpret_cast<mem::block_source_t*>((first != nullptr ? first : this)->link_);
    }

   protected:
    /** @brief A block drawn after @p older, or the vertex's first, drawn from @p src. */
    cold_block_t(cold_block_t* older, mem::block_source_t& src) noexcept
        : link_(older != nullptr ? reinterpret_cast<std::uintptr_t>(older) + kOlder
                                 : reinterpret_cast<std::uintptr_t>(&src)) {}
    /** @brief Destroyed as its own kind, never through this head. */
    ~cold_block_t() = default;

   private:
    /** @brief Set in `link_` when it holds the older block and not the source. */
    static constexpr std::uintptr_t kOlder = 1;
    static_assert(alignof(mem::block_source_t) > kOlder, "the source's low address bit is spare");

    const std::uintptr_t link_; /**< @brief The source, or the older block with `kOlder`. */
};
static_assert(alignof(cold_block_t) > 1, "a block's low address bit is spare");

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
struct edge_block_t : cold_block_t {
    /** @brief What the vertex's cold word carries in its low bit when this block is the newer
     *         one (`vertex_t::cold_`). */
    static constexpr std::uintptr_t kColdTag = 0;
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

    /** @brief An empty block drawn after @p older, or first and from @p src. Its source serves
     *         every published array too. */
    edge_block_t(cold_block_t* older, mem::block_source_t& src) noexcept
        : cold_block_t(older, src) {}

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
        destroy_edge_pub(source(), pub.exchange(nullptr, std::memory_order_acq_rel));
        for (edge_pub_t* p = retired.exchange(nullptr, std::memory_order_acq_rel); p != nullptr;) {
            edge_pub_t* next = p->retire_next;
            destroy_edge_pub(source(), p);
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
 * library types only (an entry owns a target-key share and a @ref remote_ptr_t share — a
 * `subscriber_t::callback_ctx` is caller-owned and never destroyed by us), so no embedder code
 * can execute inside this machinery.
 *
 * TWO mutators can be in here at once — each `exchange`s the whole retire list, so they hold
 * disjoint arrays, but those arrays may share a cold half with each other and with the live
 * slot. That is precisely what @ref subscriber_remote_t::refs is atomic for; the free happens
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
        // The table goes with its edges.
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
