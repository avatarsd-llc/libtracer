/**
 * @file
 * @brief The transport seam: one wire technology behind a uniform send / receive interface.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The transport seam: one wire technology behind a uniform interface. The FWD
 * router sends framed bytes (a complete TLV, typically a FWD frame) via send(),
 * and receives inbound frames through a registered receiver callback (which may
 * fire on an internal transport thread). This C++ seam is callback + recv-thread
 * (docs/reference/10 §"Transport ↔ L4: tr::Transport"), an implementation choice
 * (ADR-0013) that matches how a real socket transport's receive loop feeds the
 * FWD router. A transport never sees TLV semantics — only framed bytes.
 */
#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

#include "libtracer/core/config.hpp"
#include "libtracer/core/function_ref.hpp"
#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/peer_handle.hpp"
#include "libtracer/core/peer_names.hpp"
#include "libtracer/core/receiver_slot.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/core/view.hpp"

namespace tr::graph {
struct stats_block_t;
}  // namespace tr::graph

namespace tr::net {

class transport_t;
class fwd_router_t;

/** @brief A resolved directed egress: the link a frame leaves on, and the session it is for
 *         (not valid: the link itself). */
struct peer_route_t {
    transport_t* link = nullptr; /**< @brief The egress; null: nothing resolved. */
    peer_handle_t session{};     /**< @brief Carried to `transport_t::send_on`. */
};

/**
 * @brief The optional multi-peer (bus) capability of a transport link (ADR-0044).
 *
 * A point-to-point link (ws/tcp/udp/quic) carries exactly one peer, so its child
 * NAME fully addresses the far side. A BUS link (CAN) reaches many peers over one
 * wire; this interface is how such a link exposes them to the routing plane with
 * ZERO stored graph state (ADR-0044 §1 — no vertex is ever created for a peer):
 *
 *  - @ref enumerate_peers synthesizes, on the fly, the names of the peers
 *    currently audible on the bus (from the transport kind's own live
 *    announce/heartbeat traffic) — the `:children[]` listing of the link's
 *    connection vertex;
 *  - @ref peer_link resolves one such NAME to a directed sending endpoint, the
 *    seam `child_registry_t` falls back to when a FWD's next `dst` segment
 *    names no static child — so a peer name IS a routable hop segment;
 *  - @ref set_peer_receiver replaces the flat inbound sink with a peer-named
 *    one: each inbound frame arrives tagged with the sending peer's @ref
 *    peer_handle_t, from which @ref peer_name resolves the hop's inbound NAME —
 *    so the return route grown into `src` names the bus peer to route the reply
 *    back to, symmetrically, with no per-request state.
 *
 * Peer names are transport-defined but MUST be deterministic and collision-safe
 * within the bus (the CAN binding derives them from the structured ID's `node`
 * field). All three calls may race the transport's receive thread; impls
 * synchronize internally.
 *
 * **The per-frame identity is the HANDLE, not the name (#1294).** The name is the
 * ADDRESSING surface — @ref enumerate_peers, @ref peer_link and @ref close_peer
 * still speak it, because a name is what a routable `dst` segment carries. The
 * inbound seam speaks handles, because a name is a string a consumer would have to
 * re-derive an identity from on every frame. @ref peer_name is the one bridge
 * between them.
 */
class bus_link_t {
   public:
    /** @brief Visitor invoked once per currently-audible peer name — a synchronous,
     *         non-owning callable reference (ADR-0083 Q10): passing a lambda costs nothing.
     *         The name is spelled for the call and valid during it only; a visitor that keeps
     *         it keeps a copy. */
    using peer_visitor_t = function_ref_t<void(std::string_view)>;
    /** @brief The peer-named inbound sink fn: (ctx, sending peer's HANDLE, frame bytes). */
    using peer_receiver_fn_t = receiver_slot_t<peer_handle_t>::span_fn_t;
    /** @brief The OWNING peer-named sink fn (ADR-0053 §5): (ctx, sending peer's
     *         HANDLE, the reassembled frame as the rope it already is — refcounted
     *         links the receiver may keep, subrope, or forward past the callback). */
    using peer_rope_receiver_fn_t = receiver_slot_t<peer_handle_t>::rope_fn_t;

    /**
     * @brief Visit the peers currently audible on the bus (a live-traffic snapshot).
     * @note Synthesized on the fly — no call allocates peer state or graph structure.
     */
    virtual void enumerate_peers(const peer_visitor_t& visit) const = 0;

    /**
     * @brief Resolve a peer HANDLE back to the peer NAME it addresses — the ONE bridge
     *        between the handle the inbound seam carries and the name the routing plane
     *        grows into `src` (#1294).
     *
     * Every kind answers this as a PURE FUNCTION of the handle, because every kind's peer
     * name already is one: `slot_server_t` names a peer `p<slot>~<gen>` for the slot it
     * landed in and the tenancy generation it was minted at, and @ref can_transport_t names one
     * `n<node>` for its bus node id. So the call takes no lock, allocates nothing, and is safe to
     * make from the delivery callback on the transport's own receive thread — which is where the
     * router makes it, once per inbound frame, exactly where the name used to arrive for free.
     *
     * The answer carries the handle's generation, so it names the SESSION and not merely the
     * slot it occupies: a handle of a departed session formats a name no live peer holds.
     *
     * @param peer    The handle a delivery was tagged with.
     * @param scratch Caller-owned characters the impl MAY format into; at least
     *                `kPeerNameChars`. The returned view points either into @p scratch
     *                or into storage the link owns for its lifetime, so it is valid for as
     *                long as BOTH survive.
     * @retval {} @p peer is not @ref peer_handle_t::valid, or names no peer of this kind.
     */
    [[nodiscard]] virtual std::string_view peer_name(peer_handle_t peer,
                                                     std::span<char> scratch) const = 0;

    /**
     * @brief Resolve a peer NAME to a directed sending endpoint on this bus.
     *
     * The returned transport sends to THAT peer only (the bus binding's directed
     * framing); it is owned by this link and stays valid for the link's lifetime.
     *
     * RESOLVE PER USE — never cache the pointer across a possible departure (#1153).
     * Pointer VALIDITY and peer IDENTITY are two different guarantees, and only the
     * first holds for every kind. Where a kind names peers POSITIONALLY, the endpoint
     * is scoped to the SLOT, not to the session that occupied it: after the named peer
     * departs, a pointer resolved for it addresses whatever session inherits the slot,
     * and the endpoint's own liveness check is satisfied by that stranger. The pointer
     * never dangles; it silently changes who it means. A caller that re-resolves before
     * each send is unexposed, which is why no production caller is affected today —
     * `child_registry_t` resolves and sends in one expression, and a remote subscriber
     * edge stores the peer's handle rather than this pointer (@ref peer_link_of).
     *
     * Which kinds are exposed follows from the naming regime alone:
     *  - IDENTITY-derived names are immune — @ref can_transport_t names a peer `n<node-id>`
     *    for its own bus node id, so the name, the table key and the endpoint are one
     *    identity that no other peer can inherit.
     *  - POSITIONAL names carry their tenancy — @ref slot_server_t names a peer
     *    `p<slot>~<gen>`, so a recycled slot answers a fresh name and a stale one resolves
     *    nothing. The returned POINTER is still slot-scoped: resolve per use.
     *
     * The link outlives every send through the pointer: a caller that sends from its own
     * thread stops sending before the link is destroyed. A router-held link has this from
     * `remove_child` and `graph_t::collect()`; a caller that keeps the pointer itself must
     * give it.
     *
     * @retval nullptr @p peer names no currently-known bus peer.
     */
    [[nodiscard]] virtual transport_t* peer_link(std::string_view peer) = 0;

    /**
     * @brief @ref peer_link with the session the name resolved to: what a forward carries to
     *        the endpoint's @ref transport_t::send_on.
     *
     * The default answers no session, which is right for a kind whose endpoint is one peer's
     * for good: a send through it ignores the token. A kind whose endpoint outlives
     * a session overrides it and answers both from one look at its table; that endpoint has no
     * @ref transport_t::link_epoch.
     */
    [[nodiscard]] virtual peer_route_t peer_route(std::string_view peer) {
        return {.link = peer_link(peer), .session = {}};
    }

    /**
     * @brief Resolve a peer HANDLE to a directed sending endpoint on this bus — the
     *        @ref peer_link a remote subscriber's delivery asks, with the name taken out
     *        (#1941).
     *
     * Answers exactly what @ref peer_link answers for `peer_name(peer)`, and is scoped the
     * same way: to the SESSION the handle names, so a departed session's handle names nobody
     * once its slot is reused. The same resolve-per-use rule holds.
     *
     * Every kind indexes its table by the handle, so no name is formatted or parsed (#2152).
     *
     * @retval nullptr @p peer names no currently-known bus peer.
     */
    [[nodiscard]] virtual transport_t* peer_link_of(peer_handle_t peer) = 0;

    /**
     * @brief Close one peer's connection by NAME, freeing its slot for reuse.
     *
     * Tears down exactly the peer @p peer names, exactly as a remote hangup would:
     * the recycle is asynchronous (the link's own receive loop observes the close
     * and reclaims the slot), so @ref enumerate_peers stops listing it shortly
     * after this returns true. A point-to-point kind (the default) has no
     * per-peer teardown and returns false; a bus link that supports directed
     * teardown overrides this.
     * @retval true  @p peer named an open connection and its teardown was initiated.
     * @retval false @p peer names no open peer, or this kind cannot close one peer.
     */
    [[nodiscard]] virtual bool close_peer(std::string_view peer) {
        (void)peer;
        return false;
    }

    /**
     * @brief The MODE AUTHORITY: true iff this link's peer-named tier exists (#889).
     *
     * A kind that is a bus by construction (the CAN binding) keeps the default `true`.
     * A kind whose multi-peer surface is a WIRING-TIME choice — the tcp/ws listeners,
     * constructed `peer_named` or FLAT — reports that choice here, and its
     * `transport_t::bus()` returns null for the same reason: without the facet the link
     * keeps point-to-point hop naming, inbound frames carry the registered child NAME,
     * and `send()` fans out to every open peer.
     *
     * Each of the six peer-named wiring calls declared below — @ref set_peer_receiver and
     * @ref set_peer_rope_receiver (both spellings each) and @ref set_peer_down_notifier and
     * @ref set_peer_up_notifier — passes this gate, so a link that reports false ends up with
     * an empty `peer_rx_` and neither peer-lifecycle notifier. (A DERIVED class can still reach the
     * protected `peer_rx_` directly; the gate governs this interface's own doors.)
     * It is a query, not a knob: `bus_link_t` is a PUBLIC base, so a flat link's
     * `set_peer_receiver` is reachable by an explicit upcast past the null `bus()`, and
     * before this gate that call silently flipped the link into peer-named delivery the
     * `bus() == nullptr` contract said did not exist.
     *
     * A kind whose mode is CONSTRUCTED — the tcp/ws listeners, i.e. `slot_server_t` —
     * additionally routes its per-frame tier select and its departure seam through the same
     * flag, so for those two "which mode is this link in" has one answer. A kind that is a
     * bus outright keeps its own delivery precedence (the CAN binding still falls back to
     * the flat sink for a single-peer consumer that wired no bus facet), which this gate
     * does not disturb: `peer_named()` is true there.
     * @note Cold path only (wiring frequency, ADR-0047 §4) — an implementation's own
     *       per-frame tier select reads its stored mode directly, never this virtual.
     */
    [[nodiscard]] virtual bool peer_named() const noexcept { return true; }

    /** @brief Whether this kind's peers are SESSIONS, each with a handle of its own that
     *         @ref peer_route answers, so that one may be given a lasting name (RFC-0031
     *         Amendment 1). False for a bus whose peers are named by what they are (CAN). */
    [[nodiscard]] bool names_sessions() const noexcept { return peer_names_.sessions(); }

    /**
     * @brief Install the lasting names of this link's sessions (#3513); the router does, for a
     *        link that @ref names_sessions, and @p names must outlive every use of the link.
     *
     * From then on the link lists a named session by that name, resolves it, and gives a session
     * the name its admission supplies before it is served. Nothing is stored in a build whose
     * `config_t::kLastingNames` is 0.
     */
    void set_peer_names(peer_names_t* names) noexcept { peer_names_.set(names); }
    /** @brief The lasting names of this link's sessions; null when it has none installed. */
    [[nodiscard]] peer_names_t* peer_names() const noexcept { return peer_names_.get(); }

    /** @brief The peer-departure notifier fn: (ctx, the departed peer's HANDLE, its NAME, the
     *         frames its session still held as it closed, which it lost: #3154). The handle
     *         is the one minted at arrival and is RETIRED by this call — after it the link may
     *         hand the same index back at a higher generation. */
    using peer_down_fn_t = void (*)(void* ctx, peer_handle_t handle, std::string_view peer,
                                    std::uint32_t lost);

    /**
     * @brief Register the peer-departure notifier — the bus half of the link-teardown
     *        eviction seam (RFC-0009 §D extended to peer departure).
     *
     * The bus adapter invokes it (possibly on an internal transport thread) each time a
     * peer's session dies — remote hangup, protocol CLOSE, or a teardown initiated by
     * @ref close_peer — carrying the NAME the peer was audible under (the same NAME inbound
     * frames were tagged with, i.e. the routing plane's inbound link name for that peer).
     * `fwd_router_t::add_child` installs a notifier that evicts the departed peer's
     * subscriber edges (`fwd_router_t::link_down`). Must be set before
     * frames flow, like the receivers; a kind with no departure concept simply never
     * fires it. The peer's HANDLE rides alongside the name (#1294) so a consumer that keyed
     * per-peer state by handle at arrival can drop it here without a name lookup.
     * @note REFUSED on a link that is not @ref peer_named — a flat link has no per-peer routing
     *       identity to evict. Its sessions' departures reach the router through
     *       `transport_t::set_session_down_notifier` instead (#2910), and the whole link's
     *       through `transport_t::set_link_state_notifier`.
     * @param fn  The notifier; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible notification.
     */
    void set_peer_down_notifier(peer_down_fn_t fn, void* ctx) noexcept {
        if (peer_named()) store_peer_down(fn, ctx);
    }

    /** @brief The peer-ARRIVAL notifier fn: (ctx, the arriving peer's HANDLE, its NAME).
     *         This is where the handle is MINTED, so it is also where a consumer binds
     *         whatever hangs off it (an intern slot, #1266; an auth subject, #375 Part 2). */
    using peer_up_fn_t = void (*)(void* ctx, peer_handle_t handle, std::string_view peer);

    /**
     * @brief Register the peer-ARRIVAL notifier — the seam that says "this node's own accept
     *        policy just admitted a session", and the boundary ADR-0044 §Decision 1 was
     *        scoped to by its 2026-08-13 amendment (#1223).
     *
     * The mirror of @ref set_peer_down_notifier, fired from the thread that observed the
     * session become usable — for `slot_server_t` that is `accept()` for a raw stream peer
     * and the `101 Switching Protocols` publish for a WS peer, i.e. exactly the transition
     * whose inverse fires the departure notifier.
     *
     * **Only an accepting listener fires it, and that is the whole point.** An
     * announce-census bus (CAN, ADR-0030) learns of a peer from ANOTHER node's traffic, has
     * no closure event by design (RFC-0009 §D.5), and keeps §Decision 1 in full force; it
     * therefore never fires this seam and never grows a session vertex. So "does
     * this kind fire peer-up" IS the announced-peer / accepted-session line, expressed as a
     * capability rather than as a kind check at the consumer.
     *
     * `fwd_router_t::add_child` installs a notifier that registers (or REVIVES) the
     * session's identity anchor in the graph's vertex map, so the session gains an index and
     * a saturating generation. Must be set before frames flow, like the receivers.
     *
     * **An arrival is also the RE-TENANT edge for the peer's SLOT (#1609).** A transport that
     * reuses slots (a slot-positional `p<slot>~<gen>`) fires it once per new session, at the
     * claim, and BEFORE delivering any frame of that session, advancing the generation by
     * one per claim. The router's notifier first reclaims what the predecessor tenancy left:
     * the slot-keyed anchor generation, and the subscriber edges and pending
     * awaits filed under the predecessor's name, which @ref peer_name spells from the
     * arriving handle one generation down. So a predecessor whose departure was never
     * reported leaves nothing for the successor to inherit and nothing for a later
     * name-keyed eviction to confuse with the successor's.
     * @note REFUSED on a link that is not @ref peer_named, for the reason
     *       @ref set_peer_down_notifier is: a flat link has one routing identity for every
     *       peer it carries, so there is no per-session identity to anchor.
     * @param fn  The notifier; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible notification.
     */
    void set_peer_up_notifier(peer_up_fn_t fn, void* ctx) noexcept {
        if (!peer_named()) return;
        // Same ctx-before-fn publication as set_peer_down_notifier, and for the same
        // reason: an accept can land on the driving thread while this wiring is still running.
        peer_up_ctx_.store(ctx, std::memory_order_relaxed);
        peer_up_fn_.store(fn, std::memory_order_release);
    }

    /**
     * @brief Register the peer-named inbound sink (used INSTEAD of `set_receiver`).
     *
     * Must be set before frames flow; delivery may occur on an internal transport
     * thread. When set, it takes precedence over a flat @ref transport_t receiver.
     * @note REFUSED on a link that is not @ref peer_named (#889): a flat link has no
     *       peer-named tier to install into, and admitting the sink here is exactly the
     *       silent mode flip the null `bus()` contract denied.
     * @param fn  The sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set_peer_receiver(peer_receiver_fn_t fn, void* ctx) noexcept {
        if (!peer_named()) return;
        peer_rx_.set(fn, ctx);
    }

    /**
     * @brief Register the peer-named inbound sink from a caller-owned callable.
     *
     * Zero-erasure sugar over the `{fn, ctx}` form: @p sink is bound by address
     * (lvalues only — a temporary would dangle) and MUST outlive every delivery.
     * Routed through the `{fn, ctx}` overload, so the mode gate is stated once.
     */
    template <typename F>
        requires std::invocable<F&, peer_handle_t, std::span<const std::byte>>
    void set_peer_receiver(F& sink) noexcept {
        set_peer_receiver([](void* c, peer_handle_t peer,
                             std::span<const std::byte> f) { (*static_cast<F*>(c))(peer, f); },
                          &sink);
    }

    /**
     * @brief Register the OWNING peer-named sink (ADR-0053 §5) — used INSTEAD of
     *        @ref set_peer_receiver when the bus @ref delivers_ropes.
     *
     * A reassembling bus (CAN groups, fragmented WS) hands the frame up as the
     * rope its reassembly already built — chained refcounted slice views, never a
     * flatten memcpy; transport padding is trimmed by shortening the tail link.
     * A span-only bus never dispatches to this sink (the honesty rule of
     * `transport_t::set_rope_receiver`): install per @ref delivers_ropes.
     * @note REFUSED on a link that is not @ref peer_named (#889), for the same reason
     *       @ref set_peer_receiver is.
     * @param fn  The sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set_peer_rope_receiver(peer_rope_receiver_fn_t fn, void* ctx) noexcept {
        if (!peer_named()) return;
        peer_rx_.set_rope(fn, ctx);
    }

    /**
     * @brief Register the OWNING peer-named sink from a caller-owned callable.
     *
     * Zero-erasure sugar over the `{fn, ctx}` form: @p sink is bound by address
     * (lvalues only — a temporary would dangle) and MUST outlive every delivery.
     * Routed through the `{fn, ctx}` overload, so the mode gate is stated once.
     */
    template <typename F>
        requires std::invocable<F&, peer_handle_t, view::rope_t>
    void set_peer_rope_receiver(F& sink) noexcept {
        set_peer_rope_receiver([](void* c, peer_handle_t peer,
                                  view::rope_t f) { (*static_cast<F*>(c))(peer, std::move(f)); },
                               &sink);
    }

    /** @brief True iff this bus delivers OWNING ropes to the peer-named rope sink
     *         (ADR-0053 §5). */
    [[nodiscard]] virtual bool delivers_ropes() const { return false; }

   protected:
    ~bus_link_t() = default;  // never deleted through this facet

    /**
     * @brief Install the departure notifier with no mode gate: the one store behind
     *        @ref set_peer_down_notifier (peer-named) and a flat link's
     *        `transport_t::set_session_down_notifier` (#2910). The mode is fixed at
     *        construction, so the two never share a link and the one slot serves both.
     */
    void store_peer_down(peer_down_fn_t fn, void* ctx) noexcept {
        // Publish ctx-before-fn with a release store on fn: a transport thread
        // that observes a non-null fn (acquire, in notify_peer_down) is
        // guaranteed to see the paired ctx. Atomic because an internal transport
        // thread may fire the notifier concurrently with this wiring — a fast
        // remote hangup can beat fwd_router_t::add_child's install (the callback
        // thread is already live once the connection opens in the ctor).
        peer_down_ctx_.store(ctx, std::memory_order_relaxed);
        peer_down_fn_.store(fn, std::memory_order_release);
    }

    /**
     * @brief Fire the peer-departure notifier for @p peer (no-op when none installed), with
     *        the @p lost frames its session held as it closed.
     *
     * The bus adapter calls this from the thread that OBSERVED the departure, after its
     * own slot bookkeeping is done and with none of its internal locks held — the
     * notifier re-enters the routing plane (router → graph), which takes graph locks.
     */
    void notify_peer_down(peer_handle_t handle, std::string_view peer,
                          std::uint32_t lost = 0) const {
        const peer_down_fn_t fn = peer_down_fn_.load(std::memory_order_acquire);
        if (fn != nullptr) fn(peer_down_ctx_.load(std::memory_order_relaxed), handle, peer, lost);
    }

    /**
     * @brief Fire the peer-ARRIVAL notifier for @p peer (no-op when none installed).
     *
     * Same contract as the departure notifier below and the same discipline: called from the
     * thread that observed the arrival, after the slot's own bookkeeping is complete and
     * with none of the adapter's internal locks held, because the notifier re-enters the
     * routing plane and takes graph locks. Firing it while a slot lock is held would nest
     * the transport's mutex inside `graph_t::map_mutex_`, the reverse of the order
     * `fwd_router_t` documents.
     */
    void notify_peer_up(peer_handle_t handle, std::string_view peer) const {
        const peer_up_fn_t fn = peer_up_fn_.load(std::memory_order_acquire);
        if (fn != nullptr) fn(peer_up_ctx_.load(std::memory_order_relaxed), handle, peer);
    }

    /** @brief The peer-named delivery-tier slot (the ONE tier-select mechanism);
     *         the bus adapter's receive path dispatches through it. */
    receiver_slot_t<peer_handle_t> peer_rx_;

   private:
    /** @brief Installed peer-departure sink. Atomic: a transport thread may fire
     *         it (notify_peer_down) while add_child is still installing it. */
    std::atomic<peer_down_fn_t> peer_down_fn_{nullptr};
    std::atomic<void*> peer_down_ctx_{nullptr}; /**< @brief Its caller-owned context. */
    /** @brief Installed peer-arrival sink. Atomic for the same reason its departure
     *         twin is: the driving thread can accept while add_child is still wiring. */
    std::atomic<peer_up_fn_t> peer_up_fn_{nullptr};
    std::atomic<void*> peer_up_ctx_{nullptr}; /**< @brief Its caller-owned context. */
    /** @brief The sessions' lasting names (@ref set_peer_names), and whether it has sessions. */
    class peer_names_slot_t {
       public:
        /** @brief Install @p names. */
        void set(peer_names_t* names) noexcept { names_.store(names, std::memory_order_release); }
        /** @brief The installed names, or null. */
        [[nodiscard]] peer_names_t* get() const noexcept {
            return names_.load(std::memory_order_acquire);
        }
        /** @brief Its peers are sessions; said once, as the link is built. */
        void mark_sessions() noexcept { sessions_ = true; }
        /** @brief Whether they are. */
        [[nodiscard]] bool sessions() const noexcept { return sessions_; }

       private:
        std::atomic<peer_names_t*> names_{nullptr};
        bool sessions_ = false;
    };
    /** @brief Its type in a build without lasting names: it stores nothing. */
    struct no_peer_names_t {
        /** @brief Nothing. */
        static constexpr void set(peer_names_t*) noexcept {}
        /** @brief None. */
        [[nodiscard]] static constexpr peer_names_t* get() noexcept { return nullptr; }
        /** @brief Nothing. */
        static constexpr void mark_sessions() noexcept {}
        /** @brief No. */
        [[nodiscard]] static constexpr bool sessions() noexcept { return false; }
    };
    /** @brief See @ref set_peer_names. */
    [[no_unique_address]] std::conditional_t<graph::kLastingNames != 0, peer_names_slot_t,
                                             no_peer_names_t> peer_names_{};

    friend class session_bus_link_t;  // marks peer_names_
};

/** @brief A bus whose peers are SESSIONS (@ref bus_link_t::names_sessions): the base of one that
 *         mints a handle per connection and answers it from `bus_link_t::peer_route`. */
class session_bus_link_t : public bus_link_t {
   protected:
    session_bus_link_t() noexcept { peer_names_.mark_sessions(); }
    /** @brief Never destroyed through this base. */
    ~session_bus_link_t() = default;
};

/**
 * @brief The memory a link draws from, as the one nested member every per-kind link config
 *        carries (#1593, RFC-0028 §8.2).
 *
 * Shared, and deliberately tiny: the transport-vertex lean rule keeps kind-private knobs in
 * the kind's own config struct, and this holds only the two memory planes every link kind
 * has. A deployer that bounds a node points both at its slab; since RFC-0028 slice 10 a
 * `mem_backend_t` IS a `block_source_t`, so one synchronized pool can serve both.
 *
 * Each must outlive the link, and each must be thread-safe on a target where the link's
 * receive thread and a sender run concurrently.
 */
struct link_memory_t {
    /**
     * @brief The RX memory seam (ADR-0042 §2): each inbound frame is read into a segment drawn
     *        from it. Exhaustion is backpressure — the frame is dropped and counted, never an
     *        OOM. Default: the process net sub-pool (#1777).
     */
    mem::mem_backend_t* rx = &mem::net_backend();
    /**
     * @brief The link's EGRESS store (ADR-0079, #873): the per-frame scratch a kind draws
     *        while one outbound frame is in flight — `ws_client_transport_t`'s masked-frame copy
     *        and the base class's gather temporary. A kind with no such draw ignores it.
     *        Default: `mem::io_source()`, not null: the link I/O pool on a static-arena
     *        build that sets `config_t::kLinkIoBytes`, elsewhere the process net sub-pool
     *        (#3093). So a node-wide default
     *        (`transport_vertex_t`'s `link_memory`, #2574) that leaves this out puts every
     *        built-in link's egress store on that source instead of the vertex's
     *        `egress_src`; write `.io = nullptr` to keep `egress_src` (#2612).
     */
    mem::block_source_t* io = &mem::io_source();

    /**
     * @brief The link's connection-STATE store (#1780): what a kind holds for as long as a
     *        connection or the link lives — the link's own endpoint object, a server's slot
     *        table and per-peer sessions, handshake and receive-accumulation buffers, a QUIC
     *        stream-context table. Peer-provoked, so the receiving link pays: a refusal at
     *        runtime sheds that one peer or frame, counted; only a refusal while the link
     *        is being built leaves it inert (`ok()` false). Default: the process net
     *        sub-pool. Kept apart from @ref io so a bound on in-flight egress never caps
     *        how many peers can connect, and the reverse.
     */
    mem::block_source_t* state = &mem::net_source();

    /**
     * @brief The link's THREAD-STACK store (#2288): where each receive or dispatch thread the
     *        link spawns (`tr::static_thread_t`) draws its stack and task block on ESP-IDF, and
     *        its boot record on a host. Its own plane, not @ref state, because a stack is the
     *        largest single block a link draws: on an MCU it would starve a shared value pool,
     *        and a bound on peers or frames must never cap whether a link can receive at all.
     *        Default: `tr::mem::stack_source()`, which on an MCU arena build is a static region
     *        of its own. A refused spawn while the link is built leaves it inert (`ok()`
     *        false); one at a later bring-up step brings the link down. Either way the
     *        source's census counts the refusal. Must outlive the link.
     */
    mem::block_source_t* stack = &mem::stack_source();

    /** @brief @ref io, or `mem::io_source()` when a config left it null. */
    [[nodiscard]] mem::block_source_t& io_or_default() const noexcept {
        return io != nullptr ? *io : mem::io_source();
    }
    /** @brief @ref state, or the process net sub-pool when a config left it null. */
    [[nodiscard]] mem::block_source_t& state_or_default() const noexcept {
        return state != nullptr ? *state : mem::net_source();
    }
    /** @brief @ref stack, or the process thread-stack source when a config left it null. */
    [[nodiscard]] mem::block_source_t& stack_or_default() const noexcept {
        return stack != nullptr ? *stack : mem::stack_source();
    }
};

/**
 * @brief Why a link last dropped an outbound frame (#2788): the value of the
 *        `dropped_tx_cause` noun a link that keeps one publishes from its own `kind_stats()`
 *        in `:stats.link.<child>` (RFC-0010 Amendment 6). One byte, stored on the drop arm
 *        only; the shared drop snapshot does not carry it.
 */
enum class drop_cause_t : std::uint8_t {
    NONE = 0,            /**< @brief No outbound frame dropped since the link was constructed. */
    OVERSIZE = 1,        /**< @brief The frame was larger than the link's per-frame ceiling. */
    LINK_DOWN = 2,       /**< @brief No connection stood to write to, or it went down with the frame
                                     still waiting. */
    SHED = 3,            /**< @brief The link's own bound shed it: a full lane ring (conflate,
                                     drop-oldest, the reliable arm's refusal), the budget for waiting
                                     frames, or a store that refused its block. */
    TRANSPORT_ERROR = 4, /**< @brief The transport failed the write. */
};

/**
 * @brief One transport's shed-frame counters, as a generic `transport_t*` holder
 *        can read them (#932).
 *
 * Before #932 each transport counted *some* of this behind its own concrete accessors,
 * which a consumer that holds only the interface could not call — so swapping tcp for ws
 * or CAN silently lost all drop observability. This is the ONE shape they all answer
 * with, and since #2482 the only one: a counting link keeps its counters in a
 * @ref drop_tally_t and answers with its snapshot. A transport that
 * does not count a given class leaves it zero. Named `drop_stats`, not `stats`: a
 * platform link may already publish a RICHER, kind-specific stats block of its own
 * (`ws_server_transport_t::stats()`), and this seam is only the shed-frame subset every
 * kind can answer.
 *
 * Monotonic since construction, sampled without synchronization: the three fields
 * are read one relaxed load at a time, so a snapshot is eventually-consistent, not
 * an atomic instant across counters.
 */
struct transport_drop_stats_t {
    /** @brief Inbound frames shed rather than delivered — backend exhausted, or the
     *         frame is undeliverable through the injected resources (backpressure). */
    std::uint64_t dropped_rx = 0;
    /** @brief Inbound frames refused as protocol-malformed; for a stream transport this
     *         is also the teardown reason (a desynced stream cannot be re-framed). */
    std::uint64_t malformed_rx = 0;
    /** @brief Outbound frames the caller believed sent that never reached the wire —
     *         oversize for the peer's cap, no peer/dead socket, or a refused gather. */
    std::uint64_t dropped_tx = 0;
};

/**
 * @brief Which of the three @ref transport_drop_stats_t classes a @ref drop_tally_t counts
 *        (#2482) — a build-time choice, so a link with no such class pays no word for it.
 */
struct drop_classes_t {
    bool dropped_rx = true;        /**< @brief Count inbound frames shed (backpressure). */
    bool malformed_rx = true;      /**< @brief Count inbound frames refused as malformed. */
    bool dropped_tx = true;        /**< @brief Count outbound frames that never reached the wire. */
    bool dropped_tx_cause = false; /**< @brief Keep the cause of the last outbound drop: one
                                               byte, for a link that can name it (#2788). */
};

/**
 * @brief A link's shed-frame counters: the storage behind @ref transport_t::drop_stats
 *        (#2482).
 *
 * A counting link embeds one and answers @ref transport_t::drop_stats with @ref snapshot. It
 * is a member of the link, never of the @ref transport_t base: a per-peer facade counts
 * nothing of its own, and reports its owner's tally instead.
 *
 * Each counter is a relaxed word-wide atomic (cpp/core/STYLE.md §Introspection, counting doctrine
 * rules 1 and 5), stepped on the drop arm only. A class @p Classes leaves out has no storage,
 * cannot be counted (the count operation does not exist), and reads zero in the snapshot.
 * Sampled per the snapshot-coherence clause of cpp/core/STYLE.md §Introspection.
 *
 * With @ref drop_classes_t::dropped_tx_cause, an outbound drop is counted together with its
 * cause, and the last one is kept (one relaxed byte store beside the count), read through
 * @ref dropped_tx_cause rather than the snapshot.
 *
 * @tparam Classes The classes this link can drop; the three counters by default, no cause.
 */
template <drop_classes_t Classes = drop_classes_t{}>
class drop_tally_t {
    static_assert(Classes.dropped_tx || !Classes.dropped_tx_cause,
                  "a cause is kept only for the outbound drops a tally counts");

   public:
    /** @brief Count @p n inbound frames shed rather than delivered. */
    void count_dropped_rx(std::size_t n = 1) noexcept
        requires(Classes.dropped_rx)
    {
        dropped_rx_.fetch_add(n, std::memory_order_relaxed);
    }

    /** @brief Count @p n inbound frames refused as protocol-malformed. */
    void count_malformed_rx(std::size_t n = 1) noexcept
        requires(Classes.malformed_rx)
    {
        malformed_rx_.fetch_add(n, std::memory_order_relaxed);
    }

    /** @brief Count @p n outbound frames that never reached the wire. */
    void count_dropped_tx(std::size_t n = 1) noexcept
        requires(Classes.dropped_tx && !Classes.dropped_tx_cause)
    {
        dropped_tx_.fetch_add(n, std::memory_order_relaxed);
    }

    /** @brief Count @p n outbound frames that never reached the wire, all lost to @p cause. */
    void count_dropped_tx(std::size_t n, drop_cause_t cause) noexcept
        requires(Classes.dropped_tx_cause)
    {
        dropped_tx_cause_.store(cause, std::memory_order_relaxed);
        dropped_tx_.fetch_add(n, std::memory_order_relaxed);
    }

    /** @brief The three counters, one relaxed load each; a class not counted reads zero. */
    [[nodiscard]] transport_drop_stats_t snapshot() const noexcept {
        transport_drop_stats_t s;
        if constexpr (Classes.dropped_rx)
            s.dropped_rx = dropped_rx_.load(std::memory_order_relaxed);
        if constexpr (Classes.malformed_rx)
            s.malformed_rx = malformed_rx_.load(std::memory_order_relaxed);
        if constexpr (Classes.dropped_tx)
            s.dropped_tx = dropped_tx_.load(std::memory_order_relaxed);
        return s;
    }

    /** @brief The cause of the last outbound drop, `NONE` before the first (#2788). */
    [[nodiscard]] drop_cause_t dropped_tx_cause() const noexcept
        requires(Classes.dropped_tx_cause)
    {
        return dropped_tx_cause_.load(std::memory_order_relaxed);
    }

   private:
    /** @brief A counter, or nothing when its class is left out; the index keeps the empty
     *         ones distinct types, so they all fold into no storage. */
    template <bool Counted, int I>
    using word_t =
        std::conditional_t<Counted, std::atomic<std::size_t>, std::integral_constant<int, I>>;

    [[no_unique_address]] word_t<Classes.dropped_rx, 0> dropped_rx_{}; /**< @brief Shed inbound. */
    [[no_unique_address]] word_t<Classes.malformed_rx, 1> malformed_rx_{}; /**< @brief Malformed. */
    [[no_unique_address]] word_t<Classes.dropped_tx, 2> dropped_tx_{}; /**< @brief Shed outbound. */
    /** @brief The last outbound drop's cause, or nothing when the link names none. */
    [[no_unique_address]] std::conditional_t<Classes.dropped_tx_cause, std::atomic<drop_cause_t>,
                                             std::integral_constant<int, 3>> dropped_tx_cause_{};
};

/**
 * @brief One pass of the application's clock over a link (#2481, @ref transport_t::sweep):
 *        the `now` and `deadline` it was given, and the earliest next-due time it found.
 *
 * Kind-neutral: a kind builds one per @ref transport_t::sweep call, judges each peer through
 * @ref frozen, adds any deadline of its own through @ref due, and returns @ref next.
 */
struct sweep_t {
    /** @brief The application's clock reading, as passed to the seam. */
    std::uint64_t now = 0;
    /** @brief The oldest record that still counts as alive (at most @ref now). */
    std::uint64_t deadline = 0;
    /** @brief The earliest next-due time found so far, 0 when none. */
    std::uint64_t next = 0;

    /** @brief Fold @p at into @ref next, the earliest wins; 0 (nothing due) is ignored. */
    constexpr void due(std::uint64_t at) noexcept {
        if (at != 0 && (next == 0 || at < next)) next = at;
    }

    /**
     * @brief One verdict of the liveness check (#2198), the rule every kind applies per peer.
     *
     * A peer that owes bytes and is kept is due again one window (`now - deadline`) after its
     * record: the first `now` at which, with the same window, it can be judged frozen. A peer
     * that owes nothing adds nothing, and neither does one this verdict closes.
     *
     * @param owing The peer owes a direction progress (a frame of ours it has not taken, or one
     *              of its own it has begun and not finished).
     * @param stuck It owed a direction progress, and that direction moved no byte since the
     *              previous check.
     * @param since The peer's record: the `now` of the last check that found it moving or owing
     *              nothing. A peer that is not stuck is stamped @ref now here.
     * @return True iff the peer is to be closed. The caller re-stamps @p since once it has.
     */
    [[nodiscard]] constexpr bool frozen(bool owing, bool stuck, std::uint64_t& since) noexcept {
        assert(deadline <= now);  // the seam's precondition; a wrapped window yields a past due
        if (!stuck) since = now;
        if (stuck && since < deadline) return true;
        if (owing) due(since + (now - deadline) + 1);
        return false;
    }
};

/** @brief True iff this build bounds a session's READs under contention (#2774): see
 *         @ref tr::graph::default_config_t::kReadBudget. */
inline constexpr bool kReadBudgetOn = graph::config_t::kReadBudget != 0;

/**
 * @brief One session's READ tally for the current run (#2774), kept in the session's own slot.
 *
 * One word: the run stamp the router's census handed out (bits 31-8) and the READs this session
 * sent in that run (bits 7-0, saturating). A stamp that is not the current run's means zero
 * READs, so closing a run touches no session (`%fwd_router_t::close_read_run`). Written only on
 * the thread delivering the session's frames.
 *
 * The stamp skips 0 and so repeats every 2^24 - 1 closes (about 19 days at one close per
 * 100 ms). A tally last written exactly a multiple of that many runs ago reads as a member of
 * the open run: it skips the census join and resumes its old count, for that one run only.
 *
 * Beside the word, the READs this session was refused over the budget (#2890), counted for the
 * tenancy: a slot's tally is reset whole at a new tenancy, and a link that is one session
 * clears it when it is attached again. Stepped on the refusal arm only, on the delivering
 * thread, and read from any thread, both through a relaxed `std::atomic_ref`.
 */
struct read_tally_t {
    std::uint32_t word = 0;    /**< @brief Run stamp and READ count; 0 ⇒ no READ yet. */
    std::uint32_t refused = 0; /**< @brief READs refused over the budget this tenancy. */

    /** @brief Count one READ refused over the budget; on the delivering thread. */
    void count_refused() noexcept {
        std::atomic_ref<std::uint32_t>(refused).fetch_add(1, std::memory_order_relaxed);
    }
    /** @brief Start a new tenancy's refusal count; any thread. */
    void clear_refused() noexcept {
        std::atomic_ref<std::uint32_t>(refused).store(0, std::memory_order_relaxed);
    }
    /** @brief The READs refused over the budget this tenancy; any thread. */
    [[nodiscard]] std::uint32_t refused_count() const noexcept {
        return std::atomic_ref<const std::uint32_t>(refused).load(std::memory_order_relaxed);
    }
    /** @brief Publish @ref refused_count as `read_budget_refused` (RFC-0010 Amendment 7).
     *  @tparam Block `graph::stats_block_t`, complete where this is called. */
    template <class Block>
    void sample(Block& out) const noexcept {
        out.add("read_budget_refused", refused_count());
    }
};

/** @brief What a `%read_tally_t` becomes when the budget is off: an empty member, no byte, and
 *         no noun to publish. */
struct no_read_tally_t {
    /** @brief Off, nothing is refused. */
    static constexpr void clear_refused() noexcept {}
    /** @brief Off, nothing is refused. */
    [[nodiscard]] static constexpr std::uint32_t refused_count() noexcept { return 0; }
    /** @brief Off, a seam names no `read_budget_refused` (RFC-0010 Am. 1 §D.3). */
    template <class Block>
    static constexpr void sample(Block& /*out*/) noexcept {}
};

/** @brief A session slot's tally member: `%read_tally_t`, or nothing when the budget is off. */
using session_read_tally_t = std::conditional_t<kReadBudgetOn, read_tally_t, no_read_tally_t>;

/** @brief The address of a session slot's tally, the answer `transport_t::inbound_tally` gives. */
[[nodiscard]] inline read_tally_t* tally_of(read_tally_t& tally) noexcept { return &tally; }
/** @brief Off, a slot has no tally to point at. */
[[nodiscard]] constexpr read_tally_t* tally_of(no_read_tally_t& /*tally*/) noexcept {
    return nullptr;
}

/**
 * @brief The node's READ census (#2774): which run is open, and whether two or more sessions
 *        have READ in it. The off arm is empty and answers "not over budget" as a constant.
 *
 * One word, `%fwd_router_t`'s: the run stamp (bits 31-8) and the sessions that READ in the run
 * (bits 7-0, saturating at 2, which is all the budget asks). A session's first READ of a run
 * joins by CAS, so a close racing it makes it join the run that is open.
 *
 * @tparam On `%kReadBudgetOn`.
 */
template <bool On>
class read_census_t {
   public:
    /**
     * @brief Count one READ of the session that owns @p slot, or @p own when the link delivering
     *        it named no slot.
     * @return The tally the READ was counted in iff it is beyond @p budget while two sessions
     *         READ, so the refusal is counted in the same session (#2890); null otherwise.
     * @param slot   The delivering link's `%transport_t::inbound_tally`; null ⇒ the link is the
     *               session.
     * @param own    The tally of a link that is one session.
     * @param budget `%graph::config_t::kReadBudget`.
     */
    read_tally_t* over(read_tally_t* slot, read_tally_t& own, std::uint32_t budget) noexcept {
        read_tally_t& tally = slot != nullptr ? *slot : own;
        std::uint32_t run = word_.load(std::memory_order_relaxed);
        if (((tally.word ^ run) & ~kCount) != 0) {
            while ((run & kCount) < 2 &&
                   !word_.compare_exchange_weak(run, run + 1, std::memory_order_relaxed)) {
            }
            tally.word = run & ~kCount;
            run += (run & kCount) < 2 ? 1u : 0u;
        }
        if ((tally.word & kCount) != kCount) ++tally.word;
        return (run & kCount) >= 2 && (tally.word & kCount) > budget ? &tally : nullptr;
    }
    /** @brief Close the run: the next stamp, no session counted; stamp 0 is skipped, because a
     *         fresh tally (word 0) must never look like a member of the open run.
     *
     * A compare-and-swap from the word it read, so the stamp only moves forward: a closer that
     * stalled between its load and its store cannot put back a stamp that sessions still carry
     * and revive their old counts uncounted. Each close advances the stamp by exactly one. */
    void close() noexcept {
        std::uint32_t run = word_.load(std::memory_order_relaxed);
        std::uint32_t next = 0;
        do {
            next = (run | kCount) + 1;
            next = next != 0 ? next : kCount + 1;
        } while (!word_.compare_exchange_weak(run, next, std::memory_order_relaxed));
    }

   private:
    static constexpr std::uint32_t kCount = 0xFFu; /**< @brief The low byte of both words. */
    std::atomic<std::uint32_t> word_{kCount + 1};  /**< @brief Stamp 1, nobody read yet. */
};

/** @brief The census when the budget is off: no state, never over budget. */
template <>
class read_census_t<false> {
   public:
    /** @brief Never over budget. */
    static constexpr read_tally_t* over(read_tally_t* /*slot*/, no_read_tally_t& /*own*/,
                                        std::uint32_t /*budget*/) noexcept {
        return nullptr;
    }
    /** @brief Nothing to close. */
    static constexpr void close() noexcept {}
};

/**
 * @brief A point-to-point (or bus-facet-exposing) transport link: the byte seam
 *        between the routing plane and one wire (ws/tcp/udp/quic/CAN).
 *
 * The router sends complete TLV frames via @ref send and receives them through an
 * installed sink (@ref set_receiver for borrowed spans, or @ref set_rope_receiver
 * for owning refcounted rope frames when @ref delivers_ropes is true). A multi-peer
 * bus link additionally exposes a @ref bus_link_t facet via @ref bus.
 */
class transport_t {
   public:
    /** @brief The borrowed-span inbound sink fn: (ctx, frame) — the frame is
     *         valid only for the callback. */
    using receiver_fn_t = receiver_slot_t<>::span_fn_t;
    /** @brief The OWNING inbound sink fn (ADR-0042, generalized to ropes per
     *         ADR-0053): (ctx, frame) — each frame is a `rope_t` of refcounted
     *         links the receiver may keep, subrope, or forward — a contiguous
     *         frame is the trivial single-link case ("delivers views" and
     *         "delivers ropes" are ONE capability, not two tiers — CONTEXT.md
     *         §ingress rope delivery). */
    using rope_receiver_fn_t = receiver_slot_t<>::rope_fn_t;

    /**
     * @brief Emit one frame (a complete TLV's bytes) onto the wire.
     *
     * @par The transport plane is BEST-EFFORT by contract, and a drop MUST be counted.
     * This is the one place in libtracer where the refuse-by-value law
     * (`docs/reference/22-backpressure-and-sizing.md` §1, the third reading rule)
     * does not apply, and the reason is not an oversight: **there is no wire carrier for
     * backpressure in v1** (the per-edge credit window is parked as the v2 escalation,
     * RFC-0025 §4.6.1 clause 7). A link that could refuse by value would have nobody to
     * refuse *to* — the caller is a forwarding hop with a frame it cannot un-receive, and the
     * peer cannot be told to slow down. So the contract is:
     *
     * - **`void` is deliberate, and stays.** A returned status here would be a promise the
     *   plane cannot keep: on every real link the frame is queued and written later, on
     *   another task, so "sent" at this call site can only ever mean "accepted", which is
     *   what a `void` already says. Callers MUST NOT read a successful return as delivery.
     * - **A link that drops a frame MUST count it** in @ref drop_stats — `dropped_tx` for a
     *   frame the caller believed sent, `dropped_rx` / `malformed_rx` on the ingress side.
     *   That counter is the ONLY feedback this plane offers, which is exactly why it is
     *   mandatory rather than a courtesy: an uncounted drop is invisible to a deployment,
     *   and `cpp/core/STYLE.md` §Introspection forbids the silent loss it hides.
     * - **The counter is how a monitor closes the loop.** The tally is wire-readable as
     *   `read <any-vertex>:stats.link.<child>` (RFC-0010 Amendment 2), so a supervisor polls
     *   it and reacts, in place of the per-frame refusal v1 has no room for.
     *
     * @note Re-opening this is scoped to **M5** (a real socket transport), where a link that
     *       owns its own socket buffer has something to push back WITH. Until then, "counted
     *       shed" IS the transport contract.
     */
    virtual void send(std::span<const std::byte> frame) = 0;

    /**
     * @brief This link's shed-frame counters — the interface-level observability seam.
     *
     * The DEFAULT is all-zero, which is the honest answer for a link that counts
     * nothing (an in-process or test stub): "no drops observed here", never a
     * fabricated number. A counting transport overrides it with its @ref drop_tally_t's
     * snapshot (#932, #2482); a per-peer facade, with its owner's.
     */
    [[nodiscard]] virtual transport_drop_stats_t drop_stats() const noexcept { return {}; }

    /**
     * @brief Append this kind's own nouns to its `:stats.link.<child>` block, after the three
     *        universal ones @ref drop_stats answers.
     *
     * A kind with counters of its own beyond the shed-frame triple publishes them here: the
     * Noise link's ten `noise_*` nouns (RFC-0033 §5.11) are the first. Readers already ignore
     * unknown names (RFC-0010 Amendment 1 §Compatibility), so a kind that adds nouns breaks no
     * reader. The DEFAULT adds nothing. Called only from the cold `:stats` read path, on any
     * thread, and that includes this link's own receive callback when the read arrived over it:
     * a kind must not hold its own lock across a delivery. Same snapshot rule as
     * @ref drop_stats.
     * @param out The block being sampled; nouns must be literals (`graph::stats_counter_t`).
     */
    virtual void kind_stats(graph::stats_block_t& out) const noexcept { (void)out; }

    /**
     * @brief Scatter-gather send: emit the gathered spans as ONE frame, no flatten copy.
     *
     * Hand a rope's `to_iovec()` straight to the wire. The default gathers into a
     * temporary and calls @ref send(std::span<const std::byte>); transports with native
     * scatter-gather (sendmsg/writev/RDMA SGE) override this to avoid the copy.
     *
     * **The same best-effort contract as @ref send(std::span<const std::byte>)**: `void` is
     * deliberate, and a gather this overload cannot complete is DROPPED and COUNTED in
     * @ref drop_stats (`dropped_tx`) — never truncated, and never silently lost. The default
     * body below is where that rule is enforced for every transport that does not override
     * it.
     *
     * @param iov The spans to emit, in order, as a single frame.
     */
    virtual void send(std::span<const std::span<const std::byte>> iov) {
        // NOTHROW soft-fail (#477/#848): this used a throwing `reserve` + `insert`, which
        // under `-fno-exceptions` ABORTS the node on an exhausted heap rather than shedding
        // the frame. That is reachable on the FORWARD hot path today — `route_fwd_forward`
        // scatter-gathers into `send(iov)`, and a transport that does not override this
        // (`can_transport_t`, and any embedder's) lands here. An egress that cannot allocate
        // must DROP, exactly as every other writer-side allocation on this plane does.
        //
        // The store is a `tr::mem::block_array_t`, NOT a `std::vector` + `try_reserve`:
        // `std::vector::reserve` reports exhaustion by throwing, and under
        // `-fno-exceptions` that is a bare `abort()` inside `reserve` that no wrapper can
        // intercept — so on the profile this body exists for, `try_reserve` can only guess
        // ahead with a nothrow probe and hope nothing takes the block in between (#923).
        // Drawing from the failable seam (ADR-0065) leaves ONE refusable allocation on both
        // profiles.
        std::size_t total = 0;
        for (const auto& s : iov) total += s.size();
        mem::block_array_t<std::byte> tmp(egress_source());
        // Honour the `probe_fail_hook_t::hook` OOM-injection seam explicitly, exactly as
        // `iov_table_t::acquire` does: the hook lives inside `probe_bytes`, which the
        // failable seam does not route through, so a drop leg reached only via
        // `block_source_t::try_alloc` would otherwise be untestable without genuinely
        // exhausting the host heap.
        if (!tr::detail::probe_hook_ok(total)) return;
        if (!tmp.reserve(total)) return;  // heap exhausted ⇒ drop, never abort
        // Reserved exactly, so the copies below cannot grow the block and cannot fail.
        std::byte* out = tmp.data();
        std::size_t off = 0;
        for (const auto& s : iov) {
            if (!s.empty()) std::memcpy(out + off, s.data(), s.size());
            off += s.size();
        }
        send(std::span<const std::byte>(out, total));
    }

    /**
     * @brief Retained send (RFC-0028 §6.9, §8.2): emit @p head followed by @p value's bytes as
     *        ONE frame, where a link that writes LATER keeps the value by reference instead of
     *        gathering a copy of it.
     *
     * The egress half of the lean value path. A remote delivery is a small head (the FWD
     * header, the op, the return route) in front of a published value; the head is the
     * caller's and short-lived, the value is a refcounted block. A link that writes in-call
     * (`writev` under its write lock) needs neither kept, and the DEFAULT below is exactly
     * that: it lowers to @ref send(std::span<const std::span<const std::byte>>) over
     * `head ++ value.links()`, through an iov table on the stack. A link that QUEUES the frame
     * and writes it from another thread overrides this: it copies the head (header-sized) into
     * its queue slot and RETAINS the value (`value_ref_t::keep` — one refcount for a published
     * block), so the payload is written from the block it was published in and never
     * gathered. That is the difference between a queued fan-out to K peers costing K payload
     * copies and costing K refcounts.
     *
     * Same best-effort contract as @ref send(std::span<const std::byte>): `void`, and a frame
     * the link cannot carry (the iov table's overflow refused, the value could not be kept,
     * the queue is full) is dropped, never truncated — and counted in @ref drop_stats by every
     * link that counts, which is every link that overrides this.
     *
     * @warning An overriding link owns the one hazard the queued form adds (RFC-0028 §9 item
     *          6): the frame's bytes now leave in several writes from a queue shared with every
     *          other frame on the socket, so a partial write MUST end the frame's stream (close
     *          the peer), never let another frame's bytes follow it.
     *
     * @param head  The frame's leading bytes, in order. Borrowed for the call only.
     * @param value The payload that completes the frame. Borrowed for the call; a link that
     *              writes later keeps it through `value_ref_t::keep`.
     * @param lane  The vertex the value comes from and the shape of the per-peer ring it waits
     *              in (ADR-0087 §2, #2144): a link that queues per peer keeps one ring per
     *              lane, so one vertex's backlog never displaces another's. A link that
     *              writes in-call ignores it, as the default below does.
     */
    virtual void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
                      const graph::delivery_lane_t& lane) {
        (void)lane;  // written in-call: nothing waits, so there is no ring to choose
        lower_retained(egress_source(), head, value,
                       [this](std::span<const std::span<const std::byte>> iov) { send(iov); });
    }

    /**
     * @brief The retained send to the session @p to names (#2923): a subscription push to a
     *        session, which reaches that session and no other.
     *
     * @p to is the session's handle as `peer_handle_t::bits()`, read off the push edge. The
     * DEFAULT ignores it and calls the retained @ref send, which is right for a link that is
     * one session for its whole life. A link whose connections follow one another takes
     * @ref link_epoch's handle and checks it the same way. A link's per-session endpoint checks it
     * where the frame enters the session's egress, and drops and counts the frame (`dropped_tx`)
     * when the slot no longer holds that session. 0 sends to whichever session holds the slot
     * when the call is made, or on a link with an epoch to the connection the call was made in.
     */
    virtual void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                         const graph::value_t& value, const graph::delivery_lane_t& lane) {
        (void)to;
        send(head, value, lane);
    }

    /**
     * @brief The gathered @ref send of a frame forwarded over this link: to the session @p to
     *        the hop resolved (@ref bus_link_t::peer_route), in the epoch @p to (@ref link_epoch),
     *        or for 0 to the link itself.
     *
     * The DEFAULT ignores @p to and is @ref send(std::span<const std::span<const std::byte>>): a
     * kind whose connections or sessions follow one another overrides it, and sheds the frame,
     * counted, when the epoch or session @p to names has passed. A link that wraps another one
     * forwards this and @ref link_epoch together.
     */
    virtual void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) {
        (void)to;
        send(iov);
    }

    /**
     * @brief The EGRESS store this link's per-send gather allocations draw from
     *        (ADR-0079's net-plane failable store, #873 family 1).
     *
     * Every allocation an outbound frame provokes on this link — the base
     * @ref send(std::span<const std::span<const std::byte>>) gather temporary above, and the
     * `tr::net::iov_table_t` overflow block of the socket transports that build a gather
     * table — is drawn from HERE rather than from the process-wide `%mem::heap_source()`. The
     * entry count and the byte count are both the SENDING peer's choice (a rope's link count
     * x its region count), so this is the seam that makes "bounded node" a property the
     * deployer injects (ADR-0079 §Decision 4) instead of one the library fixes: size the
     * store and the egress path is bounded by it, with exhaustion answered the way it
     * already is — the frame is DROPPED and counted, never truncated and never `abort()`.
     *
     * The default is `mem::io_source()` (#3093): the link I/O pool, apart from the value, table
     * and net sub-pools, on a static-arena build that sets `config_t::kLinkIoBytes`; elsewhere,
     * and on every host, the process net sub-pool.
     */
    [[nodiscard]] mem::block_source_t& egress_source() const noexcept { return *egress_src_; }

   protected:
    /**
     * @brief Lay `head ++ value.links()` out as one gathered frame and hand it to @p sink: the
     *        copy path of a retained send, shared by the default and by a link whose own table
     *        is too narrow for the value.
     *
     * The #1620 (c) table: a delivery's head is a handful of spans and a value is one or two
     * links, so the stack array holds the common frame and the overflow block (from @p src)
     * is the exception, not a per-send allocation. Overflow refused: the frame is dropped
     * exactly as the base gather drops a refused temporary, and @p sink is not called.
     */
    static void lower_retained(
        mem::block_source_t& src, std::span<const std::span<const std::byte>> head,
        const graph::value_t& value,
        function_ref_t<void(std::span<const std::span<const std::byte>>)> sink) {
        std::array<std::span<const std::byte>, 8> inline_iov;
        iov_table_t<std::span<const std::byte>> table(inline_iov, src);
        const std::size_t n = head.size() + value.link_count();
        std::span<const std::byte>* const iov = table.acquire(n);
        if (iov == nullptr) return;
        std::size_t i = 0;
        for (const std::span<const std::byte>& h : head) iov[i++] = h;
        for (const view::view_t& l : value.links()) iov[i++] = l.bytes();
        sink(std::span<const std::span<const std::byte>>(iov, n));
    }

   public:
    /**
     * @brief Wire this link's egress store — the transport-factory injection point.
     *
     * Same contract as the receiver slots: call it during bring-up, BEFORE frames flow. The
     * built-in factories apply it to every socket they construct (the `egress_src` argument
     * of `register_builtin_transports`), which is how a deployer choosing ADR-0079's MID
     * composition hands the whole net plane its own store, or its NARROW fan gives each
     * link's own thread a contention-free one. @p src must outlive this transport.
     *
     * @warning A link's egress store is touched by EVERY thread that sends on that link, so
     *          @p src must declare a concurrency contract covering them (`block_source_t`
     *          §"each source declares its own"). `heap_source_t` does; a
     *          `pool_source_t<tr::no_guard_t>` or a `bump_source_t` does NOT, and belongs to a
     *          link only one thread ever sends on — which is the ADR-0079 NARROW shape, and
     *          the reason it is per-link rather than one node-wide store. None of the six
     *          egress sites holds a transport lock across the allocation, so a locking
     *          @p src introduces no lock-ordering obligation here (#1049).
     *
     * @warning This setter reaches the allocations a send makes THROUGH this base — it does
     *          not re-seat a concrete link's CONSTRUCTION-BOUND buffers. A
     *          `mem::block_array_t` member takes its source in its own constructor and keeps
     *          it for life, so a link that owns one takes the store as a CONSTRUCTOR argument and
     * applies it to both halves there (#873). Wiring such a link only through this setter would
     * leave that buffer on whatever source it was built with.
     */
    void set_egress_source(mem::block_source_t& src) noexcept { egress_src_ = &src; }

    /**
     * @brief Register the borrowed-span sink for inbound frames (the bridge's ingest).
     *
     * Must be set before frames flow; delivery may occur on an internal transport
     * thread. The delivered span is valid only for the callback — a receiver that needs
     * to keep the frame uses @ref set_rope_receiver instead.
     * @param fn  The inbound frame sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set_receiver(receiver_fn_t fn, void* ctx) noexcept { rx_.set(fn, ctx); }

    /**
     * @brief Register the borrowed-span sink from a caller-owned callable.
     *
     * Zero-erasure sugar over the `{fn, ctx}` form: @p sink is bound by address
     * (lvalues only — a temporary would dangle) and MUST outlive every delivery.
     */
    template <typename F>
        requires std::invocable<F&, std::span<const std::byte>>
    void set_receiver(F& sink) noexcept {
        rx_.set([](void* c, std::span<const std::byte> f) { (*static_cast<F*>(c))(f); }, &sink);
    }

    /**
     * @brief Register the optional OWNING inbound sink (the ADR-0042 receiver seam).
     *
     * A transport that can hand up owning frames (its @ref delivers_ropes returns
     * true) delivers each inbound frame to the sink as a `view::rope_t` whose
     * links are refcounted views over segments drawn from a host-injected
     * `mem_backend_t` — the receiver may pin, subrope, or forward the frame beyond
     * the callback (unlike the borrowed span of @ref set_receiver, which dies when
     * the callback returns). A contiguous frame arrives as a single-link rope; a
     * scattered one (a CAN reassembly group, fragmented WS message) crosses this
     * seam AS THE ROPE IT ALREADY IS — reassembly is chaining views, never a
     * memcpy (ADR-0053 §5). Must be set before frames flow; delivery may occur on
     * an internal transport thread.
     *
     * A span-only transport never dispatches to this sink, honestly — there is NO
     * adapter that wraps a borrowed span into a rope whose refcounts would lie
     * about lifetime (ADR-0042 §1). A transport that honors this seam MUST
     * override @ref delivers_ropes to return true, so `fwd_router_t::add_child`
     * installs the receiver matching the link's capability.
     * @param fn  The owning frame sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible delivery.
     */
    void set_rope_receiver(rope_receiver_fn_t fn, void* ctx) noexcept { rx_.set_rope(fn, ctx); }

    /**
     * @brief Register the OWNING sink from a caller-owned callable.
     *
     * Zero-erasure sugar over the `{fn, ctx}` form: @p sink is bound by address
     * (lvalues only — a temporary would dangle) and MUST outlive every delivery.
     */
    template <typename F>
        requires std::invocable<F&, view::rope_t>
    void set_rope_receiver(F& sink) noexcept {
        rx_.set_rope([](void* c, view::rope_t f) { (*static_cast<F*>(c))(std::move(f)); }, &sink);
    }

    /**
     * @brief Begin delivering inbound frames — the second half of a two-phase bring-up.
     *
     * Every sink above says "must be set before frames flow", and for a transport whose
     * receive thread starts inside its own constructor that contract is UNSATISFIABLE from
     * the outside: the thread is already draining the socket while the owner is still
     * installing its sinks, so a frame the peer pushes the instant the connection comes up
     * is decoded into an empty slot and dropped — silently, with no counter moving (#1025).
     * A DIAL connection is where that bites, because the peer's push is triggered by our own
     * connect. This is the window: construct (dial + handshake), install the sinks, then
     * call this.
     *
     * IDEMPOTENT, and the DEFAULT IS A NO-OP — a transport that is already receiving from
     * its constructor has nothing left to do — so an owner may call it unconditionally on
     * any link. `%transport_vertex_t::make_connection` does exactly that, once the link
     * is registered and `%fwd_router_t::add_child` has installed its receiver.
     *
     * @return false when the receive could not start (#2288: its thread's stack or record
     *         was refused by `link_memory_t::stack`, or the platform refused the thread). The
     *         link is then dead: its connection is closed and `ok()` is false, and no
     *         link-down is fired from this call, because the owner may hold its own locks
     *         here. The owner takes the failure as a refused bring-up and rolls the link back.
     *         A repeat call answers what the first did not change: true.
     */
    virtual bool start_receiving() { return true; }

    /**
     * @brief Stop for good, short of being destroyed: the counterpart of
     *        @ref start_receiving.
     *
     * It waits for nothing, on every thread (#2813): it stops delivery, shuts the link's
     * descriptors down (shutdown, never close) and stops the link's driver, then returns. It
     * joins no thread and waits out no callback, so an owner may call it under a lock that a
     * callback takes; at most it waits out a sender's one nonblocking write. No new
     * inbound frame starts delivery once it returns; a callback already in flight may still finish,
     * and does not put the link back on its wait. A connection's peer sees the close then, not at
     * the destructor.
     * The destructor is the one join and the one close: it waits out that callback, joins the
     * link's threads, closes its descriptors and frees, and it runs off every callback thread.
     * Until then the object stays valid and every call on it stays safe, and a send never waits on
     * it: it is shed or counted as a drop, except on a link that keeps its socket or bus until
     * destruction, where it may still leave (see each override). That is the point: an owner that
     * removes a link while a forward that looked it up may still be on its way into it shuts it
     * down at removal and destroys it later, where no such call can remain. `%transport_vertex_t`
     * does that, destroying an owned link at the graph's next `collect()`, and its own destructor
     * runs one, so the links it removes are joined before it returns; a link that owns a thread
     * holds its stack and its descriptors until then.
     *
     * IDEMPOTENT, and safe to follow with the destructor. The DEFAULT IS A NO-OP, which is
     * right for a link with no thread and no descriptor of its own; a link that has either
     * overrides it.
     */
    virtual void shut_down() {}

    /**
     * @brief The application's clock reached @p now (#2481): run every deadline it passed and
     *        answer the next one.
     *
     * The one seam through which a link learns time; @ref transport_vertex_t::sweep calls it on
     * every connection's link, and the application calls it directly on a link it wired by hand
     * (one attached only to the router). What runs is the kind's own:
     *
     * - **Frozen peers (#2198).** A peer OWES bytes in a direction where something waits on it: a
     *   frame of ours it has not taken (TX), or a frame or handshake of its own it has begun and
     *   not finished (RX, where the link tracks one). A peer that owes nothing is idle, and an idle
     *   peer is never closed here. The link records, per peer, the @p now of the last call that
     *   found it moving or owing nothing; a call that finds it owing in a direction with no byte
     *   moved since the previous call, and recorded before @p deadline, closes it as a remote
     *   hangup would and counts the close in the kind's own counter (@ref sweep_t::frozen).
     * - **Other windows.** A kind with a window of its own (an auth handshake, a Noise retry or
     *   attempt) runs it here too, against @p deadline or its own configured spans.
     *
     * libtracer reads no clock and runs no timer for this: @p now and @p deadline are the
     * application's, in whatever monotonic unit it picks; a kind's configured spans (a Noise
     * deadline, a self-heal `backoff`) are read in that same unit, so a node with self-heal links
     * passes `now` in milliseconds, the unit of their keys. The return value tells it when to
     * call next, so it sleeps until then with no idle wakeup; a link that later starts owing
     * (a send, a new peer) can be due earlier, so an application that wants that bounded also
     * calls after such events or on a cadence of its own. A link whose application never calls
     * this runs no window and closes no frozen peer; a self-heal link then makes the one
     * attempt the loss starts, and after that retries only on an op or an `acquire`, never in
     * the background (#2304). Calls must not overlap
     * each other on one link; they may race the link's own threads.
     *
     * The DEFAULT runs nothing and answers 0, which is right for a link with no per-peer
     * connection and no window (an in-process link, a datagram link).
     *
     * @param now      The application's clock, now.
     * @param deadline The oldest progress the application accepts (at most @p now).
     * @return The earliest time, in @p now's units, at which a call has work; 0 when none.
     */
    virtual std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) {
        (void)now;
        (void)deadline;
        return 0;
    }

    /**
     * @brief The owning-delivery capability (ADR-0042 §1): true iff this transport
     *        honors @ref set_rope_receiver by delivering refcounted rope frames.
     */
    [[nodiscard]] virtual bool delivers_ropes() const { return false; }

    /**
     * @brief Liveness: true while this link can still carry frames (#1059).
     *
     * The uniform PULL-side liveness query, the poll twin of @ref set_link_state_notifier's push
     * — an owner can ask any link the same question. It is deliberately NOT the concrete
     * types' `ok()`: `ok()` is the CONSTRUCTED predicate (did construction succeed — a
     * listener's bind, or that a dial STARTED: a tcp dial's connect in flight (#2857), a QUIC
     * or WebTransport dial's handshake begun, #2306), answered once, right after construction
     * (the `make_checked` gate), and it never reverts; THIS is the runtime state, set when the
     * connection comes up — the up the link-state notifier reports — and cleared by the
     * transport's own teardown path when its one connection dies or its dial fails. The two
     * diverge: a dial is `ok()` before it is up, a failed dial stays `ok()` with `link_up()`
     * never true, and after a teardown `ok()` stays true while `link_up()` answers false.
     *
     * The default is TRUE: a connectionless (UDP) or bus (CAN) kind has no closure
     * concept — its link is as up as it ever is — and a multi-peer server outlives any
     * one peer. Connection-oriented transports override it. Implementations read a
     * relaxed atomic (or state that is already atomic): this is a hint, never a
     * synchronisation point, and deliberately carries no is-always-lock-free assertion
     * (one target is an rv32 core without the A extension).
     */
    [[nodiscard]] virtual bool link_up() const noexcept { return true; }

    /**
     * @brief The peer HANDLE of the frame this link is delivering RIGHT NOW — the WHO seam
     *        (#375 Part 2), answerable at either setting of `peer_named` (ADR-0082).
     *
     * The bus seam already tags each frame with its peer, so a peer-named link's consumers
     * never need this. A FLAT link has no such seam by design — one routing identity for
     * every peer it carries — and ADR-0082 is explicit that the two claims are independent:
     * a subject must be reachable at `peer_named=false` or the decouple is not real. This is
     * the door that makes it reachable WITHOUT the addressing facet: the link states which
     * peer the in-flight frame came from, and nothing about where that peer sits in the graph.
     *
     * @warning Valid ONLY for the duration of a receive callback, read on the thread that is
     *          running it. Outside one the answer is unspecified (implementations return the
     *          last delivery's handle or a default one); it is never a query about link state.
     * @return The in-flight frame's peer, or a default-constructed (not
     *         @ref peer_handle_t::valid) handle when this kind has no per-peer identity —
     *         the DEFAULT, so a dialer, a datagram kind and every custom transport keep
     *         today's behaviour: the subject falls back to the inbound link's own name.
     */
    [[nodiscard]] virtual peer_handle_t inbound_peer() const noexcept { return {}; }

    /**
     * @brief True iff this link carries several sessions under one name, so a path through it
     *        names none of them: a stream or WebSocket listener built with `peer_named = false`.
     *
     * A subscription target spelled through such a link is refused, and a permanent one toward
     * a peer of it is too (RFC-0021 Amendment 2 "A link whose peers have no names", Amendment 3
     * rule 6). Asked when a subscription is made, never per frame. The DEFAULT is a link with
     * one peer.
     */
    [[nodiscard]] virtual bool unnamed_peers() const noexcept { return false; }

    /**
     * @brief Where a reply to the frame this link is delivering RIGHT NOW goes back to: an
     *        opaque 64-bit token for @ref send_to (#2911).
     *
     * A link that carries several sessions answers a request to the session that sent it, not
     * to all of them. The DEFAULT is @ref inbound_peer's handle as one integer, which is the
     * session on a stream listener and 0 (the link itself) on a link with no per-peer
     * identity. A UDP listener answers the datagram's source instead, and a link with one
     * connection at a time its @ref link_epoch. Valid on the same terms
     * as @ref inbound_peer, that is only inside a receive callback, on the thread running it.
     */
    [[nodiscard]] virtual std::uint64_t inbound_reply_to() const noexcept {
        return inbound_peer().bits();
    }

    /**
     * @brief This link's epoch as a handle: which of its successive connections is the one
     *        now, for an edge made on the link itself rather than on one of its sessions.
     *
     * A link whose connection can be followed by another one answers it. @ref send_on and the
     * retained @ref send_to take it as a token and refuse a frame whose epoch has passed; on a
     * link that carries several sessions the gathered @ref send_to takes a session's handle,
     * never an epoch. The DEFAULT, not valid, is a
     * link that has none. A kind that overrides it overrides @ref send_on too, whose default
     * ignores the token. Read inside a receive callback it is the delivering connection's;
     * elsewhere the one now, connected or not: an arrival does not change it. A link whose
     * edges outlive its connections answers the delivering connection's epoch inside a
     * callback and, elsewhere, the link itself (not valid).
     */
    [[nodiscard]] virtual peer_handle_t link_epoch() const noexcept { return {}; }

    /**
     * @brief Send @p iov as one frame to the session @p reply_to names (#2911): the reply to
     *        a request, which goes to the session that asked.
     *
     * @p reply_to is a token @ref inbound_reply_to answered while the request was delivered.
     * The DEFAULT ignores it and calls @ref send, which is right for a link that is
     * one session for its whole life. A link that carries several, at once or one after
     * another, sends to that session alone, and drops and counts
     * the frame (`dropped_tx`) when that session has gone, so a reply never reaches another
     * session.
     */
    virtual void send_to(std::uint64_t reply_to, std::span<const std::span<const std::byte>> iov) {
        (void)reply_to;
        send(iov);
    }

    /**
     * @brief The READ tally of the session whose frame this link is delivering RIGHT NOW
     *        (#2774), or null when the link itself is the session.
     *
     * The READ budget's seam, shaped like @ref inbound_peer and valid on the same terms: only
     * inside a receive callback, on the thread running it. A link that carries several
     * sessions (a stream server's slots) answers with the delivering session's tally; the
     * router then counts that READ in it. Null, the DEFAULT, makes the router count the READ
     * against the link's registration. Asked only by a build whose budget is on.
     */
    [[nodiscard]] virtual read_tally_t* inbound_tally() noexcept { return nullptr; }

    /**
     * @brief The SUBJECT token of the peer @p peer names — *who wrote this*, never *where*
     *        (ADR-0082 §Decision 1).
     *
     * Called at the resolve TERMINUS, once per locally-terminating operation, to derive the
     * ACL caller context (ADR-0018's pluggable subject token) and the `graph::write_ctx_t`
     * a HANDLER sees. It is deliberately NOT `bus_link_t::peer_name`: that is an ADDRESSING
     * answer gated on the bus facet, and this must answer on a FLAT link too. A kind whose
     * two answers coincide — the stream servers, whose subject is the same `p<slot>~<gen>` session
     * token their peer name is — implements both from one place.
     *
     * @warning The token attests to NOTHING about the far end on its own: it is minted by
     *          this node's own transport at accept, exactly as ADR-0082 §Guidance warns. An
     *          authenticated subject is the identity-layer's job (ADR-0045); this is the
     *          per-writer discriminator the ACL evaluates until one exists.
     * @param peer    The handle to resolve — typically @ref inbound_peer's answer.
     * @param scratch Caller storage the token may be formatted into, at least
     *                `kPeerNameChars` bytes. The returned view points either into
     *                @p scratch or at storage that outlives the call.
     * @retval {} @p peer is not @ref peer_handle_t::valid, or this kind mints no per-peer
     *            subject — the DEFAULT, on which the terminus falls back to the inbound
     *            link's own name, i.e. exactly the pre-#375 caller context.
     */
    [[nodiscard]] virtual std::string_view peer_subject(peer_handle_t peer,
                                                        std::span<char> scratch) const {
        (void)peer;
        (void)scratch;
        return {};
    }

    /** @brief The link-state notifier fn: (ctx, up) — the link carries its own identity via
     *         ctx, and @p up says which way its one connection went. */
    using link_state_fn_t = void (*)(void* ctx, bool up);

    /**
     * @brief Register the link-state notifier — the point-to-point half of the
     *        link-teardown eviction seam (RFC-0009 §D extended to peer departure), and the
     *        one door a link reports its connection's ups and downs through.
     *
     * The transport invokes it (possibly on an internal transport thread) with `up = false`
     * when its ONE connection dies — remote hangup, protocol CLOSE, or a fatal receive
     * error — and with `up = true` when a connection comes up after construction: a
     * reconnect, a listener's accept, a dial's connect, a flat server's first open session
     * (#2835). Ups and downs alternate, each agreeing with @ref link_up when it fires, with
     * two exceptions: the one down without an up before it is a dial that never connected,
     * and a Noise session boundary's down fires while @ref link_up still reads true, because
     * the new session is already sending (its up follows at once). A notifier that only
     * evicts returns at once on `up = true`, which costs one test.
     * `fwd_router_t::add_child` installs a notifier that evicts the child's subscriber
     * edges under the child's registered NAME (`fwd_router_t::link_down`) on a down. Must
     * be set before frames flow, like the receivers; a connectionless kind (UDP) has no
     * closure concept and never fires it. Fire with no internal transport locks held — the
     * notifier re-enters the routing plane, which takes graph locks.
     *
     * A down that comes before any notifier is installed is not lost (#2306): the link
     * keeps it, and this call reports it, so the installer runs its notifier once itself —
     * after it lets its own locks go, which this call cannot know. The router does so
     * through @ref notify_down, which now finds its notifier installed. A QUIC dial
     * that fails its handshake before the router installs its notifier is the case. An up
     * before the install is not kept: an installer that needs it reads @ref link_up after
     * this call returns, or an up that came in between is lost.
     * @param fn  The notifier; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible notification.
     * @return True iff the link went down before this install: @p fn was not called for it,
     *         and the caller calls it once, with its own locks released.
     */
    bool set_link_state_notifier(link_state_fn_t fn, void* ctx) noexcept {
        // Publish ctx-before-fn (release on fn); the fires' acquire loads pair
        // fn with its ctx. Atomic because a transport's callback thread — spawned
        // in the ctor, so already live — can fire notify_down on a fast remote
        // hangup before fwd_router_t::add_child finishes this install.
        state_ctx_.store(ctx, std::memory_order_relaxed);
        return state_fn_.exchange(fn, std::memory_order_acq_rel) == &missed_down;
    }

    /** @brief The room notifier fn (#2252): @p peer (a session of a bus link, not valid for a
     *         link that is one address) takes frames again after the link's store refused a SAMPLE
     *         the block to wait in, and marked it (`graph::delivery_lane_t::owe`). Called on the
     *         link's driving thread with none of its locks held; the installer sends what is
     *         owed through the link's ordinary doors.
     *  @return True to be called again at the peer's next writable turn. */
    using room_fn_t = bool (*)(void* ctx, peer_handle_t peer);

    /**
     * @brief Install the room notifier (@ref room_fn_t): called with the ctx of @ref
     *        set_link_state_notifier, which the installer sets first.
     *
     * A virtual and not a slot here, so a link that never queues, a session's facade included,
     * carries no byte for it. The DEFAULT ignores the call: what such a link drops waits for its
     * vertex's next write.
     */
    virtual void set_room_notifier(room_fn_t fn) noexcept { (void)fn; }

    /** @brief The session-departure notifier fn: the bus facet's departure shape, (ctx, the
     *         departed session's HANDLE, its name). The handle is retired by the call. */
    using session_down_fn_t = bus_link_t::peer_down_fn_t;

    /**
     * @brief Register the SESSION-departure notifier of a FLAT link that carries several
     *        sessions (#2910): a stream or WebSocket listener constructed with
     *        `peer_named = false`.
     *
     * Such a link has one routing identity for all its sessions, so a mid-life departure is
     * not the link's (@ref set_link_state_notifier fires only when the last session goes),
     * and it has no bus facet to report one through. Yet the router keeps state per session
     * on it: a deferred AWAIT is answered to the session that asked (#2911) and is filed
     * under that session's handle. The link fires this once per departed session that
     * reached `open`, carrying the handle @ref inbound_peer answered for its frames, from the
     * thread that observed the departure, after its own slot bookkeeping and with none of its
     * locks held (the @ref set_link_state_notifier discipline). A last session's departure
     * fires it before the link's down.
     *
     * `fwd_router_t::add_child` installs a notifier that releases the departed session's
     * deferred AWAITs at once, matched by the child's name and the handle. The DEFAULT
     * ignores the call: a link that is one session, or that has no sessions (a datagram
     * kind), never fires it. A peer-named link ignores it too: its departures go through
     * `bus_link_t::set_peer_down_notifier`.
     * @param fn  The notifier; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context; must outlive every possible notification.
     */
    virtual void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept {
        (void)fn;
        (void)ctx;
    }

   protected:
    /**
     * @brief Destroyed only as the class it is, never through this base.
     *
     * Protected and non-virtual (#2022). The one owner of a link through this base is
     * `%tr::mem::poly_ptr_t` (a factory's `transport_ptr_t`), and it records the concrete
     * destructor, so nothing here needs a virtual one. A virtual one would emit a deleting
     * destructor naming `operator delete` in every object that emits a link's vtable, on a
     * build that must name no heap. Own a link as its concrete type, or through
     * `%tr::mem::make_poly`; `std::unique_ptr<transport_t>` no longer compiles.
     */
    ~transport_t() = default;

    /** @brief Fire the link-state notifier with `up = false` — see
     *         @ref set_link_state_notifier for the calling discipline. With none installed
     *         the fire is kept for the next install. */
    void notify_down() const {
        link_state_fn_t fn = state_fn_.load(std::memory_order_acquire);
        while (fn == nullptr)
            if (state_fn_.compare_exchange_weak(fn, &missed_down, std::memory_order_acq_rel,
                                                std::memory_order_acquire))
                return;  // kept: the next set_link_state_notifier reports it
        fn(state_ctx_.load(std::memory_order_relaxed), false);
    }

    /** @brief Fire the link-state notifier with `up = true`, when the link's one connection
     *         comes up after construction. With none installed the fire is dropped: an
     *         installer reads @ref link_up after its install, or this up is lost. */
    void notify_up() const {
        const link_state_fn_t fn = state_fn_.load(std::memory_order_acquire);
        if (fn != nullptr) fn(state_ctx_.load(std::memory_order_relaxed), true);
    }

    /** @brief Call @p fn , the notifier a link kept from @ref set_room_notifier, or do nothing
     *         when it is null: driving thread, no lock held.
     *  @return Whether to call again at the peer's next writable turn. */
    bool notify_room(room_fn_t fn, peer_handle_t peer) const {
        return fn != nullptr && fn(state_ctx_.load(std::memory_order_relaxed), peer);
    }

    /** @brief The delivery-tier slot (the ONE tier-select mechanism, ADR-0042 /
     *         ADR-0053): adapters dispatch inbound frames through it —
     *         `rx_.deliver(view)` for owning frames, `rx_.deliver_borrowed(span)`
     *         for borrowed ones — and key receive-buffer strategy off
     *         `rx_.has_rope()`. */
    receiver_slot_t<> rx_;

   private:
    /** @brief The router replays a down that came before its install
     *         (@ref set_link_state_notifier) through @ref notify_down, the same slot a
     *         transport fires. */
    friend class fwd_router_t;
    /** @brief The mark @ref notify_down leaves in `state_fn_` for a down that found no
     *         notifier. A no-op, so a later fire calls it like any notifier. */
    static void missed_down(void* /*ctx*/, bool /*up*/) noexcept {}
    /** @brief Installed link-state sink, or `missed_down`. Atomic: a transport's callback
     *         thread may fire it (notify_down) while add_child is still installing it. */
    mutable std::atomic<link_state_fn_t> state_fn_{nullptr};
    std::atomic<void*> state_ctx_{nullptr}; /**< @brief Its caller-owned context. */

    /** @brief The injected egress store — see @ref egress_source. Not atomic: it is wired
     *         once during bring-up, before any thread can send on this link, exactly as the
     *         receiver slots are. */
    mem::block_source_t* egress_src_ = &mem::io_source();

   public:
    /**
     * @brief The multi-peer (bus) capability (ADR-0044): non-null iff this link
     *        reaches many peers and exposes them via @ref bus_link_t.
     *
     * A point-to-point transport keeps the default nullptr; a bus transport (the
     * CAN binding) returns its own @ref bus_link_t facet, which the router and the
     * connection vertex consult for peer resolution and peer enumeration.
     */
    [[nodiscard]] virtual bus_link_t* bus() { return nullptr; }
};

/**
 * @brief @p link's BUS facet, or nullptr on a target that closed the bus module out —
 *        the ONE door the routing plane asks through (#375 deliverable 3).
 *
 * At the default binding this is `link.bus()` and nothing else: the `if constexpr` selects the
 * live branch, so every consumer's machine code is byte-identical to the direct call (verified
 * by object-file `cmp` — 68 of 68 objects unchanged). Bound
 * @ref tr::graph::default_config_t::kBusLinks `false`, the call is not merely predicted away —
 * it is not compiled, so the peer-resolution, peer-enumeration and peer-lifecycle code that
 * hangs off a non-null result is unreachable and the linker keeps none of it.
 *
 * Consumers ask through here rather than reading @ref tr::net::kBusLinks so that the
 * point-to-point answer is spelled once. `transport_t::bus()` itself is untouched — still a
 * virtual, still `return nullptr` by default (ADR-0047 §4: peer wiring is a wiring-frequency
 * query, and this adds no template parameter and no dispatch mechanism to any control
 * structure).
 *
 * @warning A DIRECT `link.bus()` call bypasses the gate and is correct only where the caller
 *          IS the bus (a transport's own facet, a test pinning a link's shape). Anything on
 *          the routing plane asks here.
 * @param link The link to interrogate.
 * @retval nullptr @p link is point-to-point, or this target carries no bus module at all.
 */
[[nodiscard]] inline bus_link_t* bus_of(transport_t& link) {
    if constexpr (kBusLinks)
        return link.bus();
    else
        return nullptr;
}

}  // namespace tr::net
