/**
 * @file
 * @brief Multi-hop `FWD` forwarding and zero-copy `src` accumulation across transports
 *        (RFC-0004).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * RFC-0004 / ADR-0035 slice 3 — multi-hop FWD forwarding + zero-copy `src`
 * accumulation across transports. A node holds a set of NAMED transport-child
 * vertices (ADR-0027): each child is a link, addressed in THIS node's space by its
 * **mount run** `net/<module>/<name>[/<peer>]` — a run of NAME segments of ANY width,
 * not one (RFC-0014 S2a; the strip-K descent of ADR-0061, single-pass since #523).
 * On an inbound FWD that arrived on child `inbound_name`:
 *
 *   - resolve the LEADING `dst` segments against the child registry, longest mount
 *     first. If nothing matches a mount, the address is local: apply the op via the
 *     slice-2 op_resolver_t, build the reply write (RFC-0030 §8.3), and send it back over
 *     the link the request arrived on;
 *   - if they name a transport-child vertex (forward), STRIP that whole matched run
 *     from `dst`, PREPEND to `src` (zero-copy rope head-prepend) the mount run by
 *     which THIS node addresses the inbound link (the way back), and send the
 *     shortened FWD over the named child to the peer. An EMPTY `src` stays empty at every
 *     hop: it asks for no reply (RFC-0030 §8.5);
 *   - a reply is an ordinary WRITE whose `dst` is the requester's reply path, routed by the
 *     same step. At the requester its `dst` ends in a reply token (`~o…`), and the reply
 *     endpoint matches it to the pending request it answers, or drops it, counted
 *     (RFC-0030 §9).
 *
 * Forwarders are STATELESS: there is no per-request table — the forward route is
 * the shrinking `dst` and the return route is the growing `src`, both carried in
 * the frame (RFC-0004 §B/§D). A hop may reboot mid-operation and the reply still
 * routes. Forward resolution lives at the L4 router + the tr::net transport seam
 * (ADR-0035). The FWD plane builds no tlv_t: forward hops offset-dispatch with
 * zero heap (ADR-0038), terminus requests decode into the pmr arena (ADR-0041).
 */
#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <string_view>

#include "libtracer/core/child_registry.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/path_element.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/path_ref.hpp"
#include "libtracer/core/sink_slot.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::detail {

/**
 * @brief Test seam: called by `fwd_router_t::bound_egress` after its gate and just before it
 *        loads the door's egress word, so a test can remove and re-add the connection at
 *        exactly that point (#3683).
 *
 * Both callers, a PAIR hop and a remote delivery's first element, reach it between the door's
 * gate and the load; the element's generation is checked after the load. Install it before
 * the frame and clear it before the test returns. Consulted only when the build binds
 * `%tr::graph::default_config_t::kFaultInjection` (#1719): a default build carries no branch
 * for it.
 */
struct pair_egress_load_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() noexcept = nullptr;
};

/**
 * @brief Test seam: called by `fwd_router_t::door` after it read its hop and just before it
 *        arms the request's record, so a test can take the link down at exactly that point
 *        (#3714). Consulted only when the build binds
 *        `%tr::graph::default_config_t::kFaultInjection` (#1719).
 */
struct door_arm_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() noexcept = nullptr;
};

/**
 * @brief Test seam: called by a reply that claimed a pending record and matched nothing, just
 *        before it puts the record back, so a test can run another end (a departure, a cancel,
 *        another reply) while the claim is held. Consulted only when the build binds
 *        `%tr::graph::default_config_t::kFaultInjection`.
 */
struct pending_held_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() noexcept = nullptr;
};

}  // namespace tr::detail

namespace tr::net {

/** @brief Offsets a `dst` peek recorded for the head rebuild (defined in fwd_frame_view.hpp).
 *         Forward-declared: the router only passes it through by pointer, so this header does
 *         not pull in the forward-plane cluster. */
struct fwd_pre_t;

/**
 * @brief Test-only door into @ref fwd_router_t's private reply-mint path (#2560).
 *
 * Declared here and never defined by the library: only the test suite defines it. It is not
 * part of the API; code outside the test suite must not define it.
 */
struct fwd_router_test_door_t;

/**
 * @brief The default `config_t::frame_observer_t` (#2580): it observes nothing, so the call
 *        the router makes on every inbound frame compiles away.
 */
struct no_frame_observer_t {
    /** @brief Does nothing with @p inbound_link_name. */
    static constexpr void on_frame(std::string_view /*inbound_link_name*/) noexcept {}
};

/**
 * @brief What a `config_t::frame_observer_t` must be (#2580): a type with a static
 *        `noexcept` `on_frame(std::string_view)` returning `void`, so it can only observe.
 */
template <class O>
concept frame_observer = requires(std::string_view inbound_link_name) {
    { O::on_frame(inbound_link_name) } noexcept -> std::same_as<void>;
};

static_assert(graph::config_t::kReadBudget <= 254,
              "config_t::kReadBudget counts in a saturating byte; at most 254 (#2774).");

static_assert(frame_observer<graph::config_t::frame_observer_t>,
              "config_t::frame_observer_t needs `static void on_frame(std::string_view) "
              "noexcept` (#2580); see default_config_t::frame_observer_t in config.hpp.");

/**
 * @brief This boot's epoch (RFC-0030 §9.1): the part of every reply token that tells this boot's
 *        requests from an earlier boot's.
 *
 * It MUST differ across boots, so a reply still in flight from before a reboot can never match
 * a fresh request with the same slot and generation. The library reads no clock and draws no
 * random number, so the application supplies it when it builds the router: a counter kept in
 * NVS or flash and bumped at boot, the RTC's seconds, or a value from an RNG. A router built
 * without one does not compile, unless the build sets `config_t::kBootEpochOptOut`.
 */
struct boot_epoch_t {
    /** @brief The epoch @p v. */
    constexpr explicit boot_epoch_t(std::uint32_t v) noexcept : value(v) {}
    std::uint32_t value; /**< @brief The epoch. */
};

/**
 * @brief The router's counted cold-path drops — one snapshot of every frame this router
 *        lost rather than forwarded (#1503 step 3).
 *
 * Vocabulary and polarity per `cpp/core/STYLE.md` §Introspection; the snapshot-coherence clause
 * stated there applies verbatim (each field is one relaxed load, so a multi-field snapshot
 * may tear — the intended use is the difference between two snapshots).
 *
 * Every field but @ref door_refused counts a **`dropped`**, not a `refused`: these sites lose a
 * frame and tell nobody, which is exactly why the doctrine requires them counted. They are
 * ROUTER-LOCAL and deliberately NOT folded into the graph's delivery-drop counters — these frames
 * die before the graph is involved, and one refusal must not be tallied on both sides of the
 * net/graph seam (#1503 Q2).
 *
 * The resource causes are split per-cause because a sizing operator grows a *different* seam
 * for each; the malformed/opcode drops are fused into @ref malformed_rx because they are one
 * operator symptom (#1503 Q3).
 */
struct router_stats_t {
    /** @brief Rope-tier flattens the injected byte backend could not serve: a refused hop whose
     *         answer needed one, so the frame was dropped, or an addressed refusal whose edge
     *         reclaim needed one, so the edge stayed bound. */
    std::size_t flatten_dropped = 0;
    /** @brief Forward hops dropped because the scatter-gather iov table could not be built —
     *         the rope arm's source refusing growth, or the contiguous arm overrunning
     *         `kFwdMaxIov`. Both arms state one policy: drop, never truncate. */
    std::size_t forward_iov_dropped = 0;
    /** @brief Terminus requests dropped because the injected rx source could not serve the
     *         decode arena — `TLV_NESTING_TOO_DEEP`, which RFC-0006 spells as "exceeds this
     *         receiver's decode resources". The number a deployment grows `rx` against. The
     *         request is still ANSWERED — an addressed `STATUS{BACKPRESSURE}` built on the
     *         stack from its own bytes (#1612) — so this counts work lost, not silence. */
    std::size_t arena_dropped = 0;
    /** @brief Terminus REPLIES dropped because reply assembly was refused memory — the
     *         resolver's BACKPRESSURE by value (#2256). The request is still answered from the
     *         stack (#1612). An unacknowledged WRITE (empty `src`) has no reply and is never
     *         counted here. */
    std::size_t assemble_dropped = 0;
    /** @brief Terminus REPLIES dropped because the egress span table could not be drawn
     *         from the per-owner receive source (#1570). The request is lost; the client
     *         retries — at any reply size, including a composed root's. */
    std::size_t reply_iov_dropped = 0;
    /** @brief Remote DELIVERIES dropped before they reached a link (`deliver_remote`): the
     *         edge's link or session no longer resolves (an edge its departure has not
     *         reached yet), or the delivery's head could not be built. Since RFC-0028 slice 9
     *         the delivery draws no iov table (the head rides stack spans and the value goes to
     *         the link by reference), so the second cause stays 0 unless a head outgrows its
     *         fixed stack buffer. A link that refuses the frame counts it in its own
     *         `dropped_tx`. */
    std::size_t delivery_iov_dropped = 0;
    /** @brief Frames dropped as MALFORMED — a failed decode, a failed root CRC, an oversized
     *         or non-forwardable op, an unknown/unauthorized opcode. ONE bucket by ruling:
     *         an operator reads every one of these as the same symptom ("a peer is speaking
     *         something this node cannot parse"), and nothing is sized against them. Also here,
     *         as frames this node cannot route and answers to nobody: one holding a
     *         device-memory link or too short for a TLV header, an outer type that is neither
     *         `FWD`, retired nor a bare `ERROR` report, and one from a removed child or from a
     *         bus peer its link does not name. So a rise can also mean a peer still sending on
     *         a connection this node has taken down, and a frame of the retired `REPLY` opcode
     *         (RFC-0030 §10.1). Not counted anywhere: a refused hop that cannot be answered,
     *         and a delivery its door denies. */
    std::size_t malformed_rx = 0;
    /** @brief Outer frames of a RETIRED core type code — `0x11`, `0x12`, `0x13`, the
     *         `ADVERTISE` / `COMPACT` / `HANDLE_NACK` an older peer still sends (RFC-0032
     *         §6.1). Each one is also answered with a bare `ERROR{tr::schema::type_mismatch}`
     *         on its arrival link, and counted here whether or not that answer could be
     *         sent. A new node never sends these codes, so a non-zero count names an old peer
     *         on some link. */
    std::size_t retired_rx = 0;
    /** @brief Requests through this node's own door (`graph_hooks_t::door`, #1944) that this
     *         node refused, with nothing sent: by value, before anything is armed, when the first
     *         hop below a bus link is the bus's own NAME or a lasting name no session holds; or
     *         through the pending handle's sink, with `NOT_FOUND`, when the door's `:acl` refuses
     *         the op.
     *         A `refused`, not a `dropped`, so it is not a `:stats.router.drops` noun. */
    std::size_t door_refused = 0;
    /** @brief Replies dropped because they did not arrive by their request's egress (RFC-0030
     *         §9.2 rule 2, §9.3, #3698): the reply write's token named a pending
     *         request, but it came on another link, another connection
     *         of it, or from another peer or session of the bus the request was sent on. Such a
     *         reply pairs with no request and reaches no sink. */
    std::size_t reply_arrival_dropped = 0;
    /** @brief Reply writes that reached this node's reply endpoint and matched no pending
     *         request (RFC-0030 §9.3): an unknown or malformed token, a duplicate, one after its
     *         request ended (cancel, link down, teardown), one from a previous boot, one whose
     *         payload is not the recorded op's shape, or one that asks for a reply. Each is
     *         dropped, changes nothing and teaches nothing. */
    std::size_t reply_unmatched = 0;
};

/**
 * @brief The router's allocation planes as ONE aggregate (RFC-0028 §8.2, slice 10) — what
 *        `fwd_router_t`'s constructor takes in place of six positional, defaulted seams.
 *
 * Every member defaults to null, meaning the bound graph's net plane: @ref
 * graph::graph_t::net_source for a source plane, @ref graph::graph_t::net_backend for a byte
 * backend (#3486). On a default graph that is the process net sub-pool (#1777), so
 * `router_planes_t{}` is the unbounded host router; on a graph built over an injected root it is
 * that root, so the root alone bounds the node and no plane needs naming:
 *
 * @code
 * tr::graph::graph_t graph{root};      // root: a synchronized pool over the node's one slab
 * tr::net::fwd_router_t router{graph, tr::net::boot_epoch_t{1}}; // every plane draws from root
 * @endcode
 *
 * A node names a plane only to split it from the root, e.g. a separate @p rx pool sized
 * against decode scratch.
 *
 * Every plane must outlive the router, and every injected one must be thread-safe (several
 * transport receive threads reach them concurrently). Since slice 10 a `mem_backend_t` IS a
 * `block_source_t`, so one synchronized pool can serve a source plane and a backend plane.
 */
struct router_planes_t {
    /**
     * @brief The nothrow source the router's LONG-LIVED link state draws from (#603 defect 1 /
     * #873 family 3, ADR-0065 / ADR-0079 §Decision 4): the NAME->link demux table, each child's
     * receive context, the bus token caches, the bound-path scratch and the pending index's
     * chunks past the first (RFC-0030 §10.2) — the library holds no buffer of its own. A bounded
     * node injects a @ref mem::pool_source_t over its static slab (one slab, whole stack — ADR-0039
     * §2); the default (null) is the bound graph's net source (@ref graph::graph_t::net_source),
     * which is its injected root, else the process net sub-pool (the static arena on an MCU build).
     * Must outlive the router, and must be thread-safe: several transport receive threads draw from
     * it. A remote subscription's retained
     * segment is drawn from it too when no @p retained is injected (#2875); that segment lives in
     * the graph, so this source must also outlive the graph's subscriptions.
     *
     * This plane used to be a `%std::pmr::memory_resource*`. It could not stay one: a pmr resource
     * cannot report exhaustion by value, so on the shipping `-fno-exceptions` profile a peer-driven
     * allocation against an aborting `heap_resource_t` rebooted the node. A call site that passed
     * its OWN resource — a node whose graph and router historically shared one pmr arena —
     * migrates by pointing @ref mem::pool_source_t's SPAN CONSTRUCTOR at the same storage
     * that resource was partitioning (#1493). It must NOT reach for the adapter that shape invites,
     * a `block_source_t` wrapping the pmr resource: that wrapper's `try_alloc` cannot answer
     * `nullptr`, so it reinstates the very abort this parameter change removed. @ref
     * mem::block_source_t's warning carries the full reasoning, including why a budget-tracking
     * variant is declined too. Split from @p rx deliberately (ADR-0079's per-plane default): @p rx
     * is per-frame decode scratch, while link state is LONG-LIVED.
     */
    mem::block_source_t* link_src = nullptr;

    /**
     * @brief The nothrow source the TERMINUS ARENA draws from (#588). Split from @p link_src
     * because the arena is built from a peer's frame, on the RX path, behind no ACL: a
     * `std::pmr::memory_resource` cannot report exhaustion by value, so on `-fno-exceptions` its
     * only failure mode is `abort()`. Drawing the arena from a @ref mem::block_source_t instead
     * makes an over-large frame a `TLV_NESTING_TOO_DEEP` refusal, counted as `arena_dropped` and
     * answered with an addressed `STATUS{BACKPRESSURE}` that draws from no source at all (#1612).
     * The default (null) is the bound graph's @ref graph::graph_t::net_source, as for
     * @p link_src. Must outlive the router.
     */
    mem::block_source_t* rx = nullptr;

    /**
     * @brief The byte backend EVERY rope flatten on the router's forward AND terminus paths draws
     * its owned `segment` from — the router's own (#730): the cold bus-name rejection flatten and
     * the reply endpoint's flatten of a multi-link reply write; PLUS the terminus resolver's
     * rope-tier flattens one call below `resolve_terminus_rope` (#766) — `view_node::ensure_cache`
     * (the per-node contiguous span every `wire()`/`body()` read of a multi-link TLV materializes)
     * and `view_node::own_wire` (the ADR-0053 ⑤ ownership flatten) — which the router reaches by
     * passing this pointer straight to its @ref graph::op_resolver_t. Until #766 the terminus half
     * drew from the global heap, so a fragmented request from a peer escaped the bound; the honest
     * sentence now is that all rope flattens on the forward and terminus paths draw from the
     * injected seam. Since #801 that sentence covers the SPAN-tier terminus too:
     * `arena_node::own_wire`, the ADR-0041 §2 ownership copy a span-delivered request takes, is
     * this backend's as well — so the MCU terminus (a synchronous CAN/UART child delivers spans,
     * not ropes) no longer escapes the bound on its ordinary WRITE. Still NOT every allocation the
     * router path makes: the reply head segment and the arena are their own injections (@p egress
     * and @p rx) — the head drew from `view::heap_alloc`'s global heap until #795 gave it @p
     * egress below, which is the reading #730 was filed about. Split from @p rx because these are
     * BYTE buffers with cache hooks and an owning refcount (a @ref mem::mem_backend_t), not the
     * arena's raw blocks — the same split `graph_t` makes between its `ctl` and its
     * `value_backend` (ADR-0060). Until #730 all of them took @ref mem::heap_backend by default,
     * so a bounded node's memory bound did NOT cover them; now a node that points this at its own
     * slab bounds them all, and every flatten failure is answered by value — the forward-path
     * frame is dropped (never stored empty), and a refused terminus flatten answers an addressed
     * reply write carrying `ERROR{BACKPRESSURE}` (or, when the refusal hit the reply's own route
     * bytes, a drop).
     *
     * An injected @p flat MUST be thread-safe, with the same force `graph_t` requires of its
     * `value_backend` (ADR-0060 §2) — and for the same two reasons, both of which hold here. Three
     * of the four sites run on a transport child's RECEIVE thread and several children receive
     * concurrently; the fourth runs on the WRITER thread inside the remote-delivery fan-out. And
     * the `segment` this backend hands out self-routes its reclaim on whichever thread drops the
     * last reference, which is not in general the thread that allocated it. The default
     * `heap_backend()` already is thread-safe. A bare @ref mem::pool_t is NOT — its free list is a
     * plain `std::size_t` head and count with no lock and no atomic, so two receive threads can be
     * handed the same slot — and must be composed with the target's arch-selected synchronisation
     * before injection: `mem::synchronized_pool_t<>` guards it with the build's one reader
     * guard — the host `mutex_guard_t`, or `tr::mem::critical_pool_t`'s interrupt-masked
     * `critical_guard_t` on an MCU. A bounded node points this at the same slab as @p link_src /
     * @p rx only through such a composition. The default (null) is the bound graph's net
     * backend (@ref graph::graph_t::net_backend), which is a backend over its injected root,
     * else the process net sub-pool's. Must outlive the router.
     */
    mem::mem_backend_t* flat = nullptr;

    /**
     * @brief The byte backend the terminus reply write's egress-construction segments draw from
     * (#795, ADR-0074): the reply head (peer-driven size — the swapped route bytes plus the inline
     * tail). It is the last *reply-egress* byte source that escaped a bounded node's slab (both
     * folded READs' POINT headers — the composed root's and the `":children"` listing's — are
     * payload framing and draw from the graph's own `value_backend` seam instead: #831, closed) —
     * the head was hard-wired to `view::heap_alloc`'s global heap, one allocation on every reply,
     * peer-drivable and pre-auth reachable (the denied path builds a head too). A DEDICATED
     * injection, deliberately NOT folded into @p flat: @p flat is documented and sized against
     * FLATTEN (payload) bytes, and a reply head is egress construction sized against ROUTE bytes,
     * so widening @p flat's contract would silently re-scope a slab deployments already set for
     * flattens (a node could begin refusing replies it used to send). Passed straight to the @ref
     * graph::op_resolver_t. The default (null) is the bound graph's @ref
     * graph::graph_t::net_backend, as for @p flat. A refusal degrades through the same empty-rope →
     * `or_backpressure` → addressed `STATUS{BACKPRESSURE}` path OOM already takes — answered by
     * value, never an abort. MUST be thread-safe on the same terms as
     * @p flat. Must outlive the router.
     */
    mem::mem_backend_t* egress = nullptr;

    /**
     * @brief The backend for what a REMOTE SUBSCRIBE keeps for the LIFE OF THE SUBSCRIPTION — the
     * source `SUBSCRIBER` TLV, "the ONE route copy of the subscription's life" (ADR-0041 §2) and
     * the completed reverse chain, together ONE segment the edge keeps three windows into (#2875).
     * A DEDICATED injection for the reason @p egress is one: @p flat is documented and sized
     * against per-operation FLATTEN bytes, and this block is neither per-operation nor a flatten.
     * Its live set is the SUBSCRIPTION POPULATION, so a host that size-classes @p flat would find
     * the classes filled by a set that never returns and nothing left for the churn they were cut
     * for — the classes stop working exactly when a client is attached (#1610).
     *
     * DEFAULTS TO NULL, meaning @p link_src, through a `mem::detached_source_backend_t` the
     * router keeps over it: the router's long-lived link plane, which a peer's subscription is
     * long-lived link state of. Each segment names the source in its own block, so it may outlive
     * the router. A node that bounds @p link_src therefore bounds
     * its subscriptions too, and its census counts them (#2875). A host that injects this plane
     * can send the block to a plain heap arm instead: one alloc and one free per subscription is
     * not churn and wants no class.
     *
     * Sized against the subscription population, NOT a concurrency factor. Exhaustion is answered
     * by value — a `BACKPRESSURE` on the subscribe, which simply does not bind. MUST be thread-
     * safe on the same terms as @p flat: the segment goes back on whichever thread drops the
     * subscription's last window. An injected one must outlive every segment it serves, which
     * may be longer than the router: a subscription lives in the graph.
     */
    mem::mem_backend_t* retained = nullptr;
};

/**
 * @brief A session-anchor id (`:<mount>/<peer>`) in a fixed buffer — what
 *        @ref fwd_router_t::session_anchor_id returns (#1779).
 *
 * Bounded by the one packed segment record the anchor key is stored as, so it never needs
 * an allocation. Reads as a `std::string_view`; an id that would not fit reads EMPTY.
 */
struct session_anchor_id_t {
    std::array<char, wire::kPackedSegMaxBytes> bytes{}; /**< @brief The id's characters. */
    std::size_t len = 0;                                /**< @brief How many are used. */
    /** @brief The id; empty ⇔ it did not fit one segment record. */
    [[nodiscard]] std::string_view view() const noexcept { return {bytes.data(), len}; }
    /** @brief Implicit, so the id passes wherever a `std::string_view` is taken. */
    // NOLINTNEXTLINE(google-explicit-constructor)
    operator std::string_view() const noexcept { return view(); }
};

/**
 * @brief A stateless hop-by-hop FWD forwarder (RFC-0004 §A/§B, ADR-0035 slice 3).
 *
 * Wires a local @ref graph::graph_t (terminus op resolution, via an internal
 * @ref graph::op_resolver_t) to a set of named transport children. Configure the
 * children before frames flow; thereafter @ref on_frame
 * fires on the transports' receive threads — possibly several concurrently — and
 * holds no mutable routing state, so no per-request locking is required.
 */
class fwd_router_t {
   public:
    /**
     * @brief Bind to the local @p graph; terminus ops resolve against it.
     *
     * Also installs the graph's remote-delivery sink (#136): a write to a vertex with a
     * remote subscriber fans out a `FWD{WRITE}` back over the subscriber's link. The sink captures
     * `this`, so the router must outlive @p graph's use — the same lifetime the held `graph_`
     * reference already requires.
     *
     * @param graph The node's local graph.
     * @param epoch This boot's epoch (@ref boot_epoch_t): it MUST differ across boots.
     * @param planes The router's allocation planes (@ref router_planes_t); every member left
     *               null takes @p graph's net plane (#3486). Each must outlive the router.
     */
    fwd_router_t(graph::graph_t& graph, boot_epoch_t epoch, const router_planes_t& planes = {})
        : fwd_router_t(
              graph, epoch,
              {.link_src = planes.link_src != nullptr ? planes.link_src : &graph.net_source(),
               .rx = planes.rx != nullptr ? planes.rx : &graph.net_source(),
               .flat = planes.flat != nullptr ? planes.flat : &graph.net_backend(),
               .egress = planes.egress != nullptr ? planes.egress : &graph.net_backend(),
               .retained = planes.retained},
              bound_planes_t{}) {
        // The captureless {fn, ctx} pair the ADR-0047 doctrine prescribes (#1049) — the same
        // shape as `on_reverse_ref` below. The graph publishes it through a `sink_slot_t`,
        // so `this` must outlive every write that can still reach the producer fan-out;
        // constructing a router against a graph that is ALREADY serving frames is
        // unsupported, which is what `configure_` in the verb's name says.
        // The responder's reverse-element seam (RFC-0029 §7.1): the resolver's
        // remote-subscribe arm asks for THIS node's reference to the connection vertex a
        // subscribe arrived on — the transport plane's mapping, so it is
        // injected here as the captureless {fn, ctx} pair the ADR-0047 doctrine prescribes.
        resolver_.on_reverse_ref(
            [](void* ctx,
               std::string_view inbound_link) -> std::optional<wire::path_ref_element_t> {
                return static_cast<fwd_router_t*>(ctx)->hop_mint(inbound_link, nullptr);
            },
            this);
        // The terminus SUBJECT seam (#375 Part 2 / #1266): the resolver carries the frame's
        // opaque `peer_handle_t` but only the transport plane can say what peer it names, so
        // the derivation is injected through the same captureless {fn, ctx} pair. Installed
        // unconditionally and costing nothing until a link actually mints a per-peer subject
        // — with none, the thunk answers empty and the resolver keeps the inbound link name.
        resolver_.on_peer_subject(&fwd_router_t::peer_subject_thunk, this);
        // The terminus LINK-TOKEN seam (#1266 / #1417), installed beside the subject one and
        // for the mirror-image reason: only the transport plane knows which link a frame's
        // handle belongs to, and only it has somewhere to CACHE the graph's answer. Asked
        // lazily, at a remote subscribe and nowhere else, so an ordinary read or write
        // frame never touches it.
        resolver_.on_link_id(&fwd_router_t::link_id_of, this);
        // The wire `:subscribers[]` door's target descent (RFC-0021, #491): a SUBSCRIBER's
        // PATH child is an address in THIS node's frame, so deciding whether it leaves the
        // node is a mount question — the transport plane's, which L4 cannot name. Installed
        // here, through the same captureless {fn, ctx} pair, so a node that HAS a transport
        // plane resolves mount-path targets and one that does not cannot.
        // The graph's four TRANSPORT-PLANE seams, each installed in its own slot (#2239), so
        // the application's seams (subject, subscription observer) are never touched and an
        // application that installs one later never unplugs these. Each is the captureless
        // {fn, ctx} pair the ADR-0047 doctrine prescribes (#1049), published through a
        // `sink_slot_t`; `~fwd_router_t` clears all four if they are still this router's, so
        // a write after the router is gone finds no sink. `this` must still outlive every
        // dispatch already in flight; constructing a router against a graph that is ALREADY
        // serving frames is unsupported.
        //  - remote_delivery (#136): a write to a vertex with a remote subscriber fans out
        //    over the subscriber's link.
        //  - wire_target (RFC-0021, #491): a SUBSCRIBER's PATH child is an address in THIS
        //    node's frame, so deciding whether it leaves the node is a mount question — the
        //    transport plane's, which L4 cannot name.
        //  - stats_sampler (RFC-0010 Amendment 2, #1503): the router / per-link
        //    counters live on this side of the L4<->net-plane seam, so the router registers a
        //    sampler UP rather than L4 reaching DOWN.
        graph_.set_hook(
            &graph::graph_hooks_t::remote_delivery,
            {[](void* ctx, const graph::remote_delivery_t& sub, const graph::value_t& value) {
                 static_cast<fwd_router_t*>(ctx)->deliver_remote(sub, value);
             },
             this});
        graph_.set_hook(
            &graph::graph_hooks_t::wire_target,
            {[](void* ctx, std::span<const std::byte> key) -> graph::wire_target_split_t {
                 return static_cast<fwd_router_t*>(ctx)->split_subscriber_target(key);
             },
             this});
        graph_.set_hook(&graph::graph_hooks_t::stats_sampler,
                        {&fwd_router_t::stats_sampler_thunk, this});
        //  - door (RFC-0030 §6.1): which connection vertex is a door, and to which link, is
        //    this router's binding, so a host-API call that misses locally asks here.
        graph_.set_hook(&graph::graph_hooks_t::door,
                        {[](void* ctx, const graph::door_request_t& req) -> graph::result_t<bool> {
                             return static_cast<fwd_router_t*>(ctx)->door(req);
                         },
                         this});
        //  - link_name (#1941): an edge stores its link as a pair, and the session seam
        //    (#1841) still names a session. A build without that seam stores nothing for it.
        graph_.set_hook(&graph::graph_hooks_t::link_name,
                        {[](void* ctx, graph::link_pair_t link, std::span<char> scratch) {
                             return static_cast<const fwd_router_t*>(ctx)->link_name_of(link,
                                                                                        scratch);
                         },
                         this});
        //  - peer_names (#3513): the names sessions keep across connections are the net plane's,
        //    and a permanent edge is stored on one. A build without them stores nothing for it.
        if constexpr (kNames)
            graph_.set_hook(&graph::graph_hooks_t::peer_names, {names_seam(), this});
    }

    /**
     * @brief A router with no boot epoch, for a build that opted out
     * (`config_t::kBootEpochOptOut`): every boot uses epoch 0, which breaks RFC-0030 §9.1's MUST
     * (see the option).
     */
    template <class Cfg = graph::config_t>
        requires(Cfg::kBootEpochOptOut)
    explicit fwd_router_t(graph::graph_t& graph, const router_planes_t& planes = {})
        : fwd_router_t(graph, boot_epoch_t{0}, planes) {}

    /**
     * @brief Answer nothing more: clear the graph seams this router installed (#2239), then end
     *        every request still pending in this router's index (RFC-0030 §9.4 teardown): each
     *        `graph::pending_t` is disarmed, and no sink runs.
     */
    ~fwd_router_t();

    fwd_router_t(const fwd_router_t&) = delete;
    fwd_router_t& operator=(const fwd_router_t&) = delete;

    /**
     * @brief Requests through this node's door that ended because their link went down (#3698,
     *        RFC-0030 §9.4): the link or the connection the request left by went down, or was
     *        removed, before its reply came. Each one's pending handle ended with
     *        `TRANSPORT_DOWN`. Monotonic and relaxed (`cpp/core/STYLE.md`
     *        §Introspection).
     */
    [[nodiscard]] std::size_t origin_link_downs() const noexcept {
        return origin_link_down_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Terminus replies whose egress link was found by NAME rather than taken from the
     *        receive context the request arrived on (#1709).
     *
     * A request that arrives through a point-to-point child's receiver is answered through
     * that child's link directly, and never moves this counter. It moves only where a name is
     * all the router has: a BUS frame, whose inbound name is the sending peer's and resolves
     * through ADR-0044's peer fallback, and a frame pushed through the public by-name
     * @ref on_frame door, which carries no receive context. A count that grows on a
     * deployment with no bus children and no by-name ingress is a defect, never a correctness
     * one. Monotonic and relaxed (`cpp/core/STYLE.md` §Introspection).
     */
    [[nodiscard]] std::size_t reply_name_lookups() const noexcept {
        return reply_name_lookups_.load(std::memory_order_relaxed);
    }

    /**
     * @brief One snapshot of this router's counted cold-path drops (#1503 step 3).
     *
     * See @ref router_stats_t for what each field means and why the drops are counted HERE
     * rather than in the graph's delivery-drop counters. Snapshot coherence is the
     * `cpp/core/STYLE.md` §Introspection clause: six relaxed loads, so use the difference
     * between two snapshots, never the instant.
     */
    [[nodiscard]] router_stats_t drop_stats() const noexcept {
        return {.flatten_dropped = flatten_dropped_.load(std::memory_order_relaxed),
                .forward_iov_dropped = forward_iov_dropped_.load(std::memory_order_relaxed),
                .arena_dropped = arena_dropped_.load(std::memory_order_relaxed),
                .assemble_dropped = assemble_dropped_.load(std::memory_order_relaxed),
                .reply_iov_dropped = reply_iov_dropped_.load(std::memory_order_relaxed),
                .delivery_iov_dropped = delivery_iov_dropped_.load(std::memory_order_relaxed),
                .malformed_rx = malformed_rx_.load(std::memory_order_relaxed),
                .retired_rx = retired_rx_.load(std::memory_order_relaxed),
                .door_refused = door_refused_.load(std::memory_order_relaxed),
                .reply_arrival_dropped = reply_arrival_dropped_.load(std::memory_order_relaxed),
                .reply_unmatched = reply_unmatched_.load(std::memory_order_relaxed)};
    }

    /**
     * @name The four injected seams, exposed
     *
     * A host that injected a seam already holds it; a host that took a DEFAULT (the
     * process-wide heap source / backend) could not reach it at all, so it could not read
     * the `stats()` #1503 step 2 put on `mem::block_source_t`. These mirror
     * `graph_t::control_source` — a reference, never null, never owned, and
     * observation only — nothing in the library reads its own seams back through them.
     *
     * Per-seam, never aggregated (ADR-0079): there is deliberately no combined census here.
     * @{
     */
    /** @brief The source the router's long-lived link state draws from (@ref
     * router_planes_t::link_src). */
    [[nodiscard]] mem::block_source_t& link_source() const noexcept { return *link_src_; }
    /** @brief The DEFAULT terminus-arena / rx-scratch source. A child that carries its own
     *         (ADR-0067 §3) is not reported here — that one is the child's. */
    [[nodiscard]] mem::block_source_t& rx_source() const noexcept { return *rx_; }
    /** @brief The byte backend every rope flatten this router performs draws from (#730). */
    [[nodiscard]] mem::mem_backend_t& flatten_backend() const noexcept { return *flat_; }
    /** @brief The byte backend the terminus reply head draws from (#795). */
    [[nodiscard]] mem::mem_backend_t& egress_backend() const noexcept { return *egress_; }
    /** @} */

    /**
     * @brief Register a named transport-child vertex (ADR-0027) at its EXISTING connection
     *        vertex.
     *
     * @p name is the mount RUN by which THIS node addresses @p link — both the leading
     * `dst` segments that route onward through @p link, and the run prepended to `src`
     * when a frame arrives on @p link (the way back).
     *
     * **A link cannot exist without its connection vertex (#1940).** The vertex keyed by
     * @p name must already be registered in the router's graph; it is the door every address
     * spelling reaches the link through and is gated at (RFC-0029 §6, §6.4). A mount with no
     * vertex is REFUSED, by value, with nothing registered — so "no connection vertex" always
     * means "no route". `transport_vertex_t::make_connection` registers the vertex first;
     * @ref attach_link registers both for a link wired by hand.
     * Installs a receiver on @p link that funnels each inbound frame to
     * `on_frame(name, ...)`. Call once per link, during setup (before frames flow).
     *
     * Installs the receiver matching the link's capability (ADR-0042 §1, ropes
     * per ADR-0053): an owning link (`link.delivers_ropes()`) gets a rope
     * receiver whose frame funnels through the SAME routing (the forward hop
     * stays span-based zero-heap; the refcounts ride only to the terminus);
     * every other link keeps the borrowed-span receiver unchanged.
     *
     * **@p name may have ANY number of segments** — `"up"`, `"ws-server/up"`, the RFC-0014
     * mount `"net/<module>/<name>"`, or something far deeper. The 1..3 bound is GONE (#523):
     * the mount descent no longer tries key widths from a compile-time constant downward, it
     * makes ONE pass over the registry and matches each slot against the prefix of that slot's
     * own width. Mount width is therefore bounded by the path-depth budget every address
     * spends from, and by nothing else — there is no constant to raise.
     *
     * The one thing still refused, and now refused ALWAYS rather than in debug builds only, is
     * a name **no address could ever name**: empty, containing an empty or over-long segment,
     * or wider than `graph::kMaxSegments` (a `dst` cannot carry that many segments, so nothing
     * could ever prefix-match it). Such a name used to append a slot that `size()` and
     * `live_size()` reported as a healthy child while every forward to it missed and fell through
     * to the terminus with no error anywhere — the #516 failure shape, one layer up.
     *
     * **A NAME owns exactly one receiver ctx, for the router's life (#884).** Registering a
     * name that already has one — a re-add after @ref remove_child, or a duplicate add of a
     * live name — REBINDS that ctx rather than appending a second, the same one-slot-per-name
     * rule @ref child_registry_t::add follows and for the same two reasons. A second ctx would
     * shadow the first on every name-keyed lookup (which returns the FIRST match, so the DEAD
     * one), and churn on a stable name set would grow the published chain without bound.
     *
     * @param name This node's local mount name for the link (e.g. "up", "ws-server/up").
     * @param link The transport carrying the next/previous hop.
     * @param rx   Optional per-child failable-block source; null uses the router's. Give
     *             each child its OWN when injecting a bounded one — see ADR-0067 3
     *             for why sharing one across receive threads is the wrong shape. Recorded
     *             on the child's receive context, not on the link (#1941).
     * @param kind The link's transport-catalog `(kind, role)` (#1650), which every write this
     *             child carries presents to the target's admission filter and handler as
     *             `graph::write_ctx_t::link`. Copied and interned here, ONCE per
     *             registration, and the interned record kept on the child's receive context,
     *             so a frame carries a pointer and pays no lookup;
     *             an empty `kind.kind` (the default) registers a link with no catalog
     *             identity, whose writes present a null `link`. `transport_vertex_t` passes
     *             its connection's declared pair.
     * @return false ⇔ @p name is unaddressable, has no connection vertex, or the registry
     *         could not grow — in every case NOTHING was registered.
     *
     * `[[nodiscard]]` since #892, and the reason it was NOT is worth recording because it was
     * wrong in a way that shipped a bug. The attribute was declined on the ground that "every
     * existing call site registers a name it composed itself, so it stays correct ignoring
     * it" — true of the *unaddressable-name* half, and false of the other half the return
     * value also carries. `child_registry_t::add` returns false when the table could not grow,
     * which no composed name can rule out; `make_connection` discarded exactly that and minted
     * a connection published UP but resolvable by no `dst` (#930). With the attribute, that
     * bug is a compile error rather than a silent ghost.
     *
     * A caller that genuinely cannot act on the failure writes `(void)` and says so. That is
     * the point of the attribute: it does not forbid ignoring the result, it makes ignoring it
     * a deliberate, greppable act instead of the default.
     *
     * The router's own registration state — the receiver ctx, a bus mount's token cache and
     * an interned link kind — is drawn from the link plane's source (`router_planes_t::
     * link_src`, the net sub-pool by default; #1779). A refusal there is the same `false`,
     * with nothing registered.
     */
    [[nodiscard]] bool add_child(std::string_view name, transport_t& link,
                                 mem::block_source_t* rx = nullptr, link_kind_t kind = {});

    /**
     * @brief Register @p link together with its connection vertex — the one helper for a
     *        link wired by hand (tests, SDK hosts, examples; #1940).
     *
     * Registers a plain `STORED_VALUE` vertex keyed by @p name, unless one is already
     * registered there (a vertex the caller made first, to carry an `:acl`, is used as it is),
     * then @ref add_child with the remaining arguments. A refused @ref add_child retires the
     * vertex this call registered, so a `false` leaves the graph as it found it.
     *
     * The production wiring is `transport_vertex_t::make_connection`, which registers its own
     * vertex (with the bus `:children` seam) before @ref add_child; this helper is for the
     * code that used to call @ref add_child with no vertex at all.
     *
     * Defined here, inline, so it is emitted only where it is called: the MCU archive, whose
     * wiring is `make_connection`, carries none of it (the no-heap link check, #1783).
     *
     * @return @ref add_child's verdict. A name with no mount run, which @ref add_child refuses,
     *         is refused before it is asked.
     */
    [[nodiscard]] bool attach_link(std::string_view name, transport_t& link,
                                   mem::block_source_t* rx = nullptr, link_kind_t kind = {}) {
        // The vertex's key is the mount's packed run, the same bytes `add_child` finds it by,
        // spelled into control-plane scratch from the link plane's source (#1779) and released
        // before returning. A name with no run keys nothing and `add_child` would refuse it, so
        // it is refused here, before a block is drawn or written.
        const std::size_t n = child_registry_t::encode_mount_name(name, nullptr);
        if (n == 0) return false;
        auto* const key = static_cast<std::byte*>(link_src_->try_alloc(n + 1, 1));
        if (key == nullptr) return false;
        (void)child_registry_t::encode_mount_name(name, key);
        // `PATH_IN_USE` is the caller's own vertex, which is used as it is and never retired here.
        const graph::result_t<graph::vertex_handle_t> made = graph_.register_vertex_key(
            std::span<const std::byte>(key, n), graph::role_t::STORED_VALUE);
        link_src_->release(key, n + 1, 1);
        if (add_child(name, link, rx, kind)) return true;
        if (made) (void)graph_.retire(*made);
        return false;
    }

    /**
     * @brief Un-register child @p name — it stops resolving, and its routing state goes.
     *
     * The teardown counterpart of @ref add_child (#494). Tombstones the registry entry
     * (@ref child_registry_t::erase) and then runs the full @ref link_down eviction, so
     * the subscriber edges bound to the name leave with it. On a bus mount every session that
     * still holds a slot leaves first, through the departure its link would have announced,
     * so the edges, pending requests, index entries and anchors filed under each session's own
     * name go too.
     *
     * **This is removal, not departure.** @ref link_down alone is the right hook for a
     * link that merely dropped: under RFC-0014 a DIAL connection's *vertex* outlives its
     * *socket* and self-heals, so evicting its registry entry on a down notification
     * would permanently unroute a link that is only reconnecting. Call this one when the
     * connection itself is gone — and call it BEFORE destroying the `transport_t`, so no
     * NEW forward resolves it.
     *
     * **The link must outlive the call by a grace point.** A forward that resolved the child
     * just before this call may still be inside the link's `send` when it returns, so the
     * caller must not destroy the link yet. Every way into a child link is bracketed
     * (`frame_scope_t`), so the grace point is the graph's: hand the destruction to
     * `graph_t::park_release` after this call, and the first `graph_t::collect()` that no
     * frame open now is still inside runs it. @ref transport_t::shut_down stops the link
     * at once without destroying it. `tr::net::transport_vertex_t` does exactly this for the
     * links it owns; a link the app wired here itself is the app's to keep.
     *
     * The child's receiver ctx is TOMBSTONED, not unlinked (#884): it stays on the published
     * chain — a lock-free reader may be walking it right now — but stops answering every
     * name-keyed and slot-keyed lookup, and a later @ref add_child of the same name revives it
     * in place. That is what keeps `hop_mint` off the dead context after a
     * re-add, and what keeps create/remove churn on a stable name set from growing the chain.
     *
     * **A removal ends the tenancy for the pair form too** (RFC-0029 §8.2 rule 1). A
     * point-to-point child's connection vertex is restamped (`graph_t::restamp`) after the
     * tombstone, so a PAIR minted for it before this call is refused `NOT_FOUND` even when
     * a same-named @ref add_child keeps the vertex. A handle to that vertex kept across the
     * call is stale: every door that resolves it answers `NOT_FOUND`, and `graph_t::retire`
     * of it succeeds and retires nothing, so find the vertex again by its path first.
     * @param name The child's registered NAME.
     * @return true if @p name named a live child, false if it named none.
     */
    bool remove_child(std::string_view name);

    /** @brief A child link's connection came up (@p up) or went down, by its mount name. */
    using link_edge_fn_t = void (*)(void* ctx, std::string_view name, bool up);

    /**
     * @brief Install the one observer of every child link's up and down (#2857), or clear
     *        it with null: the owner that publishes each connection's state hears the edges
     *        the router's own notifier receives, with no lock held.
     *
     * One per router, not per child: the owner resolves the connection by @p name. A down
     * reaches it after the router's own departure eviction.
     */
    void set_link_edge_observer(link_edge_fn_t fn, void* ctx) noexcept {
        edge_ctx_.store(ctx, std::memory_order_relaxed);
        edge_fn_.store(fn, std::memory_order_release);
    }

    /**
     * @brief Split a subscriber target key at the mount it routes through (RFC-0021 §4.B) —
     *        the descent every `:subscribers[]` door shares (#3447).
     *
     * The one place "does this target leave this node, and over which link" is decided, so
     * the owner's own subscribe and its wire twin (#491) cannot drift. Runs the ADR-0061 strip-K
     * descent over the child registry, exactly as the forward path resolves a frame's `dst`.
     *
     * @param key The target's canonical key — concatenated `NAME` records. Its bytes must
     *            outlive the returned split, whose `residual` borrows from them.
     * @return `{}` (empty link, not unroutable) ⇔ NO mount matched — the target names
     *         something this node terminates; `unroutable` ⇔ a mount was named but no
     *         directed delivery can be bound through it; otherwise the mount's registry NAME
     *         and the residual below it.
     */
    [[nodiscard]] graph::wire_target_split_t split_subscriber_target(
        std::span<const std::byte> key) const;

    // -- link departure: what the routing plane holds against a link that left ----------

    /**
     * @brief The link-departure hook (RFC-0009 §D extended to peer departure): evict
     *        everything the routing plane holds against a link that just died.
     *
     * Two halves, in order: `graph_t::evict_link_edges(link_name)` deactivates and
     * reclaims every subscriber edge whose stored link is @p link_name (write fan-outs
     * stop addressing the dead session, and its ~90 B/edge of route/link/caller state is
     * released — the C6's measured ~27 KB/browser-session leak), then every request this
     * node's door sent over it that is still pending ends with `TRANSPORT_DOWN` (RFC-0030 §9.4).
     *
     * `add_child` installs this automatically behind every child's departure notifier
     * (`transport_t::set_link_state_notifier` with the child's registered NAME; the bus facet's
     * `bus_link_t::set_peer_down_notifier` with the departed PEER's name — the same name
     * inbound frames were tagged with, hence the name subscriber edges stored). A host
     * that learns of a departure out-of-band (its own session manager) may call it
     * directly; calling it for a live or unknown link is safe (eviction of nothing is a
     * no-op). Edges name their link by PAIR (#1941), so this by-name door evicts the edges of
     * the registered child @p link_name names; a bus PEER's edges leave through the bus's
     * own peer-down seam, which holds the peer's handle, or through the by-handle overload.
     *
     * Runs on the calling thread (typically a transport receive/close thread) and takes
     * graph locks — callers must hold no transport-internal locks (the
     * `set_link_state_notifier` calling discipline).
     * @param link_name The routing plane's inbound NAME for the departed link/peer.
     */
    void link_down(std::string_view link_name);

    /**
     * @brief The by-HANDLE door for one bus peer's departure (#2237): what the bus's own
     *        peer-down seam runs, for an application that learned of it some other way.
     *
     * An announce-census bus (the CAN binding) never sees a peer leave, so it never fires
     * `bus_link_t::set_peer_down_notifier`, and @ref link_down by name reaches only a
     * registered child's edges. Here the application names the bus mount @p link_name and
     * the peer's @p peer handle, and the router runs that peer's departure: it evicts every
     * edge filed under the peer, ends every request this node's door sent to it, retires the
     * peer's session anchor if the peer still holds its slot, and drops its cached link token. A
     * CAN peer's handle is
     * `{node id, can_transport_t::kAnnouncedPeerGeneration}`, the one its frames arrive under.
     *
     * Calling it for a peer that already left, or never subscribed, evicts nothing and is
     * safe. The calling discipline is @ref link_down's: callers hold no transport-internal
     * locks.
     * @return The number of subscriber edges this call reclaimed (#2591), summed over the
     *         graph: the count the eviction itself reports, so a ghost-session sweep learns what
     *         each departure freed without walking the edges again. 0 when no live child is
     *         named @p link_name, it has no bus facet, @p peer is not a handle that bus mints,
     *         or the peer had no edges left to reclaim (a second call for the same peer).
     */
    std::size_t link_down(std::string_view link_name, peer_handle_t peer);

    /**
     * @brief Give a live session a LASTING name (RFC-0031 Amendment 1, #3513): the owner's half
     *        of `<link>/<peer>:name`.
     *
     * @p name becomes the session's name in effect, over the one its admission supplied. It is
     * the session's segment below the listener in every path this node spells, and the next
     * session given it takes over the `permanent` subscriptions made through it. The session
     * itself stays: its edges, its pending replies and `p<slot>~<gen>` go on working, and an
     * earlier lasting name stops resolving at once.
     *
     * Permanent subscriptions that wait for @p name resume. Where one of them and one of this
     * session deliver from one vertex to one target, the waiting one stays and the other ends.
     *
     * Whoever has a name gets the data that waits for it: give it only to a session whose device
     * the application has identified. Not from a graph callback, or under a transport's lock.
     *
     * @param link_name The listener's registered name (`net/<module>/<name>`).
     * @param peer      The session, by its lasting name or as `p<slot>~<gen>`.
     * @param name      One path segment of at most `kLastingNameChars` bytes, with no `~`.
     * @retval INVALID_PATH     @p name is not such a segment.
     * @retval PATH_IN_USE      Another live session of the listener has the name; it keeps it.
     * @retval NOT_FOUND        No such listener, or no such live session.
     * @retval SCHEMA_NOT_FOUND The link's peers are not sessions, or `config_t::kLastingNames`
     *                          is 0.
     * @retval BACKPRESSURE     No room for one more name, or for the walk; nothing changed.
     */
    [[nodiscard]] graph::result_t<void> name_peer(std::string_view link_name, std::string_view peer,
                                                  std::string_view name);

    /**
     * @brief This node's NAME for the link @p link names (#1941): its registry slot's name,
     *        or, for a bus peer under it, the bus's positional peer name.
     *
     * The edge stores its link as a pair, so a consumer that still keys by name asks here,
     * off the delivery path: the session seam's `RELEASE` (`graph::graph_hooks_t::link_name`)
     * and the link-hold count (`transport_vertex_t`). A peer's name may be formatted into
     * @p scratch (at least `kPeerNameChars`); the answer is borrowed for the call.
     * @retval {} @p link names no live slot.
     */
    [[nodiscard]] std::string_view link_name_of(graph::link_pair_t link,
                                                std::span<char> scratch) const;

    /**
     * @brief The node-scoped identity string of the session @p peer holds on bus mount
     *        @p mount — the key `graph_t::register_session_anchor` allocates against (#1223).
     *
     * Keyed by the peer's SLOT (`%session_slot_of`: `p<slot>~<gen>` anchors as `p<slot>`), so
     * one slot keeps ONE anchor however many sessions pass through it — the count is the slot
     * count (ADR-0044 amendment) — and the anchor's own retire generation tells its tenancies
     * apart. Which tenancy holds it is the mount's tenancy word for that slot
     * (`session_tenancy_t`): its session's peer handle, whose exact name the bus spells (#2234).
     *
     * Deliberately NOT a spellable address. It is `:<mount>/<slot>`, and both `:` and `/` are
     * among the seven characters `path::valid_segment` rejects, so the anchor's rendered key
     * is bytes no registered path in this graph can produce — the property that keeps an
     * anchor out of every listing, every descent and every sweep-set collision. Qualified by
     * the mount because two listeners each name their first session `p0`, and those are two
     * sessions.
     *
     * Exposed because it is what a test (and a later step's mint) needs in order to name the
     * anchor the router created; it is a pure function of its arguments and holds no state.
     *
     * Returned BY VALUE in a fixed buffer, with no allocation (#1779): the anchor key is ONE
     * packed segment record, so an id longer than `%wire::kPackedSegMaxBytes` could never be
     * stored anyway. Such an id comes back EMPTY, and the router anchors nothing for it.
     */
    [[nodiscard]] static session_anchor_id_t session_anchor_id(std::string_view mount,
                                                               std::string_view peer) noexcept;

    /**
     * @brief Sample one NET-PLANE `:stats` seam (RFC-0010 Amendment 2, #1503 residual).
     *
     * The body behind the sampler this router installs on the graph in its constructor;
     * public so an in-process supervisor can ask for the same block the wire door serves,
     * without re-deriving the seam vocabulary from the raw accessors.
     *
     * The classes, and the nouns each publishes:
     *
     * - `router.drops` — @ref drop_stats, all seven per-cause counters.
     * - `link.<child>` — one registered child, by its `child_registry_t` NAME (the same key
     *   as its `/net/<module>/<name>` connection vertex): `dropped_rx`, `malformed_rx`,
     *   `dropped_tx` from @ref transport_t::drop_stats, the kind's own nouns, and, when the
     *   READ budget is on, `read_budget_refused`: the refusals over the budget since the link
     *   was attached that it could not attribute to one of its sessions (#2890). A name that is
     *   not registered, or
     *   whose slot is a
     *   tombstone (a removed link), is NOT a seam — the caller gets `false`.
     *
     * @param seam_class The seam CLASS.
     * @param seam_name  The seam NAME within it.
     * @param out        Where to write the block, or `nullptr` to PROBE recognition only —
     *                   which is how the graph settles NAME validity above its READ gate
     *                   without sampling anything for a caller it will refuse.
     * @return `true` iff the spelling names a seam this router serves.
     */
    [[nodiscard]] bool sample_stats(std::string_view seam_class, std::string_view seam_name,
                                    graph::stats_block_t* out) const noexcept;

    /**
     * @brief Route one inbound FWD frame that arrived on child @p inbound_name.
     *
     * Forwards (dst-shrink + src-grow) toward a transport child, resolves+replies
     * for a local terminus, or hands a reply write to this node's reply endpoint. A
     * malformed or non-FWD frame is dropped. Never blocks on a downstream peer:
     * every transport write is nonblocking (#2252).
     *
     * Runs on the calling (transport RX) thread and takes graph and router locks — the
     * caller must hold no transport-internal locks across this call.
     *
     * @param inbound_name This node's NAME for the link the frame arrived on.
     * @param frame        The complete inbound FWD frame bytes (borrowed; consumed
     *                     before this call returns — sends happen inline).
     */
    void on_frame(std::string_view inbound_name, std::span<const std::byte> frame);

    /**
     * @brief Close the current READ run (#2774): every session starts the next one with no
     *        READs counted, and the census of sessions that READ starts at zero again.
     *
     * The application's clock drives the budget (`%graph::default_config_t::kReadBudget`): it
     * calls this from any task or timer on its own clock, e.g. every 100 ms; a starved idle
     * task stretches the run, and the budget with it. The library reads no clock.
     *
     * O(1) whatever the session count: a close is a compare-and-swap loop on one atomic word
     * that advances the run stamp by exactly one, takes no lock and touches no session, so it is
     * safe from any thread and from several closers at once, concurrently with READs on every
     * receive thread; the stamp never moves backwards. When the budget is off it does nothing, so
     * application code need not test the build.
     */
    void close_read_run() noexcept { read_run_.close(); }

    /** @brief The connection registry (test introspection — the shared demux table). A link
     *         it names is for identity checks: nothing here brackets a send on it, so send
     *         through `transport_vertex_t::with_link` instead. */
    [[nodiscard]] const child_registry_t& registry() const noexcept { return registry_; }

    /**
     * @brief How many receiver contexts this router holds (test introspection — the churn
     *        bound of #884): one per NAME ever registered, live or tombstoned.
     *
     * The twin of @ref child_registry_t::size, and asserted against for the same reason: it is
     * the length of the chain every name-keyed and slot-keyed lookup walks, so "create/remove
     * churn does not grow it" is a latency property as well as a memory one. Takes the control
     * lock, so it is a control-plane call — never a per-frame one.
     */
    [[nodiscard]] std::size_t receiver_ctx_count() const {
        const std::lock_guard ctl(ctl_m_);
        std::size_t n = 0;
        for (const child_rx_ctx_t* c = rx_head_.load(std::memory_order_relaxed); c != nullptr;
             c = c->next.load(std::memory_order_relaxed))
            ++n;
        return n;
    }

   private:
    // Test-only: hop_mint, session_tenant (#2413, the tenancy word in the bus token cache),
    // on_frame_rope.
    friend struct fwd_router_test_door_t;
    friend class graph::pending_t;  // `pending_t::cancel` disarms through `cancel`.

    /**
     * @brief The DOOR seam's body (`graph::graph_hooks_t::door`, RFC-0030 §6.1): send a host-API
     *        request whose path crosses a door straight to that door's link, as the frame the
     *        forward hop would have sent: `dst` below the door, `src` grown by nothing.
     *
     * The hop is the descent the forward path walks, over the key (`door_hop`), or for a
     * request that asks for no reply through a path object that learned its chain, the chain
     * itself (`chain_hop`): element 0 names the door and the rest is the `dst`, so the path
     * is neither parsed nor walked. Only the headers and the selector are written, on the stack
     * (a head past it is one head-sized segment from @ref router_planes_t::egress); `dst`, the
     * reply path and the payload's links go to the link's gathered send where they are. The
     * frame path is not re-entered, the door takes no lock, and for a payload of up to five links
     * nothing is drawn. The router keeps no buffer and no per-request state.
     *
     * An unacknowledged stream re-binds on the next acknowledged request: it is never answered,
     * so it cannot see the far side re-route, and its writes are dropped there until a reply
     * teaches the new chain. The library keeps no timer for this; an application that streams
     * unacknowledged writes sends one acknowledged write or read every N ms of its own clock.
     *
     * `src` is the record's reply path (RFC-0030 §8.2): the token its pending-index slot mints,
     * `~o` + boot epoch + slot + generation in hex (a reserved segment, never a vertex or a
     * mount), behind the record's `reply_to` when it has one (RFC-0021 Amendment 4). With no
     * record it is the empty `PATH`: no reply is asked for, at any hop (RFC-0030 §8.5). A caller
     * other than the local owner was judged by the graph before it asked (`graph::door_fn_t`).
     * Arming takes no lock: a slot is claimed by one compare-and-swap.
     *
     * @return As `graph::door_fn_t`.
     */
    [[nodiscard]] graph::result_t<bool> door(const graph::door_request_t& req);

    /** @brief End @p slot's request without waiting (`graph::pending_t::cancel`). */
    graph::pending_t::cancel_t cancel(graph::pending_t& slot) noexcept;

    /**
     * @brief This node's reply endpoint (RFC-0030 §8.1, §9.2): a WRITE whose `dst` ended in a
     *        reply token here. Matches it to the pending request it answers and ends that
     *        request with its outcome, teaching the request's path object the chain the reply's
     *        `PATH_REF_REVERSE` carries; anything else is dropped, counted in
     *        `reply_unmatched`. Emits nothing, ever.
     *
     * @param frame The whole reply frame, contiguous. @p frame_view owns it when the link
     *              delivered a view, so the payload is handed to the sink by reference;
     *              otherwise it is copied once into a segment of the flatten backend.
     * @param pre   What the ingress peek read of @p frame's leading headers, or null when it
     *              peeked other bytes (a flattened rope); then they are read here.
     * @param in    The pair of the link, and the session, it arrived on.
     * @param peer  The name of the link or the sending peer it arrived from (the inbound name).
     */
    void take_reply(std::span<const std::byte> frame, const view::view_t* frame_view,
                    const fwd_pre_t* pre, graph::link_pair_t in, std::string_view peer) noexcept;

    /**
     * @brief Where a door request leaves: the link, the session or connection its send names,
     *        and the `dst` the far side reads. No link and no `ends`: the path crosses no
     *        door.
     */
    struct door_hop_t {
        transport_t* link = nullptr;       /**< @brief The egress; null: no hop. */
        peer_handle_t to{};                /**< @brief Named by the send and kept by the record. */
        std::uint32_t conn = 0;            /**< @brief The door's connection vertex slot. */
        std::span<const std::byte> peer{}; /**< @brief On a bus with no sessions (CAN): the peer
                                                segment the request named; else empty. */
        std::span<const std::byte> dst{};  /**< @brief The `dst` body on the wire. */
        /** @brief Set when the door takes the request and ends it with this status, through the
         *         record's sink and with no frame: the door refuses the op, or its link is gone. */
        std::optional<graph::status_t> ends{};
    };
    /**
     * @brief The hop for @p key: the forward path's descent over the key's own records, with the
     *        forward path's gate at the door it reaches. A bus's own NAME, or a peer or lasting
     *        name no session holds, is the error `INVALID_PATH`, counted in `door_refused`; a
     *        door that refuses @p op (counted too), or whose link is gone, is a hop that
     *        `door_hop_t::ends` with `NOT_FOUND`.
     */
    [[nodiscard]] graph::result_t<door_hop_t> door_hop(std::span<const std::byte> key,
                                                       graph::fwd_op_t op);
    /**
     * @brief End @p rec, when there is one, with @p status through its sink, as the forward hop's
     *        refusal of a request this node sent did: no frame, no index slot. A record armed
     *        already is refused `BACKPRESSURE`.
     */
    [[nodiscard]] static graph::result_t<bool> end_at_door(graph::pending_t* rec,
                                                           graph::status_t status) noexcept;
    /**
     * @brief The hop the chain @p req's path object learned names (RFC-0030 §5.2), read into
     *        @p buf, which the hop's `dst` points into: element 0 dereferenced to its door, that
     *        door's gate for the op, and the rest as the `dst`. Only for a request that asks for
     *        no reply. No hop when there is no chain; when the door retired, refuses or is a
     *        bus's, the chain is dropped too.
     */
    [[nodiscard]] door_hop_t chain_hop(const graph::door_request_t& req,
                                       std::span<std::byte> buf) const;

    /** @brief End every pending request, running no sink: the router's teardown. */
    void end_all_pending() noexcept;

    /** @brief What a reply write carries, read off its frame. Defined in fwd_originate.cpp. */
    struct reply_write_t;
    /** @brief Read @p frame as a reply write; `nullopt` for any other frame (RFC-0030 §8.3,
     *         §9.2 conditions 1 and 4). @p seen is the ingress peek of @p frame, or null to peek
     *         here; @p spill is the payload walk's spill source. */
    [[nodiscard]] static std::optional<reply_write_t> read_reply_write(
        std::span<const std::byte> frame, const fwd_pre_t* seen,
        mem::block_source_t& spill) noexcept;
    /** @brief Null iff @p r answers @p rec: its reply path whole, from the peer its request
     *         named on a link with several, with a payload of the
     *         recorded op's shape (§9.2 conditions 1-3; the link and the connection are judged
     *         before the claim, off the slot). Otherwise the counter the drop goes to:
     *         `reply_arrival_dropped` for a reply from another peer, `reply_unmatched` for the
     *         rest. @p rec must be claimed. */
    [[nodiscard]] std::atomic<std::size_t>* mismatch(const graph::pending_t& rec,
                                                     const reply_write_t& r,
                                                     std::string_view peer) noexcept;
    /** @brief The PAIR this node gives for the door @p conn that a reply to @p rec arrived
     *         through, element 0 of the chain the reply teaches: the one @p rec's path object
     *         holds while it still names the door's tenancy (no lock), else minted; none for a
     *         bus door (a request sent to a session, @p to, or by name). @p buf is scratch for
     *         the held chain. */
    [[nodiscard]] std::optional<graph::vertex_slot_t> door_element(const graph::pending_t& rec,
                                                                   peer_handle_t to,
                                                                   std::uint32_t conn,
                                                                   std::span<std::byte> buf) const;
    /** @brief The connection @p door's link carries now (`transport_t::link_epoch`); not valid
     *         for no door, or a link whose connections have no epoch. */
    [[nodiscard]] static peer_handle_t link_epoch_of(
        const child_registry_t::child_t* door) noexcept {
        return door != nullptr && door->egress().link != nullptr ? door->egress().link->link_epoch()
                                                                 : peer_handle_t{};
    }
    /** @brief Reserve a pending-index slot for @p rec and mint its token; slot 0, unused, for a
     *         request with no record. `nullopt` when @p rec is armed already or the index is
     *         full. */
    [[nodiscard]] std::optional<std::uint32_t> reserve_for(graph::pending_t* rec) noexcept;
    /** @brief Give back the slot `reserve_for` reserved for @p rec; nothing for no record. */
    void unreserve(const graph::pending_t* rec, std::uint32_t slot) noexcept;
    /** @brief File @p rec, when there is one, under its reserved @p slot: record the request's
     *         egress, shape and path object, then publish it pending. @return false when a
     *         departure ran since the door read @p seen (`departures_`) before its hop: the
     *         request has then ended with `TRANSPORT_DOWN`, and nothing may be sent for it. */
    [[nodiscard]] bool arm(graph::pending_t* rec, const graph::door_request_t& req,
                           const door_hop_t& hop, std::uint32_t slot, std::uint32_t seen) noexcept;

    /**
     * @brief End, with `TRANSPORT_DOWN`, every pending request whose request left by @p link
     *        (RFC-0030 §9.4 link down): the link's connection vertex and, when @p link names
     *        one, the session. Runs each record's sink; each end is counted in
     *        @ref origin_link_downs.
     */
    void end_pending_on(graph::link_pair_t link) noexcept;

    /** @brief Tags the constructor whose @p planes are already resolved: none null but
     *         `retained`. */
    struct bound_planes_t {};

    /**
     * @brief Bind the members to resolved @p planes; the public constructor resolves them and
     *        installs the seams.
     */
    fwd_router_t(graph::graph_t& graph, boot_epoch_t epoch, const router_planes_t& planes,
                 bound_planes_t /*tag*/)
        : graph_(graph),
          // The terminus tier draws flatten from the SAME seam (#766), reply egress from
          // `egress` (#795), and subscription-scoped retention from `retained` (#1610), else
          // from the long-lived link plane (#2875).
          resolver_(graph, planes.flat, planes.egress,
                    planes.retained != nullptr ? planes.retained : &link_backend_),
          link_src_(planes.link_src),
          rx_(planes.rx),
          flat_(planes.flat),
          egress_(planes.egress),
          // The NAME->link demux table's chunks are long-lived control state whose high-water
          // mark is the count of DISTINCT link names ever registered, so they take the LINK
          // store rather than the per-frame `rx` one (#873 phase 1).
          registry_(*planes.link_src),
          link_backend_(*planes.link_src),
          epoch_(epoch.value) {}

    /**
     * @brief Brackets one inbound frame, or one origination, on this thread.
     *
     * Every way into a child link goes through one of these: the child receivers, the bus
     * notifiers, `on_frame`, `door`, `deliver_remote`,
     * and `link_down`. A link the transport plane
     * removes is parked on the graph at an epoch closed after it was unrouted
     * (`graph_t::park_release`), and `graph_t::collect()` frees it only once every bracket open at
     * that epoch has closed, so a removed link is never freed while a frame is inside it
     * (`transport_vertex_t::with_link` opens the same bracket). In every
     * build, under every ADR-0080 policy: the bracket is the QSBR domain's read side
     * (`%detail_qsbr::enter` / `leave`), whose nesting depth `fan_out`'s own bracket shares. The
     * outermost exit is a quiescent state (`graph_t::thread_quiescent`, a no-op unless
     * `reclaim_qsbr` is bound).
     */
    using frame_scope_t = graph::detail_qsbr::frame_scope_t;

    struct child_rx_ctx_t;  // defined below; the gate takes the arrival context (#3347)

    /**
     * @brief The egress link the connection vertex @p element names leaves on, after its gate.
     *
     * A forwarder's hop and a stored chain's first element are the same act — consume the
     * element, dereference it, egress — so they share this last step. It evaluates the ACL at
     * the door's vertex for @p right (§6.2: a generation match authorizes nothing), loads the
     * door's egress word, and only then checks @p element against the vertex
     * (`graph_t::deref_vertex_slot`), the order `anchor_tenant` reads in (#2234). A re-add
     * publishes its link after the vertex revived one generation up, so a link loaded for
     * a connection removed and re-added since the element was minted fails that check (#3683).
     *
     * @param element The element naming the connection vertex: its slot and generation.
     * @param caller      The inbound link's name at a forwarder, the subscription's stored
     *                    caller on a remote delivery.
     * @param caller_ctx  The receive context the frame arrived through, or null (a delivery).
     * @param caller_peer The frame's peer tag, if the seam gave one. With @p caller_ctx it is
     *                    what `door_allows` derives the subject from.
     * @param right  The right the operation carries; `nullopt` for an opcode this build names
     *               no right for, which the gate refuses on a graph that enforces an ACL.
     * @retval nullptr The gate refused, the element's generation no longer matches, or the
     *         vertex is not a connection vertex of a live point-to-point child of this node.
     *         The gate is `door_allows`, the one every spelling runs. The caller MUST then
     *         drop — never repair, never fall through to a different route (§5.3). A bus PEER
     *         is among the refusals and not by omission: a peer has no vertex, so no element
     *         can name one, and egressing over the bus link itself would BROADCAST a
     *         directed operation (ADR-0073 §3 / RFC-0020).
     *
     * Private because the link it answers is valid only inside the frame bracket its caller
     * holds (`frame_scope_t`).
     */
    [[nodiscard]] transport_t* bound_egress(wire::path_pair_t element, std::string_view caller,
                                            const child_rx_ctx_t* caller_ctx,
                                            peer_handle_t caller_peer,
                                            std::optional<graph::acl_right_t> right) const;

    /**
     * @brief A link's stable per-child receiver state — its identity AND its mount run.
     *
     * `mount_tlv` is the child's mount path pre-encoded as a run of NAME TLVs, the same
     * bytes @ref child_registry_t::child_t holds. Carrying a COPY here is what keeps the
     * forward path off the registry entirely: a hop grows `src` from `ctx->mount_tlv`
     * instead of scanning the table for the inbound child, which removes one of the two
     * per-frame linear scans (`docs/performance.md` §2b).
     *
     * A copy rather than a pointer into the registry slot is deliberate — but NOT for the
     * reason this comment used to give. It read: *"Slot addresses are NOT stable across a
     * connection-create — `children_` is a vector and `add` appends (#521) — so a cached slot
     * pointer would be a use-after-free."* That was true when written and is now the exact
     * OPPOSITE of the shipped invariant: ADR-0063 replaced the vector with a chunked list
     * precisely so slot addresses would become permanently stable, and calls that "a deliberate
     * second effect, not a side effect": a holder may keep a `const child_t*` and let the
     * teardown tombstone be the invalidation. Anyone reasoning
     * about slot lifetime from the old sentence would reach the wrong conclusion, which is why
     * it is corrected rather than deleted.
     *
     * The surviving reason for the copy is drift-freedom, not lifetime: the run is a pure
     * function of the child's name, so re-adding a tombstoned name yields identical bytes, and
     * this deque never invalidates a reference either.
     */
    /**
     * @brief A bus mount's TENANCY WORDS: per session slot, the `peer_handle_t::bits()` of the
     *        session that holds the slot's anchor, `0` when none does (#2234).
     *
     * What a route to an anchor, and the reverse-direction mint, resolve the session by: one
     * acquire load names the exact tenancy, so a delivery reaches `peer_link_of` for that
     * handle and never a successor's. Held here rather than as the anchor's value, so an
     * arrival or a departure touches no `value_t` and allocates nothing once the table covers
     * the slot. 8 B per slot; the words follow this header in one block from the link plane's
     * source.
     *
     * Grown, never shrunk, under `tenancy_m_`: a table too small for an arriving slot is
     * replaced by one twice as large and the old one PARKED on `parked`, not freed, so a
     * lock-free reader still holding it reads a live (if stale-sized) table. The whole chain
     * goes back in the router's destructor.
     */
    struct alignas(std::atomic<std::uint64_t>) session_tenancy_t {
        std::uint32_t size = 0;              /**< @brief Slots the words cover. */
        session_tenancy_t* parked = nullptr; /**< @brief The table this one replaced. */
        /** @brief The word for @p slot; `slot < size`. */
        [[nodiscard]] std::atomic<std::uint64_t>& word(std::uint32_t slot) noexcept {
            return std::launder(reinterpret_cast<std::atomic<std::uint64_t>*>(this + 1))[slot];
        }
    };

    /**
     * @brief The BUS tier's per-peer LINK-TOKEN cache — direct-mapped, fixed, lock-free.
     *
     * The carry (#1266 / #1417) needs the arriving peer's `graph_t::intern_link` token in
     * hand at the subscribe branch, and a bus mount carries MANY peers through one receive
     * context, so the token cannot live on the ctx the way the flat tier's does.
     *
     * Direct-mapped on `peer_handle_t::index` and FIXED rather than grown, deliberately. A
     * growable table would have to be published to a lock-free reader on the transport's own
     * receive thread, which is a retire list and a lifetime argument for a CACHE whose every
     * miss is already correct — the index simply interns the name it was handed. Peer indices
     * are slot numbers (`p<slot>~<gen>`) or bus node ids (`n<node>`), so they are small and dense
     * and the ways collide only past `kWays` live peers on one mount; a collision costs
     * one name lookup and nothing else.
     *
     * WHY THE PEER'S GENERATION IS NOT PART OF THE KEY: a recycled index carries a NEW
     * name (`p<slot>~<gen>`), so its entry must not survive the departure — and it does not:
     * `bus_peer_down` drops the way after the eviction, and an arrival runs that departure
     * first. The stamp the cache holds is the token's own, and `graph_t` validates that
     * itself — an entry left behind by a departed session fails there and degrades to a
     * lookup.
     */
    struct bus_token_cache_t {
        /** @brief Ways in the direct-mapped table. */
        static constexpr std::size_t kWays = 16;
        /** @brief Occupancy tag: the peer index PLUS ONE, so `0` reads as empty. */
        std::atomic<std::uint32_t> key[kWays] = {};
        /** @brief `link_id_t::bits()` for the peer `key` names. 64-bit because the id is an
         *         `(index, generation)` pair read whole — stored and loaded, never an RMW; on
         *         rv32 each access is an `__atomic_*_8` call (#1697). */
        std::atomic<std::uint64_t> val[kWays] = {};
        /**
         * @brief The mount's tenancy words (#2234); null until its first arrival.
         *
         * Held HERE, on the allocation only a bus mount makes, rather than on every child's
         * ctx (#2413): a point-to-point child has no session slots, so an 8 B word on its ctx
         * was pure overhead on every link. The cache lives as long as the ctx and is reused
         * across every re-add. While the mount is registered, the word is what the next
         * arrival in that slot finds its predecessor by. Removing the mount runs the
         * departure of every session still holding a word, so no word outlives its mount's
         * registration. `clear` leaves the words to that departure.
         *
         * OWNED with every table it replaced (`session_tenancy_t::parked`), returned by the
         * router's destructor. Written under `tenancy_m_`, read lock-free.
         */
        std::atomic<session_tenancy_t*> tenancy{nullptr};
        /** @brief A build without lasting names keeps none. */
        struct no_names_t {};
        /** @brief The lasting names of the mount's sessions (#3513), made at its first
         *         registration and kept across every re-add, as the tenancy words are. */
        [[no_unique_address]] std::conditional_t<graph::kLastingNames != 0,
                                                 std::optional<peer_names_t>, no_names_t> names{};

        /**
         * @brief @p peer's cached token, or an invalid one.
         *
         * The tag is read, the value taken, and the tag RE-READ: a writer hides its way
         * before rewriting it, so a tag that reads the same peer index either side of the
         * value pins the value to that peer. Two peers cannot both tag one way — the tag is
         * `index + 1` and indices are distinct — so this cannot hand back another peer's
         * token, and a torn read of one peer's own successive tokens is harmless because
         * both name the same link NAME.
         */
        [[nodiscard]] graph::link_id_t peek(peer_handle_t peer) const noexcept {
            const std::size_t w = peer.index % kWays;
            const std::uint32_t want = peer.index + 1;
            if (key[w].load(std::memory_order_acquire) != want) return {};
            const std::uint64_t bits = val[w].load(std::memory_order_relaxed);
            if (key[w].load(std::memory_order_acquire) != want) return {};
            return graph::link_id_t::from_bits(bits);
        }

        /** @brief Record @p id for @p peer, hiding the way while the pair is inconsistent. */
        void put(peer_handle_t peer, graph::link_id_t id) noexcept {
            const std::size_t w = peer.index % kWays;
            key[w].store(0, std::memory_order_release);
            val[w].store(id.bits(), std::memory_order_relaxed);
            key[w].store(peer.index + 1, std::memory_order_release);
        }

        /** @brief Forget @p peer, if this way is still its — the departure half. */
        void drop(peer_handle_t peer) noexcept {
            const std::size_t w = peer.index % kWays;
            if (key[w].load(std::memory_order_relaxed) == peer.index + 1)
                key[w].store(0, std::memory_order_release);
        }

        /** @brief Forget every peer — a re-add rebinds the whole mount (#884). The tenancy
         *         words are kept: see `tenancy`. */
        void clear() noexcept {
            for (std::atomic<std::uint32_t>& k : key) k.store(0, std::memory_order_release);
        }
    };

    /**
     * @brief One registered child's receive context: what the frame path reads per inbound
     *        frame without taking `ctl_m_`.
     *
     * **`link_token` is an IDENTITY, not a counter (#1697).** It packs an `(index, generation)`
     * pair that one relaxed load must read whole, and it is never an RMW: the control plane
     * stores, the frame path loads. On rv32 such a load is an `__atomic_load_8` call, and the
     * flat-carry load is on the frame path, so it stays a known per-frame cost on the ESP32-C6
     * until the pair is split or seqlocked. `rmw_counter_t` does not apply to a value that is
     * stored, not bumped.
     */
    struct child_rx_ctx_t {
        fwd_router_t* self;
        /** @brief The child's registered NAME — a view of its registry slot's text, which is
         *         immutable after publish and lives as long as the router (#1779). */
        std::string_view name;
        /** @brief The child's mount run — a view of the same slot's text (#1779). */
        std::span<const std::byte> mount_tlv;
        /**
         * @brief This child's OWN failable-block source; null falls back to the router's.
         *
         * ADR-0067 §3: a `pool_source_t` shared across receive threads is measured-worse
         * than the heap it replaces (ADR-0060 erratum 1 — ~1/15 of its single-thread rate
         * on 12 cores). Each transport has its own receive thread, so a source parked here
         * is touched by exactly one — the per-thread shape, obtained by ownership rather
         * than by a lock. A bounded node gives each child its own slab, which also makes
         * the bound per-peer: one noisy link cannot starve another's decode.
         *
         * Held HERE and not on the link (#1941): it is a fact of the registration, which only
         * a router child has. A bus peer's endpoint, or any link no router registers, carries
         * nothing for it. Atomic because a re-add REBINDS this ctx (#884) — the store runs on
         * the control thread while the departing transport's receive thread may still be
         * reading it. Relaxed on both sides: the value names an object that outlives the
         * router either way, and the ordering edge for the rebind as a whole is `retired`.
         */
        std::atomic<mem::block_source_t*> rx{nullptr};
        /**
         * @brief This child's interned transport-catalog `(kind, role)` — null when it was
         *        registered without one (#1650).
         *
         * The admission context's LINK claim, resolved once per registration: the terminus
         * hands this pointer on with each write the child carries, so a filter can tell a
         * session a `ws` listener accepted from a link this node dialled at the cost of one
         * relaxed load per frame. It points into `kinds_`, which never frees a record before
         * the router, so a reader holding it across a re-add reads a live record. Held here
         * for the reason `rx` is, and atomic and relaxed for the same reason.
         */
        std::atomic<const link_kind_t*> kind{nullptr};
        /**
         * @brief Tombstoned: this ctx names no live child, and every lookup SKIPS it (#884).
         *
         * The ctx cannot simply be unlinked on `remove_child` — a lock-free reader may be
         * standing on it — and it must not be left resolving either: `ctx_by_name` answers
         * with the FIRST match, so a re-add that appended a second ctx handed every
         * name-keyed consumer the DEAD one, whose state is the retired tenancy.
         * The registry solved the identical problem the identical way, so this is its scheme
         * one layer out: retire in place, skip on read, revive on re-add.
         *
         * **This is the publication edge for a REVIVED node**, the role `next`'s release-store
         * plays for a fresh one: `acquire_ctx` hides the node, rewrites its per-tenancy words,
         * and `publish_ctx` release-stores `false`; a reader acquire-loads it before reading
         * them, so it sees a whole tenancy or skips the node. The narrow window in between is
         * the same one `child_registry_t::add`'s rebind has, and lands in the same place: a
         * mint that straddles it resolves against a vertex whose registration state
         * `graph_t::vertex_slot_at` re-checks, so the answer is `nullopt` and the caller stays
         * canonical.
         *
         * Declared before `link_token`: on a 32-bit ABI it sits in the padding the u64's
         * alignment leaves, so the READ tally's refusal count (#2890) costs that ABI no byte.
         */
        std::atomic<bool> retired{false};
        /**
         * @brief The FLAT tier's resolved-once LINK TOKEN, as `link_id_t::bits()`; `0` ⇒ not
         *        minted yet (#1266 / #1417).
         *
         * One relaxed load is the whole of the carry on a point-to-point child: the link has
         * ONE name, so it has one interned identity for its whole tenancy.
         *
         * Minted LAZILY, at the first remote subscribe over this child rather than at
         * registration. A registered child that never carries a subscription then charges the
         * graph's arena nothing at all, which matters because the arena is the budget #1160 is
         * making configurable on the C6 and a pre-minted slot per child would spend it on
         * links that never use the index. Two threads racing the mint agree by construction:
         * `graph_t::intern_link` is idempotent by NAME.
         *
         * `mutable` and atomic because it is a CACHE written from the frame path through the
         * `const` context the subject seam already hands around, and cleared from the control
         * thread on a re-add (#884) — relaxed, with `retired` carrying the ordering edge for
         * the rebind as a whole.
         */
        mutable std::atomic<std::uint64_t> link_token{0};
        /**
         * @brief The BUS tier's per-peer token cache — null on a point-to-point child.
         *
         * Allocated once, on the first registration of this name as a bus mount, and never
         * freed before the ctx: a re-add CLEARS it rather than replacing it, so a lock-free
         * reader on the receive thread can never hold a pointer to a freed table. Cleared to
         * null (not destroyed) when the same name is re-added as a FLAT child: a name that
         * used to be a bus mount must not keep answering with the facet it no longer has.
         *
         * OWNED: drawn from the link plane's source and returned by the router's destructor
         * (#1779). A refused table refuses the bus registration, with nothing registered.
         */
        bus_token_cache_t* peer_tokens_own = nullptr;
        /** @brief `peer_tokens_own` as the frame path reads it; null ⇒ the FLAT tier. */
        std::atomic<bus_token_cache_t*> peer_tokens{nullptr};
        /**
         * @brief The registry slot this child was registered into — resolved once, here.
         *
         * A bound hop needs the LINK an element names, and the link lives in the registry
         * slot, so the alternative is a `entry_by_name` string scan on every bound frame to
         * re-find a slot whose address never moved. Registry slots are embedded in
         * heap chunks that are appended to and never freed before the registry itself, so a
         * slot pointer is stable for the registry's lifetime — which is what makes caching it
         * sound. (The `mount_tlv` member doc's older aside about an append invalidating a slot
         * pointer describes a shape the registry has not had since it became chunked.)
         *
         * Written ONCE and never rewritten, which is why it stays non-atomic while the
         * per-tenancy words around it are atomics for the rebind (#884). It is also how the
         * receive path reaches the link a frame is inside (`child_t::bound`): the router keeps
         * no copy of the link pointer or its bus facet (#1941), and this slot is the binding
         * to it. A registry slot is keyed by NAME and reused for that name forever — `erase`
         * tombstones the slot in place and `add` rebinds the tombstone rather than appending — so a
         * re-add of this ctx's name always yields the pointer already stored here. `acquire_ctx`
         * asserts exactly that, which is where the coupling to `child_registry_t`'s tombstone
         * contract is pinned.
         */
        const child_registry_t::child_t* entry = nullptr;
        /**
         * @brief The READ tally of a link that is one session (#2774): one whose
         *        `%transport_t::inbound_tally` answers null. Written only on the link's receive
         *        thread; no byte when the READ budget is off.
         *
         * NOT reset when a re-add rebinds this ctx (#884). It is a plain word owned by the
         * receive thread, and a departing link's thread may still be inside a frame when the
         * control thread rebinds. A reset there would be a data race, and it would buy little:
         * the run stamp already ages the count, so a link re-added within one run carries its
         * count to the end of that run and no further. Its refusal count (#2890) IS cleared
         * at the rebind: it is atomic on both sides, so the clear races nothing.
         */
        [[no_unique_address]] mutable session_read_tally_t read_tally{};
        /**
         * @brief Next published receiver ctx — the LOCK-FREE reader chain (ADR-0063 §3).
         *
         * The bound hop reads this table from a transport RECEIVE thread while `add_child`
         * appends to it from whichever thread a CREATE arrived on, and those are genuinely
         * concurrent (see `ctl_m_`). The chain both OWNS and PUBLISHES the contexts (#1779;
         * a `std::deque` owned them before): each node is one block from the link plane's
         * source, linked by `acquire_ctx` while still `retired`, so a reader that reaches it
         * skips it until `publish_ctx` release-clears the flag — the same edge a revived
         * tombstone takes. The chain is append-only — `remove_child` retires a node where it
         * stands rather than unlinking it, and a re-add revives that same node (`retired`) — so
         * a reader's walk is never invalidated, churn on a stable name set adds no links at
         * all, and the router's destructor is the only place a node is returned.
         */
        std::atomic<child_rx_ctx_t*> next{nullptr};
    };
    // A point-to-point child pays for no bus state beyond the two cache pointers (#2413): the
    // tenancy words live on `bus_token_cache_t`. Pinned at its pre-#2282 size on LP64, and with
    // the READ budget on, one word more: there the tally's refusal count (#2890) finds no padding.
    static_assert(sizeof(void*) != 8 || sizeof(child_rx_ctx_t) == (kReadBudgetOn ? 112 : 104),
                  "child_rx_ctx_t grew: bus-only state belongs on bus_token_cache_t");

    /**
     * @brief Route one OWNING inbound frame by name over the rope tier (ADR-0042 §1,
     *        generalized per ADR-0053); test-only.
     *
     * The rope routes a FORWARD hop directly over the rope cursor (ADR-0053 ④b): the
     * dispatch offsets are read through the link-walking @ref wire::grammar::rope_cursor_t
     * and the egress scatter-gathers the untouched links — no flatten. Only a terminus /
     * reply / control frame, which still needs a contiguous decode (the rope-aware sink is
     * the migration ⑤/⑥ follow-on), pays the one flatten fallback.
     *
     * The link receivers take a one-link host rope to `on_frame_impl` instead, with the
     * owning view threaded to the terminus (#2342); this door does not, and so drives the
     * rope tier with any rope it is handed.
     */
    void on_frame_rope(std::string_view inbound_name, view::rope_t frame);
    /**
     * @brief A frame from a bus PEER, carrying the owning child's mount alongside it (#510).
     *
     * A bus link tags each frame with the SENDING peer's name, and a peer has no registry
     * entry of its own — so the receiver alone cannot say which mount the peer hangs under.
     * These overloads carry the owning child's qualified name in from the per-child receiver
     * ctx, which is what lets a forward hop grow `src` by the FULL
     * `net/<module>/<name>/<peer>` path instead of the bare peer segment. Without it, two
     * buses with same-named peers produce identical return routes.
     *
     * `inbound_name` stays the bare PEER for every other purpose (terminus
     * replies, departure) — those key both sides consistently and the registry's peer
     * fallback resolves them.
     */
    void on_frame_bus(const child_rx_ctx_t& ctx, peer_handle_t peer,
                      std::span<const std::byte> frame);
    /** @brief Rope twin of `on_frame_bus`. */
    void on_frame_rope_bus(const child_rx_ctx_t& ctx, peer_handle_t peer, view::rope_t frame);
    /**
     * @brief Resolve an inbound peer HANDLE to the peer NAME the routing plane routes by
     *        (#1294) — the one place the seam's handle becomes a name again.
     *
     * Called once per inbound bus frame, on the transport's receive thread inside the
     * delivery callback, which is exactly where the name used to arrive for free. Every
     * kind answers it as a pure function of the handle (`p<slot>~<gen>`, `n<node>`), so
     * the resolution is a formatting into @p scratch and takes no transport lock.
     * @retval {} The ctx carries no bus facet, or the handle names no peer of that kind —
     *            the frame is then dropped, exactly as an unnamed inbound hop always was.
     */
    /**
     * @brief The peer HANDLE a locally-terminating frame is written under — the WHO half of
     *        the ingress identity (#375 Part 2), resolved at the point of use.
     *
     * On a bus the seam already tagged the frame, and @p peer is simply handed back. On a
     * FLAT link there is no such tag — that is what `peer_named=false` MEANS — so the link
     * itself is asked which peer it is delivering right now (`transport_t::inbound_peer`).
     * Called only where the answer is consumed: a terminus resolve, and a hop's door gate on a
     * graph that enforces an ACL (`door_allows`). A relayed frame on a graph that enforces
     * nothing pays nothing for it.
     * @return The frame's peer, or a handle that is not `valid()` when there is no receive
     *         context, no registered link, or the kind mints no per-peer identity — on which
     *         the subject stays the inbound link's own name.
     */
    [[nodiscard]] static peer_handle_t terminus_peer(const child_rx_ctx_t* ctx,
                                                     peer_handle_t peer) noexcept;
    /**
     * @brief The OVER-WHAT half of the ingress identity (#1650): the catalog `(kind, role)`
     *        @p ctx was registered with, or null when it has none or there is no @p ctx.
     *
     * One relaxed load of what `add_child` resolved once — called where a locally-terminating
     * write is handed to the graph, never on a forwarding hop.
     */
    [[nodiscard]] static const link_kind_t* terminus_kind(const child_rx_ctx_t* ctx) noexcept {
        return ctx != nullptr ? ctx->kind.load(std::memory_order_relaxed) : nullptr;
    }
    /**
     * @brief Derive the SUBJECT a locally-terminating write is gated under, from the peer
     *        handle — the router's own use of the seam the resolver reaches through
     *        `graph::op_resolver_t::on_peer_subject`.
     *
     * Every locally-terminating write a peer makes reaches it through that one supplier, so
     * every spelling of the same peer's write is gated under the same principal.
     * @retval {} No per-peer subject is derivable — the caller keeps the inbound link name.
     */
    [[nodiscard]] static std::string_view peer_subject_of(const child_rx_ctx_t* ctx,
                                                          peer_handle_t peer,
                                                          std::span<char> scratch);
    /** @brief The `graph::op_resolver_t::subject_fn_t` trampoline: reads the receive context
     *         back out of the opaque `inbound_ref_t::origin` the terminus put there. */
    static std::string_view peer_subject_thunk(void* ctx, const graph::inbound_ref_t& inbound,
                                               std::span<char> scratch);
    /**
     * @brief The arriving link's INTERNED TOKEN, from this router's own cache (#1266 /
     *        #1417) — the carry the subscriber index is keyed by.
     *
     * Two tiers, one door, because the 2026-08-14 ruling's `add_child`-only mint point was
     * retired for covering exactly one of them: on the ESP node EVERY WS session is a bus
     * PEER, and its name reaches the graph out of `on_frame_*_bus` without ever passing
     * through `add_child`.
     *
     * - **BUS** (`peer_tokens` non-null): the direct-mapped per-peer cache, then a LAZY MINT
     *   on a miss. The lazy path is mandatory, not an optimisation: an announce-census bus
     *   never calls `set_peer_up_notifier`, so nothing ever fills its entries eagerly and a
     *   cache-only supplier would leave every CAN peer paying the name lookup forever.
     * - **FLAT**: the ctx's own resolved-once word, minted lazily for the same reason.
     *
     * Both mints go through `graph_t::intern_link`, which is idempotent by NAME — so a race
     * between two receive threads, or between this and a redial, agrees by construction.
     *
     * Each tier also answers the PAIR the edge stores (#1941): the slot's connection vertex,
     * and under it the peer on the bus tier, the link's epoch on the flat one. The tier test is the
     * only shape test, so a flat child's per-session handle (`transport_t::inbound_peer`) never
     * reaches a pair.
     *
     * On the bus tier the peer is asked of the link first, the way a delivery asks it: a
     * session the link no longer resolves (it has left, or its mount was removed) answers no
     * pair, so an admission for it is refused, and the resolver's second ask after the edge
     * lands tells it to release that edge.
     *
     * It IS the `graph::link_id_fn_t` the resolver calls: @p ctx is the router (this supplier
     * has state, unlike the subject one), and the receive context comes back out of the
     * opaque `inbound_ref_t::origin` the terminus put there.
     *
     * @retval {} token No receive context (a direct embedder's resolve): the pair alone, by
     *            the name's cold scan.
     */
    [[nodiscard]] static graph::carried_link_t link_id_of(void* ctx,
                                                          const graph::inbound_ref_t& inbound);
    /** @brief The pair of the link a frame arrived on (#1941): its receive context's slot,
     *         or — for a frame handed in with none (the public `on_frame` doors) — the slot
     *         named @p name, found by the cold scan; not valid for neither. @p peer is the
     *         bus tag the frame carried, invalid on a flat child. */
    [[nodiscard]] graph::link_pair_t inbound_pair(const child_rx_ctx_t* ctx, std::string_view name,
                                                  peer_handle_t peer) const {
        const child_registry_t::child_t* const door =
            ctx != nullptr ? ctx->entry : registry_.entry_by_name(name);
        return door != nullptr && door->live()
                   ? graph::link_pair_t{.conn = door->conn_slot, .peer = peer}
                   : graph::link_pair_t{};
    }
    /** @brief @ref link_down with the departed link's pair in hand — the body every
     *         departure seam runs. Returns the number of edges the eviction reclaimed. */
    std::size_t link_gone(std::string_view link_name, graph::link_pair_t link,
                          bool removed = false);
    /** @brief The `graph::stats_sampler_fn_t` trampoline: `ctx` is the router
     *         (RFC-0010 Amendment 2). */
    static bool stats_sampler_thunk(void* ctx, std::string_view seam_class,
                                    std::string_view seam_name, graph::stats_block_t* out);
    /** @brief Whether this build keeps lasting names (`config_t::kLastingNames`). */
    static constexpr bool kNames = graph::kLastingNames != 0;
    /** @brief The lasting names of the sessions of @p door; null when its link has none. */
    static peer_names_t* names_of(const child_registry_t::child_t& door) noexcept;
    /** @brief What `names_of` answers for the mount @p link names; null for an unknown one. */
    [[nodiscard]] peer_names_t* names_at(graph::link_pair_t link) const noexcept;
    /** @brief Storage for a session's lasting name; no bytes in a build without them. */
    using name_scratch_t = std::array<char, kNames ? kPeerNameChars : 0>;
    /** @brief The name of session @p peer in effect: its lasting one, spelled in @p scratch, or
     *         @p own, the one its listener made for it. */
    static std::string_view name_in_effect(const child_registry_t::child_t& door,
                                           peer_handle_t peer, std::string_view own,
                                           std::span<char> scratch) noexcept;
    /** @brief The same for a frame's arrival, by its receive context; @p own without one, and for
     *         a frame of no session. */
    static std::string_view name_in_effect(const child_rx_ctx_t* ctx, peer_handle_t peer,
                                           std::string_view own, std::span<char> scratch) noexcept;
    /** @brief Give a listener whose peers are sessions the table of their lasting names. */
    void install_names(child_rx_ctx_t& ctx, bus_link_t& bus);
    /** @brief The answer for a subscriber target that names a mount nothing can be delivered
     *         through. Below a listener it may name a session that is not connected, by its
     *         lasting name: the answer then says so (`%wire_target_split_t::absent`), and the
     *         graph decides, and a request through the door is refused. @p walk is over @p key;
     *         @p refused is the descent's answer that the first hop is a bus's own NAME. */
    [[nodiscard]] graph::wire_target_split_t unroutable_split(
        std::span<const std::byte> key, wire::key_view_t::record_cursor_t& walk,
        bool refused) const;
    /** @brief `peer_names_t::in_use_fn_t`: @p ctx is the mount's receive context. */
    static bool name_in_use(void* ctx, peer_handle_t id);
    /** @brief The functions behind `graph::graph_hooks_t::peer_names`. */
    static graph::peer_names_fn_t names_seam() noexcept;
    /** @brief The name @p peer spells under @p door: a bus peer's positional name, or the
     *         door's own when it has no bus facet (a flat link, or the bus module closed). */
    static std::string_view resolve_peer_name(const child_registry_t::child_t& door,
                                              peer_handle_t peer, std::span<char> scratch);
    /** @brief The rope tier's routing body; @p inbound_ctx is the link's receiver ctx when the
     *         frame arrived through one (nullptr on the `on_frame_rope` door). A link's receiver
     *         hands it only a rope of several links, or one with a device link (#2342): a
     *         one-link host rope goes to `on_frame_impl`, so this frame is never on its
     *         stack. */
    void on_frame_rope_impl(std::string_view inbound_name, view::rope_t frame,
                            const child_rx_ctx_t* inbound_ctx, peer_handle_t peer = {});
    /** @brief Send a hop's refusal @p reply back over the link its request came in on. An
     *         empty @p reply (the egress refused it, or the frame earns no answer) sends
     *         nothing. */
    void answer_refusal(std::string_view inbound_name, const view::rope_t& reply);
    /** @brief The shared routing body: @p frame_view is the owning frame when the
     *         link delivers ropes (nullptr on the borrowed-span path). @p bus_child is the
     *         owning child's qualified name when the frame came from a bus peer, else empty. */
    void on_frame_impl(std::string_view inbound_name, std::span<const std::byte> frame,
                       const view::view_t* frame_view, const child_rx_ctx_t* inbound_ctx = nullptr,
                       peer_handle_t peer = {});
    /**
     * @brief Terminus: arena-decode @p frame (ADR-0041) and resolve + reply.
     *
     * The arena draws from the inbound child's failable source, or the router's when
     * the child has none (#588 moved this off the pmr resource; the doc lagged), and is
     * released before returning — the memory policy is entirely the host's. The
     * reply write is sent back over the link the request arrived on. @p frame_view
     * (non-null on the owning-delivery path) is threaded into the resolver for
     * the ADR-0042 §3 referenced WRITE store.
     *
     * @p dst_target is the terminus deref of an escape-headed `dst`: the vertex reference
     * its last element named — an RFC-0029 PAIR carried verbatim — handed to the resolver
     * because the element REPLACED the name it stands for and there is nothing left to look
     * up. Non-null only on the `TERMINUS` arm of `route_pair_forward` (see `head_dst_t`);
     * nullptr for every NAME-spelled frame this node terminates.
     *
     * @p pre is the routing peek's read of @p frame, handed through so a refusal answers from
     * the offsets the peek already read (`emit_refusal_reply`, #2479).
     */
    void resolve_terminus(std::string_view inbound_name, std::span<const std::byte> frame,
                          const view::view_t* frame_view, const fwd_pre_t& pre,
                          const child_rx_ctx_t* inbound_ctx = nullptr,
                          const wire::path_ref_element_t* dst_target = nullptr,
                          peer_handle_t peer = {});
    /**
     * @brief Terminus over a MULTI-LINK rope: resolve straight off the rope, NO flatten.
     *
     * The owning rope-tier twin of `resolve_terminus` (ADR-0053 ④b / 3c-iii):
     * a request FWD reassembled as a scatter-gather rope (fragmented WS / CAN) is
     * adopted as a lazy @ref wire::tlv_view_t and resolved through the view-tier
     * `op_resolver_t::resolve(tlv_view_t)`. Measured domain (ADR-0053 erratum): this tier
     * earns its place on LARGE, LIGHTLY-FRAGMENTED frames — at 64 KB / 2 links it is ~12%
     * ahead of flatten-then-arena, and behind it everywhere smaller. A single-link rope
     * never reaches here (see the short-circuit below), which is deliberate and measured.
     * The interim flatten this replaces is
     * deleted. The lazy view defers CRC, so integrity is verified here
     * (verify-all-then-apply, ADR-0053 §4) before the op mutates state, matching the
     * arena terminus's `decode_into(VERIFY)`. The ADR-0042 §3 referenced store needs
     * a contiguous frame view, so the rope tier stores its one ownership copy (no
     * `frame_view`). Reply routes back over the inbound link (`reply_link`) exactly as the
     * arena path. @p pre is the routing peek's read of @p frame, as at `resolve_terminus`.
     */
    void resolve_terminus_rope(std::string_view inbound_name, view::rope_t frame,
                               const fwd_pre_t& pre,
                               const wire::path_ref_element_t* dst_target = nullptr,
                               const child_rx_ctx_t* inbound_ctx = nullptr,
                               peer_handle_t peer = {});
    /**
     * @brief The link a terminus reply to a frame from @p inbound_name leaves on (#1709).
     *
     * A point-to-point child's frame carries its receive context, and the context holds the
     * link: the reply goes back through it, with no scan of the registry. A bus context (the
     * inbound name is a PEER's), a tombstoned one, or none at all falls back to
     * `child_registry_t::by_name` — the peer resolution ADR-0044 rules for a bus — and counts
     * the lookup in @ref reply_name_lookups.
     * @retval nullptr No link answers to @p inbound_name any more; the reply is dropped.
     */
    [[nodiscard]] transport_t* reply_link(std::string_view inbound_name,
                                          const child_rx_ctx_t* inbound_ctx) noexcept;
    /**
     * @brief The disposition of a frame `route_fwd_ingress` did not take, by its type byte:
     *        an outer frame that is not a `FWD`, or a `FWD` from a removed child.
     *
     * A RETIRED code (`0x11`-`0x13`, RFC-0032 §6.1) is counted in `retired_rx` and answered
     * with one bare `ERROR{tr::schema::type_mismatch}` on the link it arrived on, never
     * dropped in silence. Any other type is dropped and counted in `malformed_rx`, except a
     * bare `ERROR`: that is a report, not a request, so it is neither answered (two nodes
     * cannot loop) nor counted.
     */
    [[gnu::cold]] void refuse_unrouted(std::byte type, std::string_view inbound_name,
                                       const child_rx_ctx_t* inbound_ctx) noexcept;
    /**
     * @brief Hand a request this node terminates to @p terminus, unless the READ budget
     *        (#2774) refuses it: a READ whose session is over the budget while another
     *        session READ in this run is answered `tr::flow::backpressure` (the stack-built
     *        refusal) instead. With the budget off, this is the bare @p terminus call.
     *
     * The one place both terminus arms of `route_fwd_ingress` reach, so the budget's test
     * is taken once, not at each arm. The session's tally is the delivering slot's
     * (`%transport_t::inbound_tally`) or, for a link that is one session, its
     * registration's. A frame with no receive ctx (the public `on_frame` doors, a frame
     * this node originates) belongs to no session and is never refused.
     */
    template <class Cursor, class Terminus>
    void reach_terminus(const Cursor& cur, const fwd_pre_t& pre, graph::fwd_op_t op,
                        std::string_view inbound_name, const child_rx_ctx_t* inbound_ctx,
                        Terminus& terminus, const wire::path_pair_t* target);
    /**
     * @brief Classify ONE inbound FWD frame and dispatch it — the ingress driver, once.
     *
     * The whole top-level sequence a frame arriving on either tier goes through: the FWD
     * type gate, the `dst` peek, the mount descent, and the five dispositions that come out
     * of it — forward / rejected / bound-forward / terminus / reply. Templated over the
     * grammar `Cursor` (ADR-0053 ④b) exactly as `route_fwd_forward` and
     * `route_pair_forward` below already are, so the contiguous and the scatter-gather tier
     * run the SAME classification instead of two hand-written copies of it. The copies had
     * already drifted: a FWD-classified frame whose op VALUE is empty resolved at the
     * terminus contiguously and was dropped as a non-control frame when the identical bytes
     * arrived as a multi-link rope.
     *
     * The three genuinely tier-specific actions are passed in, so the shared body holds no
     * `if constexpr` of its own:
     *
     * @tparam Cursor   A grammar byte-source cursor (span or rope).
     * @param  reject   Reply to a bus NAME + residual hop (ADR-0073 §3 / RFC-0020), called
     *                  with the refusal status and the frame's `fwd_pre_t`, whose offsets
     *                  locate the routes the refusal swaps. Needs contiguous bytes, which the
     *                  rope tier buys with its one COLD flatten.
     * @param  terminus Resolve here: the arena decode on the contiguous tier, the lazy
     *                  view-tier resolve straight off the rope on the other. Takes the
     *                  PAIR-spelled `dst` resolution (`const wire::path_ref_element_t*`, null
     *                  for every NAME-spelled frame), because an element leaves no name to
     *                  look up, and the frame's `fwd_pre_t`, from which a refusal answers.
     * @param  reply    Hand a reply write that reached this node's reply endpoint (its `dst`
     *                  ends in a reply token) to `take_reply`.
     *
     * @pre `cur.size() >= 4` — the callers' own runt-frame gate has already run.
     * @retval true  The frame was FWD-classified and is fully handled; the caller returns.
     * @retval false Not a FWD frame, or one from a removed child: the caller counts it through
     *               `refuse_unrouted`.
     */
    template <class Cursor, class Reject, class Terminus, class Reply>
    bool route_fwd_ingress(std::string_view inbound_name, const Cursor& cur,
                           const child_rx_ctx_t* inbound_ctx, peer_handle_t peer, Reject&& reject,
                           Terminus&& terminus, Reply&& reply);
    /**
     * @brief The forward hop, read entirely by OFFSET — no decoded tree (ADR-0038 inv. #1).
     *
     * Consumes the `dst` records @p pre names (`strip_at`), prepends the inbound link's mount
     * path to a non-empty `src`, and scatter-gather-sends onward via @p child. @p child
     * is the transport the routing decision already resolved to. Templated over the grammar
     * `Cursor` (ADR-0053 ④b): a @ref wire::grammar::span_cursor_t reads a contiguous frame
     * (byte-identical to the pre-rope path, zero heap — a stack `iov` array), a @ref
     * wire::grammar::rope_cursor_t reads a scatter-gather frame (the egress gathers each region's
     * per-link sub-spans into a
     * @ref mem::block_array_t drawn from the injected `rx_` — still no payload copy, and
     * exhaustion DROPS the frame rather than throwing, matching the reply path's own
     * failable-seam gather (#596, #1570)).
     *
     * @tparam Cursor A grammar byte-source cursor (span or rope).
     * @param door    The registry slot the ingress gate found by name for a frame with no
     *                receive context, #2328 (one child lookup per ingress frame); nullptr
     *                otherwise. Its mount run grows `src`.
     * @param cur     The cursor positioned at the inbound FWD frame's first byte.
     * @param child   The egress the hop resolved, and the session it is for if it named one.
     * @param pre     The routing peek's offsets, with the strip and the outgoing `dst` type
     *                set by the arm that routed the frame.
     */
    template <class Cursor>
    void route_fwd_forward(std::string_view inbound_name, const child_rx_ctx_t* inbound_ctx,
                           const child_registry_t::child_t* door, peer_handle_t peer,
                           const Cursor& cur, const peer_route_t& child, const fwd_pre_t& pre);
    /**
     * @brief What an escape-headed `dst`'s head arm — RFC-0029's PAIR (`route_pair_forward`)
     *        — decided about one inbound frame.
     *
     * Three answers and not two, because the head element resolves to a `path_ref_element_t`
     * and this node may be either of the things such an element can name: one of its own
     * EGRESS connection vertices (a hop) or an ORDINARY vertex (a terminus). The two are told
     * apart by the element alone, never by the op or the frame, which is what keeps the
     * element spelling agreeing with the string one: a name that descends to a mount is a hop
     * and a name that resolves to a vertex is a terminus, and the element stands for exactly
     * that already-made resolution.
     */
    enum class head_dst_t : std::uint8_t {
        /** @brief Not this arm's element — fall to the canonical path. */
        PASS,
        /** @brief Fully handled here: forwarded over the link the element named, or refused. */
        HANDLED,
        /** @brief A local vertex: resolve HERE, against the element the out-param carries. */
        TERMINUS,
    };
    /**
     * @brief The PAIR hop (RFC-0029 §6) — route @p cur by the owner-issued `(index,
     *        generation)` standing as the HEAD element of its `PATH` `dst`.
     *
     * The whole per-hop algorithm for a PAIR head, and the reason it needs no table: the pair
     * IS this node's own index entry. `deref_vertex_slot` (bounds, generation, registered) is
     * the entire validation, and what the vertex IS decides the rest:
     *
     * - a point-to-point child's **connection vertex with a tail** — a hop: §6.4's gate and the
     *   egress through `bound_egress`, the element consumed, `src` grown canonically;
     * - the **last** element — the terminus (`head_dst_t::TERMINUS`), including a
     *   connection vertex named last, which addresses its own `:`-facets; a WRITE whose last
     *   element names an accepted session's anchor is the reverse-list delivery's last hop;
     * - a **tail below any other vertex** — `INVALID_PATH`, or `NOT_FOUND` for a bus mount
     *   (§10).
     *
     * Every refusal of a well-formed pair answers `NOT_FOUND` from the request's own `src`
     * (§6.3) and nothing is repaired: no re-resolution, no fall-through to the canonical walk,
     * because the pair replaced the name bytes. Zero heap, nothing held across frames.
     *
     * @param op_byte    The frame's op byte as the ingress read it (63 for an empty op).
     * @param out_target Written only on `head_dst_t::TERMINUS`: the pair, for the resolver.
     */
    template <class Cursor, class Reject>
    [[nodiscard]] head_dst_t route_pair_forward(std::string_view inbound_name,
                                                const child_rx_ctx_t* inbound_ctx,
                                                const child_registry_t::child_t* door,
                                                peer_handle_t peer, const Cursor& cur,
                                                const fwd_pre_t& pre, std::uint8_t op_byte,
                                                Reject&& reject, wire::path_pair_t& out_target);
    /**
     * @brief The right a `FWD` op byte carries at a hop's gate — READ for READ, WRITE
     *        for WRITE, `nullopt` for a retired or undefined opcode (masked,
     *        RFC-0024 §9.3).
     */
    [[nodiscard]] static std::optional<graph::acl_right_t> fwd_op_right(
        std::uint8_t op_byte) noexcept;
    /**
     * @brief The ONE gate (RFC-0029 §6.4, §13.2 S6): may the subject of @p caller carry an
     *        operation needing @p right through the connection vertex of @p door?
     *
     * Every spelling enters here at the door it reached: the NAME descent's matched mount,
     * the mount a PAIR hop dereferenced to, the mount a PAIR-named session anchor hangs off,
     * and the origin's and a remote delivery's first element. The vertex is the door's own
     * `child_registry_t::child_t::conn_slot`, read lock-free, and it is asked
     * `graph_t::allows(vertex, subject, right)` here and nowhere else in the router, so a hop's
     * verdict cannot depend on how it was spelled.
     *
     * The subject is the one the terminus judges (#3347): `graph::op_resolver_t::subject_for`
     * over @p caller, the peer `terminus_peer` derives from @p caller_peer and @p caller_ctx,
     * and the context as the supplier's origin. That is the per-peer subject on a link that
     * mints one, and @p caller otherwise, so a peer's operation gets one verdict whether it is
     * applied here or forwarded through a mount. It is derived only once the graph enforces
     * and the door has a vertex.
     *
     * A graph that enforces no ACL passes everything (one relaxed load), and so does a null
     * @p door: no mount was matched, so there is no door to cross and the caller's own
     * refusal (no egress) stands. On a graph that enforces an ACL, a door with no connection
     * vertex and a @p right of `nullopt` (an opcode this build names no right for, an empty op
     * included) are refused: there is nothing to grant the right.
     *
     * Always inlined up to that load, so an open graph pays no call and builds no argument for
     * one; what an enforcing graph runs stays out of the receive path's frame.
     */
    [[nodiscard, gnu::always_inline]] bool door_allows(
        const child_registry_t::child_t* door, std::string_view caller,
        const child_rx_ctx_t* caller_ctx, peer_handle_t caller_peer,
        std::optional<graph::acl_right_t> right) const {
        return !graph_.acl_enforced() || door == nullptr ||
               door_judges(door, caller, caller_ctx, caller_peer, right);
    }
    /** @brief `door_allows` on a graph that enforces an ACL, at a door that exists. */
    [[nodiscard]] bool door_judges(const child_registry_t::child_t* door, std::string_view caller,
                                   const child_rx_ctx_t* caller_ctx, peer_handle_t caller_peer,
                                   std::optional<graph::acl_right_t> right) const;
    /**
     * @brief This hop's REVERSE-direction element (RFC-0029 §7.1): a reference for the
     *        identity a subscribe ARRIVED on, prepended to its `PATH_REF_REVERSE` child.
     *
     * Point-to-point, the arrival link's connection vertex (`hop_mint` — one identity,
     * two directions, one supplier). Bus-session arrival, the accepted session's identity
     * anchor (#1254). Nullopt — no anchor (an announce-census peer), a saturated
     * generation, a tombstoned ctx — makes the rebuild STRIP the reverse list, the
     * erratum-1 rule direction-reversed.
     */
    [[nodiscard]] std::optional<wire::path_ref_element_t> reverse_hop_ref(
        std::string_view inbound_name, const child_rx_ctx_t* inbound_ctx, bool from_peer) const;
    /**
     * @brief The receiver ctx of @p name whatever its state — live OR tombstoned (#884).
     *
     * The CONTROL-PLANE half of the name → ctx direction, and deliberately a different
     * function from `ctx_by_name`: this one walks the chain under `ctl_m_` and
     * matches a tombstone, because both of its callers exist to change one. A frame path must
     * use `ctx_by_name`, which walks the published chain and skips the dead.
     */
    child_rx_ctx_t* ctl_ctx_by_name(std::string_view name);
    /**
     * @brief A bus mount admitted a session named @p peer — reclaim what the slot's previous
     *        tenancy left, then give the session an identity anchor (#1223 step 2, #1609).
     *
     * An arrival is the RE-TENANT edge: the slot has just changed hands and the new session
     * has sent nothing, so a slot anchor still live is a predecessor's whose departure never
     * reached this router. The slot's tenancy word holds that session (#2234), so the arrival runs
     * exactly its departure (`bus_peer_down`), under the handle and name it held: the anchor, the
     * cached token, the edges filed under that name and the requests sent to it. No
     * generation arithmetic is involved, so a generation the slot consumed without an arrival
     * changes nothing. That makes "edges under a session name belong to that session" true by
     * construction rather than by a sweeper's care; when the departure already ran, there is
     * no live anchor and nothing to do. Then it registers (or REVIVES, at the same slot, one
     * generation up) the anchor vertex for `:<mount>/<slot>`, after storing @p handle in the word.
     *
     * Fired ONLY by an accepting listener (`slot_server_t`), never by
     * an announce-census bus, so CAN peers keep ADR-0044 §Decision 1 in full force and grow
     * no vertices at all. Runs on the transport's driving thread with no transport lock held.
     */
    void bus_peer_up(const child_rx_ctx_t& ctx, peer_handle_t handle, std::string_view peer);
    /**
     * @brief A bus mount's session @p peer departed — retire its anchor, THEN evict.
     *
     * Retirement first, on purpose: it is the step that bumps the saturating generation, and
     * it is the one thing that must have happened before the slot can be handed to a
     * successor. Eviction (@ref link_down) is unchanged and still keyed by the peer NAME.
     * An anchor that was never created (an announce-census peer, or a session that departed
     * before its arrival was wired) simply resolves to nothing and the eviction runs alone.
     * A departure that lands after a successor anchored the slot (the tenancy word holds
     * another session's handle, #2234) evicts @p peer's name only: the anchor and the cached token
     * are keyed by slot and belong to the successor by then, pending authentication or not.
     *
     * @p handle is the departing peer's, and it is what the per-peer LINK-TOKEN cache is
     * keyed by (#1417): the eviction below releases the graph's index slot, so the cached
     * token has to go with it or the next session in that slot would ask with a stamp that
     * can never validate again and pay a name lookup for its whole life. Dropping it is
     * self-healing rather than merely tidy — correctness is already covered by `graph_t`
     * refusing the stale stamp.
     *
     * Returns the number of edges the eviction reclaimed, which the by-handle
     * @ref link_down hands back (#2591).
     */
    std::size_t bus_peer_down(const child_rx_ctx_t& ctx, peer_handle_t handle,
                              std::string_view peer);

    /**
     * @brief The session holding @p slot in @p cache's tenancy words (#2234); invalid when
     *        none does, or when @p cache is null. Lock-free: acquire loads of the table and
     *        the word.
     *
     * The words sit on a bus mount's token cache (#2413), and the caller picks the pointer.
     * A route or a mint asks through the FACET (`peer_tokens`), so a name re-added as a
     * point-to-point child names no session. The arrival and departure seams ask through the
     * OWNING pointer (`peer_tokens_own`), so a departure that lands while the name is
     * point-to-point still retires its anchor and clears its word, and a later bus re-add
     * finds no stale word.
     */
    [[nodiscard]] static peer_handle_t session_tenant(const bus_token_cache_t* cache,
                                                      std::uint32_t slot) noexcept;
    /**
     * @brief The session holding @p anchor, the anchor of the slot session name @p name
     *        spells on @p ctx's mount, provided the anchor is still at @p generation (#2234);
     *        invalid otherwise. The route to an anchor and the reverse mint both ask this.
     */
    [[nodiscard]] peer_handle_t anchor_tenant(const child_rx_ctx_t* ctx, std::string_view name,
                                              graph::vertex_handle_t anchor,
                                              std::uint32_t generation) const noexcept;
    /** @brief Store @p bits as @p slot's tenancy word, growing the table to cover it;
     *         `false` when the link plane refuses the block. Caller holds `tenancy_m_`. */
    [[nodiscard]] bool set_session_tenant_locked(const child_rx_ctx_t& ctx, std::uint32_t slot,
                                                 std::uint64_t bits);
    /**
     * @brief The receiver ctx @p name is to be registered through — reuse-or-append (#884).
     *
     * The one-ctx-per-NAME rule, enforced where it can be: an existing ctx for @p name (live
     * or tombstoned) is HIDDEN and rebound; only a name this router has never seen appends,
     * linked onto the chain already retired. The returned ctx is not visible to a reader
     * until `publish_ctx`, so the caller may finish filling it first.
     *
     * Control plane, under `ctl_m_`, after `registry_.add(name)` succeeded: a fresh ctx
     * views that slot's name and mount run.
     *
     * @retval nullptr The link plane's source refused a fresh node — nothing was linked.
     */
    child_rx_ctx_t* acquire_ctx(std::string_view name);
    /**
     * @brief Publish @p ctx to the lock-free readers. Control plane, under `ctl_m_`.
     *
     * Clears the node's tombstone with a release-store — fresh and revived nodes alike, since
     * `acquire_ctx` links a fresh one already retired — so a reader that reaches the node
     * sees every field it needs.
     */
    void publish_ctx(child_rx_ctx_t& ctx) noexcept;
    /**
     * @brief The interned record for @p kind, or null for an empty one (#1650). Control
     *        plane, under `ctl_m_`.
     *
     * One record per distinct `(kind, role)` this router has ever registered — a handful on
     * any node — found by a linear scan and appended on a miss, never freed before the router.
     * @return The record, or null when @p kind is empty (a link with no catalog identity);
     *         `nullopt` when the link plane's source refused a new record (#1779).
     */
    [[nodiscard]] std::optional<const link_kind_t*> intern_kind(link_kind_t kind);
    /** @brief The LIVE receiver ctx of child @p link_name, or nullptr — the name → ctx
     *         direction. Tombstoned nodes are skipped: a removed child resolves to nothing,
     *         and a re-added one resolves to its CURRENT tenancy (#884). */
    [[nodiscard]] const child_rx_ctx_t* ctx_by_name(std::string_view link_name) const;
    /** @brief This node's element for the link a frame arrived on — what a receiving node
     *         prepends to a `PATH_REF_REVERSE` child (RFC-0030 §8.4); nullopt when it has none to
     *         give, and the node contributes its NAME run instead. */
    [[nodiscard]] std::optional<wire::path_ref_element_t> hop_mint(
        std::string_view inbound_name, const child_rx_ctx_t* inbound_ctx) const;
    /**
     * @brief The graph remote-delivery sink (#136): emit one producer delivery to @p sub.
     *
     * Sends `FWD{WRITE, dst, src=<empty PATH>, payload}` over the stored PAIR chain when its
     * first element still validates, else over the canonical full route (RFC-0004 §D, RFC-0024
     * §7.1). No hop holds state for the flow (#1951). Fires on the writer thread, outside the
     * vertex lock.
     */
    void deliver_remote(const graph::remote_delivery_t& sub, const graph::value_t& val);

    // The {fn, ctx} context a point-to-point child's receiver is bound with: the
    // router plus the child's inbound NAME (a bus link tags frames with the peer
    // name itself, so its ctx is just the router). Deque for pointer stability —
    // insert-only, like registry_ (the transport holds the address for its life).

    /**
     * @brief Bump one cold-drop counter — OUT OF LINE, and that is measured, not stylistic.
     *
     * Inlined, the seven `fetch_add`s sit inside `route_fwd_forward` and the templated
     * ingress walk, which is the hot forward hop. Each is two or three words on a branch
     * that never runs in steady state, but they still occupy the hop's INSTRUCTION
     * footprint: `bench_forward_demux` charged **+7% at 64 registered links** for them,
     * measured best-of-3 against a same-runner `origin/main` build whose A/A null on that
     * instrument is exactly 0.0%. A control run that added 56 bytes of dead PADDING to this
     * class instead cost nothing at all, which rules out object size and leaves code size.
     *
     * `noinline` + `cold` puts the bump in `.text.unlikely` and leaves ONE call at each drop
     * site, so the hop's hot body is the shipped one plus a branch it already had.
     */
    [[gnu::noinline, gnu::cold]] static void count_drop(std::atomic<std::size_t>& c) noexcept {
        c.fetch_add(1, std::memory_order_relaxed);
    }

    /**
     * @brief The failable source a frame from @p ctx decodes through.
     *
     * A branch on a pointer already in a register, on the per-frame path — the whole cost
     * of ADR-0067 §3's per-owner topology. There is deliberately no lookup by name here:
     * resolving the child per frame would put a string scan on the hot path to save a
     * pointer, which is the wrong trade under latency-first.
     */
    [[nodiscard]] mem::block_source_t& rx_for(const child_rx_ctx_t* ctx) const noexcept {
        if (ctx == nullptr) return *rx_;
        mem::block_source_t* const own = ctx->rx.load(std::memory_order_relaxed);
        return own != nullptr ? *own : *rx_;
    }

    graph::graph_t& graph_;
    graph::op_resolver_t resolver_;
    // The long-lived link-state substrate (#603 defect 1 / #873 family 3): receive contexts,
    // bus token caches, interned kinds and bound-path scratch draw from it.
    mem::block_source_t* const link_src_;
    mem::block_source_t* rx_;     // DEFAULT terminus-arena source, NOTHROW (#588);
                                  // a child may carry its own (ADR-0067 §3)
    mem::mem_backend_t* flat_;    // every rope flatten the router performs (#730);
                                  // a null result is answered by value, never stored
    mem::mem_backend_t* egress_;  // terminus reply head bytes (#795);
                                  // a refusal degrades to addressed BACKPRESSURE
    child_registry_t registry_;   // the one NAME→link demux table (Brick 3a, ADR-0037);
                                  // its chunks draw from `link_src` (#873 phase 1)
    /**
     * @brief The default subscription-retained backend (#2875): segments over the link plane,
     *        each naming its source in its own block so it may outlive the router.
     */
    mem::detached_source_backend_t link_backend_;
    /**
     * @brief One interned link-kind record: the view a `child_rx_ctx_t::kind` points at,
     *        with the owned `kind` bytes right after it in the same block (#1779).
     */
    struct kind_rec_t {
        link_kind_t view;           /**< @brief The record a `child_rx_ctx_t::kind` points at. */
        kind_rec_t* next = nullptr; /**< @brief The next record — control plane only. */
    };
    /** @brief Interned `(kind, role)` records (#1650), under `ctl_m_`: a list of blocks from
     *         the link plane's source, so a record never moves once a ctx points at it, and
     *         returned only by the destructor. */
    kind_rec_t* kinds_ = nullptr;
    /** @brief Head of the LOCK-FREE chain of receiver contexts — it owns them, and it is the
     *         only spelling a frame-path reader may use (see `child_rx_ctx_t::next`). */
    std::atomic<child_rx_ctx_t*> rx_head_{nullptr};
    /** @brief Tail of that chain. Written under `ctl_m_` only, never read by a frame path. */
    child_rx_ctx_t* rx_tail_ = nullptr;
    /**
     * @brief Serializes CONTROL-PLANE mutation of the registry and the receiver-ctx chain
     *        (ADR-0063 §3).
     *
     * `add_child` performs a scan-then-append on the registry and on the receiver chain;
     * neither is atomic, so two concurrent creates could be handed the same empty slot
     * (losing a child) or link two nodes onto one tail. Those creates are genuinely
     * concurrent on an ordinary multi-transport node: `make_connection` runs on whichever
     * transport's RECEIVE thread delivered the CREATE, and each transport has its own.
     *
     * A plain mutex, not a spinlock or an interrupt-disable section: this holds across socket
     * construction and can block for milliseconds, where a spinlock on a single-core FreeRTOS
     * target invites unbounded priority inversion (ADR-0063 erratum 1).
     *
     * **The forward path never takes this** — that lock-freedom is ADR-0038 §3, and the whole
     * point of the chunked list is that readers need no lock. Lock order, where more than one
     * is held: `transport_vertex_t::ctl_m_` → this → `graph_t::map_mutex_` → the vertex stripe.
     */
    mutable tr::mutex_t ctl_m_;
    /** @brief The owner's edge observer (@ref set_link_edge_observer), or null. */
    std::atomic<link_edge_fn_t> edge_fn_{nullptr};
    /** @brief Its context. */
    std::atomic<void*> edge_ctx_{nullptr};

    /**
     * @name The counted cold-path drops behind @ref drop_stats (#1503 step 3)
     *
     * `std::atomic<std::size_t>` and not plain counters because `on_frame` runs on SEVERAL
     * transport receive threads at once and the router takes no lock on the frame path — a
     * plain `++` here would be a data race by the memory model. Word-sized and RELAXED per
     * `cpp/core/STYLE.md` §Introspection clause 5, so rv32 keeps a lock-free `amoadd.w` and pulls
     * no libatomic. Every bump sits on a COLD arm that has already decided to lose the frame;
     * no success arm gains an instruction (ADR-0039's steady-state hop is the referee).
     *
     * **LAST in the class, and that is a measured placement, not tidiness.** Declared among
     * the other members, these seven words push `registry_`, the
     * `rx_head_` chain and the two sink slots the FWD span path reads on every frame apart by
     * a cache line, and `bench_forward_demux` charged ~6% for it at 64 registered links. The
     * sink slots' own doc block records the same hazard from the other direction. Cold state
     * goes behind the hot state it would otherwise displace.
     * @{
     */
    std::atomic<std::size_t> flatten_dropped_{0};
    std::atomic<std::size_t> forward_iov_dropped_{0};
    std::atomic<std::size_t> arena_dropped_{0};
    std::atomic<std::size_t> assemble_dropped_{0};
    std::atomic<std::size_t> reply_iov_dropped_{0};
    std::atomic<std::size_t> delivery_iov_dropped_{0};
    std::atomic<std::size_t> malformed_rx_{0};
    std::atomic<std::size_t> retired_rx_{0};
    std::atomic<std::size_t> door_refused_{0};
    std::atomic<std::size_t> reply_unmatched_{0};
    /** @} */
    /** @brief @ref reply_name_lookups's counter: cold state, so it sits with the drops. Bumped
     *         only on the by-name arm of `reply_link`, never on a point-to-point reply. */
    std::atomic<std::size_t> reply_name_lookups_{0};
    /** @brief `router_stats_t::reply_arrival_dropped`'s counter (#3698). */
    std::atomic<std::size_t> reply_arrival_dropped_{0};
    /** @brief @ref origin_link_downs's counter: cold state, beside the drops (#3698). */
    std::atomic<std::size_t> origin_link_down_{0};
    /** @brief Departures that ended requests (`end_pending_on` calls), counted so a request the
     *         door armed while one ran ends too (`arm`). Wraps. */
    std::atomic<std::uint32_t> departures_{0};
    /** @brief The READ run's census (#2774), advanced by @ref close_read_run; no byte when the
     *         budget is off. */
    [[no_unique_address]] read_census_t<kReadBudgetOn> read_run_;

    /**
     * @brief Serializes the session-slot transitions: an arrival's store and anchor revival,
     *        a departure's compare, retire and clear, and a tenancy table's growth (#2234).
     *
     * Held across the anchor's retire or registration so a departure that read its own
     * handle cannot retire an anchor a successor has just revived. Cold: only the arrival and
     * departure seams take it, never a frame. Lock order: this → `graph_t::map_mutex_`.
     */
    tr::mutex_t tenancy_m_;

    /**
     * @name The pending index (RFC-0030 §9.1, §10.2)
     *
     * Cold, so behind the drop counters for the reason they sit behind the hot state. The
     * records are the CALLER's storage (`graph::pending_t`); a slot holds one word, one
     * pointer and the egress its request left by. The word is the slot's generation above two
     * mark bits and two state bits: free, reserved (being armed), pending, claimed (an end, or a
     * reply reading it). Every transition is one compare-and-swap, so no lock is taken to arm,
     * match, cancel or end a request, and a request ends exactly once: whichever end moves its
     * word off pending owns the outcome. Only a reply that names the request whole, from the
     * link and connection it left by, claims it to read it; every other end claims only to end.
     * A claim that is put back never hides the record from an end that ran during it: an end
     * that meets a claim marks it (a cancel the stop bit, a departure the down bit), and the
     * claimer ends the request in its place. Nothing waits. The generation advances every time a
     * request ends and wraps; the slot is never retired (the compare in `fwd_originate.cpp` says
     * why that is safe).
     * @{
     */
    /** @brief One pending-index slot: 20 B on rv32. */
    struct pending_slot_t {
        /** @brief Generation << 4 | down | stop | state. */
        std::atomic<std::uint32_t> word{0};
        std::atomic<graph::pending_t*> rec{nullptr}; /**< @brief The record, while armed. */
        /** @brief The connection vertex slot of the link the request left by (RFC-0030 §9.1).
         *         Written while the slot is reserved, so a reader that then claims the slot at
         *         the generation it read knows these were that request's. */
        std::atomic<std::uint32_t> conn{0};
        /** @brief The session (a server's) or the connection (`transport_t::link_epoch`) the
         *         send named, the value the send itself used; none when it named neither, and
         *         @ref kByName when it named a peer by its segment (CAN). */
        std::atomic<std::uint32_t> to_index{0};
        std::atomic<std::uint32_t> to_gen{0}; /**< @brief Its generation. */
        /** @brief The handle the two words spell. */
        [[nodiscard]] peer_handle_t to() const noexcept {
            return peer_handle_t{
                wire::pair_t{.index = to_index.load(std::memory_order_relaxed),
                             .generation = to_gen.load(std::memory_order_relaxed)}};
        }
    };
    /** @brief A `to` that names no session and no connection but a peer segment: not valid, and
     *         unlike none, not ended by a departure of one session. */
    static constexpr std::uint32_t kByName = 0xFFFF'FFFFu;
    static constexpr std::size_t kPendingSlots = graph::config_t::kPendingSlots;
    static constexpr std::size_t kPendingChunks = graph::config_t::kPendingChunks;
    static_assert(kPendingSlots >= 1 && kPendingChunks >= 1 &&
                      kPendingSlots * kPendingChunks <= 65536,
                  "config_t::kPendingSlots x kPendingChunks: 1 to 65536 slots (a token spells the "
                  "slot in four hex digits)");
    /** @brief This boot's epoch, every token's first part. */
    const std::uint32_t epoch_;
    /** @brief The first chunk, in the router. */
    std::array<pending_slot_t, kPendingSlots> pending_{};
    /** @brief The chunks past the first, drawn on demand from the link source and never freed
     *         before the router; none in a fixed-index build. */
    std::array<std::atomic<pending_slot_t*>, kPendingChunks - 1> more_pending_{};
    /** @brief Slot @p i of the index, or null for a chunk not drawn yet. */
    [[nodiscard]] pending_slot_t* pending_at(std::uint32_t i) noexcept;
    /** @brief Reserve a free slot, drawing a chunk when every earlier one is taken; `nullopt`
     *         when the index is full or the link source refused the chunk. */
    [[nodiscard]] std::optional<std::uint32_t> reserve_slot() noexcept;
    /**
     * @brief Move @p slot's record off pending: from (pending, g) to (claimed, g), so the caller
     *        may read the record. A cancel that meets it marks it and does not wait.
     * @return True iff the slot was pending at generation @p g.
     */
    static bool claim(pending_slot_t& slot, std::uint32_t g) noexcept;
    /** @brief End @p rec's claimed slot: the record disarmed, then (free, the record's
     *         generation + 1, wrapping). @return True iff a cancel had marked it. */
    static bool release(pending_slot_t& slot, graph::pending_t& rec) noexcept;
    /** @brief End a claimed request with @p out: release it, then run its sink unless a cancel
     *         marked it; the record reads armed until the sink has returned. */
    static void finish(pending_slot_t& slot, graph::pending_t& rec,
                       const graph::pending_outcome_t& out) noexcept;
    /** @brief Put a claimed slot that matched nothing back to pending; or, when an end marked
     *         it meanwhile, end it in that end's place: with no sink for a cancel, else with
     *         `TRANSPORT_DOWN`, counted. */
    void unclaim(pending_slot_t& slot, graph::pending_t& rec) noexcept;
    /** @brief End the request filed in @p slot at generation @p g with `TRANSPORT_DOWN`,
     *         counted: now when it is pending, or, when it is claimed, by marking it for its
     *         claimer. Nothing when it has ended. */
    void end_down(pending_slot_t& slot, std::uint32_t g) noexcept;
    /** @} */
};

}  // namespace tr::net
