/**
 * @file
 * @brief The L4 in-process graph runtime: the composite vertex tree and the read / write /
 *        await API.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The L4 in-process graph runtime. Holds the Composite vertex tree (ADR-0057:
 * parent/children links, one NAME segment per node; a canonical PATH-payload
 * key resolves by an O(segments) child walk, docs/reference/02 §dispatch) and
 * exposes the entire data API: read / write / await (ADR-0006). The hot path
 * resolves a vertex_t* once (at registration or via one guarded lookup), then
 * read/write/await on that handle are lock-free in the LKV slot. subscriber_t fan-out + field-write
 * land in M3b; M3a delivers values via the LKV and the blocking await.
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "libtracer/core/error.hpp"
#include "libtracer/core/function_ref.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/link_id.hpp"
#include "libtracer/core/link_index.hpp"
#include "libtracer/core/mem_chunked_map.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_sorted_map.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/core/mem_string.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/path_object.hpp"
#include "libtracer/core/reclaim.hpp"
#include "libtracer/core/seq_latch.hpp"
#include "libtracer/core/sink_slot.hpp"
#include "libtracer/core/status.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/vertex.hpp"
#include "libtracer/core/vertex_handle.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::wire {
class tlv_node_t;  // fwd-decl: the child factory takes a `const tlv_node_t*` config (no L2
                   // pull-in).
}

namespace tr::net {
class fwd_router_t;  // fwd-decl: the door that arms a `graph::pending_t` (no net pull-in).
}  // namespace tr::net

namespace tr::detail {

/**
 * @brief Test seam: called by a subscriber's admission (`graph_t::admit_subscriber`) between
 *        raising the vertex's subscriber count and changing its edge slot, under the shared
 *        map hold, so a test can run a racing write or assign at exactly that point (#2849).
 *
 * The #635 and #1140 guards in `graph_test.cpp` use it. A run that puts the #635 defect back
 * (the raise trailing the slot change) keeps this call between the two. Install it before the
 * subscribe and clear it before the test returns. It must not take the map lock itself;
 * another thread may. Consulted only when the build binds
 * `%tr::graph::default_config_t::kFaultInjection` (#1719): a default build carries no branch
 * for it.
 */
struct admit_count_raised_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() noexcept = nullptr;
};

}  // namespace tr::detail

namespace tr::graph {

class graph_t;

// There is no in-process dispatch-depth cap: a SUBSCRIBER delivery TERMINATES at its
// target (ADR-0051 / RFC-0007) — store + notify, never a re-dispatch to the target's
// own :subscribers[] — so a dispatch-level cycle cannot form and there is nothing to
// bound. Propagation past a target is exclusively the target's own logic (a controller
// re-emitting on its execution). The former kMaxDispatchDepth (ADR-0014/0015) is deleted
// with nothing replacing it (the no-synthetic-limits principle, RFC-0006).

/**
 * @brief What the producer fan-out hands a remote subscriber's delivery sink (#136).
 *
 * A pure description of one remote subscription edge: the consumer's accumulated
 * return route and the pair of the link it delivers over, both opaque to L4. The injected
 * sink (a `tr::net` concern — @ref graph_hooks_t::remote_delivery) interprets these: it
 * dereferences @ref link to a transport child (#1941: a pair deref, no name scan) and emits
 * a `FWD{WRITE}` (RFC-0004 §D). @ref return_route is a refcount clone of the stored route segment
 * (ADR-0041 §2) — the sink may rope it into an egress frame, and it stays alive across a concurrent
 * unsubscribe.
 */
struct remote_delivery_t {
    link_pair_t link;          /**< @brief The pair of the link the edge delivers over. */
    view::view_t return_route; /**< @brief Consumer return route (PATH TLV view, refcount clone). */
    /** @brief Completed reverse bound route (`PATH_REF` view, refcount clone; empty ⇒
     *         canonical-only). Element 0 is this node's own reference, consumed locally by
     *         the sink per delivery — RFC-0024 §7.1 amendment 1. */
    view::view_t reverse_route;
    /** @brief The edge's stored ACL fan-in context (#81) — the subject the sink's local
     *         element-0 consumption re-checks §6.2 under. */
    std::string_view caller;
    /** @brief The ring this delivery waits in toward its peer, keyed by the edge and shaped
     *         by the local vertex at subscribe time (ADR-0087 §2, #2144). */
    delivery_lane_t lane;
};

/**
 * @brief The remote-delivery sink itself — what @ref graph_hooks_t::remote_delivery
 *        installs and the producer fan-out calls per remote subscription edge.
 *
 * @note The ADR-0047 `{fn, ctx}` shape, NOT a `std::function` (#1049) — see
 *       @ref subject_lookup_fn_t for why. This is the one of the three on the WRITE hot
 *       path, so it is also the one where the `std::function` indirect call and its
 *       destroy-on-assign were most expensive; @p ctx is caller-owned (the
 *       `tr::net::fwd_router_t`) and must outlive every dispatch the graph can still make,
 *       exactly as `receiver_slot_t`'s context must.
 */
using remote_delivery_fn_t = void (*)(void* ctx, const remote_delivery_t& sub,
                                      const value_t& value);

/**
 * @brief Announce that THIS thread holds no `%edge_view_t` snapshot and drain whatever that
 *        made reclaimable — the quiescent point of a cross-thread grace period (ADR-0080).
 *
 * Compiles to nothing at all under @ref tr::graph::reclaim_strict_t. Under the default,
 * @ref tr::graph::reclaim_qsbr_t, it does two things, and both are
 * cheap-and-early-out rather than conditional on the caller knowing anything:
 *
 * 1. drains the shared retired table of every `{ctx, release}` pair whose grace period has now
 *    elapsed — guarded by one relaxed load of a count that is 0 on a node not mid-teardown;
 * 2. when this build also binds `%hazard_slot_t`, self-drains THIS thread's private retired LKV
 *    list via the already-shipped `%tr::graph::detail_hp::retire_and_flush`, which is the half
 *    of [#897](https://github.com/avatarsd-llc/libtracer/issues/897) ADR-0080 asks this policy
 *    to discharge: the displacing thread frees its own parked nodes at its own quiescent point,
 *    so `~hazard_slot_t` never has to reach across a live thread's private list. It costs
 *    `%lkv_slot.hpp` no code — the function's own early-out makes it free on a thread that
 *    parked nothing.
 *
 * Called automatically by every outermost dispatch exit; @ref graph_t::thread_quiescent is the
 * opt-in spelling for a thread that reaches a quiescent state WITHOUT dispatching.
 */
template <class P>
inline void pass_quiescent_state() noexcept {
    if constexpr (P::kDefersToDispatchExit) {
        detail_qsbr::drain();
        if constexpr (std::is_same_v<lkv_slot_t, hazard_slot_t>)
            detail_hp::retire_and_flush(nullptr);
    }
}

/**
 * @brief A `:subscribers[]` entry's identity, the result of an append (RFC-0030 §9.7): its slot
 *        and its generation. On the wire it is one `VALUE` of 8 bytes, the `u32` slot then the
 *        `u32` generation, little-endian. Every admitted edge has a generation, an owner's
 *        local one included (#3429); 0 names no entry.
 */
struct subscriber_entry_t {
    std::uint32_t slot = 0;       /**< @brief The `:subscribers[N]` slot index. */
    std::uint32_t generation = 0; /**< @brief The entry's generation, never reused in its slot. */
};

/**
 * @brief An opaque handle to ONE in-process subscription — the token @ref graph_t::unsubscribe
 *        removes it by (ADR-0049 host-SDK sugar for the wire `:subscribers[N]` clear).
 *
 * Returned by the callback-form @ref graph_t::subscribe overloads, and by
 * @ref graph_t::subscription_at for any slot (#2024). It names a producer vertex and
 * one entry of that vertex's `:subscribers[]`, by its slot and the entry's generation (#3429);
 * the vertex is pinned for the graph's lifetime (ADR-0057 — vertices are never freed). The
 * generation makes it name that edge alone: once it is unsubscribed the slot may be reused by a
 * later subscribe, and the handle then names nothing, so a second or stale unsubscribe answers
 * `NOT_FOUND` and leaves the new edge installed. Trivially copyable, a pointer and two words —
 * pass it by value.
 *
 * Opaque the same way @ref vertex_handle_t is, and for the same reason (ADR-0056): the pair it
 * carries is `graph_t`'s state, not the caller's. `graph_t` is the sole `friend` — the only code
 * that can build one from a vertex and a slot, and the only code that can read either back — so a
 * caller can neither reach the `vertex_t` behind a live subscription (whose slot mutators are only
 * valid under the graph's locks) nor forge a handle from an arbitrary pointer and index and hand
 * it to @ref graph_t::unsubscribe (@ref graph_t::subscription_at pairs only a vertex handle the
 * graph issued with a slot number). A default-constructed handle names no subscription and
 * unsubscribes to a `NOT_FOUND` no-op, as does one naming a slot that holds no edge or another
 * edge. A caller observes a handle through @ref operator==, through @ref entry (the slot and
 * generation an append answers on the wire) and through @ref graph_t::subscription_address,
 * which reads back the wire address it stands for (`<producer>:subscribers[N]`).
 *
 * @section subscription_reclamation The reclamation guarantee this handle carries (ADR-0080)
 *
 * `unsubscribe()` retires the edge, but the fan-out path snapshots a vertex's edges and
 * dispatches OUTSIDE every lock, so a snapshot taken before the retirement still names the
 * subscriber's `{fn, callback_ctx}` pair — the one leg of an `%edge_view_t` snapshot the
 * library does not own a copy of. WHEN that pair becomes safe to free is therefore a real
 * question, and ADR-0080 answers it with a **build-time-closed, per-target policy**
 * (@ref tr::graph::default_config_t::reclaim_policy_t), not with a runtime contract asking
 * the caller to reason about in-flight state.
 *
 * **This build's guarantee is the one stated on the bound policy** —
 * @ref tr::graph::reclaim_qsbr_t (the default on every target) or
 * @ref tr::graph::reclaim_strict_t (the opt-out). Under both the library owns the tracking and
 * SIGNALS release through the @ref tr::graph::subscriber_release_fn_t hook of
 * @ref graph_t::unsubscribe(const subscription_t&, subscriber_release_fn_t): the hook runs
 * exactly once, outside every graph lock, at that policy's grace point. **There is nothing to
 * poll and nothing to wait on** — that shape is precisely what ADR-0080 §Decision 4 rejects.
 *
 * Under the default the grace period spans every dispatching thread, so the hook may run on a
 * thread other than the `unsubscribe()` caller — a cross-thread grace period cannot promise
 * otherwise without blocking — and must be short, thread-safe and non-blocking; that is stated
 * on the policy itself. @ref tr::graph::reclaim_strict_t runs it inline on the caller's thread,
 * and is sound only where no dispatch is live when the caller unsubscribes.
 */
class subscription_t {
   public:
    /** @brief A handle naming no subscription — @ref graph_t::unsubscribe answers `NOT_FOUND`. */
    subscription_t() = default;

    /** @brief Two handles compare equal iff they name the same entry on the same producer
     *         vertex. (`!=` is synthesized.) */
    [[nodiscard]] friend bool operator==(const subscription_t& a,
                                         const subscription_t& b) noexcept {
        return a.vertex_ == b.vertex_ && a.entry_.slot == b.entry_.slot &&
               a.entry_.generation == b.entry_.generation;
    }
    /** @brief The entry this handle names: its `:subscribers[N]` slot and its generation, never
     *         0 for an admitted edge (#3429). */
    [[nodiscard]] subscriber_entry_t entry() const noexcept { return entry_; }

   private:
    friend class graph_t;  // sole constructor + the only code that reads the producer back.
    subscription_t(vertex_t* vertex, subscriber_entry_t entry) noexcept
        : vertex_(vertex), entry_(entry) {}
    vertex_t* vertex_ = nullptr; /**< @brief The producer vertex the edge lives on. */
    subscriber_entry_t entry_{}; /**< @brief The entry: its slot and generation (#3429). */
};

// Pass-by-value, as the doc comment above promises: privatizing the pair costs no wrapper.
static_assert(std::is_trivially_copyable_v<subscription_t>);

/**
 * @brief Where a subscription lives: the address `<producer>:subscribers[N]` a
 *        @ref subscription_t stands for, as @ref graph_t::subscription_address reads it back.
 */
struct subscription_address_t {
    vertex_handle_t producer; /**< @brief The producer vertex the edge lives on. */
    std::size_t slot;         /**< @brief The `:subscribers[N]` slot index. */
};

/**
 * @brief The pluggable subject seam (ADR-0018, #81, #1781): caller context → subject token,
 *        written into CALLER storage.
 *
 * Maps an operation's caller context — this node's NAME for the inbound link a remote FWD
 * arrived on — to the subject token ACL evaluation matches against ACE subjects: opaque bytes,
 * appended to @p out. The token is identity-provenance: v1 typically writes the
 * transport-authenticated peer id for a link; a stronger (PKI) token slots in later without
 * changing the ACL model. @p out is empty on entry and is drawn from a stack-first frame the
 * ACL gate owns, which spills to the graph's table source only for a token past 64 bytes, so a
 * gated operation allocates nothing for its subject. No owning container crosses the seam
 * (ADR-0083 Decision 11).
 *
 * @warning The ERROR arm is a **deny**, not a fallback (#905). A seam that cannot name the
 *          caller returns `std::unexpected(wire::err_t::ACCESS_DENIED)` and the operation
 *          fails `status_t::PERMISSION_DENIED` at every gate — READ, WRITE, the
 *          `:subscribers[N]` gate, and remote-edge fan-in delivery. A refused append
 *          (the source is exhausted) answers another code, such as `FLOW_BACKPRESSURE`: the
 *          operation is refused the same, and `expire_subscriptions` keeps the caller's edges.
 *          It is never invoked with an empty caller: the empty (local API) context is the
 *          trusted-by-convention channel and `graph_t::acl_allows` short-circuits it BEFORE
 *          the seam, so a remote identity — which always carries a non-empty inbound link
 *          NAME — cannot reach the trusted arm. A token spelling `EVERYONE@` is refused at
 *          every gate (#908).
 *
 * Every gate refuses the operation on any error code. @ref graph_t::expire_subscriptions
 * also reads the code: on `ACCESS_DENIED` it clears the edges admitted under that caller, and on
 * any other code it keeps them and judges them again on its next call.
 *
 * @note The ADR-0047 `{fn, ctx}` shape, NOT a `std::function` (#1049): assigning a
 *       `std::function` destroys the old target, so a setter racing a gate would free the
 *       seam's captured state while a reader was inside the call. A bare function pointer is
 *       publishable in one word, so the pair lives in a @ref tr::sink_slot_t and the gate reads
 *       a coherent snapshot. Whatever state the seam needs travels in @p ctx, which the caller
 *       owns and must keep alive across every possible gated operation.
 *
 * **The application's `now` rides beside the token (RFC-0037, #2308).** The library reads no
 * clock. An ACE's `expires_ns` is compared against the value the seam writes into @p now_ns,
 * in ns on the application's own clock, whose epoch is the application's choice and must
 * match how it writes `expires_ns`. @p now_ns arrives holding @ref kAceNowUnknown. A seam
 * that leaves it there supplies no `now`, and every leased ACE then fails closed: a leased
 * ALLOW grants nothing and a leased DENY still refuses. The gate reads @p now_ns only when
 * the effective ACL it evaluates holds a lease, so standing grants never depend on it. Only
 * the owner writes `:acl`, so an application that never issues a lease may leave it alone,
 * and one whose clock read is not cheap need only write it while it has leases out.
 *
 * Install it as @ref graph_hooks_t::subject_lookup. It replaced the returning form
 * (`subject_resolver_fn_t`, a `std::vector` token), deleted by #2239.
 */
using subject_lookup_fn_t = std::expected<void, wire::err_t> (*)(void* ctx, std::string_view caller,
                                                                 mem::bytes_t& out,
                                                                 std::uint64_t& now_ns);

/**
 * @brief One mutation of a producer's `:subscribers[]`, by any door — what @ref
 *        graph_hooks_t::subscription_observer reports.
 *
 * Every door reports (ADR-0076 Amendment 1, #3447): a peer's subscribe over the wire, a
 * `:subscribers[]` field write under any caller, the owner's included, both `subscribe()`
 * sugars, `unsubscribe()` and a `[N]` clear. An app that wires edges itself and needs only what
 * others caused tells its own apart by @ref subject, which is empty for the trusted owner. A
 * link's departure is still reported once, as the admission hook's `END` for the session,
 * never as one `REMOVED` per edge.
 *
 * Both path fields are CANONICAL KEYS (concatenated NAME records — the `PATH` payload,
 * docs/reference/03), never a slash-spelled string: that is the form the graph addresses
 * by, and rendering one is the consumer's choice, not a cost the event imposes. Every view
 * field is BORROWED for the duration of the callback only — copy what outlives it.
 */
struct sub_event_t {
    /** @brief Which way the slot moved. */
    enum class kind_t : std::uint8_t {
        ADDED,  /**< @brief A slot was appended, or an empty slot filled by a `[N]` replace. */
        REMOVED /**< @brief An active slot was cleared, or displaced by a `[N]` replace. */
    };

    /** @brief Whether a slot gained a subscriber or lost one. */
    kind_t kind = kind_t::ADDED;
    /** @brief Canonical key of the PRODUCER — the vertex whose `:subscribers[]` changed. */
    wire::key_view_t producer;
    /**
     * @brief Canonical key decoded from the `SUBSCRIBER`'s `PATH` child — WHAT the record
     *        says, verbatim.
     *
     * EMPTY when the record carries no well-formed `PATH` at all (a bare remote subscriber,
     * whose consumer is named only by its return route over @ref link).
     *
     * @warning Read it as the SPELLING the record carried, not as a local vertex. On a wire
     *          subscribe it is one of two things and the event cannot tell them apart: a path
     *          through one of THIS node's mounts, which `subscribe_wire` resolves and binds
     *          the edge to (RFC-0021 §4.B.1), or the consumer's address at ITS OWN root, which
     *          resolves to nothing here and is dropped as a re-dispatch target — delivery then
     *          rides the return route (RFC-0004 §D).
     *          On a local-target append it IS a key in this graph. The three are not
     *          distinguishable from the event alone; @ref link tells the observer which
     *          transport the op came from, and the app's own wiring says the rest.
     */
    wire::key_view_t target;
    /**
     * @brief This node's NAME for the transport link the op arrived on; EMPTY for an op the
     *        owner made locally, which no link carried.
     *
     * Not the caller context: since #1846 a session that binds a subject of its own writes
     * under that subject, which several links may share. An op no link carried (an embedder's
     * `graph_t::write` naming its inbound link as the caller) reports that caller (#943).
     */
    std::string_view link;
    /**
     * @brief The admission SESSION the edge is charged to: the string @ref session_event_t
     *        carries for it, on its `ADMIT` and on the `END` that takes it down (#3376).
     *
     * An `ADDED` names the session its admission charged; a `REMOVED` names the session the
     * removed edge was charged to, which on a `[N]` replace or clear is not necessarily the
     * caller's own. It differs from @ref link when the edge delivers over another link than
     * the one the op arrived on (a subscribe whose target descends a mount). EMPTY for an edge
     * with no session: one into a vertex of this node, whoever wrote it.
     * EMPTY in every event of a build without `config_t::kSessionAdmission`, which charges no
     * session.
     *
     * Named as the edge's `RELEASE` names it, by @ref graph_hooks_t::link_name for the edge's
     * stored link. With the session seam on but no `link_name` installed (the misconfiguration
     * that hook's doc describes) it agrees with `RELEASE`, the edge's caller, and not with the
     * name its `ADMIT` carried.
     *
     * @note No `REMOVED` fires per edge when a link goes down (ADR-0076): the departure is
     *       reported once, as the admission hook's `END` for the session. An app that keys a
     *       per-session edge count by this field drops that session's whole count on its `END`.
     */
    std::string_view session;
    /** @brief The `:subscribers[]` slot index the event concerns (RFC-0009 §D.2 stable). */
    std::size_t slot = 0;
    /**
     * @brief The SUBJECT the subscribe gate approved for the op (#3459): the writer's, as the
     *        ACL caller context the gate ran under (ADR-0082). EMPTY for the trusted owner.
     *
     * A wire subscribe that carried no subject of its own is gated, and reported, as its link's
     * name. Borrowed for the callback only, like @ref producer and @ref target.
     */
    std::string_view subject;
    /**
     * @brief The generation of the entry the event concerns (RFC-0030 §9.7, #3459): the one a
     *        guarded `:subscribers[N]` clear accepts, the added entry's on `ADDED` and the
     *        removed entry's on `REMOVED`.
     *
     * Together with @ref slot it names the entry, so an app may act on the slot safely. Never 0:
     * every admitted edge carries one, an owner's local edge included (#3429).
     */
    std::uint32_t generation = 0;
};

/**
 * @brief The app-installable subscription observer: every door's `:subscribers[]` mutation
 *        (ADR-0076 Amendment 1).
 *
 * @warning Runs SYNCHRONOUSLY on the resolver's thread, inside the operation it reports, and
 *          the reply is not assembled until it returns — so it must be cheap and
 *          non-blocking, and it MUST NOT re-enter `graph_t`. It is called outside every
 *          graph lock (the admission door has already released the vertex stripe lock and
 *          the map lock), so a re-entrant call does not self-deadlock; it is refused on the
 *          simpler ground that an observer which mutates the graph while a `:subscribers[]`
 *          write is mid-flight makes the event stream depend on its own side effects.
 *          Deferral — queueing the event and acting on it from the app's own task — is the
 *          APP's job, exactly as it is for @ref graph_hooks_t::remote_delivery.
 *
 * @note The ADR-0047 `{fn, ctx}` shape, NOT a `std::function` (#1049) — see
 *       @ref subject_lookup_fn_t for why. @p ctx is caller-owned and must outlive every
 *       subscription mutation the graph can still report.
 */
using sub_observer_fn_t = void (*)(void* ctx, const sub_event_t& event);

/**
 * @brief What the transport plane made of a wire `SUBSCRIBER`'s `PATH` target, resolved
 *        from THIS (the producer's) root — RFC-0021 §4.B.
 *
 * The target is one ordinary address in the producer's own frame, so deciding whether it
 * leaves this node is a mount question and mounts are the transport plane's (ADR-0061's
 * strip-K descent over the child registry). L4 cannot name that plane, so the split arrives
 * through the `%wire_target_fn_t` seam and this struct is the whole of what L4 needs: the
 * link to deliver over, and the route to deliver with.
 */
struct wire_target_split_t {
    /**
     * @brief The matched mount's REGISTRY identity — what the delivery sink resolves the
     *        link by. EMPTY means no mount matched: the target names a vertex of this node,
     *        or nothing.
     */
    std::string_view link{};
    /**
     * @brief The residual NAME records BELOW the mount — the delivery route the first hop
     *        forwards, exactly as an inbound `FWD`'s `dst` would carry it. Borrowed from the
     *        key handed to the seam, so it is valid only for the duration of the call.
     */
    std::span<const std::byte> residual{};
    /**
     * @brief @ref link's INTERNED identity, when the resolver had one to give (#1437).
     *
     * A mount-routed target REBINDS the key the subscriber index is written under, from the
     * link the subscribe arrived over to @ref link — so the token the arrival carried
     * (`subscribe_wire`'s `link_token`) names the wrong link and is correctly ignored, and
     * the admission falls through to the name door's scan. That is the one un-carried door
     * that runs per SUBSCRIBE rather than per hangup. A resolver that can answer this cheaply
     * — the transport plane can: a mount is a registered child with a durable word to keep
     * @ref graph_t::intern_link_hinted's slot hint in — closes it, and one that cannot leaves
     * this default and gets exactly today's behaviour.
     *
     * An OPTIMISATION and only that. It is checked against @ref link at the index door like
     * every other carried token, so a resolver that answers a token for some other link
     * degrades to the lookup instead of mis-indexing.
     */
    link_id_t token{};
    /**
     * @brief The matched mount's pair — its connection vertex's slot — which the edge stores
     *        and delivers over (#1941). Not valid exactly when @ref link is empty.
     */
    link_pair_t pair{};
    /**
     * @brief A mount WAS named, but it cannot carry a directed delivery — the target named
     *        the mount or a bus peer exactly (nothing below it), its first hop landed on a
     *        bus link's own NAME (ADR-0073 §3 / RFC-0020), or the link is a listener whose
     *        peers have no names. RFC-0021 §B.3: the subscribe-write is REJECTED (§F).
     */
    bool unroutable = false;
    /**
     * @brief On an @ref unroutable answer, the lasting name that no session of the mount has
     *        now, when that is all that is missing (RFC-0031 Amendment 1 rule 8); else empty.
     *        @ref pair then names the mount and @ref residual the route below the name. The
     *        owner may have a permanent subscription wait for it.
     */
    [[no_unique_address]] lasting_name_t absent{};
    /**
     * @brief Set with @ref unroutable exactly when the hop is REFUSED: the first hop below a
     *        bus link is the bus's own NAME (ADR-0073 §3 / RFC-0020), or a lasting name that
     *        no session holds now (@ref absent). A bus PEER first hop leaves it clear, because
     *        the forward hop routes that one. A request through a door answers it
     *        `INVALID_PATH` rather than sending a frame nobody would answer (#1944).
     */
    bool refused = false;
};

/**
 * @brief Resolve a wire `SUBSCRIBER`'s `PATH` target against this node's mounts (RFC-0021).
 *
 * @param ctx The caller-owned context installed beside the function.
 * @param key The target's canonical key — concatenated `NAME` records, the `PATH` payload.
 * @return The split; a default-constructed value (empty link, `unroutable == false`) means
 *         NO mount matched, so the target is a vertex of this node (RFC-0021 Amendment 2
 *         rule 3).
 *
 * @note The ADR-0047 `{fn, ctx}` shape, NOT a `std::function` (#1049), published through a
 *       @ref tr::sink_slot_t like every other graph seam. Called at subscribe time only —
 *       never on the delivery path.
 */
using wire_target_fn_t = wire_target_split_t (*)(void* ctx, std::span<const std::byte> key);

/** @brief The `FWD` opcode (RFC-0004 §B), declared opaquely; `op_resolve.hpp` defines it. */
enum class fwd_op_t : std::uint8_t;

class path_object_t;  // fwd-decl: a matched reply teaches its record's path object a chain.

/**
 * @brief How one request through a door ended (RFC-0030 §9.4), handed to its record's sink.
 *
 * Answered: @ref error is empty and @ref payload is the reply's payload TLV — the value a READ
 * read, the empty `STATUS` a WRITE is acknowledged with, or the entry identity (an 8-byte
 * `VALUE`) a `:subscribers` append installed. Refused by the responder: @ref error is the status
 * its top-level `ERROR` carried, and @ref payload is that `ERROR` TLV. Ended by the link its
 * request left by going down: @ref error is `TRANSPORT_DOWN` and @ref payload is empty. The
 * payload is borrowed for the call (rope-native, ADR-0055): a sink that keeps it copies it.
 */
struct pending_outcome_t {
    std::optional<status_t> error; /**< @brief Empty when answered with a result. */
    const view::rope_t& payload;   /**< @brief The reply's payload TLV; empty on link down. */
};

/** @brief Where the end of a request through a door goes: @p ctx, then how it ended. */
using pending_reply_fn_t = void (*)(void* ctx, const pending_outcome_t& outcome);

/**
 * @brief The caller-owned record of ONE request that a host-API call handed to a door
 *        (RFC-0030 §6.1 step 2, §9, §10.2): the pending handle.
 *
 * The requester owns correlation and deadline, so the state an outstanding request needs lives
 * here, in storage the caller provides. The door that sends the request (the transport plane's
 * router) files it in its pending index under a token it mints, `(boot epoch, slot,
 * generation)`, and seeds the request's `src` with that token: the reply is a write to it, and
 * is accepted only if it names this record, arrives on the link, and from the peer, its request
 * used, carries the empty `src` and a payload of the recorded op's shape (§9.2). The index holds
 * one pointer and one word per slot and takes no lock.
 *
 * A record ends exactly once, by whichever comes first (§9.4): the matched reply (the sink runs
 * with the outcome), @ref cancel (the sink does not run; it is how the caller's own deadline
 * ends a request), the link its request left by going down (the sink runs with
 * `TRANSPORT_DOWN`), or the router's destruction (the sink does not run). The library holds no
 * timer and reads no clock; how long to wait is the caller's decision. No call here waits: a
 * cancel that finds a reply reading the record answers `IN_FLIGHT`, and the reader ends it.
 * Destroying an armed record cancels it; it must not be in flight then.
 *
 * Not copyable and not movable: the index holds its address while it is armed. The record holds a
 * share of the path object its request was made through until the request ends, so a matched
 * reply teaches the path object its chain (§8.7) even when the application has let the object go.
 * The @p reply_to path must outlive the armed record.
 */
class pending_t {
   public:
    /**
     * @brief A record whose end goes to @p fn with @p ctx.
     * @param fn       Called once with @p ctx and the outcome when a reply matches or the link
     *                 goes down. It runs on the thread that ends the record: for a reply a
     *                 transport receive thread, or the caller's own thread inside the host-API
     *                 call when the reply is produced synchronously (a synchronous link); for a
     *                 link going down the thread that reports it, which may be the caller's
     *                 inside `remove_child` or any call that drives a self-healing link. The
     *                 record is already free to arm again when it runs, so it may be armed again
     *                 from inside @p fn; @ref armed reads true until @p fn returns, and @p fn
     *                 must not destroy the record or hold a lock the reporting thread may take.
     * @param ctx      Handed back as @p fn's first argument. It must outlive every dispatch:
     *                 when @ref cancel does not answer `CANCELLED` the record had ended, or its
     *                 end is being delivered, and the caller synchronizes with its own @p fn.
     * @param reply_to Optional local delivery target for a `:subscribers[]` append whose
     *                 `SUBSCRIBER` names no target: the request's `src` is `reply_to` followed
     *                 by the token, the producer stores the target without the token (RFC-0021
     *                 Amendment 4), and the acknowledgement still matches by the token. A local
     *                 path that does not cross a door. Borrowed: it must outlive every request
     *                 made through this record.
     */
    pending_t(pending_reply_fn_t fn, void* ctx, const path_t* reply_to = nullptr) noexcept
        : fn_(fn), ctx_(ctx), back_(reply_to != nullptr ? reply_to->key() : back_t{}) {}
    /** @brief Cancels the record if it is still armed. It must not be in flight (see
     *         @ref cancel_t::IN_FLIGHT) nor in its sink: the caller waits until @ref armed is
     *         `false` first, and a record destroyed while either holds it terminates the
     *         program rather than be read after it is gone. */
    ~pending_t();
    pending_t(const pending_t&) = delete;
    pending_t& operator=(const pending_t&) = delete;

    /** @brief True from the call that handed the request to a door until it ends. */
    [[nodiscard]] bool armed() const noexcept {
        return owner_.load(std::memory_order_acquire) != nullptr ||
               delivering_.load(std::memory_order_acquire) != 0;
    }

    /** @brief What @ref cancel found. */
    enum class cancel_t : std::uint8_t {
        NOT_ARMED, /**< @brief It had ended, or was never armed: nothing to do. */
        CANCELLED, /**< @brief This call ended it: its sink will not run for this request. */
        /** @brief A reply or a link down is reading it right now. This call marked it, and
         *         whoever holds it ends it with no sink. The caller polls @ref armed, which turns
         *         `false` once it has ended; the record may be destroyed from then on. */
        IN_FLIGHT,
    };

    /**
     * @brief End the record: the caller's deadline expired, or it no longer wants the reply.
     *
     * Never blocks, spins or yields: a record that a reply or a link down is reading is marked and
     * answered @ref cancel_t::IN_FLIGHT, and the reader ends it. A caller that must wait for
     * that (to destroy the record) polls @ref armed or uses a platform waiter.
     */
    cancel_t cancel() noexcept;

   private:
    friend class tr::net::fwd_router_t;
    friend class await_t;
    using back_t = std::span<const std::byte>;
    /** @brief A record whose reply path is @p back and then its token: an await's append,
     *         whose @p back is its value record's token. */
    pending_t(pending_reply_fn_t fn, void* ctx, back_t back) noexcept
        : fn_(fn), ctx_(ctx), back_(back) {}
    /** @brief The door this record is armed on, or null. Stored by the arming call, cleared by
     *         the end that won. */
    std::atomic<tr::net::fwd_router_t*> owner_{nullptr};
    pending_reply_fn_t fn_; /**< @brief End sink. */
    void* ctx_;             /**< @brief End sink context. */
    /** @brief What goes before the token in the reply path: the caller's delivery target's key,
     *         or, for an await's append, the value record's token record (RFC-0030 §10.4). */
    back_t back_;
    /** @brief A share of the path object the request was made through (`path_object_t::share`),
     *         taught the chain a reply carries; held until the request ends. */
    const void* path_ = nullptr;
    /** @brief The pending-index slot and generation the record is filed under. */
    std::uint32_t slot_ = 0;
    std::uint32_t gen_ = 0; /**< @brief Its generation, the token's. */
    /** @brief On a link with several peers and no sessions (CAN): the peer segment the request
     *         named, a window into the path object's key; else empty. */
    std::span<const std::byte> peer_{};
    /** @brief `0` READ, `1` WRITE, `2` a `:subscribers` write (answered by an entry identity). */
    std::uint8_t shape_ = 0;
    /** @brief The token as one packed record: a length byte, then `~o` and 20 hex digits. */
    std::array<std::byte, 23> token_{};
    /** @brief How its door ends it, stored by the arming call with @ref owner_: the door's
     *         cancel, reached through this pointer so that core calls into no router. */
    cancel_t (*canceller_)(tr::net::fwd_router_t*, pending_t&) noexcept = nullptr;
    /** @brief How many of its sinks are running: a sink may arm it again, and that request may
     *         end inside it, so ends nest. @ref armed reads true until the outermost returns. */
    std::atomic<std::uint16_t> delivering_{0};
};

/**
 * @brief The caller-owned record of ONE await (RFC-0030 §10.4): a one-shot subscription whose
 *        first delivery ends it with the value, armed by @ref graph_t::await.
 *
 * Its sink runs once, with the same @ref pending_outcome_t a @ref pending_t hands over: the
 * value, or how it ended without one (`TRANSPORT_DOWN` on link down, the producer's refusal of
 * the append). @ref cancel ends it with no sink. The library holds no timer and reads no clock:
 * the application's deadline is a cancel at the time it measured.
 *
 * Through a door it holds two @ref pending_t: the value record, which the producer's one
 * delivery ends, and the append's, whose answer is the producer entry's identity. A cancel
 * clears that entry on the producer with an ordinary `:subscribers[N]` write when the identity
 * has arrived; otherwise the entry goes when it fires once (a late reply, dropped), or with the
 * link. Locally it holds the one-shot subscription instead.
 *
 * Not copyable and not movable. It must not be destroyed while @ref armed reads true.
 */
class await_t {
   public:
    /** @brief A record whose end goes to @p fn with @p ctx, on the thread that ended it: a
     *         writer's for a local vertex, a transport receive thread through a door. */
    await_t(pending_reply_fn_t fn, void* ctx) noexcept
        : fn_(fn),
          ctx_(ctx),
          value_(&await_t::on_value, this),
          entry_(&await_t::on_entry, this, value_.token_) {}
    /** @brief Cancels an armed await; as for @ref pending_t, it must not be in flight. */
    ~await_t();
    await_t(const await_t&) = delete;
    await_t& operator=(const await_t&) = delete;

    /** @brief True from @ref graph_t::await until it has ended and any sink has returned: the
     *         point it turns false is the point the record may be destroyed or armed again. */
    [[nodiscard]] bool armed() const noexcept {
        return local_.load(std::memory_order_acquire) || value_.armed() || entry_.armed();
    }

    /**
     * @brief End it: the application's deadline passed, or it no longer wants the value.
     *
     * Never blocks. The answers are @ref pending_t::cancel's: `CANCELLED` (the sink will not
     * run), `NOT_ARMED` (it had ended, or its end is being delivered) or `IN_FLIGHT` (a reply is
     * reading it; poll @ref armed). A cancelled await through a door also clears the producer's
     * entry when its identity is known, with a write that asks for no reply. Call it once
     * @ref graph_t::await has returned: a local await is cancelled through the subscription the
     * call recorded.
     */
    pending_t::cancel_t cancel() noexcept;

   private:
    friend class graph_t;
    static void on_value(void* ctx, const pending_outcome_t& out);
    static void on_entry(void* ctx, const pending_outcome_t& out);
    static void on_local(void* ctx, const value_t& value);

    pending_reply_fn_t fn_;    /**< @brief End sink. */
    void* ctx_;                /**< @brief End sink context. */
    pending_t value_;          /**< @brief Through a door: ended by the one delivery. */
    pending_t entry_;          /**< @brief Through a door: ended by the append's answer. */
    graph_t* graph_ = nullptr; /**< @brief The graph that armed it. */
    const path_object_t* path_ = nullptr; /**< @brief What it awaits (the clear's target). */
    subscription_t sub_{};                /**< @brief Locally: the one-shot edge. */
    /** @brief The producer entry's slot (high half) and generation, once the append's answer
     *         named it; 0 before (no entry has generation 0). */
    std::atomic<std::uint64_t> identity_{0};
    std::atomic<bool> local_{false}; /**< @brief Armed on a local vertex, sink not yet returned. */
};

/**
 * @brief One host-API request whose walk missed locally, offered to the door seam
 *        (@ref graph_hooks_t::door). Every member is borrowed for the call.
 */
struct door_request_t {
    fwd_op_t op;                    /**< @brief `READ` or `WRITE`. */
    std::span<const std::byte> key; /**< @brief The target's canonical key, from the root. */
    const field_path_t& field;      /**< @brief The `:field` selector; empty for the value. */
    const view::rope_t& payload;    /**< @brief A `WRITE`'s value; empty for a `READ`. */
    /** @brief The caller's record for the reply, or null when no reply is wanted. */
    pending_t* pending = nullptr;
    /** @brief The path object the request was made through: a matched reply teaches it. */
    const path_object_t* path = nullptr;
    /** @brief With @p pending, a second record whose token goes before @p pending's in `src`
     *         (an await's, RFC-0030 §10.4): the producer stores the reply path up to it as the
     *         one-shot entry's target, so the first delivery ends it, and the append's answer
     *         ends @p pending. Both are reserved and armed together, or neither. */
    pending_t* inner = nullptr;
    /** @brief Only ask whether the path crosses a door: nothing is built, armed or sent. */
    bool probe = false;
};

/**
 * @brief The DOOR seam (RFC-0030 §6.1): hand a host-API request whose target is not a local
 *        vertex to the link of the connection vertex its path crosses.
 *
 * The graph asks it only after the local walk missed, so a vertex that exists locally never
 * reaches it and the local hot path pays nothing. The transport plane installs it, because
 * which connection vertex is a door, and to which link, is the router's binding. A caller that
 * is not the local owner has been judged already, by the graph, at the deepest vertex the path
 * names here (the door's connection vertex when the path crosses one).
 *
 * @param ctx The caller-owned context installed beside the function.
 * @param req The request.
 * @return `false` when the path crosses no door, and the local miss stands; `true` once the
 *         request was handed to the door's link (with @p req.pending armed when given). A
 *         refusal is the error: `INVALID_PATH` for a return route that crosses a door,
 *         `TYPE_MISMATCH` for a `WRITE` without a value or one the CPU cannot read,
 *         `BACKPRESSURE` when the record is already armed, the pending index is full, or the
 *         egress source refused the frame, and `INVALID_PATH` too when the residual below a bus
 *         link names no current peer (its own NAME, RFC-0020): that request is refused before
 *         anything is armed or sent.
 *
 * With @p req.probe the door only answers whether the path crosses a door, the same `false`
 * or `true` (or the refusal of a first hop that names no peer), and sends nothing.
 */
using door_fn_t = result_t<bool> (*)(void* ctx, const door_request_t& req);

/**
 * @brief One member of a `:stats` census block — a noun and its value (RFC-0010 Am. 2).
 *
 * The noun is BORROWED and must be a literal (or otherwise outlive the sampling call): the
 * block is encoded before the sampler's frame is left, and nothing copies the string.
 */
struct stats_counter_t {
    std::string_view noun{}; /**< @brief The `cpp/core/STYLE.md` §Introspection vocabulary name. */
    std::uint64_t value = 0; /**< @brief Its value, emitted as a fixed-width u64. */
};

/**
 * @brief One sampled seam block, filled by a `%stats_sampler_fn_t` (RFC-0010 Am. 2).
 *
 * A fixed-capacity, allocation-free carrier: the net plane samples INTO it and L4 encodes it,
 * so the whole census keeps ONE encoder and one wire shape (RFC-0010 Am. 1 §D.3), and the
 * sampling half never touches an allocator on a path a peer can drive.
 *
 * @ref kMaxMembers is a compile-time ceiling on how many nouns one seam may publish, not a
 * protocol limit: it is sized to the widest block the reference net plane serves (a Noise
 * link's `:stats.link.<child>`: the three universal nouns and RFC-0033 §5.11's
 * ten) with headroom, and a seam that outgrew it would be split rather than truncated —
 * @ref add refuses silently past the ceiling exactly so a caller cannot emit a half-member.
 */
struct stats_block_t {
    /** @brief The per-seam member ceiling — see the class brief. */
    static constexpr std::size_t kMaxMembers = 16;
    std::array<stats_counter_t, kMaxMembers> members{}; /**< @brief The filled prefix. */
    std::size_t count = 0;                              /**< @brief How much of it is filled. */

    /**
     * @brief Append one member; a no-op once @ref kMaxMembers is reached.
     * @param noun  Borrowed, and must outlive the sampling call.
     * @param value The counter's value.
     */
    void add(std::string_view noun, std::uint64_t value) noexcept {
        if (count >= kMaxMembers) return;
        members[count++] = stats_counter_t{noun, value};
    }
};

/**
 * @brief Sample one NET-PLANE `:stats` seam — the sixth `{fn, ctx}` seam the router installs
 *        UP into the graph (RFC-0010 Amendment 2, #1503 residual).
 *
 * Amendment 1 §D.4 drew the census boundary at the graph, because L4 cannot reach DOWN into
 * the net plane to sample a router or a link. This seam inverts the direction instead of the
 * dependency: the router, which already knows the graph, registers a sampler UP — the same
 * shape as `graph_hooks_t::remote_delivery` and the four resolver seams its constructor
 * installs — so L4 still names nothing below it.
 *
 * @param ctx        The caller-owned context installed beside the function.
 * @param seam_class The seam CLASS — `router` or `link` (Amendment 2 §D.4).
 * @param seam_name  The seam NAME within that class; for `link` it is the router's
 *                   `child_registry_t` name.
 * @param out        Where to write the block, or `nullptr` for a RECOGNITION PROBE: answer
 *                   whether the spelling names a seam and sample nothing.
 * @return `true` when the spelling names a seam this sampler serves. `false` is the
 *         node's "this seam is not published here" — `SCHEMA_NOT_FOUND`, and per Amendment 1
 *         §Compatibility a monitor MUST read it that way, never as an error.
 *
 * @note Called ONLY from the cold `:stats` read path, never on a hot path. It MUST NOT
 *       re-enter `graph_t`, and @p ctx must outlive every read the graph can still serve —
 *       the lifetime the router's other five seams already require.
 */
using stats_sampler_fn_t = bool (*)(void* ctx, std::string_view seam_class,
                                    std::string_view seam_name, stats_block_t* out);

/**
 * @brief Report that ONE remote subscription edge routed through link @p link was
 *        established (@p held true) or torn down (@p held false) — RFC-0014 §4's standing
 *        binding, as the routing plane sees it (#1816).
 *
 * "Routed through" means the edge DELIVERS over the link: its stored delivery link, which
 * is the link the subscribe arrived on, or the mount a `SUBSCRIBER`'s `PATH` target routes
 * through (RFC-0021). An edge that delivers to a LOCAL target is not routed through any link and is
 * never reported. Each edge is reported exactly twice over its life — once `true` when it is
 * admitted, once `false` when it is cleared, replaced, or evicted — so the receiver can keep a
 * plain reference count and nothing else.
 *
 * @param ctx  The caller-owned context installed beside the function.
 * @param link The pair of the link (`%link_pair_t`) — the connection vertex the edge
 *             delivers over, and the bus peer under it when it delivers to one.
 * @param held `true` on establishment, `false` on teardown.
 *
 * @note Called on the subscribing or unsubscribing thread, OUTSIDE every graph lock, after
 *       the mutation has landed. Never called on the write or delivery path. It may block
 *       briefly on the receiver's own control-plane lock; it MUST NOT re-enter `graph_t`.
 *       @p ctx must outlive every subscribe the graph can still admit.
 */
using link_hold_fn_t = void (*)(void* ctx, link_pair_t link, bool held);

/**
 * @brief The LINK-NAME seam (#1941): `(ctx, a link's pair, scratch) → this node's NAME for
 *        that link`, asked of the transport plane, which owns the link object.
 *
 * A remote edge stores its link as a pair (`%subscriber_remote_t::link`), not as the name
 * it used to store, so the one consumer that still keys by name and holds only the edge asks
 * here: the session seam's per-edge `RELEASE` (#1841). Asked on unsubscribe, replace,
 * retirement and a refused admission only, never on the delivery path. A bus peer's name may
 * be formatted into @p scratch (at least `%tr::net::kPeerNameChars`); the answer is borrowed
 * for the call.
 * Empty ⇒ the pair names no link the plane still knows, and the event is not offered.
 *
 * @note Asked only in a build with `config_t::kSessionAdmission`, beside the seam it serves;
 *       `tr::net::fwd_router_t` installs it in every build.
 */
using link_name_fn_t = std::string_view (*)(void* ctx, link_pair_t link, std::span<char> scratch);

/**
 * @brief One SESSION-ADMISSION event (#1841) — what @ref graph_hooks_t::session_admission is
 *        handed.
 *
 * A SESSION (CONTEXT.md §Session) is this node's name for the link a subscription was admitted
 * over: the name `graph_t::evict_link_edges` reclaims the subscription by when that link or bus
 * peer departs: the first hop of its target, whoever wrote it. A subscription a peer makes to a
 * vertex of this node has no connection in its target, so no departure ends it (RFC-0021
 * Amendment 3 rule 5): it is offered with an EMPTY session, so a budget for those is the
 * producer's and not a session's. The owner's own local subscription is never offered.
 * It is not a bus peer's session anchor (`mount:peer`), which names a vertex.
 *
 * Every member is BORROWED for the call only — copy what must outlive it.
 */
struct session_event_t {
    /** @brief What happened to the session. */
    enum class kind_t : std::uint8_t {
        /**
         * @brief A subscription is about to be admitted for the `session`: the CHECK. Fired after
         *        the subscribe (READ) gate and before the edge or its departure-index entry exists.
         * The hook's `false` refuses it, and the subscriber is answered `BACKPRESSURE`.
         */
        ADMIT,
        /**
         * @brief ONE edge an `ADMIT` charged to the `session` has ended, so the hook gives back
         *        exactly that one charge. Fired once per edge, for every end but the session's
         *        own departure: the edge did not land after all (the table source refused its
         *        index entry or its slot, or a `[N]` replace named no slot), it was cleared
         *        (`unsubscribe`, a `:subscribers[N]` clear), a `[N]` replace displaced it, a route
         *        refusal reclaimed it, its producer retired, or its connection departed while
         *        its link stays (one connection of a link with an epoch, or a departure that
         *        left permanent subscriptions of the same link in place).
         */
        RELEASE,
        /**
         * @brief ALL of the session's edges were torn down at its departure (`evict_link_edges`): a
         *        link or bus peer went down, or a successor took its name. Everything charged to
         *        the `session` may be refunded at once.
         *
         * At least once per departure and SAFE TO REPEAT: a bus peer's arrival clears its name
         * first, and a child link's down notifier and its removal both depart it, so a session
         * may see an `END` with nothing charged, or two in a row. No `END` fires at node
         * teardown (the graph's or the router's destruction): the embedder's ledger ends with
         * its `ctx`. A `RELEASE` dispatched by a concurrent clear may arrive AFTER the `END`
         * for the same session, so an embedder floors the session's charge at zero.
         */
        END
    };

    /** @brief Which of the three this is. */
    kind_t kind = kind_t::ADMIT;
    /** @brief The session — this node's NAME for the link; empty for a peer's subscription to a
     *         vertex of this node (see the struct brief). Never empty on `END`. */
    std::string_view session;
    /**
     * @brief Canonical key of the PRODUCER the subscription is on (concatenated NAME records,
     *        as in @ref sub_event_t::producer). Empty on `END`, which names no producer, and on
     *        a `RELEASE` whose producer retired or that a route refusal reclaimed.
     */
    wire::key_view_t producer;
    /**
     * @brief The caller context the subscribe (READ) gate ran under — the subscriber's SUBJECT,
     * which several sessions may share. Set on `ADMIT` only; empty on `RELEASE` and `END`.
     */
    std::string_view caller;
};

/**
 * @brief The app-installable SESSION-ADMISSION hook (#1841): a per-session subscription check
 *        before the edge is added, plus the per-session teardown event.
 *
 * @return For `ADMIT`, `true` to admit the subscription and `false` to refuse it with
 *         `BACKPRESSURE` — refused, nothing was added, so nothing is owed back. Read for
 *         `ADMIT` only; `RELEASE` and `END` are notifications.
 *
 * An embedder that holds each session to a budget of N live subscriptions charges one on an
 * admitting `ADMIT`, refunds one on each `RELEASE` (floored at zero), and drops the session's
 * whole charge on `END`. Every admitted edge is therefore given back exactly once: by its own
 * `RELEASE`, or by its session's `END`. A `[N]` replace is offered as an `ADMIT` before the edge
 * it displaces is `RELEASE`d, so a session already at its budget is refused a replace even
 * though the replace would leave its count unchanged.
 *
 * @warning Runs SYNCHRONOUSLY on the subscribing (or departing) thread, outside every graph
 *          lock, inside the operation it gates — so it must be cheap and non-blocking, and it
 *          MUST NOT re-enter `graph_t`, for the reason @ref sub_observer_fn_t gives.
 *
 * @note Exists only in a build with `config_t::kSessionAdmission` (off by default): without
 *       it the graph has no slot for the hook and pays nothing for it, and installing one does
 *       not compile (@ref graph_hooks_t::session_admission). The ADR-0047 `{fn, ctx}`
 *       shape, published through a @ref tr::sink_slot_t like every other graph seam; @p ctx
 *       is caller-owned and must outlive every subscribe and departure the graph can still see.
 */
using session_admission_fn_t = bool (*)(void* ctx, const session_event_t& event);

/**
 * @brief @ref graph_hooks_t::session_admission in a build without `config_t::kSessionAdmission`:
 *        no `fn` and no `ctx`, so a hook installed there is a compile error, never a budget
 *        that silently does not apply.
 */
struct no_session_admission_t {};

/**
 * @brief One `{fn, ctx}` graph seam: a captureless function pointer and the context handed
 *        back as its first argument (ADR-0047, #1049).
 *
 * The shape `receiver_slot_t` and `hook_t` already use. A null @ref fn is the uninstalled
 * seam — the graph's documented default for each one.
 */
template <class Fn>
struct graph_hook_t {
    Fn fn = nullptr;     /**< @brief The callback, or null when the seam is not installed. */
    void* ctx = nullptr; /**< @brief Handed back as @ref fn's first argument; caller-owned. */
};

/**
 * @brief The CREATION HOOK (RFC-0030 §7.2): a parent vertex's app logic that decides whether a
 *        data write to a missing child creates it.
 *
 * Called with the parent, the missing child's full canonical key (its last segment is the
 * child's name, `key_view_t{child_key}.last_segment()`), the writer's subject (empty for the
 * node's own local write) and the written payload. To create, the hook registers exactly ONE
 * vertex at `child_key` — typed, configured and policied as the application decides, through
 * the ordinary registration calls — and returns success. To refuse, it returns
 * `std::unexpected(status_t::NOT_FOUND)`, which is what the writer is told. Any other status
 * (for example `BACKPRESSURE` from a registration the graph's source refused) passes through to
 * the writer unchanged.
 *
 * The graph has already evaluated the parent's `WRITE` right for the subject before the call;
 * a denial never reaches the hook. A hook that answers success but registers nothing answers
 * the writer `NOT_FOUND`. Any bound on how many children a peer may cause is the hook's own
 * decision; the library adds none (`CONTEXT.md` §Resource bound).
 *
 * @warning All arguments are BORROWED for the call. The hook runs on the writer's thread with
 *          no graph lock held, so it may register vertices; it must not retire the parent.
 */
using creation_hook_t =
    hook_t<result_t<void>(vertex_handle_t parent, std::span<const std::byte> child_key,
                          std::string_view subject, const view::rope_t& payload)>;

/**
 * @brief The graph's wiring seams as ONE aggregate (RFC-0028 §4.12, D12) — what `graph_t`'s
 *        constructor takes, and what names each seam for @ref graph_t::set_hook.
 *
 * Every slot is a @ref graph_hook_t, published through a `tr::sink_slot_t`, so a hot-path
 * reader dispatches from one coherent `{fn, ctx}` snapshot — never a new `fn` beside a stale
 * `ctx`. Every slot defaults to null, which is each seam's documented default, so
 * `graph_hooks_t{}` is the un-wired graph and a caller names only what it installs:
 *
 * @code
 * tr::graph::graph_t g{pool, {.subject_lookup = {&resolve, &my_acl}}};
 * @endcode
 *
 * After construction each seam is installed on its own (#2239, which reverses D12's one
 * replace-everything verb): `g.set_hook(&graph_hooks_t::remote_delivery, {fn, ctx})` touches
 * that slot and no other.
 *
 * CONFIGURATION, not runtime knobs (#1049): install at wiring time, from one thread, before
 * frames flow. Each `ctx` must outlive every dispatch that can still reach its seam.
 */
struct graph_hooks_t {
    /**
     * @brief The subscription observer — fired on every `:subscribers[]` mutation, whichever
     *        door made it (#3447, ADR-0076 Amendment 1; see @ref sub_event_t).
     *
     * Fires from the one admission door every subscribe lands in, from the `:subscribers[N]`
     * clear and from `unsubscribe`. `evict_link_edges` stays silent, by design: a departure is
     * the admission hook's one `END`. Null (the default) costs one relaxed load on the
     * subscribe path.
     */
    graph_hook_t<sub_observer_fn_t> subscription_observer{};

    /**
     * @brief The sink the producer fan-out hands each REMOTE subscriber's delivery to (#136,
     *        RFC-0004 §D/§E.1) — the transport plane's seam; `tr::net::fwd_router_t`'s
     *        constructor installs it.
     *
     * Fires on whatever thread calls `write` (outside the vertex lock), and on `subscribe`
     * for a transient-local latch. Null ⇒ remote slots are stored but never deliver.
     */
    graph_hook_t<remote_delivery_fn_t> remote_delivery{};

    /**
     * @brief The SUBSCRIBER target resolver (RFC-0021) — the transport plane's mount
     *        descent, borrowed by every `:subscribers[]` door (#3447); the router installs it.
     *
     * Null ⇒ a `SUBSCRIBER`'s `PATH` child names no mount: a wire subscribe keeps its arrival
     * session and a field write binds a local edge, every pre-RFC-0021 embedder's behaviour.
     * With one, a subscribe whose target routes through a mount binds the edge to `(that
     * mount, the residual below it)` (#491), whichever door made it (#3447).
     */
    graph_hook_t<wire_target_fn_t> wire_target{};

    /**
     * @brief The DOOR seam (RFC-0030 §6.1, @ref door_fn_t): where a host-API read or write whose
     *        target is below a connection vertex goes; the router installs it.
     *
     * Null ⇒ the graph has no doors, and a local miss is the answer, every graph without a
     * router. Asked only after the local walk missed, so it is off every hot path.
     */
    graph_hook_t<door_fn_t> door{};

    /**
     * @brief The NET-PLANE `:stats` seam sampler (RFC-0010 Amendment 2, #1503); the router
     *        installs it.
     *
     * Null ⇒ the census answers for the graph alone and every `router` / `link`
     * spelling answers `SCHEMA_NOT_FOUND`.
     */
    graph_hook_t<stats_sampler_fn_t> stats_sampler{};

    /**
     * @brief The routed-subscription hold seam (RFC-0014 §4, #1816) — the net plane's
     *        standing-binding refcount; `tr::net::transport_vertex_t`'s constructor installs
     *        it on a build that carries the liveness engine.
     *
     * Null ⇒ subscriptions hold no link, which is every node without that engine. See
     * `%link_hold_fn_t` for when it fires.
     */
    graph_hook_t<link_hold_fn_t> link_hold{};

    /**
     * @brief The ACL enforcement switch (ADR-0018, @ref subject_lookup_fn_t): maps a non-empty
     *        caller context to a subject token.
     *
     * Null (the default) DISABLES enforcement: every operation is allowed and the hot path
     * pays one relaxed load. With one installed, each gated operation with a NON-EMPTY caller
     * evaluates the target's *effective* ACL (own ACEs + inherited, ADR-0020); denial returns
     * `PERMISSION_DENIED`. The EMPTY caller context is the local-API convention and is
     * trusted without consulting the seam (#905), so its error arm is free to mean DENY.
     * The seam also supplies the application's `now` for ACE expiry (RFC-0037).
     */
    graph_hook_t<subject_lookup_fn_t> subject_lookup{};

    /**
     * @brief The SESSION-ADMISSION seam (#1841): an embedder's per-session subscribe check
     *        and teardown event (@ref session_admission_fn_t).
     *
     * Null (the default) admits every subscription, which is every node without a per-session
     * budget. In a build without `config_t::kSessionAdmission` the member is the empty
     * `%no_session_admission_t`: it costs the aggregate nothing, and naming its `fn` does
     * not compile.
     */
    [[no_unique_address]] std::conditional_t<kSessionAdmission,
                                             graph_hook_t<session_admission_fn_t>,
                                             no_session_admission_t> session_admission{};

    /**
     * @brief The LINK-NAME seam (#1941, @ref link_name_fn_t) — how the session seam names the
     *        session of an edge that stores only its link's pair. The router installs it.
     *
     * Declared in every build so an installer names it unconditionally; a graph built without
     * @ref session_admission stores nothing for it and never asks it.
     *
     * An embedder that installs @ref session_admission without a router must install this
     * too. Without it, ADMIT charges the link name the edge was admitted under while RELEASE
     * falls back to the edge's caller, so a charge goes back to a different session whenever
     * the caller is not the link.
     */
    graph_hook_t<link_name_fn_t> link_name{};

    /**
     * @brief The LASTING-NAMES seam (@ref peer_names_seam_t); the router installs it.
     *
     * Declared in every build so the installer names it unconditionally; a graph built with
     * `config_t::kLastingNames` 0 stores nothing for it and never asks it.
     */
    graph_hook_t<peer_names_fn_t> peer_names{};
};

/**
 * @brief Everything the OWNER declares about one vertex, as ONE aggregate (RFC-0028 §4.12,
 *        D12) — what `graph_t::register_vertex` and @ref graph_t::set_policy take, in place of
 *        the per-vertex `set_*` wiring verbs slice 10 deleted.
 *
 * Owner-side, host-only, with no wire surface: no peer can read or write any of it, and
 * nothing is inherited (RFC-0022 §3.F). Every member is optional and a caller names only what
 * it declares: at registration an unnamed member takes what an undeclared vertex does, so
 * `vertex_policy_t{}` is the default vertex:
 *
 * @code
 * const auto v = g.register_vertex(path, role_t::STREAM, {},
 *                                  {.retention = retention_t::N, .depth = 64,
 *                                   .ring_source = &ring_pool, .ring_reliable = true});
 * @endcode
 *
 * @ref graph_t::set_policy changes ONLY the members it names (#2239): an unnamed member keeps
 * what the vertex holds, so `g.set_policy(v, {.depth = 64})` moves the depth and nothing else.
 * To reset a property, name its default (`.ring_source = nullptr`,
 * `.app_fields = %app_fields_decl_t{}`). Applying a member that already holds costs nothing —
 * in particular a default policy on a fresh vertex allocates no extension block.
 */
struct vertex_policy_t {
    /**
     * @brief What the vertex retains after a write is delivered (RFC-0028 §5.4, D4); unset at
     *        registration ⇒ the role's default (`STORED_VALUE` → `LAST`, `STREAM` → `N` at depth 1,
     *        `HANDLER` → `NONE`).
     *
     * Legal pairings: `STORED_VALUE` `NONE`|`LAST`, `STREAM` `NONE`|`N`, `HANDLER` `NONE`. An
     * illegal one answers `SCHEMA_NOT_FOUND` from the verb that applies the policy.
     * - `NONE` on a `STORED_VALUE` makes it a pure relay: every write is delivered and
     *   released, `await` still wakes, `read` answers
     *   `NOT_FOUND`, and `assign` / `propagate` refuse with `SCHEMA_NOT_FOUND`. A direct write
     *   whose only subscribers are callbacks draws no block at all.
     * - `N` sets the ring depth (@ref depth); `NONE` on a `STREAM` empties and stops the ring.
     *
     * Switching to `NONE` drops what is already held. Costs zero bytes: `NONE` is a bit in the
     * vertex's flag byte, so a vertex declaring only `NONE` (no fields, no ring source, the
     * default share hint) draws no extension block — a STREAM included, at registration
     * (#2001). `N` draws the block, which holds the depth.
     */
    std::optional<retention_t> retention{};

    /** @brief Ring depth under `retention_t::N` (0 behaves as 1); ignored otherwise. Unset at
     *         registration ⇒ 1. */
    std::optional<std::uint32_t> depth{};

    /**
     * @brief The copy-or-share hint (RFC-0022 Amendment 3): whether a written value is stored
     *        by reference to its inbound receive block or as a copy.
     *
     * Shared, a view-delivered, trailer-less WRITE is stored as a refcounted link to the
     * inbound receive segment — no allocation for the bytes, no copy; copied, it lands in the
     * value's own block. `DEFAULT` takes the build's @ref default_config_t::kDefaultShareHint,
     * which by default follows the build's block source (@ref tr::mem::share_fits): the static
     * arena and the heap root share, the slab pool shares on a class fit. `SHARE` shares whenever
     * the block can be shared; `COPY` always copies. What sharing costs on a POOLED RX backend: the
     * shared value BORROWS its receive block until it is displaced, so a long-lived value on a
     * small pool is the case for `COPY`. Unset at registration ⇒ `DEFAULT`.
     */
    std::optional<share_hint_t> share_hint{};

    /**
     * @brief The receiving STREAM vertex's own ring source (RFC-0025 §4.6.1 clause 3); null ⇒
     *        the graph's @ref graph_t::default_ring_source.
     *
     * A producer never queues; the queue belongs to whoever consumes it, bounded in BYTES by
     * that party's own source. Each admitted entry reserves its retained width from the
     * source until it retires. Per-injection-point, never a shared pool: one receiver running
     * its source dry must not affect another. Changing it DRAINS the ring (every reservation
     * goes back to the source that served it). Meaningful only on a `STREAM`. Unset at
     * registration ⇒ null; naming `nullptr` returns the vertex to the graph default.
     */
    std::optional<mem::block_source_t*> ring_source{};

    /**
     * @brief The §4.4 pressure arm for `ring_source`: `false` (default) BEST-EFFORT — a
     *        refused admission sheds the oldest entry whole, accounts the loss and raises
     *        `tr::flow::address_shift_gap`; `true` RELIABLE — the admission is refused,
     *        nothing is shed, and the LOCAL producer's write answers `BACKPRESSURE`.
     */
    std::optional<bool> ring_reliable{};

    /**
     * @brief How the vertex participates in an ANCESTOR's propagate sweep (RFC-0008 §C);
     *        unset at registration ⇒ `IF_NEWER`. Maintains the sweep's UNCONDITIONAL
     *        membership.
     */
    std::optional<delivery_mode_t> delivery_mode{};

    /**
     * @brief The vertex's application property field table (RFC-0010 §A) — owning, or
     *        BORROWED from static storage (ADR-0058); empty ⇒ no fields (the closed
     *        `ENOTTY` surface).
     *
     * Applying a policy REPLACES the table (atomically with respect to concurrent field
     * operations), unless the declaration is the very one already installed — the same
     * borrowed array, or an owning table while one of the same shape stands, in which case
     * stored field values are kept. A borrowed table AND the bytes it points at must outlive
     * the vertex. Unset ⇒ the vertex keeps the table it has (none, at registration); naming an
     * empty declaration (`%app_fields_decl_t{}`, not `{}`, which is the unset optional)
     * uninstalls it.
     */
    std::optional<app_fields_decl_t> app_fields{};
};

/**
 * @brief The L4 in-process graph runtime: the Composite vertex tree plus the whole data
 *        API (register / read / write / await / subscribe, ADR-0006).
 *
 * Vertices form a Composite tree (ADR-0057): each node stores its own NAME segment and
 * its children; a canonical PATH-TLV payload key (docs/reference/02 §dispatch) resolves
 * by an O(segments) child walk at wiring frequency. The hot path resolves a `vertex_t*`
 * once — at registration or via one guarded @ref find — then read/write/await on that
 * handle are lock-free in the vertex's last-known-value slot. Non-copyable; a graph is a
 * fixed runtime root.
 */
class graph_t {
   public:
    /**
     * @brief Construct a graph drawing **every** byte it allocates from the single
     *        injected @p src (#873 phase 1) — the collapsed successor to the four-seam
     *        constructor.
     *
     * @par What this replaced, and why
     * Until #873 phase 1 this constructor took four positional, defaulted seams —
     * a `std::pmr::memory_resource*`, a @ref mem::mem_backend_t*, and two
     * @ref mem::block_source_t* — so a deployer who wanted a bounded node had to know
     * which of four allocation channels each of its bytes travelled on, and injecting all
     * four still did not bound the process because a fifth channel (the un-injected global
     * heap) ran alongside them. ADR-0079 settled the composition and the 2026-08-26 ruling
     * settled the shape: **@ref mem::block_source_t is the substrate**, and the graph builds
     * the other two vocabularies on top of the one source it is handed. `mem_backend_t`
     * survives as a wrapper TYPE (@ref mem::source_backend_t), not as an injection seam.
     *
     * @par Which bytes flow through @p src after phase 1
     * ALL of the following, where before they came from four separately-injected places:
     * - the graph's own tables (#1778): the vertex tree, the vertex index, the link index,
     *   subscriber edge tables, the seam park, the creation catalog, the identity record, the
     *   declaration lists and the propagate-sweep sets — through the table sub-pool
     *   (@ref table_source), in core containers;
     * - the write-path copy-store's owned value @ref view::segment_t and both folded READs'
     *   exactly-sized POINT headers (ADR-0060, #831) — through an internally-built
     *   @ref mem::source_backend_t;
     * - every #551 FAILABLE allocation a peer can provoke: vertex registration, the
     *   branch-write decode's bump upstream, the composed read's collect stack
     *   (@ref control_source);
     * - the graph-level DEFAULT receiver-ring admissions of a STREAM vertex that has
     *   declared no source of its own (@ref default_ring_source);
     * - every segment the graph's READ-BACK encoders mint (#873 phase 3) — `:point`,
     *   `:settings`, `:settings.app`, `:acl`, `:children`, the identity record, the stats
     *   block, an app field's stored bytes, and the subscriber / mount-route records
     *   `subscribe` composes. These reached `tr::view::over_bytes`'s single-argument,
     *   global-heap overload until phase 3 pointed them at @ref value_backend, so a peer's
     *   READ is now charged to the deployer's slab like every other channel.
     *
     * @par Which bytes do NOT, and where that is tracked
     * Two carve-outs, both measured or documented rather than pending:
     * - the LKV **hazard-slot nodes** (`lkv_slot.hpp`) stay `new (std::nothrow)` on the
     *   global heap. #873 phase 2 built the migration, measured it, and **reverted** it:
     *   +22.7 % on hazard-node acquisition and +3.5 % on the free-list-hit steady arm, with
     *   disjoint ranges against an A/A null band of −0.12 %. The seam's own `@note` carries
     *   the figures.
     * - the read-back encoders' STAGING buffers, pinned by `tr::wire::emit_tlv`'s
     *   `std::vector<std::byte>&` sink. Phase 3 moved the resulting SEGMENT onto the
     *   injection; the transient buffer it is copied from is still the global heap's. The
     *   public signatures that still take or return owning `std` types are the same kind of
     *   residual, and move with the public-API batch of the seam migration.
     *
     * @par Failure convention
     * The substrate speaks raw `nullptr`-on-exhaustion and the graph does not wrap it.
     * The one adapter translates at its own boundary and nowhere else: the backend adapter
     * turns a refusal into a null @ref view::segment_t, which is the BACKPRESSURE signal the
     * write path already answered. The graph's own tables answer BACKPRESSURE directly. So an
     * injected @p src bounds the node, and a peer's CREATE frame can no longer reboot a
     * `-fno-exceptions` node through the failable channels.
     *
     * @par NARROW vs WIDE is WHICH source, never a config knob
     * A host that passes nothing gets @ref mem::default_root (ADR-0083 Decision 4, #1777).
     * Where `kSlabPool` is `true` that is the host root (`%mem_slab_pool.hpp`), and the graph
     * DERIVES its sub-pools from it: values (published values, ring admissions and every
     * segment @ref value_backend mints, through @ref mem::heap_backend) from the value
     * sub-pool, and registration and container blocks from the table sub-pool. The platform
     * allocator then sees whole slabs only. Where it is `false` the default is the MCU
     * static arena (`%mem_arena.hpp`, #1783), with the same three sub-pools and no heap. A bounded
     * node injects a @ref mem::pool_source_t (or a
     * @ref mem::bump_source_t over `null_source()`) and the slab's size IS the bound
     * (ADR-0079): an injected root serves every purpose itself, and no sub-pool is derived
     * from it (@ref derives_sub_pools). No `default_config_t` option expresses the bound and
     * none will: the divergence is the injected object.
     *
     * @par Per-domain overrides still exist, at the seams that own the resource
     * One injection is the DEFAULT, not a mandate that everything share a store. A STREAM
     * vertex that must not be affected by another receiver's exhaustion declares its own
     * ring source through @ref vertex_policy_t::ring_source (receiver-pays, RFC-0025 §4.6.1 clause
     * 3) — that seam is untouched, and per-vertex isolation stays a tested property.
     *
     * @warning **A `value_ref_t` must not outlive the graph it was read from.** This is the
     *          one contract the collapse tightens, and it is stated rather than discovered: a
     *          stored LKV is a `value_t` block drawn from the graph's source, so the handle's
     *          last `release` hands the block back to that source when
     *          the last reference drops. Before the collapse that resource was HOST-owned and
     *          the host could keep it alive past the graph; now it is a graph member, so a
     *          handle released after `~graph_t` calls a destroyed object. The graph's own
     *          members are safe by construction — the two adapters are declared FIRST, so they
     *          are destroyed LAST, after the vertex tree that holds every stored LKV — but a
     *          handle the application copied out is the application's to drop first. Every
     *          `vertex_handle_t` obtained from the graph already dangles at that point, so
     *          nothing in the reference API is meant to outlive it.
     *
     * @param hooks The graph's wiring seams (@ref graph_hooks_t), installed before the
     *              constructor returns. Default: none — ACL enforcement off, no observer, no
     *              transport plane. A router constructed later installs its three through
     *              @ref set_hook, one seam at a time.
     * @param src The one nothrow failable block source every allocation above draws from.
     *            Host-owned; it MUST outlive the graph and every value handle obtained
     *            from it. An injected source must be thread-safe on a target where a value
     *            segment's reclaim can self-route onto a reader/subscriber thread
     *            concurrent with a writer's allocation (ADR-0060 §2) — @ref mem::heap_source
     *            is; a @ref mem::pool_source_t must be composed with the target's
     *            arch-selected synchronisation. Any `mem_backend_t` is a source too
     *            (RFC-0028 slice 10), so a deployer that injects one slab has one slab.
     * @param stamp Left at its default: it names the caller's @ref config_t in this
     *              constructor's symbol, so a TU built against another configuration than
     *              the library fails to link (@ref config_stamp_t , #3436).
     */
    explicit graph_t(mem::block_source_t& src = mem::default_root(), graph_hooks_t hooks = {},
                     config_stamp_t<config_t> stamp = {});

    graph_t(const graph_t&) = delete;
    graph_t& operator=(const graph_t&) = delete;

    /**
     * @brief The injected #551 nothrow failable-block seam (@ref tr::mem::block_source_t).
     *
     * Exposed so a host can name it in a memory census and so the wiring is
     * observable without reaching into the graph's state. Callers inside the
     * library draw from `ctl_` directly.
     */
    [[nodiscard]] mem::block_source_t& control_source() const noexcept { return *ctl_; }

    /**
     * @brief The graph-level DEFAULT receiver-ring source (RFC-0025 §4.6.1 clause 3).
     *
     * What a STREAM vertex charges its ring admissions against until it declares its own
     * through @ref vertex_policy_t::ring_source, is the value sub-pool (@ref value_source), since
     * #1777. Exposed for the same reason @ref control_source is: so a host can name it in a
     * memory census and so the wiring is observable.
     */
    [[nodiscard]] mem::block_source_t& default_ring_source() const noexcept { return *values_; }

    /**
     * @brief Where this graph's VALUES are drawn from (ADR-0083 Decision 3, #1777): every
     *        published value and the default ring admissions.
     *
     * The value sub-pool of the host root (`:stats.mem.values`) on a default graph that
     * @ref derives_sub_pools; the injected root otherwise.
     */
    [[nodiscard]] mem::block_source_t& value_source() const noexcept { return *values_; }

    /**
     * @brief Where this graph's TABLE blocks are drawn from: vertex registration, the
     *        control-plane containers, the failable scratch of a branch write, and a subtree
     *        walk's tables when the read is local (`:stats.mem.tables`); a peer's walk draws
     *        its receiving link's source instead (#2872). On a default graph of a `kSlabPool`
     * build, a table sub-pool of the graph's OWN, derived from the host root's platform heap
     * (#1778): independent graphs share no class lock and no cache line. On the MCU arena, the
     *        arena's table sub-pool (#1783). The injected root otherwise, as @ref value_source.
     */
    [[nodiscard]] mem::block_source_t& table_source() const noexcept { return *tables_; }

    /**
     * @brief Return every fully free slab of this graph's own table sub-pool to the platform
     *        heap, on the caller's schedule (the graph keeps no timer to do it). A no-op on a
     *        graph without one (an injected root, or a build without the slab pool); the
     *        process-wide sub-pools are trimmed by `tr::mem::host_root().trim()`.
     */
    void trim_tables() noexcept;

    /**
     * @brief The NET sub-pool a router or link on this graph defaults to when the application
     *        injects nothing (ADR-0083 Q21, `:stats.mem.net`): @ref mem::net_source on a graph
     *        that @ref derives_sub_pools, the injected root otherwise.
     *
     * The router and transport sources stay separately injectable (receiver-pays); this is
     * only their default, and the census name a monitor reads it by. A router's unset planes
     * take it (#3486), so `graph_t g(root); fwd_router_t r(g, tr::net::boot_epoch_t{1});` keeps the
     * router in `root`.
     */
    [[nodiscard]] mem::block_source_t& net_source() const noexcept {
        return derives_sub_pools() ? mem::net_source() : *ctl_;
    }

    /**
     * @brief The byte backend a router on this graph defaults to for its flatten and egress
     *        planes (#3486): @ref mem::net_backend on a graph that @ref derives_sub_pools, the
     *        graph's own backend over the injected root otherwise (@ref value_backend).
     */
    [[nodiscard]] mem::mem_backend_t& net_backend() const noexcept {
        return derives_sub_pools() ? mem::net_backend() : *value_backend_;
    }

    /**
     * @brief Whether this graph derived its sub-pools from the build's default root (#1777,
     *        #1783): `true` for a graph built without a source, on the host slab pool and on the
     *        MCU arena alike.
     *
     * An injected root serves every purpose itself, so its census is `:stats.mem.control`
     * alone, and `:stats.mem.values`, `.tables` and `.net` answer `SCHEMA_NOT_FOUND`
     * (RFC-0010 Amendment 3: "a node that does not derive a given sub-pool").
     */
    [[nodiscard]] bool derives_sub_pools() const noexcept { return values_ != ctl_; }

    /**
     * @brief The @ref tr::mem::mem_backend_t every @ref view::segment_t this graph owns is
     *        drawn from (#873 phase 3).
     *
     * @ref mem::heap_backend for a process-default graph, and the graph's own
     * @ref mem::source_backend_t over the injected source otherwise — the pointer the
     * constructor resolved once. Exposed for the reason @ref control_source is (census and
     * observable wiring) and because the graph's own read-back encoders, which are free
     * functions in `graph.cpp` rather than members, need to name it: every segment the graph
     * mints must come from the one injection, not from the global heap that
     * `tr::view::over_bytes`'s single-argument overload reaches.
     */
    [[nodiscard]] mem::mem_backend_t& value_backend() const noexcept { return *value_backend_; }

    /**
     * @brief Register a vertex at a known-good @p path LITERAL, parsing nothing further (any
     *        `:field` tail is ignored) — INFALLIBLE (ADR-0056).
     *
     * The init-time registration form: a `PATH_IN_USE` collision on a compile-site literal is
     * a source bug, not a runtime condition, so this **hard-aborts** (like
     * `path_t(std::string_view)`, ADR-0054) rather than yielding a `result_t` the caller would
     * only `*`-deref unchecked. Returns the pinned @ref vertex_handle_t directly — no `*`.
     * For a genuine runtime path whose collision is a real outcome, use @ref try_register_vertex.
     */
    [[nodiscard]] vertex_handle_t register_vertex(const path_t& path, role_t role,
                                                  handlers_t handlers = {},
                                                  vertex_policy_t policy = {});

    /**
     * @brief Register a vertex at @p path — FALLIBLE (the runtime-path form of
     *        @ref register_vertex).
     * @param handlers The vertex's user seams (@ref handlers_t); every `ctx` must outlive
     *        the registration.
     * @param policy The owner's declarations about the vertex (@ref vertex_policy_t), applied
     *        before the handle is returned. A default policy costs nothing. An illegal
     *        retention for @p role answers `SCHEMA_NOT_FOUND` and registers nothing.
     * @return The pinned @ref vertex_handle_t, or `PATH_IN_USE` if the path is already
     *         registered.
     */
    [[nodiscard]] result_t<vertex_handle_t> try_register_vertex(const path_t& path, role_t role,
                                                                handlers_t handlers = {},
                                                                vertex_policy_t policy = {});

    /**
     * @brief The memory one later @ref retire of a vertex draws, drawn ahead: room for its
     *        rendered key, one subscriber-table entry per vertex of its subtree, and one park
     *        entry per value seam already below it.
     *
     * Drawn by @ref register_vertex_key when the caller passes one, for an owner that may have
     * to take the registration straight back (a creation a later step refuses). It holds its
     * blocks and park entries only while it lives, and it serves one retire.
     */
    class retire_room_t {
       public:
        /** @brief An empty room on @p g: holds nothing, draws nothing yet. */
        explicit retire_room_t(graph_t& g) noexcept
            : graph_(g), key_(g.table_source()), gone_(g.table_source()) {}
        retire_room_t(const retire_room_t&) = delete;
        retire_room_t& operator=(const retire_room_t&) = delete;
        /** @brief Give back the park entries a retire did not take. */
        ~retire_room_t() {
            if (seams_ != 0) graph_.unreserve_park(seams_);
        }

       private:
        friend class graph_t;
        graph_t& graph_;                            /**< @brief The graph whose park it holds. */
        mem::bytes_t key_;                          /**< @brief The rendered key. */
        mem::block_array_t<detached_edges_t> gone_; /**< @brief The moved-out tables. */
        std::size_t seams_ = 0; /**< @brief Park entries reserved for seams below. */
    };

    /**
     * @brief Register a vertex by its canonical PATH-payload @p key directly (the in-band
     *        `:children[]` path) — FALLIBLE.
     *
     * The key is a composed parent-key + `NAME(child)`, not parsed from a string. This is the
     * genuine runtime path (a `:children[]` write can race a duplicate name), so it stays
     * fallible. @p handlers and @p policy are exactly @ref try_register_vertex's.
     * @param schema_catalog OPTIONAL content of the vertex's `:schema` `SETTINGS` — the catalog
     *        a CONTROL vertex declares for what its writes accept (RFC-0014 Amendment 3: the
     *        creator endpoint's `POINT{NAME, SETTINGS{…catalog…}}`). The bytes are a sequence of
     *        encoded TLVs, served VERBATIM and never parsed here; the declaring caller owns their
     *        vocabulary and validates writes against it itself. BORROWED for the call: copied
     *        onto the graph under the lock that publishes the vertex, so it is in force before
     *        the vertex is reachable. Empty (the default) ⇒ the
     *        ordinary empty `SETTINGS`, and a vertex that declares no catalog carries nothing.
     * @param rollback OPTIONAL room for taking this registration straight back: when given, it
     *        is drawn under the lock that publishes the vertex, sized from the subtree already
     *        at @p key (its placeholders included), and the vertex is SEALED: every registration
     *        below it answers `BACKPRESSURE` until @ref unseal or its retirement. So the subtree
     *        cannot outgrow the room, and a @ref retire that names it draws nothing. One
     *        creation owns a sealed key at a time: the owner that passed @p rollback lifts the
     *        seal, and holds neither the seal nor the room past its own creation call.
     * @return The pinned @ref vertex_handle_t, `PATH_IN_USE` if the key is already registered,
     *         or `BACKPRESSURE` if a source refused (with @p rollback: before anything changed).
     */
    [[nodiscard]] result_t<vertex_handle_t> register_vertex_key(
        std::span<const std::byte> key, role_t role, handlers_t handlers = {},
        vertex_policy_t policy = {}, std::span<const std::byte> schema_catalog = {},
        retire_room_t* rollback = nullptr);

    /** @brief Lift the seal @ref register_vertex_key's @p rollback put on @p vh, so
     *         registrations below it are served again. A no-op on a vertex retired since. */
    void unseal(vertex_handle_t vh) noexcept;

    /**
     * @brief Retire a vertex and its whole subtree — the owner-facing mirror of
     *        @ref register_vertex
     * (RFC-0009 §A.1 / §B).
     *
     * Marks @p vh (and, per §B.3, every descendant) **logically absent**: invisible to
     * `find` / `read` / `:children[]`, reading `tr::path::not_found` exactly like a
     * never-built path (§C). The allocation is NOT freed and the handle stays
     * dereferenceable forever (ADR-0057 insert-only) — the vertex is *emptied*, not
     * erased. Retirement **re-virginizes** each vertex (§B.6): it clears the previous
     * owner's `:acl`, value seam, stored value, history, app-field table, subscribers,
     * owner-side storage declarations, delivery mode and creation hook, so a later
     * registration that revives the same address
     * inherits **nothing** of the retired owner — in particular the revived path inherits
     * its live ancestor's ACL policy, never the retired one's (the §Discussion-7 ruling:
     * an ACL does not survive churn).
     *
     * Delivers nothing and wakes no `await` (§B.5). Idempotent (§B.4): retiring an
     * already-retired or unregistered vertex succeeds and does nothing. The root cannot be
     * retired. There is **no wire operation** that reaches here — a peer goes through the
     * device's own logic (§A.1 / §A.1.1), which is what calls this.
     *
     * Each retired vertex that bore a value seam takes one park entry until @ref collect
     * (see @ref park_capacity). An owner that must be able to retire without meeting the
     * park's bound (`kParkEntries`) reserves those entries ahead with @ref reserve_park and
     * names them here.
     *
     * An owner whose retire must not be refused memory has its room drawn at registration
     * (@ref register_vertex_key's @p rollback) and names it here.
     *
     * @param reserved Park slots the caller reserved with @ref reserve_park for this
     *        retirement's seams. Consumed when the call succeeds (a no-op success included);
     *        still the caller's, to park or give back, when it fails.
     * @param room     The room @ref register_vertex_key drew for this retirement, or null to
     *        draw it now. With room for the vertex's key and its subtree, the call draws nothing.
     * @retval BACKPRESSURE A table could not grow, or the park would pass `kParkEntries`;
     *         nothing is retired. Counted in @ref reclaim_refusals_t::retire_refused.
     */
    [[nodiscard]] result_t<void> retire(vertex_handle_t vh, std::size_t reserved = 0,
                                        retire_room_t* room = nullptr);

    /**
     * @brief The retirement generation the vertex @p vh addresses holds now (ADR-0062), for
     *        diagnostics and the bound-path tests that watch it move.
     *
     * Nothing has to compare it by hand: @p vh carries the generation it was minted under, and
     * every door that takes a handle refuses one from an earlier registration (#3428). It reads
     * the vertex whichever registration @p vh names, so it answers for a stale handle too.
     * Lock-free.
     */
    [[nodiscard]] std::uint32_t retire_generation(vertex_handle_t vh) const noexcept;

    /**
     * @brief This vertex's OWN delivering subscriber-slot count (#635) — how many slots a
     *        delivery here would feed, for sizing and observability. A suspended slot
     *        (@ref set_suspended) is not counted (#1533).
     *
     * @warning This is NOT the "is anyone listening" question, on two counts, and a
     *          producer must not gate a publish on it — use @ref has_subscribers.
     *          It omits subtree subscribers, who subscribe on a strict ANCESTOR and are
     *          counted by `listeners_above` rather than here (RFC-0005), so a zero here
     *          says nothing about them. And it is the relaxed load, which
     *          @ref vertex_t::own_subs_ordered documents as unfit for a skip decision.
     *
     * Relaxed by design: this answers "how much work would a delivery be", the use
     * @ref vertex_t::own_subs is specified for. A racing subscribe is observed by the next
     * read at worst, which is what a sizing hint needs.
     */
    [[nodiscard]] std::uint32_t own_subs(vertex_handle_t vh) const noexcept {
        const vertex_t* const v = vh.get();
        return v != nullptr ? v->own_subs() : 0u;  // a stale handle feeds nothing (#3428)
    }

    /**
     * @brief Would a **delivery** at @p vh reach any subscriber — its own, OR a subtree
     *        subscriber on a strict ancestor (RFC-0005)?
     *
     * The gate for a demand-driven producer that wants to skip *delivery work*. It joins the
     * two gates `deliver_vertex`, the per-vertex delivery unit, applies — `fan_out`'s own
     * self-gate on the own count, then the `listeners_above` gate `deliver_vertex` holds over
     * `bubble_up` — so a producer that skips a `deliver_vertex` on `false` skips exactly what
     * that call would have found no receiver for. (A decomposing BRANCH write is not one
     * `deliver_vertex`: it fans out at each descendant landing site under that site's own
     * gate, which this predicate does not answer for.) Gating on the own-slot count alone
     * silently drops every subtree subscriber, which is why @ref own_subs carries a warning
     * against it. (`mark_pending`, the deferred half, gates on `delivery_mode` first and so
     * asks a third question this predicate deliberately does not.)
     *
     * @warning **Subscribers are not the only consumers.** `read` pollers and threads blocked
     *          in @ref await are invisible here — this counts subscription edges only, which
     *          ADR-0006 makes a field-write to `:subscribers[]` rather than one of its three
     *          verbs. A producer that skips its *delivery* on `false` is fine; one that also
     *          skips the VALUE STORE starves every awaiter (no write to wake them) and
     *          freezes the LKV for every reader.
     *
     * @warning **A skip here has no durability-latch backstop.** ADR-0049's latch belongs to
     *          @ref vertex_t::own_subs_ordered's fan-out skip, whose protocol is *store the
     *          LKV, THEN load the count*; a producer that skips on this predicate never
     *          reaches the store, so there is no new value to latch. What ordering this
     *          predicate does give is just its two loads' — the `seq_cst`
     *          @ref vertex_t::own_subs_ordered and the relaxed `listeners_above` — making it
     *          exactly as ordered as `deliver_vertex`'s own two gates and no more. The
     *          `seq_cst` half's argument is documented there; it is not restated here.
     *
     * @warning **The ancestor half can be one subscribe behind, with no bound but the
     *          platform's.** `listeners_above` is a relaxed load, so a `false` here may miss a
     *          subtree subscribe that has already COMPLETED on another thread — latch taken,
     *          counter bumped — and nothing synchronizes when this reader catches up. That
     *          staleness is deliberate and ruled on measurement (#854, REFUTED — the `seq_cst`
     *          candidate doubled the idle write's fence count on rv32 and bought nothing): per
     *          the #555 standard, the outcome a stale-`false` skip produces — the racing
     *          publish reaching no subtree subscriber — is indistinguishable from the write
     *          linearizing BEFORE the subscribe, and the subscriber's ADR-0049 latch cannot
     *          contradict that ordering, because the latch snapshots the SUBSCRIBED ancestor's
     *          own LKV (@ref vertex_t::add_edge), which never holds a descendant's value.
     *          There is no forbidden observation for an ordered load to exclude, so the
     *          ordered load does not exist.
     *
     * @note Swapping the `seq_cst` own half for the relaxed @ref vertex_t::own_subs leaves
     *       the whole suite green, so its presence here rests on that argument, not coverage.
     */
    [[nodiscard]] bool has_subscribers(vertex_handle_t vh) const noexcept {
        const vertex_t* const v = vh.get();
        return v != nullptr && (v->own_subs_ordered() != 0 || v->listeners_above() != 0);
    }

    /**
     * @brief Slots in the node-scoped vertex index — the cardinality a bound-path element's
     *        index is bounds-checked against (RFC-0024 §6.4).
     *
     * One slot per `vertex_t` ever allocated in this graph, in allocation order, slot 0 being
     * the structural root. The index is **append-only** because registration already is
     * ("vertices are added, never erased"), so a slot handed out once names the same
     * allocation for the graph's lifetime and there is no new invalidation event to observe.
     *
     * Node-local and unobservable on the wire: a peer learns another node's cardinality only
     * by being handed an element that came from it, and an element is meaningless anywhere
     * but on the host that minted it.
     */
    [[nodiscard]] std::size_t vertex_slot_count() const noexcept;

    /** @brief @ref set_vertex_ceiling's "no ceiling" value, and its default. */
    static constexpr std::size_t kNoVertexCeiling = static_cast<std::size_t>(-1);

    /**
     * @brief Cap the node's vertex population at @p max_vertices allocations, charged
     *        against the @ref vertex_slot_count census (#1314).
     *
     * The census already counts every `vertex_t` this graph ever allocated — including the
     * placeholders a descent materializes and the landing sites an RFC-0005 §D branch write
     * decomposes into. What it did not do was *charge* anything: every creation door
     * (registration, then the write-create `mkdir -p` and branch-write decomposition, which
     * RFC-0030 §7 replaced with a parent's creation hook) allocated until
     * the allocator itself refused. A branch writer that is already resolved and already
     * WRITE-gated is therefore governed — every landing site passes its WRITE gate —
     * but its landing sites cost nothing, so "more writes, wider writes" is an unbounded
     * vertex population multiplied by a peer's choice. That is the peer/writer-multiplied
     * allocation class
     * [ADR-0079](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0079-allocation-store-composition-defaults-to-per-plane-mid.md)
     * fences elsewhere: a per-call bound a caller can multiply is not a node bound.
     *
     * This is the node bound, and it is the #838 shape — **count, then act** — over the census
     * that already exists rather than a second, bespoke counter. Past the ceiling every
     * creation door answers `BACKPRESSURE`, the same exhaustion status an injected
     * @ref tr::mem::block_source_t answers with, so a caller that already handles a refusing
     * store needs no new vocabulary. Refusals are counted (@ref vertex_ceiling_refusals) so a
     * node can see the bound bite instead of inferring it from a failed write.
     *
     * **Policy stays with the deployer**, per ADR-0079 §Decision 4: the default is
     * @ref kNoVertexCeiling, so an un-sized node behaves exactly as before and the library
     * fixes no synthetic limit. When ADR-0079's stage-2 graph placement store lands and
     * `vertex_t` itself draws from the injected `ctl` seam, the store's size becomes the
     * natural bound and this ceiling becomes the coarse-grained backstop rather than the
     * primary one.
     *
     * @note The census is append-only (retirement revives in place, it does not free), so the
     *       ceiling is a high-water mark on ALLOCATIONS, not a live occupancy that a retire
     *       gives back. That matches what it is bounding — memory a peer made this node
     *       commit — and it is why no release path is needed.
     * @note A refusal mid-descent leaves the levels already created in place, exactly like a
     *       refusal partway down a chain of creation hooks (each level a hook created stays).
     *       The bound holds regardless: those levels are themselves charged.
     * @note Session identity anchors are NOT charged here. They take a census slot but are
     *       created through @ref register_session_anchor, which is already bounded by the
     *       listener's `max_peers` accept policy; charging them twice would let graph growth
     *       refuse a session admission the accept policy had already granted.
     */
    void set_vertex_ceiling(std::size_t max_vertices) noexcept;

    /** @brief The ceiling in force (@ref kNoVertexCeiling when unset). */
    [[nodiscard]] std::size_t vertex_ceiling() const noexcept;

    /** @brief How many creations the ceiling has refused since construction (monotonic). */
    [[nodiscard]] std::uint64_t vertex_ceiling_refusals() const noexcept;

    /**
     * @brief Register — or REVIVE — a session **identity anchor**: a vertex that exists to
     *        be REFERENCED and never to be ADDRESSED (#1223 step 2).
     *
     * ADR-0044's 2026-08-13 amendment scopes §Decision 1 to announce-census peers and lets
     * an **accepted** ws/tcp session hold a vertex, so that the session's death is a RETIRE
     * and a route naming it fails the RFC-0024 §5.1 generation check. This is the seam that
     * gives it one. @p id is the session's node-scoped identity string — the router composes
     * it from the mount's qualified name and the peer's slot name, so the SAME slot always
     * asks for the SAME anchor.
     *
     * **An anchor is not part of the addressable tree, deliberately.** It hangs off a private
     * structural root that `roots_` cannot reach, so:
     *   - `find`, `read`, every path descent and every `:children[]` listing are byte-for-byte
     *     unchanged — an anchor is invisible to all of them. That is what keeps
     *     `bus_link_t::enumerate_peers` the ONE source of truth for a bus vertex's synthesized
     *     members (ADR-0044 §Decision 1, unamended in this respect), instead of a second one.
     *   - nothing below a bus mount becomes locally resolvable, so RFC-0020 §3's MUST ("a node
     *     MUST NOT resolve the residual against its local graph") keeps the premise it was
     *     argued on. An anchor cannot be the shadow vertex that MUST is about, because no
     *     spelling of any `dst` reaches it.
     * What an anchor DOES have is the only thing it is for: a slot in the pinned, insert-only
     * vertex map, hence a `(index, generation)` an RFC-0024 element can name.
     *
     * **Revive is in place.** The anchor for a given @p id is allocated ONCE and re-`fill`ed
     * afterwards, exactly as a retired addressable vertex is revived by a second registration
     * at its path — so a recycled `p<slot>` returns the SAME `vertex_t` in the SAME slot with
     * only the saturating retire generation bumped (RFC-0024 §4.4 rule 3). Anchor count is
     * therefore bounded by the listener's `max_peers`, not by session churn, which is the
     * measurement the ADR amendment rests on.
     *
     * Retire an anchor through the ordinary @ref retire — it is an ordinary vertex in every
     * respect the mint, the deref and retirement care about.
     *
     * @retval status_t::PATH_IN_USE @p id already names a LIVE anchor (a duplicate arrival
     *         notification, or an id collision). The caller keeps the existing anchor.
     */
    [[nodiscard]] result_t<vertex_handle_t> register_session_anchor(std::string_view id);

    /** @brief The live anchor for @p id, or `std::nullopt` when none is registered (it was
     *         never created, or it has been retired). Never descends the addressable tree. */
    [[nodiscard]] std::optional<vertex_handle_t> find_session_anchor(std::string_view id) const;

    /**
     * @brief How many anchor `vertex_t`s this graph has ever ALLOCATED — live or retired.
     *
     * The bounded-across-churn number, exposed so a test can assert it rather than infer it:
     * it counts allocations, not registrations, so a revive must leave it unchanged.
     */
    [[nodiscard]] std::size_t session_anchor_slots() const noexcept;

    /**
     * @brief This node's own reference to @p vh — the MINT side of a bound-path element
     *        (RFC-0024 §6.4, §7).
     *
     * Returns the index **and** the generation that stamps it, because the two are one fact:
     * read separately they can straddle a `retire`, and the pair would then name the
     * successor tenant's vertex while the caller believes it bound the one its operation
     * reached. Both fields are read under a single `map_mutex_` hold, which retirement takes
     * uniquely, so the pair is always a consistent snapshot.
     *
     * @retval std::nullopt @p vh's generation has SATURATED (`kGenerationSaturated`), so
     *         the vertex is permanently unbindable and the caller stays on the canonical
     *         form (RFC-0024 §4.4 rule 3) — or, defensively, @p vh is not in this graph's
     *         index at all.
     *
     * @note This is a **control-plane** call, but it is no longer priced as a scan (#1486).
     *       The reverse direction IS memoized: every vertex carries the index of its own
     *       slot, stamped once at slot assignment under the same unique hold that appended
     *       it, and this call validates that memo against the index and returns. The scan
     *       survives only as the fallback for a `vertex_t` no graph slotted.
     *
     *       The memo was previously declined on a footprint argument — "4 bytes on rv32,
     *       where `sizeof(vertex_t)` sits at its ratchet with zero headroom" — and the #1487
     *       census falsified its premise: the memo first lived in dead bytes. Since #2672
     *       it shares one word with the vertex's name length (23 bits of slot index, 9 of
     *       length), so it still costs nothing; a graph with more slots than 23 bits hold
     *       resolves those by the scan. A pointer→index side map, the other candidate,
     *       would still cost strictly more than the 4 B/vertex RFC-0024 §6.4 priced.
     *
     *       What made it worth spending is that the scan was O(N) **under the shared
     *       `map_mutex_`** — 450 ns at 10³ resident vertices and 410 µs at 10⁶
     *       (#1485/#1496) — so route formation over M bindings paid O(M×N) and every
     *       concurrent reader queued behind the hold. The mint is once per binding, but
     *       "once per binding" is M times, not once.
     *
     * @warning The memo is INTERNAL. It is not exposed on `vertex_t`, is not exposed here,
     *          and is not a second staleness signal: the generation remains the whole of
     *          that (RFC-0024 §5.1). The hot path — @ref deref_vertex_slot — pays a bounds
     *          check and one compare and never comes here.
     */
    [[nodiscard]] std::optional<vertex_slot_t> vertex_slot(vertex_handle_t vh) const noexcept;

    /**
     * @brief Dereference a bound-path element — the §5.1 check, and the whole of it.
     *
     * Bounds-checks @p index against @ref vertex_slot_count, refuses a SATURATED
     * @p generation outright, and compares the rest against the slot's
     * @ref retire_generation. The vertex map is pinned, pointer-stable and insert-only, so
     * an in-range index always names a live allocation and the deref itself cannot fault.
     *
     * A generation only ever moves forward, so a stale element can only ever compare lower
     * and never becomes valid again by waiting — **except at the ceiling**, where the
     * counter stops. There, and only there, "moves forward" stops being a guard: a
     * `kGenerationSaturated` element would match the slot for the rest of the node's life,
     * across every subsequent retire and revive, so staleness detection would be dead for
     * that slot and the #603 misroute class the saturation rule exists to close would be
     * open again. The mint refuses to issue such an element; this refuses to honour one,
     * which is what makes "permanently unbindable" (RFC-0024 §4.4 rule 3) a property of the
     * vertex rather than of one code path's good manners.
     *
     * @retval std::nullopt Out of range, saturated, or the generation does not match. The
     *         caller MUST then drop — never forward, never apply, never repair
     *         (RFC-0024 §5.3).
     *
     * @warning A match authorizes **nothing**. It says the vertex is the same one, never
     *          that the caller may still act on it: every bound-form operation re-evaluates
     *          `acl_allows` at the dereferenced vertex for its own right, exactly as the
     *          canonical form does (RFC-0024 §6.2). The graph's own data ops do that
     *          themselves, which is why the two spellings are equivalent by construction.
     */
    [[nodiscard]] std::optional<vertex_handle_t> deref_vertex_slot(
        std::uint32_t index, std::uint32_t generation) const noexcept {
        // The handle carries the generation the element matched, not a later reading of the
        // vertex's: a retire that lands after the match leaves a stale handle.
        vertex_t* const v = slot_vertex(index, generation);
        return v != nullptr ? std::optional(vertex_handle_t{v, generation}) : std::nullopt;
    }

    /**
     * @brief The element a mint would issue for the slot at @p index — the FORWARDER's mint
     *        (RFC-0024 §7.1 step 2), in O(1).
     *
     * The terminus mints for a vertex it just resolved, so it has a handle and can afford
     * @ref vertex_slot's scan. A forwarder mints for the connection vertex of the link a
     * reply arrived on — a vertex whose index it recorded once, at registration — so all it
     * needs is that index's CURRENT generation, and paying a scan of the whole index per
     * forwarded reply to re-derive an index it already holds would be the wrong shape at the
     * wrong place. This is the same read the other way round: index in, generation out.
     *
     * @retval std::nullopt @p index is out of range, the slot's generation has SATURATED — a
     *         permanently unbindable vertex (RFC-0024 §4.4 rule 3) — or the slot holds a
     *         retired/never-registered PLACEHOLDER, which `deref_vertex_slot` refuses on the
     *         honouring side and which is therefore refused here too: otherwise the window
     *         between a retire and its revival mints an element valid against the SUCCESSOR
     *         tenancy. A node that cannot mint contributes its NAME run to a reply's reverse
     *         child instead (RFC-0030 §8.4), so that part of the chain stays canonical.
     */
    [[nodiscard]] std::optional<vertex_slot_t> vertex_slot_at(std::uint32_t index) const noexcept;

    /**
     * @brief The vertex at slot @p index while it is registered — a DOOR's lookup, lock-free.
     *
     * A router that recorded a mount's connection vertex by slot asks this per frame to
     * evaluate the door's ACL (RFC-0029 §6.4). It holds a slot, not an element, so no
     * generation is compared or issued: unlike @ref vertex_slot_at this cannot mint, and so
     * takes no lock (#1939). A bounds check, a slot load and the registration test.
     *
     * @retval std::nullopt @p index is out of range, or the slot holds a retired or
     *         never-registered placeholder.
     *
     * @warning Like @ref deref_vertex_slot, the answer authorizes nothing; the caller asks
     *          `allows` at the returned vertex.
     */
    [[nodiscard]] std::optional<vertex_handle_t> registered_vertex_at(
        std::uint32_t index) const noexcept;

    /**
     * @brief Advance @p v's generation and change nothing else: the tenancy bump of RFC-0029
     *        §8.2 (rule 3's generation-only door).
     *
     * Every element and every @ref vertex_handle_t minted for @p v before the call stops
     * matching it, while the vertex keeps its registration, `:acl`, `:settings` and fields,
     * which @ref retire would empty. `fwd_router_t::remove_child` calls it on a
     * point-to-point child's connection vertex, so a PAIR issued against the departed
     * tenancy never resolves to a same-named re-add. A holder of a handle to that vertex
     * finds it again by its path. A stale @p v does nothing, and a saturated generation stays
     * where it is (RFC-0024 §4.4 rule 3). Takes the map lock, unique.
     */
    void restamp(vertex_handle_t v);

    /**
     * @brief Evaluate the ACL at @p v for @p caller and @p right — the §6.2 check, exposed.
     *
     * The same predicate every data op already runs before it acts, published for the ONE
     * caller that reaches a vertex without performing a data op on it: the bound-path
     * forwarder, whose element dereferences to a **connection** vertex it will egress
     * through rather than read or write (RFC-0024 §6.2 — "every operation arriving on a bound
     * path MUST evaluate `acl_allows` at the dereferenced vertex, for the operation's own
     * right"). Nothing is cached: an `:acl` write marks the subtree dirty and the next call
     * rebuilds, so a revoked right takes effect on the very next frame over an already-minted
     * binding.
     *
     * @param v      The vertex to evaluate at.
     * @param caller The subject context — a transport link name; empty is the trusted local
     *               caller, which is allowed everything (the shipped convention).
     * @param right  The right the operation needs.
     */
    [[nodiscard]] bool allows(vertex_handle_t v, std::string_view caller, acl_right_t right) const;

    /**
     * @brief True iff this graph enforces an ACL at all — a subject hook is installed
     *        (`subject_lookup`).
     *
     * One relaxed load of the slot the ACL gate reads. With no hook every @ref allows answers true
     * for a remote caller, so a hop that would first have to LOCATE the vertex to evaluate at (a
     * NAME-spelled forward hop) asks this first and skips the lookup on a node that enforces
     * nothing. A hint, like `sink_slot_t::installed`: a resolver installed concurrently is observed
     * by the next frame.
     */
    [[nodiscard]] bool acl_enforced() const noexcept { return subject_lookup_.installed(); }

    /**
     * @brief Free every value seam @ref retire parked, and run every release @ref park_release
     *        parked, that no router frame can still reach — the EXPLICIT collector (#576).
     *
     * @ref retire detaches a vertex's value seam and **parks** it: the seam is read
     * lock-free, so the retiring thread cannot free the block a concurrent reader may
     * still be dereferencing. Parking alone has no other end, so a node that retires
     * seam-bearing vertices repeatedly grows the park forever. This is that other end, and
     * it is the embedder's call, not the library's.
     *
     * **What it waits for: every router frame open at park time.** Each park closes an epoch
     * of the QSBR domain (`%detail_qsbr::advance`) after its unpublish, and `fwd_router_t`
     * brackets every inbound frame and every origination with that domain's read side, in
     * every build. An entry is freed only once every bracket open at its epoch has closed, so a
     * frame still inside a removed link, or inside a retired seam it reached over the wire,
     * keeps it alive however many times this runs, and the first call after the frame leaves
     * frees it. An entry that is not yet ripe stays parked for a later call.
     *
     * **Which vertices park — handler PRESENCE, never role.** `vertex_t::adopt_identity`
     * allocates the `value_handlers_t` iff at least one of `on_read`, `on_write`,
     * `on_children` was installed at registration; `role_t` is never consulted. So a
     * `role_t::STORED_VALUE` vertex registered with an `on_children` parks one seam on
     * retirement, and a `role_t::HANDLER` registered with an empty @ref handlers_t parks
     * nothing. Scoping a quiescent point by role excludes exactly the production case
     * below.
     *
     * **The transport plane's append sites.**
     * `tr::net::transport_vertex_t::remove_connection` retires the `/net/<module>/<name>`
     * identity vertex, which is registered `role_t::STORED_VALUE` — and it bears a seam
     * only when its link exposes a bus facet (`transport_t::bus() != nullptr`): the CAN
     * binding, and a tcp/ws server wired `peer_named = true`, get an `on_children` that
     * synthesizes the live peer listing (ADR-0044). That seam is peer-driven: a bus node
     * parks one `value_handlers_t` per connection teardown, and a point-to-point teardown
     * (a dial link, UDP, loopback, a default-wired server) parks no seam. EVERY connection
     * teardown parks one release, though (@ref park_reserved): the removed link, shut down,
     * which this call destroys. Destroying a `tr::net::transport_vertex_t` also parks one seam per
     * declared module's `<module>/conn` creator endpoint, plus one release for that
     * endpoint's context. So a node whose connections come and go needs a collect point, or
     * the park grows by that much per teardown until the graph goes; until it runs, a
     * removed link holds its object (and, over lwIP, its socket).
     *
     * @warning **In-process readers are still the caller's to settle.** A router frame never
     *          needs a quiet point, but a `read` / `write` / `:children[]` an application
     *          thread makes on the graph directly is not bracketed, and it holds the raw seam
     *          pointer across the user callback it invokes. So call this where no such call
     *          is in flight on another thread: on a single-threaded node any point between
     *          operations, on a threaded node the one thread that runs the application's
     *          graph operations. The hazard is NOT limited to a thread that started on an
     *          already-retired vertex: those calls load the seam pointer ONCE (deliberately
     *          — a second load could see a concurrent retire's null), so a thread that
     *          entered while the vertex was still **LIVE** holds that raw pointer across the
     *          whole user callback, and a retire landing mid-callback moves the block it is
     *          using into the park.
     *
     * The free runs on the CALLER's thread and OUTSIDE every graph lock: the ripe entries
     * are taken in stack-sized batches under the map lock, which draws nothing, and freed
     * after it is released. So a release may re-enter the graph (drop a handle, `find` a
     * path, retire something else) without deadlocking, and an arbitrarily slow one blocks
     * no reader or writer. Seams and releases share one park and are freed in the order they
     * were parked.
     *
     * A no-op when nothing is parked or nothing is ripe. An embedder that never calls it
     * keeps the pre-#576 behaviour — the park grows without bound — which @ref
     * parked_seam_count makes observable. Called from inside a router frame, it frees
     * nothing that frame could reach: the calling thread is itself still inside a bracket.
     * Called on a thread that runs link callbacks (`%tr::net::on_callback_thread`), it returns
     * at once and frees nothing, leaving everything parked for the next call. A removed link
     * is only shut down at its removal (`%transport_t::shut_down` waits for nothing): its
     * threads, their stacks and its descriptors live until the next collect() or graph
     * destruction, which joins, closes and frees them (#2813): what the link held while live,
     * held for longer. Destroying a `%tr::net::transport_vertex_t` runs this call once the
     * frames open then have left, so the links it removes are joined before it returns.
     * A node that removes links and creates others calls this after each removal, so a held
     * link and the next one do not add up.
     *
     * The call also gives the park's own capacity back. Once the most the park held during
     * the call (what was parked when it began, plus the room @ref reserve_park promised) is
     * at most a quarter of the park's block, the park moves into a block of twice that, or
     * returns its block when that is 0. So a burst of retirements does not keep its
     * high-water block for the life of the graph: the call after the burst gives it back. A
     * park that fills to the same level between every two calls keeps its block rather than
     * regrowing it each time. Best effort: when the source refuses the smaller block the park
     * keeps the one it has, and the call still frees everything ripe. @ref park_capacity
     * makes the result observable.
     *
     * @note Whatever is still parked when the graph is destroyed is freed by the graph's
     *       own teardown, ripe or not — a backstop against unbounded growth, NOT a substitute
     *       for this call; by then the embedder has stopped every frame. The park is
     *       drained **first**, before any other member goes: a release still parked then runs
     *       against a graph that is still whole, and a seam goes back to a source still alive.
     */
    void collect();

    /**
     * @brief Hand the graph a retired seam's context to release at the first @ref collect
     *        that no router frame open now can still be inside.
     *
     * The other half of @ref retire for a seam owner that is going away. Retiring stops new
     * calls through the seam, but a reader that loaded it before the retire may still be on
     * its way into the callback, holding the context the owner would free. So an owner that
     * unpublishes what it is about to free parks the free here instead: this call closes an
     * epoch after the caller's unpublish, and @p release runs exactly once,
     * `release.release(release.ctx)`, on the thread of the first @ref collect call made after
     * every router frame open at that epoch has left, outside every graph lock, in the order
     * it was parked among the seams that call frees (one park, #2118). A release still parked when
     * the graph is destroyed runs in its teardown, with the same caveat as a parked seam there: it
     * must not re-enter the graph.
     *
     * The callback is the ADR-0080 @ref retired_callback_t, the shape `unsubscribe` hands a
     * retired subscription's context back through. Whatever reaches the context in the
     * meantime is the owner's to answer; it stays valid until the release runs.
     *
     * An owner that cannot take a refusal at teardown reserves its entry when it creates the
     * context instead (@ref reserve_park) and parks it with @ref park_reserved, which cannot be
     * refused.
     *
     * A null `release.release` has nothing to run, so nothing is parked and the call answers
     * `{}`; the graph never frees `release.ctx` itself.
     *
     * @retval BACKPRESSURE The park could not grow, or would pass `kParkEntries`; nothing is
     *         parked and @p release will
     *         never run, so the context must stay valid for as long as the graph lives.
     *         Counted in @ref reclaim_refusals_t::park_refused.
     */
    [[nodiscard]] result_t<void> park_release(retired_callback_t release);

    /**
     * @brief Reserve room in the park for @p n later entries (a @ref park_reserved, or the seams
     *        a @ref retire names), so the teardown that parks them cannot be refused (#2117).
     *
     * Taken when an owner creates a context it will one day hand to the park, at the point its
     * creation can still be refused with nothing changed. The reservation holds park capacity,
     * not an entry: it costs one park slot each of the graph's table source while it is held,
     * and @ref collect frees nothing for it. Give it back with @ref unreserve_park when the
     * context is never parked.
     *
     * @retval BACKPRESSURE The park could not grow, or would pass `kParkEntries`; nothing is
     *         reserved. Counted in @ref reclaim_refusals_t::park_refused.
     */
    [[nodiscard]] result_t<void> reserve_park(std::size_t n = 1);

    /** @brief Give back @p n reservations @ref reserve_park took, for a context that will never
     *         be parked (a creation rolled back, or a retirement refused). */
    void unreserve_park(std::size_t n = 1) noexcept;

    /**
     * @brief @ref park_release into a slot @ref reserve_park reserved: the same epoch and the
     *        same release point, and it cannot be refused. Consumes the reservation.
     *
     * Precondition: the caller holds a reservation it has not used or given back. A null
     * `release.release` consumes the reservation and parks nothing, as in @ref park_release.
     */
    void park_reserved(retired_callback_t release) noexcept;

    /**
     * @brief Make a `T` in @ref table_source together with the @p slots park reservations
     *        its teardown will use: both, or neither.
     *
     * The one way an owner creates a context its teardown hands to @ref park_reserved, so a
     * creation answers one refusal for either shortage. One slot is the context's own; an
     * owner whose teardown also retires a seam-bearing vertex reserves one more per seam and
     * names them in @ref retire. Undo it with @ref drop_parked and the same @p slots.
     *
     * @return The new object, or null when the park could not grow (counted in
     *         @ref reclaim_refusals_t::park_refused) or the source refused the block.
     */
    template <class T, class... Args>
    [[nodiscard]] T* make_parked(std::size_t slots, Args&&... args) noexcept {
        if (!reserve_park(slots)) return nullptr;
        T* const made = mem::make_in<T>(table_source(), std::forward<Args>(args)...);
        if (made == nullptr) unreserve_park(slots);
        return made;
    }

    /** @brief Undo one @ref make_parked that will never be parked: free @p made and give back
     *         its @p slots reservations. A null @p made is a no-op. */
    template <class T>
    void drop_parked(T* made, std::size_t slots) noexcept {
        if (made == nullptr) return;
        mem::drop_in(table_source(), made);
        unreserve_park(slots);
    }

    /**
     * @brief How many retired value seams are currently parked, awaiting @ref collect.
     *
     * The observability half of the collector: an embedder that never calls @ref collect
     * has a number it can watch (a health field, an assert in a soak test) instead of a
     * silent, peer-driven leak. Grows by one per retired vertex that BORE a value seam —
     * i.e. one that had any of `on_read` / `on_write` / `on_children` installed at
     * registration, whatever its `role_t` — and drops to zero on a @ref collect that no
     * router frame open at their retirement is still inside. A
     * retired vertex with no value seam parks nothing, including a `role_t::HANDLER` one
     * registered with an empty @ref handlers_t. On the transport plane that means one per
     * `/net/<module>/<name>` identity vertex whose link exposes a bus facet (CAN, or a
     * tcp/ws server wired `peer_named = true`) and **zero** for every point-to-point
     * connection, plus one per creator endpoint of each `tr::net::transport_vertex_t`
     * destroyed over this graph — so on a default deployment that never destroys its
     * transport vertex this legitimately never leaves 0.
     *
     * The seams share the graph's one park with the releases @ref park_release parks (#2118),
     * so this walks it and counts the seams only: linear in what is parked.
     */
    [[nodiscard]] std::size_t parked_seam_count() const;

    /**
     * @brief How many entries the park's current block holds, parked or not: the memory the
     *        park keeps between two @ref collect calls, in entries.
     *
     * It grows with retirement and @ref reserve_park. A @ref collect call gives it back once
     * the most the park held during that call is at most a quarter of it, so a burst shows
     * here as a rise, the collect that drains it leaves the block, and the collect after
     * that shows the fall. Beside @ref parked_seam_count, the number a soak test or a health
     * field watches.
     */
    [[nodiscard]] std::size_t park_capacity() const;

    /**
     * @brief Evict every subscriber edge a departed link left behind — the graph half
     *        of link-teardown eviction (RFC-0009 §D, extended to peer departure).
     *
     * Walks the vertices the departure index files under @p link_name (the NAME this node
     * addressed the link by — a bus peer's tag, or a point-to-point child's registered NAME)
     * and deactivates + RECLAIMS each active subscriber edge that DELIVERS over the link,
     * unwinding the RFC-0005 listener bookkeeping for each. Such an edge stores the link's pair,
     * and matches when that `belongs_to` @p link (#1941). An edge into a vertex of this node
     * stores none and stays, whoever wrote it, and a permanent edge stays unless @p removed
     * (RFC-0021 Amendment 3). Slot indices of surviving edges never renumber
     * (§D.2), and the freed slots are reused by later appends (@ref vertex_t's
     * add_edge reuse) — so a redialing peer's re-subscriptions reoccupy the memory
     * its dead session held instead of growing every vertex's edge list forever.
     *
     * A local, host-facing API in the §A.1 sense: no wire operation reaches here —
     * the transport plane calls it when it LEARNS a link died (`fwd_router_t::
     * link_down`, the link-departure hook), exactly as the owner's own logic might.
     * Concurrency: the vertex set is snapshotted under a shared `map_mutex_` hold,
     * then each vertex is evicted under its own stripe lock inside a fresh shared
     * hold (never across vertices), so concurrent writes/deliveries interleave
     * freely; an in-flight delivery keeps its route alive by refcount clone
     * (ADR-0041 §2). Safe to call for a link that never subscribed (a no-op).
     *
     * An EMPTY @p link_name matches nothing and returns 0. This entry point reports a
     * COUNT and has no error channel, so a nameless link is a no-op rather than a
     * status: a link with no name never subscribed anything (#1056).
     * @p landed names one more vertex to evict at, whether or not the index files it: the
     * vertex an admission landed an edge on after the departure had already taken the
     * index entry that named it. The admission's own re-test of its session passes it.
     * @param link_name This node's NAME for the departed link; empty ⇒ no-op, 0.
     * @param link      The departed link's pair; not valid ⇒ nothing matches.
     *                  A peer that is a connection's epoch (`net::link_epoch_t`) departs that
     *                  connection alone: the index entry stays for the link's other edges, and
     *                  each evicted edge's charge goes back as a `RELEASE`, with no `END`.
     * @param landed    A vertex evicted at as well; none by default.
     * @param removed   The link was removed from this node rather than disconnected, which ends
     *                  its permanent edges too (RFC-0014).
     * @return The number of edges evicted, summed over the graph.
     */
    std::size_t evict_link_edges(std::string_view link_name, link_pair_t link,
                                 std::optional<vertex_handle_t> landed = std::nullopt,
                                 bool removed = false);

    /**
     * @brief How many vertices a @ref evict_link_edges for @p link_name would EXAMINE — the
     *        departure's cost, observable (#1071).
     *
     * A diagnostic, and the instrument the #1071 acceptance test asserts on: before the
     * per-link index this number was "every vertex in the graph holding any subscriber
     * edge", so one peer's hangup was priced by every OTHER peer's subscriptions. It is now
     * the count of vertices that peer itself ever subscribed on.
     *
     * Reports the INDEX's size, not a live edge count, and the two differ by design: the
     * index is a superset that keeps a vertex after an individual unsubscribe (see
     * `%link_index_t`), so this can exceed the number of edges an eviction would actually
     * reclaim. It is an upper bound on work, which is exactly what the scaling property is
     * about — never read it as "how many edges this link has".
     * @param link_name This node's NAME for the link; empty ⇒ 0 (a local edge is not
     *                  reachable by link teardown).
     * @return The number of candidate vertices, i.e. the departure's bounded cost.
     */
    [[nodiscard]] std::size_t link_edge_candidates(std::string_view link_name) const;

    /**
     * @brief Mint-or-find @p link_name's interned token — the LINK-UP door (#1266 / #1417).
     *
     * The transport plane calls this ONCE, when a link or a bus peer becomes audible, caches
     * the answer in its own per-link receive context, and hands it to every subsequent
     * subscribe through `op_resolver_t::on_link_id`. That is the whole of the carry, and it
     * is what takes the index operation from 14.1–17.2 ns to 9.4 ns — FLAT in link count —
     * and its footprint from 175.8 to 128.0 bytes per link (measured on #1416's harness,
     * `cpp/bench/bench_subscribe_index`, 8 vertices, best-of-13-rounds against a carried A/A null).
     *
     * IDEMPOTENT BY NAME, which is the property #1263 pinned and this must not move: the
     * same spelling always answers the same live token, so a redialing peer that comes back
     * under its old name re-enters its old slot rather than stranding it. A name that has
     * never been interned takes a fresh slot (or a released one), and the returned token is
     * valid until @ref release_link or a whole-link eviction retires that slot.
     *
     * @param link_name This node's NAME for the link; empty ⇒ an invalid token (the #1056
     *                  empty-key rule — the LOCAL spelling is not a link).
     * @return The token, or a default-constructed one for an empty name.
     */
    [[nodiscard]] link_id_t intern_link(std::string_view link_name);

    /**
     * @brief @ref intern_link with a caller-held SLOT HINT — the O(1) door for a caller that
     *        has somewhere stable to keep one word (#1437).
     *
     * @ref intern_link's mint-or-find goes through the name door, and that door is a LINEAR
     * SCAN of the live slots (`%link_index_t`'s "DENSE SLOT VECTOR" block spells out why —
     * deliberately NOT an `@ref`, because that anchor lives on an implementation type the
     * rendered API reference does not emit, and a link to it is a `-n -W` sphinx failure).
     * Cheaper than the hash it
     * replaced up to about 32 live links and about 2x dearer at 65 — which is fine on the
     * paths the trade was argued on (once per peer hangup) and NOT fine on the un-carried
     * subscribe doors, which pay it per subscribe. This is those doors' way out: a caller
     * that owns a durable word per link (a registered mount, say) keeps the slot number in
     * it and gets the whole find for one bounds check and one name compare.
     *
     * The hint is a PURE CACHE with NO invalidation contract, which is the property that
     * makes it safe to park in a structure nobody synchronizes: a stale hint — a slot
     * released and re-minted under another name, a hint from a different graph, an
     * uninitialized zero — fails the name compare and costs one wasted comparison before the
     * scan it would have paid anyway. Nothing a wrong hint can spell produces a wrong token,
     * so the caller owes this word no upkeep on link-down, on re-add, or on teardown.
     *
     * The generation is NOT part of the hint and must not become part of it. The slot's name
     * IS the validation: a live slot's spelling is unique across the index (@ref intern_link
     * is mint-or-find by name) and a dead slot spells itself empty, so a name match already
     * proves the slot is live, is this link's, and carries the stamp that is current right
     * now — read from the slot under the same lock rather than remembered by the caller.
     *
     * @param link_name This node's NAME for the link; empty ⇒ an invalid token, hint
     *                  untouched (the #1056 empty-key rule).
     * @param hint      In: where this name was last seen. Out: where it is now, on any
     *                  non-empty name that interned — so the next call is the fast path.
     * @return Exactly what @ref intern_link would answer for @p link_name.
     */
    [[nodiscard]] link_id_t intern_link_hinted(std::string_view link_name, std::uint32_t& hint);

    /**
     * @brief Retire @p token's slot so it can be reused — the LINK-DOWN half of @ref
     *        intern_link.
     *
     * Bumps the slot's stamp, so every copy of @p token still in flight stops validating and
     * degrades to a name lookup rather than addressing whatever link takes the slot next.
     * The candidate list is released with it: this is the teardown door, so anything still
     * listed is by definition an edge that departed with the link.
     *
     * Optional in the safety sense and NOT in the footprint sense: a node that never calls it
     * keeps one 64-byte slot per distinct link name it has ever seen, where one that does
     * keeps one per link it currently holds. `evict_link_edges` already releases the slot it
     * empties, so the transport plane's ordinary hangup path needs no extra call; this exists
     * for an owner tearing a link down without evicting through the graph.
     *
     * A token that is invalid, out of range, or already released is a no-op.
     */
    void release_link(link_id_t token);

    /**
     * @brief How many index inserts had to fall back to a NAME LOOKUP — the carry's own
     *        observability (#1417).
     *
     * A carried token that validates costs a subscript; anything else costs a scan of the
     * live slots. This counts the second case, and it is the ONLY way to see from outside
     * whether the carry is actually working: a valid token and a name lookup produce
     * byte-identical index state by construction, which is what makes the carry safe and
     * also what makes it invisible.
     *
     * Expected to be SMALL and bounded, not zero. It counts one per link that has never been
     * interned (the transport plane's lazy mint goes through `intern_link`, so that is not
     * counted), one per admission whose key is not the arrival link (a mount-routed
     * target) and one per `subscribe_wire` reached with
     * no transport plane behind it, which is every host-side caller and every test that binds an
     * edge directly. The purely LOCAL `subscribe()` doors never reach here at all: they admit
     * no `remote`, so there is no link to index them under. A count that GROWS with traffic on
     * a steady link set means the carry is not reaching the index, which is a performance
     * defect, never a correctness one.
     */
    [[nodiscard]] std::size_t link_index_name_lookups() const;

    /**
     * @brief Appends that refreshed a live entry's way back in place (RFC-0021 Amendment 5): the
     *        same subscription, by its own subject (or any caller on a node that judges none),
     *        whose reverse chain, return route or link had moved — a session back under the same
     *        name. Slot, generation and subject are kept. Monotonic and relaxed
     *        (`cpp/core/STYLE.md` §Introspection).
     */
    [[nodiscard]] std::size_t subscription_refreshes() const noexcept {
        return subscription_refreshes_.load(std::memory_order_relaxed);
    }

    /** @brief Whether an edge indexed under @p link_name delivers over a link @p through says yes
     *         to (RFC-0031 Amendment 1): how the net plane learns that a paused name is no longer
     *         used. Also true when the table source refuses the walk. @p through takes no lock. */
    [[nodiscard]] bool delivers_through(std::string_view link_name,
                                        function_ref_t<bool(link_pair_t)> through);

    /**
     * @brief The live entries that become a second one for their target when a session takes over
     *        a paused name (RFC-0031 Amendment 1 rule 8): of each vertex holding an edge under
     *        @p link_name, those over a link that @p goes, beside one over a link that @p stays
     *        with the same route. Appended to @p out for @ref unsubscribe.
     * @retval false The table source refused; @p out may be short.
     */
    [[nodiscard]] bool find_twins(std::string_view link_name,
                                  function_ref_t<bool(link_pair_t)> stays,
                                  function_ref_t<bool(link_pair_t)> goes,
                                  mem::block_array_t<subscription_t>& out);

    /**
     * @brief The (mount, peer) a SESSION ANCHOR names, or nullopt for every ordinary vertex —
     *        the reverse-list delivery's egress question (RFC-0024 §7.1 amendment 1, #1223).
     *
     * A bound delivery's LAST element dereferences to the accepted session's identity vertex
     * (the #1254 anchor); the hop that consumes it must egress to the SESSION, and this is
     * where it learns which one. Classification is by the anchor's own key shape — the id is
     * `:<mount>/<peer>`, and both `:` and `/` are characters `path::valid_segment` forbids,
     * so no addressable vertex's key can ever satisfy it (the same argument that makes the
     * anchor unspellable makes this test unforgeable). The views are BORROWED from the
     * vertex's immutable key record and stay valid for the graph's life (vertices are never
     * freed).
     */
    struct session_anchor_route_t {
        std::string_view mount; /**< @brief The bus child's registered NAME. */
        std::string_view peer;  /**< @brief The accepted session's routable name. */
    };
    /** @brief Classify @p vh per the block above: the anchor's (mount, peer), or nullopt
     *         for every ordinary vertex. Lock-free — the key record is immutable. */
    [[nodiscard]] std::optional<session_anchor_route_t> session_anchor_route(
        vertex_handle_t vh) const noexcept;

    /**
     * @brief Visit every REGISTERED vertex once, in ascending canonical-key BYTE order —
     *        the graph's enumeration surface (a census, a directory listing, a paginated
     *        `/system/…` projection).
     *
     * `fn` is invoked as `fn(wire::key_view_t key, vertex_handle_t vh)`. @p key is the
     * vertex's full canonical key (concatenated NAME records, the `PATH` payload) rendered
     * on demand — ADR-0057 stores one segment per node, so no such key exists until this
     * asks for it — and is BORROWED for the duration of that one call. Placeholders (the
     * unregistered intermediates a deep `register_vertex` creates) are SKIPPED: they are
     * addressing scaffolding, not vertices an owner declared, and `find` does not answer
     * for them either.
     *
     * **SORTED, and there is no unsorted twin**, deliberately. The tree walk's natural order
     * is `for_each_descendant`'s, which no caller should encode a dependency on; a consumer
     * paginating this surface — "give me vertices 40..60" across two operations — needs the
     * order to be the SAME both times whenever the graph did not change, and byte order over
     * canonical keys is the only order this container can promise that of. The sort is not
     * what costs: every visit needs @p key, and rendering the keys is already `O(n)`
     * allocations, so ordering them is a comparison pass on top of work the unsorted form
     * would have done anyway. Offering both would buy nothing and invite the wrong one.
     *
     * The order is the SAME one the RFC-0008 sweep sets are kept in (`pending_` /
     * `unconditional_`, byte-keyed sorted tables), and it earns its keep the same way: the
     * length-prefixed NAME framing makes a parent's key a byte-prefix of every descendant's,
     * so a parent always precedes its subtree and that subtree is a CONTIGUOUS run. The
     * result therefore reads as a stable pre-order tree listing.
     *
     * @note It is byte order over the KEY, not alphabetical order over the spelled path. A
     *       NAME record is `02 00 <u16 len> <text>`, so siblings sort by name LENGTH first
     *       and only then by text (`/zone` before `/sensor` before `/actuator`). A consumer
     *       that wants alphabetical DISPLAY order sorts what it collected; what this promises
     *       is stability and subtree contiguity.
     *
     * @warning **CONTROL-PLANE ONLY** and priced as such: it allocates one owned key per
     *          registered vertex plus the snapshot array, all from the graph's table source,
     *          then sorts. Do not put this on a delivery or write path.
     *
     * @return false when the table source refused the snapshot (#1778), or when a thread was
     *         waiting to take the map lock exclusively and the snapshot yielded to it (#2846;
     *         a snapshot started while one waits takes no hold, #2900): @p fn was called for
     *         nothing, and a retry may succeed. A walk either visits every
     *         vertex or none. A steady stream of exclusive lockers can refuse a walk
     *         repeatedly; retry pacing is the caller's.
     *
     * Concurrency: the {key, vertex} snapshot is taken under ONE shared `map_mutex_` hold and
     * `fn` runs OUTSIDE it — the same two-phase discipline @ref evict_link_edges and the
     * fan-out sweep use. So `fn` MAY re-enter the graph (read a value, register a vertex,
     * retire something) without self-deadlocking. What it gets in exchange is a SNAPSHOT:
     * a vertex registered after the hold is not visited, one retired during the walk is
     * still visited (handles stay valid — vertices are pointer-stable and never freed,
     * ADR-0057), and a caller that must distinguish those re-reads under its own lock.
     * Vertices registered BEFORE the hold are all visited.
     */
    template <typename Fn>
    bool for_each_vertex(Fn&& fn) const {
        struct entry_t {
            mem::bytes_t key; /**< @brief The vertex's canonical key. */
            vertex_t* v;      /**< @brief The vertex. */
        };
        mem::block_array_t<entry_t> snap(*tables_);
        bool ok = true;
        {
            const auto lock = lock_map_walk();  // none while a writer waits (#2900)
            if (!lock) return false;
            vertex_t* const r = root();
            // Every node, skipped or taken, first checks for a waiting writer (#2846), which
            // ends the snapshot as a refused draw does: a run of unregistered nodes yields too.
            const auto take = [this, &snap, &ok](vertex_t& c) {
                ok &= !map_writer_waiting();
                if (!ok || !c.registered()) return;
                mem::bytes_t k(*tables_);
                ok = try_build_key(&c, k) && snap.push_back(entry_t{std::move(k), &c});
            };
            take(*r);
            r->for_each_descendant(take);
        }
        if (!ok) return false;
        std::sort(snap.begin(), snap.end(), [](const entry_t& a, const entry_t& b) {
            return mem::bytes_less_t{}(a.key, b.key);
        });
        for (const entry_t& e : snap) fn(wire::key_view_t{mem::as_span(e.key)}, handle_of(e.v));
        return true;
    }

    /**
     * @brief A child-vertex factory: the device-catalog entry ADR-0017 makes concrete.
     *
     * Given the composed child key (parent key + the SPEC's `name` NAME; a view BORROWED for
     * the call) and the optional
     * SPEC `config` SETTINGS (a node read in place over the SPEC's bytes, valid for the call
     * only — #1829), it registers the child vertex(es) and returns the primary
     * handle (or a status — e.g. `PATH_IN_USE`). The graph owns the *addressing* (the key
     * is composed for it); the factory owns the *catalog* (what a `type` instantiates).
     * A @ref hook_t (RFC-0028 D10): its `ctx` must outlive the graph.
     */
    using child_factory_t = hook_t<result_t<vertex_handle_t>(
        graph_t&, std::span<const std::byte> child_key, const wire::tlv_node_t* config)>;

    /**
     * @brief Populate the device creation catalog (ADR-0017): map a SPEC `type` selector
     *        to a @ref child_factory_t.
     *
     * A `:children[]` SPEC write whose `type` is unregistered returns `SCHEMA_NOT_FOUND`
     * (the ENOTTY of an unsupported creation). The built-in `stored_value` type is
     * registered by the constructor.
     *
     * CONFIGURATION, like the `graph_hooks_t` seams: populate the catalog at setup,
     * before frames flow. Unlike them the catalog is a sorted table, so #1049's `{fn, ctx}`
     * publication does not reach it — a concurrent insert moves entries the in-band
     * creation path may be reading. Registration and lookup therefore take a lock, which
     * costs nothing: both are control-plane cold (one lookup per created vertex) and
     * neither is on a read, write or dispatch path. Violating the setup-only contract is
     * consequently slow rather than corrupting.
     *
     * The entry draws from the graph's table source (#1778). Setup is where the catalog is
     * sized, so a refusal here is a sizing bug: it aborts with a message naming the source
     * and the bytes it was asked for (ADR-0056, ADR-0083).
     */
    void register_child_type(std::string_view type, child_factory_t factory);

    /**
     * @brief Read a resolved vertex's stored value (the hot path — lock-free in the LKV slot).
     *
     * Returns the last-known-value as a @ref value_ref_t (RFC-0028 D11, one read type): a
     * reference to the published block, not a copy. A scalar is the single-link case; a
     * consumer needing contiguous bytes calls `value_t::only()` (single-link, zero copy) or
     * `value_t::materialize()`, and one that needs a `rope_t` clones it with `value_t::rope()`. The
     * trailing @p caller is the ACL caller context
     * (#81): empty for a local API call (the default — zero churn), the inbound link NAME
     * when the FWD resolver drives the op. With no subject resolver installed it costs one
     * null check.
     *
     * A vertex with ≥ 1 registered child serves the COMPOSED BRANCH READ instead — the
     * folded POINT tree of @ref read_subtree_folded (per-node stored TLVs verbatim,
     * READ-denied subtrees pruned): a view over the existing last-known-value ropes, not
     * a copy. Leaf reads are byte-identical to the pre-composed-read behavior, and a
     * HANDLER target's `on_read` seam keeps precedence over the composed read.
     *
     * @param walk The source the composed read's working tables draw from (#2872): the
     *             receiving link's own, when a peer's request drives the read, so the walk a
     *             peer provokes is charged to that link and a refused draw answers
     *             `BACKPRESSURE`. Null for a local read: the graph's table source.
     */
    [[nodiscard]] result_t<value_ref_t> read(vertex_handle_t v, std::string_view caller = {},
                                             mem::block_source_t* walk = nullptr) const;
    /**
     * @brief Write a resolved vertex's value: `assign` then deliver (RFC-0008 §D).
     *
     * Takes a rope; an existing `view_t` caller compiles unchanged via the implicit
     * `view_t`→`rope_t`. @p caller is the ACL caller context (see @ref read).
     *
     * @p link is the transport-catalog `(kind, role)` of the link the write arrived on, or
     * null for a write that arrived over none (#1650). It gates nothing here: it reaches the
     * vertex's admission filter and handler as `write_ctx_t::link`, beside @p caller as
     * `write_ctx_t::subject`. The router passes it for a write a link carried; an API write
     * leaves it null.
     */
    [[nodiscard]] result_t<void> write(vertex_handle_t v, view::rope_t value,
                                       std::string_view caller = {},
                                       const net::link_kind_t* link = nullptr);
    /**
     * @brief Field-write by handle: resolve the @ref vertex_handle_t and @ref field_path_t
     *        once, then reuse them on the hot path — no string parse, no map lookup per call.
     *
     * An empty @p field is an ordinary value write. Pass `path.field()` for the field
     * selector. A field write targets a contiguous control TLV, so a multi-link value is
     * materialized first. @p link is as for the plain overload: an empty @p field hands it to
     * `handlers_t::on_admit` and `on_write`, and a `:settings.app.<name>` field write hands it,
     * with @p caller, to `handlers_t::on_app_field_admit` in the same `write_ctx_t` (#1832).
     *
     * @p session is this node's name for the link the write arrived over, as
     * `write_ctx_t::session`, and @p back, for a `:subscribers` record a link carried, the way
     * back to its writer (`write_ctx_t::back`, RFC-0021 Amendment 2). With @p back the record is
     * owned by the entry as it is; without it the entry keeps a copy, and a record that names no
     * target is refused with `TYPE_MISMATCH`.
     *
     * A `:subscribers` append or `[N]` replace that installs an edge writes the entry's identity
     * to @p entry when it is given: its slot and its generation, 0 for an owner's edge
     * (RFC-0030 §9.7). A clear, a refusal and every other field leave it as it was.
     */
    [[nodiscard]] result_t<void> write(vertex_handle_t v, const field_path_t& field,
                                       view::rope_t value, std::string_view caller = {},
                                       const net::link_kind_t* link = nullptr,
                                       std::string_view session = {},
                                       const return_address_t* back = nullptr,
                                       subscriber_entry_t* entry = nullptr);
    /**
     * @brief Assign a vertex's value — the STATE transition only, sends NOTHING (RFC-0008).
     *
     * One of the two irreducible operations `write` composes: swap v's last-known-value
     * (atomic), append to the stream ring, wake await, and
     * mark v for the next covering @ref propagate sweep (unless v is EXPLICIT, or nobody
     * observes at/above it). WRITE-gated like @ref write; never gated by delivery_mode. A
     * branch POINT decomposes and assigns each descendant (no notify). Pair with
     * @ref propagate for the "update many, propagate once" workflow.
     *
     * @retval SCHEMA_NOT_FOUND @p v's role RETAINS NOTHING (a `HANDLER`), so the state half has
     *         nowhere to land and the covering sweep — which takes no value argument and reads
     *         the last-known-value — would deliver silence (RFC-0008 Amendment 2). Checked
     *         after the WRITE gate. Use @ref write instead: it dispatches the `on_write` seam
     *         and delivers eagerly, which is what a non-retaining vertex can actually do.
     */
    [[nodiscard]] result_t<void> assign(vertex_handle_t v, view::rope_t value,
                                        std::string_view caller = {});
    /**
     * @brief Propagate along subscription edges — the EDGE transition only (RFC-0008 §B/§C).
     *
     * Delivers v's current value (always — @p v is the explicit target, so a direct
     * propagate is never gated by v's delivery_mode) AND the qualifying descendants of v's
     * subtree per each descendant's delivery_mode: IF_NEWER descendants assigned since the
     * last covering sweep, and every UNCONDITIONAL descendant. Reads the last-known-value
     * — no value argument. Costs O((pending + unconditional)-in-subtree).
     *
     * @retval SCHEMA_NOT_FOUND The sweep ROOT retains nothing (a `HANDLER`) — @ref assign's
     *         refusal, at the other half of the pair (RFC-0008 Amendment 2). Only the root is
     *         judged: a sweep rooted at a retaining ancestor still walks a subtree containing
     *         non-retaining vertices exactly as before.
     */
    [[nodiscard]] result_t<void> propagate(vertex_handle_t v);
    /**
     * @brief Propagate with an explicit EMISSION MODE (RFC-0025 §4.1.2, Amendment 3 clause 5).
     *
     * Selection is identical to @ref propagate(vertex_handle_t) in both modes — same
     * `delivery_mode` gating, same subtree, same drained pending marks. Only the FRAMING
     * differs, and `emission_mode_t::PER_VERTEX` is exactly the one-arg overload, so the
     * shipped default moves under nobody.
     *
     * Under `emission_mode_t::FOLD` the sweep emits **one branch-write frame** for the swept
     * subtree instead of RFC-0008 §D's one `FWD{WRITE}` per selected vertex: the RFC-0016
     * `POINT` tree of the selection, node shape byte-for-byte RFC-0005 §B's (leading `NAME`,
     * optional `VALUE`, recursive `POINT` sub-branches), the root carrying its own leading
     * `NAME` per §B — the one root asymmetry RFC-0016 §A names between a composed-*read* root
     * and a branch-*write* root. Interior vertices that were not themselves selected appear as
     * value-free skeleton nodes so the tree stays connected; §B calls that a valid no-op node.
     *
     * The TERMINUS is untouched. RFC-0005 §B's branch-write slicing already hands each covered
     * subscription point the smallest subview covering every value at-or-below it, so a folded
     * frame needs no new decode path — and this door emits nothing a §B decomposer would
     * refuse. It is ONE FRAME PER SUBTREE, never a container across several: two disjoint
     * subtrees are two calls and two frames (the retired-LIST ban, RFC-0005 §E / ADR-0003).
     *
     * REFUSALS, all before anything is delivered or any pending mark is drained, so a refused
     * fold leaves the sweep exactly as it found it and the caller may retry `PER_VERTEX`:
     * - `TYPE_MISMATCH` — a selected vertex's stored value is not a single trailer-less `VALUE`
     *   TLV. Trailer-carrying nodes are REJECTED rather than silently stripped (§B strictness);
     *   this is admissible only because RFC-0025 Amendment 1 moved sample time out of the
     *   trailer into payload `TIME` children. A selected STREAM vertex refuses here too: its
     *   since-flush LIST cannot ride a §B node, which admits at most one `VALUE`.
     * - `BACKPRESSURE` — the fold could not be framed within the injected memory seams.
     * - `SCHEMA_NOT_FOUND` — the root retains nothing; the VERB's refusal, shared with the
     *   one-arg overload, so both modes answer alike for the same root.
     *
     * @param v    The sweep root; always delivered, never gated by its own `delivery_mode`.
     * @param mode The emission mode.
     */
    [[nodiscard]] result_t<void> propagate(vertex_handle_t v, emission_mode_t mode);
    /** @brief What @p v retains (RFC-0028 §5.4): its role's default unless its
     *         @ref vertex_policy_t declared otherwise. */
    [[nodiscard]] retention_t retention(vertex_handle_t v) const noexcept;

    /**
     * @brief Apply the members @p policy NAMES to @p v (RFC-0028 §4.12, D12; #2239) — the one
     *        owner-side wiring verb that replaced `set_retention`, `set_share_threshold_bytes`,
     *        `set_ring_source`, `set_delivery_mode` and the graph-level app-field installers
     *        (the matching `vertex_t` members went in #2547).
     *
     * A member left unset keeps what @p v holds, so a caller names only what it changes and
     * needs nothing to read first; a named member that already holds is skipped, so
     * re-applying a policy costs nothing. `retention_t::N` named without a `depth` keeps the
     * current depth. A wiring-time call,
     * like `register_vertex` (the "configure before frames flow" contract): changing the ring
     * source drains the ring, switching retention to `NONE` drops what is held, and
     * re-declaring an owning field table resets its values to the declared ones.
     *
     * @return `NOT_FOUND` when @p v is no longer registered (retired, and not yet registered
     *         again), checked under the map lock: nothing is applied, so the next
     *         registration at its path inherits nothing from the call (#2669).
     *         `SCHEMA_NOT_FOUND` when the policy's retention is illegal for @p v's role (a
     *         `HANDLER` asked to retain, a `STORED_VALUE` asked for a ring, a `STREAM` asked
     *         for `LAST`) — checked before anything is applied, so a refused policy changes
     *         nothing. `BACKPRESSURE` when the table source refused a block the policy needs;
     *         the policy is all-or-nothing (#1883), so this too changes no member.
     */
    [[nodiscard]] result_t<void> set_policy(vertex_handle_t v, vertex_policy_t policy);
    /**
     * @brief Install @p doc as @p v's intent document (RFC-0010 Amendment 5), or replace the
     *        installed one. An empty @p doc clears it, as @ref clear_intent_document does.
     *
     * The device maker's statement of what the vertex is: UTF-8 text, a JSON-compatible YAML
     * subset whose one normative key is `contract`. Every reader the READ gate admits gets it
     * verbatim from `read <v>:schema`, as `NAME "doc"` → `VALUE <doc>` at the `POINT` level,
     * after the protocol part and before the owner part (`NAME "app"`), which stays present
     * iff a field table is installed. It never appears in a `:settings` read, and no wire
     * operation installs, replaces or removes it.
     *
     * The document is BORROWED, the same contract as a borrowed field table: the graph holds
     * no copy and never parses or validates it, and the caller keeps the bytes alive while they
     * are installed, typically a constant in flash. Many vertices may install the same bytes.
     * Each `:schema` read copies the bytes into its reply under the vertex lock, so once a
     * clear or a replacement returns, no read touches the old bytes again. A local host
     * call, so no ACL gate. A retirement clears it with the vertex's other declarations.
     *
     * The view is held off the vertex, in one graph-side node per vertex address that ever
     * installed a document, so a vertex without one pays no byte for the feature.
     *
     * @return `NOT_FOUND` when @p v is no longer registered (retired, and not yet registered
     *         again), checked under the map lock: nothing is installed, so the next
     *         registration at its address serves no document from the call (#2669). The
     *         retirement already cleared the document, so a clear has nothing left to do.
     *         `BACKPRESSURE` when the table source refused that node on the address's first
     *         install; @p v is then unchanged. A clear on a registered vertex never fails.
     */
    [[nodiscard]] result_t<void> set_intent_document(vertex_handle_t v, std::string_view doc);
    /** @brief Remove @p v's intent document, if it has one: its `:schema` read is then the
     *         record it was before any install. Allocates nothing; on a retired @p v it does
     *         nothing, the retirement having cleared the document already. */
    void clear_intent_document(vertex_handle_t v) { (void)set_intent_document(v, {}); }
    /** @brief Bytes @p v's receiver ring currently holds RESERVED against its source — the
     *         byte bound's observable. `SCHEMA_NOT_FOUND` on a non-STREAM role, matching
     *         @ref history. */
    [[nodiscard]] result_t<std::size_t> ring_reserved_bytes(vertex_handle_t v) const;
    /** @brief Shed points on @p v's receiver ring since registration — the cumulative
     *         `tr::flow::address_shift_gap` census (RFC-0025 §4.4: a shed with no accounting is
     *         non-conforming). `SCHEMA_NOT_FOUND` on a non-STREAM role. */
    [[nodiscard]] result_t<std::uint64_t> stream_gaps(vertex_handle_t v) const;
    /**
     * @brief Clear every subscription edge whose admitting subject no longer has READ on the
     *        vertex the edge is on.
     *
     * READ is tested when a subscription is admitted and on every read. An admitted edge then
     * delivers until it is cleared or its link departs, so a grant that ends afterwards (an
     * ACE whose `expires_ns` has passed, or an `:acl` write that withdraws it) is applied to
     * the edges already admitted by calling this. Each edge is judged as its admission was:
     * for the context it was admitted under (whichever party made it, RFC-0036 Amendment 1),
     * by the same gate, which takes the application's
     * `now` from the subject hook (@ref subject_lookup_fn_t). The library reads no clock and
     * runs no timer for it; the application calls this from its own expiry or housekeeping
     * tick, and after an `:acl` write that withdraws READ.
     *
     * An edge is cleared exactly as its owner clears it with `:subscribers[N]`: the same
     * counters, the same release of what its admission held, and one `REMOVED` to
     * @ref graph_hooks_t::subscription_observer under the owner's empty subject, as for any
     * owner's clear (#3447). An edge the owner
     * made itself stores no subject and is never cleared. No ACE is removed or rewritten: one
     * past its expiry stays in `:acl` and still closes an otherwise open vertex. An edge is
     * kept whenever the gate reached no answer for its subject: the hook was being replaced,
     * it answered an error other than `ACCESS_DENIED`, or the table source refused the
     * effective list. The next call judges it again. A subject hook that supplies no `now`
     * leaves every leased grant granting nothing (@ref subject_lookup_fn_t), so the edges
     * admitted under one are cleared.
     *
     * CONTROL-PLANE ONLY: one walk of the vertex tree under the shared map hold, which draws a
     * list of the vertices that have edges from the graph's table source for the length of the
     * call, then one READ judgement per held edge outside that hold. Nothing is added to a
     * write, a read or a delivery, and nothing is stored per edge or per vertex.
     *
     * @return The number of edges cleared; 0 when no subject hook is installed, where no gate
     *         is evaluated at all. `BACKPRESSURE` when the table source refused the list, or
     *         a thread was waiting to take the map lock exclusively (#2846): nothing was
     *         judged or cleared, and a later call may succeed.
     */
    [[nodiscard]] result_t<std::size_t> expire_subscriptions();
    /**
     * @brief Field-read by handle (the read dual of the field-write overload).
     *
     * An empty @p field is an ordinary value read — the SAME reference @ref read hands back,
     * no copy; otherwise serve `:schema`, `:acl`, `:children[]` (the folded listing) or a
     * single `:subscribers[N]` slot (the slot's stored SUBSCRIBER view, zero-copy). For the
     * whole-array `:subscribers[]` read use @ref read_subscribers. Used by the FWD resolver.
     *
     * One read type (RFC-0028 D11): a field answer is a @ref value_ref_t like every other
     * read. A field value is COMPOSED — nothing published it — so it costs the one block
     * `value_ref_t::composed` draws from the heap; an empty @p field costs nothing.
     *
     * @param walk The source the composed read's and the `:children[]` listing's tables draw
     *             from, as on the value read: the receiving link's own, null for the graph's
     *             table source (#2872).
     */
    [[nodiscard]] result_t<value_ref_t> read(vertex_handle_t v, const field_path_t& field,
                                             std::string_view caller = {},
                                             mem::block_source_t* walk = nullptr) const;
    /**
     * @brief Read the `:subscribers[]` array (#1781): @p out is replaced by the populated slot
     *        SUBSCRIBER views in slot order, each a zero-copy refcount clone of the stored
     *        source view. The FWD resolver ropes these under a fresh PL=1 wrapper into the
     *        reply write (RFC-0030 §8.6, no byte copy).
     *
     * The table is drawn from @p out's own source (the caller's choice), so nothing here
     * allocates on the graph's account, and never while a lock is held (#3552).
     *
     * **The lock, and who waits on it.** The copy holds @p v's stripe mutex
     * (`%vertex_stripe_of`), for one refcount per populated slot. Whatever else takes that mutex
     * waits, on @p v or on any vertex that hashes to its stripe: a subscribe, an unsubscribe, a
     * clear, a suspend, another `:subscribers` read, an `:acl` or app-field change, and a write
     * that appends to a history ring or wakes an await. A write that only replaces the last value
     * and fans out does not wait: the fan-out reads the edges under a pin, and takes the mutex only
     * on a thread past the `kEdgePinSlots` pin cells. A table that subscribes outgrew while it was
     * being sized is re-sized with the mutex released, so the listing is complete as of the copy,
     * in a bounded number of rounds. An @p out that arrives with room enough takes one hold, one
     * without it two. On a build with lasting names (`config_t::kLastingNames`) the links
     * beside the views take up to 8 entries on the stack, and past them a table from
     * @ref table_source and the second hold.
     *
     * The listing is compacted today: a cleared slot is not in it, so entry `i` is not slot
     * `i`. It becomes positional, a hole per cleared slot, with #2092 (RFC-0035 §5.2).
     *
     * To watch ONE edge, do not poll the whole array. `graph_hooks_t::subscription_observer`
     * reports each entry added or cleared, by slot and generation, when it happens (a link's
     * departure is the admission hook's `END` instead). A `:subscribers[N]` read whose
     * address carries the generation (RFC-0030 §9.7) answers `NOT_FOUND` once that entry is
     * gone, also when its slot was reused; it takes the same mutex, for one entry.
     * @return The number of views written.
     * @retval status_t::NOT_FOUND @p v is not registered, or was retired during the read.
     * @retval status_t::PERMISSION_DENIED @p caller lacks READ.
     * @retval status_t::BACKPRESSURE @p out's source refused the table; @p out is left empty.
     */
    [[nodiscard]] result_t<std::size_t> read_subscribers(vertex_handle_t v,
                                                         mem::block_array_t<view::view_t>& out,
                                                         std::string_view caller = {}) const;
    /**
     * @brief Stream history into caller storage, oldest first (Stream role only) — RFC-0028 D11.
     *
     * Fills @p out with the NEWEST `min(out.size(), retained)` ring entries, oldest first, each
     * a @ref value_ref_t share of the retained block: one refcount bump per entry, NO
     * allocation and no byte copy. A span as long as the vertex's `retention_t::N` depth
     * always holds the whole ring. Entries past the returned count are left untouched.
     *
     * @return The number of entries written to @p out.
     * @retval status_t::SCHEMA_NOT_FOUND @p v is not a STREAM.
     * @retval status_t::PERMISSION_DENIED The local caller lacks READ.
     */
    [[nodiscard]] result_t<std::size_t> history(vertex_handle_t v,
                                                std::span<value_ref_t> out) const;

    /**
     * @brief Drain @p v's STREAM entries appended since the last flush, in order — a queue,
     *        not a coalesce (RFC-0008 §E) — and advance the drain cursor.
     *
     * The handle-based mirror of the drain half of §E: the same cursor the internal write and
     * sweep paths advance, reachable by an owner that drives propagation itself. It is the
     * observation seam for §E's "a stream's flush delivers each ring entry appended since the
     * previous flush" — `history` shows what the ring RETAINS, this shows what is OWED.
     *
     * The out-param is deliberate, not a returned vector: `vertex_t::drain_unflushed`'s #477
     * nothrow contract is "on OOM return 0 WITHOUT advancing the cursor, so the entries
     * re-drain on the next covering flush", and that only holds with caller storage the
     * snapshot can nothrow-reserve into. This form inherits that contract verbatim, including
     * the note that entries trimmed out of the keep-last ring before the drain are lost.
     *
     * Draining ADVANCES the cursor, so a later @ref propagate sweep will not re-deliver what
     * this took — the caller now owns delivering them.
     *
     * The snapshot is drawn from @p out's own source (#1781); a refused reservation drains
     * nothing (0) and leaves the entries owed to the next covering flush.
     *
     * @param v   The STREAM vertex to drain.
     * @param out Caller storage the drained entries are assigned into (overwritten).
     * @param gap_before Optional out: shed points on this ring since the previous drain — the
     *            in-order `tr::flow::address_shift_gap` signal of RFC-0025 §4.4/§4.5. Non-zero
     *            means entries this consumer would have seen are MISSING immediately before
     *            the returned batch. Written whenever non-null, including on a zero drain, so
     *            polling a quiet ring still surfaces a shed. Silence is the one behaviour the
     *            pressure contract forbids, and this is where it is broken.
     * @return The number of entries drained (0 ⇒ nothing appended since the last flush, or
     *         the snapshot could not be allocated — retry on the next flush).
     * @retval status_t::SCHEMA_NOT_FOUND @p v is not a STREAM — no ring, no cursor, the same
     *         disposition @ref history gives a non-stream role.
     * @retval status_t::PERMISSION_DENIED The local caller lacks READ. A drain hands back the
     *         SAME bytes @ref history serves, so leaving it ungated would be a READ-gate
     *         bypass wearing a different verb's name.
     */
    [[nodiscard]] result_t<std::size_t> drain_unflushed(vertex_handle_t v,
                                                        mem::block_array_t<value_ref_t>& out,
                                                        std::uint64_t* gap_before = nullptr);
    /**
     * @brief Advance @p v's STREAM drain cursor to "now" WITHOUT draining (RFC-0008 §E) — an
     *        eager delivery already flushed the ring, so a later sweep must not re-deliver.
     *
     * The handle-based mirror of the flush half of §E, and the exact verb `write_branch`
     * already uses internally after it fans a decomposed slice out eagerly. Takes no cursor
     * argument: the cursor is the per-vertex "appended since flush" count and the only thing
     * a flush can say about it is "nothing is owed".
     *
     * Ungated beyond the role check, unlike @ref drain_unflushed — it discloses no bytes and
     * has no wire surface — the same owner-side shape @ref propagate and @ref set_policy
     * carry.
     *
     * @retval status_t::SCHEMA_NOT_FOUND @p v is not a STREAM.
     */
    [[nodiscard]] result_t<void> mark_flushed(vertex_handle_t v);

    /**
     * @brief FOLDED projection of the `:children` listing (L4 fold, Slice 0) — the SAME
     *        `POINT{ POINT{NAME}… }` that the materialized `read_children` serializes, but
     *        produced as a scatter-gather link chain (an outer POINT header link plus the
     *        member links) instead of one flat buffer, answered as a @ref value_ref_t
     *        (RFC-0028 D11: every value read answers one type).
     *
     * A read-only projection over the materialized tree — the tree stays the source of
     * truth; this walks it and gathers rather than copying the whole listing into a
     * single allocation. `read_children_folded(v)->flatten()` is **byte-identical** to the
     * materialized `read_children` serialize, which `folded_children_test` gates over many
     * graph shapes. The value is valid while the graph (and its insert-only, pointer-stable
     * vertices) outlive it. The synthesized-listing case (ADR-0044) has nothing to gather
     * and crosses as a single-link value. The composed value is one block from the global
     * heap (`value_ref_t::composed`), whose refusal is `BACKPRESSURE`. Each member is ONE link: its
     * POINT header and `NAME` TLV in one segment drawn from the graph's value backend (#2665),
     * so the listing is never copied whole.
     *
     * The listing yields to a thread waiting to take the map lock exclusively (#2846): it
     * answers `BACKPRESSURE`, keeping nothing, and one that starts while a writer waits does
     * not take its shared hold at all (#2900). A retry completes once no writer waits.
     * A steady stream of exclusive lockers can refuse a walk repeatedly; retry pacing is the
     * caller's.
     *
     * @param walk The source the listing's member and reply chains draw from (#2872): the
     *             receiving link's own for a peer's request, null for the graph's table source.
     */
    [[nodiscard]] result_t<value_ref_t> read_children_folded(
        vertex_handle_t v, mem::block_source_t* walk = nullptr) const {
        return read_children_folded(v, walk, reg_read_t{});
    }

    /**
     * @brief COMPOSED BRANCH READ (RFC-0005 §C follow-on): the POINT tree of @p v's
     *        registered subtree, folded as a scatter-gather link chain of views over the
     *        live last-known values (zero flatten, zero byte copies), answered as one
     *        composed @ref value_ref_t (RFC-0028 D11).
     *
     * `composed(target) = POINT{ [stored TLV of target]?, child_node* }` and
     * `child_node(c) = POINT{ NAME(c), [stored TLV of c]?, child_node(grandchild)* }` —
     * each node's value is that vertex's stored TLV **verbatim** (the landed LKV bytes,
     * opaque: a non-VALUE TLV such as a STATUS composes as-is; descendant HANDLER `on_read`
     * seams are **not** invoked). Unregistered placeholders are skipped exactly as
     * `read_children` skips them; synthesized `on_children` transport listings are not
     * graph children and are absent. A vertex the @p caller may not READ **prunes** its
     * whole subtree (siblings unaffected). A branch with no descendant values folds to a
     * names-only (topology) POINT tree.
     *
     * This is what a plain @ref read serves when the target has ≥ 1 registered child.
     * Per node: one atomic `read_stored()` load, LKV links refcount-**cloned** (no byte
     * copy), the child's NAME record borrowed **in place** over the pinned vertex, and an
     * owned per-level POINT header (`opt.ll` auto-widened at the same 0xFFFF boundary as
     * `wire::emit_tlv`). The walk is an ITERATIVE stack machine over a HEAP-BACKED stack, so
     * it needs no synthetic cap: the bound is the allocator, and exhaustion is `BACKPRESSURE`.
     *
     * It does NOT rely on `kMaxSegments`, and this comment used to claim it did ("graph depth
     * is `kMaxSegments`-bounded structurally"). That claim is false: `kMaxSegments` is enforced
     * only in `path_t::parse` (`%path.cpp`), the LOCAL string→bytes builder.
     * `register_vertex_key` takes raw key bytes and counts nothing, so a vertex can be
     * registered at any depth, and a creation hook may register one at whatever depth the
     * writes it admits reach (RFC-0030 §7). The iterative walk is safe
     * because it is iterative and resource-bounded — which is the real reason, and the only one
     * that survives `kMaxSegments` being lifted.
     *
     * Resolver contract: with a subject resolver installed, `acl_allows` — and therefore
     * the resolver callback — runs O(nodes) times per composed read **under the shared
     * `map_mutex_`**; a resolver MUST NOT re-enter graph mutation APIs (self-deadlock).
     *
     * The walk yields to a thread waiting to take the map lock exclusively (#2846): at the next
     * child or node it answers `BACKPRESSURE`, keeping nothing, and a walk that starts while a
     * writer waits answers it without taking its shared hold (#2900). So a vertex
     * registration, `retire` or `collect` waits about one node visit per walk already inside,
     * not every overlapping walk, and walks retrying back to back cannot keep it out. A retry
     * completes once no writer waits. A steady stream of exclusive lockers can refuse a walk
     * repeatedly; retry pacing is the caller's.
     *
     * @param walk The source the walk's collect stack, node table and reply chain draw from
     *             (#2872): the receiving link's own for a peer's request, so a refusal there
     *             answers `BACKPRESSURE` with no other pool to fall back on; null for the
     *             graph's table source.
     */
    [[nodiscard]] result_t<value_ref_t> read_subtree_folded(
        vertex_handle_t v, std::string_view caller = {}, mem::block_source_t* walk = nullptr) const;

    /**
     * @brief Subscribe @p src to a @p target vertex — a write to src re-dispatches the
     *        cloned value to target (spec-faithful). `NOT_FOUND` if src is unknown, and
     *        `SCHEMA_NOT_FOUND` if @p src or @p target carries a `:field` tail: a field
     *        has no notification surface (docs/reference/02 §#585), and a delivery lands on
     *        the target vertex, never in one of its fields.
     *
     * These `subscribe(...)` overloads are *host SDK sugar*, not new wire primitives: the
     * wire data API stays read/write/await (ADR-0006). On the wire, subscription is a
     * consumer-initiated SUBSCRIBER write into the producer's `:subscribers[]` field
     * (ADR-0026), exactly as connect() is sugar over that field-write. Per ADR-0049 (#59)
     * this overload ENCODES a `SUBSCRIBER{PATH}` TLV and enters the same `:subscribers[]`
     * field-write admission door as a wire subscribe — one parse, one subscribe (READ) gate, one
     * durability latch, and the edge's stored SUBSCRIBER view reads back byte-identically
     * from `:subscribers[]`.
     *
     * A @p target under one of this node's mounts binds that mount and delivers the residual
     * to the remote (#3447), as a wire subscribe naming it does. One a mount cannot deliver
     * to answers `INVALID_PATH` (RFC-0021 §4.B.3, §F): a mount named exactly, with nothing
     * below it, or a bus listener's own name with a residual (RFC-0020). A bus-peer first hop
     * (`/<listener>/<peer>/…`) binds only for the producer's owner (#3512), which this door
     * is. A @p target that matches no mount binds a LOCAL edge, so a mistyped mount name
     * (`/net/ws-clinet/b/x`) is not refused: it binds a local edge that never reaches the
     * remote. Read `:subscribers[]` back, or check the
     * delivery, when the target is meant to leave the node.
     *
     * @param policy This subscription's DELIVERY policy (RFC-0022 §3.A) — the same packed
     *               16 bits a wire subscriber sends in its `SETTINGS` child, and encoded
     *               into exactly that child here so the two doors stay byte-identical.
     *               Defaulted to all-zero: best-effort, default priority, no durability
     *               request — today's behaviour for every caller that says nothing.
     * @return The installed entry, its slot and generation (#3429), the identity a guarded
     *         `:subscribers[N]` clear or replace names; a duplicate append answers the live
     *         entry it matched.
     */
    [[nodiscard]] result_t<subscriber_entry_t> subscribe(const path_t& src, const path_t& target,
                                                         delivery_policy_t policy = {});
    /**
     * @brief Subscribe @p src to an in-process `{fn, ctx}` callback (sugar; fires inline
     *        on each delivery to src with the rope value).
     *
     * The per-edge sink is a plain function-pointer pair (ADR-0047 hot-path shape, like
     * `transport_t::set_receiver`), so the per-publish edge snapshot is a trivial copy —
     * no `std::function` clone. Delivery is value-agnostic (RFC-0008): WHICH vertices a
     * sweep propagates is the source vertex's delivery_mode, not a per-edge policy. A
     * callback cannot ride a TLV, so this overload skips the door's parse — but it enters
     * the SAME single admission step (subscribe (READ) gate → append → durability latch,
     * ADR-0049) as every other door.
     * @param fn  The per-delivery sink; @p ctx is passed back as its first argument.
     * @param ctx Caller-owned context, passed back to @p fn on every delivery. Its lifetime
     *            is bounded by this build's reclamation policy (ADR-0080), not by prose: keep
     *            it alive until @ref unsubscribe releases it — under the default
     *            @ref tr::graph::reclaim_qsbr_t that is before `unsubscribe()` returns when
     *            no thread is mid-dispatch, and otherwise once every dispatching thread has
     *            passed a quiescent state. Pass a
     *            @ref tr::graph::subscriber_release_fn_t to
     *            @ref unsubscribe(const subscription_t&, subscriber_release_fn_t) to be TOLD
     *            which; there is no in-flight state to poll. See @ref subscription_t.
     * @param policy This subscription's DELIVERY policy (RFC-0022 §3.A); defaulted to
     *               all-zero, i.e. today's behaviour. A callback edge carries no TLV, so
     *               the policy is set on the slot directly rather than parsed out of one.
     * @return A @ref subscription_t handle for @ref unsubscribe; error on an unknown @p src
     *         or a denied subscribe (READ) gate, and `SCHEMA_NOT_FOUND` on a @p src with a `:field`
     *         tail, as for the edge form.
     */
    [[nodiscard]] result_t<subscription_t> subscribe(const path_t& src, subscriber_fn_t fn,
                                                     void* ctx, delivery_policy_t policy = {});

    /**
     * @brief Subscribe @p src to a caller-owned callable (sugar over the `{fn, ctx}` form).
     *
     * Zero-erasure sugar mirroring `transport_t::set_receiver`: @p callback is bound by
     * address (lvalues only — a temporary would dangle). Its lifetime bound is the `{fn, ctx}`
     * form's, since it IS the `ctx`: it must stay alive until @ref unsubscribe releases it,
     * which this build's reclamation policy (ADR-0080) pins to a moment the library reaches
     * on its own — see @ref subscription_t.
     * @param policy This subscription's DELIVERY policy (RFC-0022 §3.A); all-zero default.
     * @return A @ref subscription_t handle for @ref unsubscribe (as the `{fn, ctx}` form).
     */
    template <typename F>
        requires std::invocable<F&, const value_t&>
    [[nodiscard]] result_t<subscription_t> subscribe(const path_t& src, F& callback,
                                                     delivery_policy_t policy = {}) {
        return subscribe(
            src, [](void* c, const value_t& v) { (*static_cast<F*>(c))(v); }, &callback, policy);
    }

    /**
     * @brief Remove the in-process subscription @p sub returned by @ref subscribe.
     *
     * The host-SDK-sugar counterpart of the wire `:subscribers[N]` clear (ADR-0049): it
     * deactivates the edge slot and unwinds the RFC-0005 listener bookkeeping (descendants'
     * writes stop bubbling to the producer @p sub names), exactly as the wire path does. The shell
     * stays (index-stable) and a later @ref subscribe reuses it. Idempotent-ish: a
     * default-constructed or already-cleared handle returns `NOT_FOUND`.
     *
     * **On the `ctx`.** Retirement takes effect at once — the next snapshot skips the slot —
     * but a fan-out ALREADY walking a snapshot — inside this call's own delivery or on another
     * thread — still names the retired `{fn, ctx}` pair. This overload cannot tell the caller
     * when that pair died, because it was given no way to: free a `ctx` only through the
     * two-argument overload below, which is the form that carries a signal. Under
     * @ref tr::graph::reclaim_strict_t the release is inline, and the caller has promised that
     * no dispatch is live, so this overload is quiescent on return.
     * @note Applies to the callback-form subscriptions; a path→path (`subscribe(src, target)`)
     *       edge is a wire `:subscribers[]` field-write, removed via that wire clear.
     */
    [[nodiscard]] result_t<void> unsubscribe(const subscription_t& sub);

    /**
     * @brief Remove the in-process subscription @p sub and be TOLD when its `ctx` is dead —
     *        ADR-0080's event-driven half.
     *
     * Identical to the one-argument overload in what it retires; it adds the one thing that
     * overload structurally cannot provide, a **signal**. @p release is invoked exactly once
     * with the subscription's `callback_ctx`, outside every graph lock, at the grace point the
     * bound @ref tr::graph::default_config_t::reclaim_policy_t names:
     *
     * | bound policy | no dispatch live anywhere | some dispatch live (here or elsewhere) |
     * | --- | --- | --- |
     * | @ref tr::graph::reclaim_qsbr_t (default) | inline, on this thread, before this call
     *   returns | once every participant has passed a quiescent state — possibly on another
     *   thread |
     * | @ref tr::graph::reclaim_strict_t | inline, before this call returns | forbidden, and not
     *   detected |
     *
     * So the caller frees its context from @p release and never asks a question about
     * in-flight state — the library owns that tracking. A hook is run ONLY for a call that
     * actually retired an edge: a `NOT_FOUND` return (a default-constructed handle, an
     * already-cleared slot) owes no signal and runs nothing.
     *
     * @param sub     The handle @ref subscribe returned.
     * @param release The release hook; `nullptr` degrades this to the one-argument overload.
     *                It must not itself unsubscribe the same handle, and it runs on whichever
     *                thread reached the grace point, so it must be short, thread-safe,
     *                non-blocking and `noexcept`.
     * @return `{}` on success; `NOT_FOUND` when @p sub names no active edge — and then
     *         @p release is *not* called.
     * @retval BACKPRESSURE The edge IS removed, but its deferred hook found no parking slot,
     *         so @p release will never run and the caller must not free the context: a live
     *         fan-out may still name it, for the life of the process. A deferred hook needs
     *         one of the @ref tr::graph::default_config_t::kDeferredReleaseSlots slots of the
     *         QSBR domain's shared table, and running it
     *         with every slot taken would free a context a live fan-out still names: a
     *         deliberate leak in preference to a use-after-free. Counted in
     *         @ref reclaim_refusals_t::release_refused. Do not retry: the edge is gone,
     *         and a second call answers `NOT_FOUND`.
     */
    [[nodiscard]] result_t<void> unsubscribe(const subscription_t& sub,
                                             subscriber_release_fn_t release);

    /**
     * @brief Suspend or resume the in-process subscription @p sub without removing it (#1533).
     *
     * The edge keeps its slot index, its callback pair, its binding and its admission
     * decision; only its suspended flag moves, and no subscribe gate runs again. A suspended
     * edge leaves the RFC-0005 counts (@ref own_subs, @ref has_subscribers, the ancestors'
     * bubbling count), so a vertex whose every edge is suspended skips the fan-out exactly as
     * one with none does; while other edges deliver, each suspended one costs a write one
     * skipped entry of the published array. A resume replays nothing: the edge delivers from
     * the next propagated value on, and durability stays a join-time property.
     *
     * **What a toggle costs.** A flip of the edge's published entry under the vertex's stripe
     * lock, plus the counter walk over the vertex's descendants that a subscribe also pays:
     * no republish, and nothing drawn from any source, so a switch (one suspend plus one
     * resume) allocates nothing and sends nothing. Neither direction can fail, even after an
     * edge republish on this vertex was refused for want of memory: the array then still
     * carries a dead entry for a cleared slot, never one naming a slot's previous occupant,
     * because an add or a replace publishes its edge or changes nothing (#1622).
     *
     * **The guarantee, exactly.** This is not a grace point. A fan-out that took its snapshot
     * before the flip — concurrently on another thread, or re-entrantly up this one's stack —
     * still delivers to the edge once AFTER this returns; every snapshot taken after the flip
     * skips it. That is @ref unsubscribe's guarantee without the grace point, and a context is
     * freed only through @ref unsubscribe.
     *
     * A stale handle, whose edge was unsubscribed and whose slot a later subscribe reused,
     * names nothing: it answers `NOT_FOUND` and leaves the later edge be (#3429).
     * @note The callback-form subscriptions only, as for @ref unsubscribe.
     * @retval NOT_FOUND No live edge @p sub names.
     */
    [[nodiscard]] result_t<void> set_suspended(const subscription_t& sub, bool suspended);

    /**
     * @brief The handle naming @p producer's `:subscribers[N]` slot @p slot, however its edge
     *        was admitted (#2024).
     *
     * The handle a target-form, field-write or peer-made subscription otherwise has none of, so
     * that @ref set_suspended and @ref is_suspended reach it: the owner names it by the address
     * the wire uses, `<producer>:subscribers[N]`. Its slot number comes from the subscription
     * observer (`graph_hooks_t::subscription_observer`) for a peer's subscribe, or from a read
     * of `:subscribers[N]`. It reads the slot's generation under the vertex's lock and draws
     * nothing. A slot that holds
     * no edge answers `NOT_FOUND` to every operation on the handle, as a default handle does.
     * A slot past `%pub_edge_t::kMaxSlot` can hold none, so it answers a default handle: a
     * consumer that keeps the slot in 16 bits never reads it as a lower slot.
     *
     * The handle names the edge the slot holds when it is built, by its generation (#3429), so
     * once that edge is gone it names nothing, a later edge in the slot included.
     *
     * @warning A handle does not own its edge. @ref unsubscribe through one built here releases
     *          no caller context (a target-form edge holds none).
     */
    [[nodiscard]] subscription_t subscription_at(vertex_handle_t producer, std::size_t slot) const {
        vertex_t* const v = producer.get();
        if (v == nullptr || slot > pub_edge_t::kMaxSlot) return {};
        return {v, {static_cast<std::uint32_t>(slot), v->edge_generation(slot)}};
    }

    /**
     * @brief The wire address @p sub stands for, `<producer>:subscribers[N]`, as its producer
     *        vertex and its slot (#2024): @ref subscription_at read backwards.
     *
     * It reads the handle, not the slot, so it answers for a handle whose edge is gone as
     * well; whether the edge is live is @ref is_suspended's `NOT_FOUND`. No lock, no draw;
     * @ref key_of renders the producer's key.
     * @retval NOT_FOUND @p sub is a default-constructed handle.
     */
    [[nodiscard]] result_t<subscription_address_t> subscription_address(
        const subscription_t& sub) const noexcept {
        if (sub.vertex_ == nullptr) return std::unexpected(status_t::NOT_FOUND);
        return subscription_address_t{handle_of(sub.vertex_), sub.entry_.slot};
    }

    /**
     * @brief Render @p v's canonical PATH key into @p out (#2024).
     *
     * Control-plane cold: one walk up @p v's parents and one draw from @p out's own source.
     * A retired vertex keeps its place in the tree, so it still has a key, and a handle from
     * an earlier registration renders the same path (#3428): this reads no state of the
     * registration, so it is no door a stale handle could act through.
     * @retval BACKPRESSURE @p out's source refused the key; @p out is left empty.
     */
    [[nodiscard]] result_t<void> key_of(vertex_handle_t v, mem::bytes_t& out) const {
        if (!try_build_key(v.ptr_, out)) return std::unexpected(status_t::BACKPRESSURE);
        return {};
    }

    /**
     * @brief Is the in-process subscription @p sub suspended (#1533)?
     * @retval NOT_FOUND No live edge @p sub names: its slot is cleared, or holds a later edge
     *         (#3429).
     */
    [[nodiscard]] result_t<bool> is_suspended(const subscription_t& sub) const;

    /**
     * @brief Declare that this thread holds no in-flight delivery — the OPT-IN quiescent point
     *        of a cross-thread grace period (ADR-0080, #1376).
     *
     * **No policy's guarantee depends on an embedder calling this**, and that is deliberate: it
     * would otherwise contradict ADR-0080 §Decision 4 and the reference article's "there is no
     * verb the embedder must remember to call". Every dispatching thread announces and drains
     * AUTOMATICALLY at its outermost dispatch exit, which already covers ADR-0080 §Decision 3's
     * named case — an RX thread that has finished a message and returned to its event loop.
     *
     * It exists for the thread the automatic path cannot reach: one that mutates LKV slots
     * (displacing nodes onto its own private retired list) **without ever dispatching**, and
     * one that wants a stated teardown precondition before an injected `%std::pmr` resource
     * dies (ADR-0039 §Erratum 8's "domain quiescence point", which #897 asks be nameable). Call
     * it at the top of an event loop, or once before joining such a thread.
     *
     * Under the two per-thread policies it is an empty inline function — it compiles to
     * literally nothing, and `graph.cpp` is not even aware of it. It must NOT be confused with
     * @ref collect, which is the ADR-0072 value-seam park and answers an unrelated question;
     * this verb is not a poll of in-flight state and returns nothing.
     */
    static void thread_quiescent() noexcept { pass_quiescent_state<reclaim_policy_t>(); }

    /**
     * @brief Install this NODE's identity — the key `read <vertex>:identity` serves
     *        (#406, RFC-0011; ADR-0045 decision 3 "the public key *is* the identity").
     *
     * NODE-scoped, not per-vertex: a node is one path tree, so EVERY vertex of this graph
     * answers `:identity` with the same byte-identical record. That invariant is the whole
     * point — it is what makes the record a valid CROSS-PATH key, so a client walking
     * `/b` and `/c/a/b` can prove they are one device (ADR-0044 point 3: the core never
     * dedups; the client does, keyed by an identity it chooses — this is that key).
     *
     * NO CRYPTO IS INVOLVED HERE, deliberately. The record is a **claim**: this seam
     * stores and serves bytes the owner supplies and verifies nothing. Proving a node
     * HOLDS the key is authentication (the ADR-0045 challenge/Noise handshake) and lives
     * elsewhere; a claim is nevertheless exactly what a TOFU peer needs to pin, and what
     * a topology walk needs to dedup. Treat an unpinned identity accordingly.
     *
     * Idempotent and re-callable; the last install wins. CONFIGURATION, like
     * @ref register_child_type — install before frames flow.
     *
     * Install, `clear_identity` and `read_identity` nevertheless serialize on one
     * lock (#1049), because this is the one member on that list whose READ is served ABOVE
     * the READ gate — an unauthenticated peer may pin the key on first use (RFC-0011 §C),
     * which is deliberate. The read memcpys the stored record, so a rotation racing it would
     * otherwise be a remotely-reachable use-after-free. All three verbs are cold, so the
     * lock is invisible; a runtime rotation is therefore SAFE here, merely outside the
     * doctrine.
     *
     * @param kind The RFC-0011 §B identity-kind (`0x01` = ed25519 raw public key).
     * @param key  The raw public key. Length MUST match @p kind (ed25519 ⇒ exactly 32).
     * @retval TYPE_MISMATCH `kind` is outside the registry (`0x00` is reserved-invalid),
     *         or `key`'s length contradicts `kind`.
     */
    [[nodiscard]] result_t<void> set_identity(std::uint8_t kind, std::span<const std::byte> key);

    /**
     * @brief Drop this node's identity — `:identity` reverts to `SCHEMA_NOT_FOUND`.
     *
     * The keyless state is the surface being ABSENT, not empty (RFC-0011 §C.3): a node
     * without a keypair genuinely has no identity facet, which is the `ENOTTY` of an
     * unsupported field, byte-for-byte the pre-RFC behaviour.
     */
    void clear_identity();

    /**
     * @brief Install ONE wiring seam (#2239), leaving every other seam as it was.
     *
     * @p seam names the slot by its @ref graph_hooks_t member; @p hook is what goes in it, and
     * a null `fn` clears it. The application, `tr::net::fwd_router_t` (`remote_delivery`,
     * `wire_target`, `stats_sampler`, `link_name`) and `tr::net::transport_vertex_t` (`link_hold`)
     * each install their own seams through this verb, and none can unplug another's: an application
     * that installs its subject seam after building a router keeps remote delivery.
     *
     * @code
     * g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&lookup, &my_acl});
     * @endcode
     *
     * In a build without `config_t::kSessionAdmission`, naming `session_admission` does not
     * compile.
     *
     * CONFIGURATION, not a runtime knob (#1049): from one thread, before frames flow. The slot
     * is published through its own `tr::sink_slot_t`, so a dispatch racing the install sees a
     * whole new pair, a whole old one, or none — never a new `fn` beside a stale `ctx`; what it
     * does NOT do is stop a dispatch already in flight, so @p hook's `ctx` must outlive every
     * dispatch that can still reach its seam.
     */
    template <class Fn>
    void set_hook(graph_hook_t<Fn> graph_hooks_t::* /*seam*/, graph_hook_t<Fn> hook) noexcept {
        seam_slot<Fn>(*this).set(hook.fn, hook.ctx);
    }

    /**
     * @brief Clear @p seam only if @p owner installed what it holds (#2239) — what a party's
     *        destructor calls, so a seam someone else installed since is left alone.
     *
     * `~fwd_router_t` clears its four this way and `~transport_vertex_t` its one, so a write
     * that reaches a remote edge after the router is gone finds no sink instead of calling
     * into freed memory. A dispatch already in flight is not waited for.
     */
    template <class Fn>
    void clear_hook(graph_hook_t<Fn> graph_hooks_t::*seam, const void* owner) noexcept {
        if (hook(seam).ctx == owner) set_hook(seam, {});
    }

    /** @brief What @p seam holds now — the read half of @ref set_hook (one coherent snapshot). */
    template <class Fn>
    [[nodiscard]] graph_hook_t<Fn> hook(graph_hook_t<Fn> graph_hooks_t::* /*seam*/) const noexcept {
        const auto h = seam_slot<Fn>(*this).get();
        return {h.fn, h.ctx};
    }

    /**
     * @brief Ask the installed sampler for one net-plane seam — the read side of
     *        @ref graph_hooks_t::stats_sampler.
     *
     * Public because the census encoder is a free function over `graph_t`'s public accessors
     * (it needs no friendship and mints no other symbol), and useful on its own to an
     * in-process supervisor that wants one seam's block without going through the wire door.
     *
     * @param seam_class The seam CLASS (`router`, `link`).
     * @param seam_name  The seam NAME within it.
     * @param out        Where to write the block, or `nullptr` to probe recognition only.
     * @return `false` when no sampler is installed or the spelling names no seam.
     */
    [[nodiscard]] bool sample_stats(std::string_view seam_class, std::string_view seam_name,
                                    stats_block_t* out) const noexcept;

    /**
     * @brief The wire `:subscribers[]` APPEND — the same admission door as the local
     *        sugars and field-writes (ADR-0049), plus the remote delivery binding.
     *
     * For a caller that has the return address in parts; the FWD resolver writes the field
     * itself and reaches the same admission. @p source_view (the
     * SUBSCRIBER TLV, an owned copy) is parsed ONCE here — the delivery policy comes from
     * this parse (the resolver no longer parses it in parallel) and the view is
     * retained zero-copy so a `:subscribers[]` read serves it back. A record with no PATH
     * child names its writer: delivery rides @p return_route (a view over a refcounted
     * segment — the ONE copy of the route; every later delivery clones the refcount,
     * ADR-0041 §2) over @p link via the remote sink. A PATH child is a place on this node, or
     * through one of its mounts, exactly as in the owner's own record, and @p return_route is
     * then unused (RFC-0021 Amendment 2). Admission is the single ADR-0049
     * step: subscribe (READ) gate on @p v's `:acl` under @p link (#81, ADR-0026,
     * `PERMISSION_DENIED` on denial) → slot append → durability latch (if the parsed
     * `delivery_policy_t` sets `durability_request` and @p v holds a value, the LKV is
     * latched to this subscriber — one synchronous sink call, RFC-0004 §D / RFC-0022 §3.A).
     *
     * It writes the entry's identity, its slot and generation (RFC-0030 §9.7), to @p entry when
     * it is given, which the wire door returns as the append's result; a refusal leaves it as
     * it was. One target has one entry (RFC-0021 Amendment 3
     * rule 7): an append of a live entry's target with the same delivery policy installs nothing
     * and answers that entry, so a retry after a lost reply adds no second edge; with another
     * policy it replaces the entry in its slot.
     *
     * @p return_route and @p link MUST both be non-empty — either empty is `INVALID_PATH`
     * (#1055, #2135). This door is the only one that binds a route for delivery, so it is where
     * the two fields are held to ONE meaning: an edge that carries a route carries the link to
     * deliver it over. The fan-out body (`dispatch_edge`) therefore tests the route alone and
     * hands the sink the link unchecked, which is what keeps that deliberately-inlinable
     * per-edge test at one comparison. Admitting a routeless
     * edge here once bought a `FWD{WRITE}` with a zero-byte `dst` on every publish. The in-tree
     * caller already satisfies this (the resolver rejects a failed route copy as
     * `BACKPRESSURE`), so the door narrowed to what the wire already produced. A target under a
     * mount replaces both with the mount's, whichever door named it (#3447).
     *
     * @p reverse_route, when non-empty, is the COMPLETED reverse-direction bound route
     * (RFC-0024 §7.1 amendment 1): a `PATH_REF` TLV whose element 0 is THIS node's own
     * reference to the connection vertex the subscribe arrived on, followed by the elements
     * the forwarding hops contributed. Stored beside @p return_route as the delivery
     * optimisation + liveness check; empty (the default, and every pre-amendment caller)
     * keeps the subscription canonical-only, byte-identical to before.
     *
     * @p caller is the SUBJECT this admission is gated under and the fan-in context every
     * later delivery through the edge re-gates under — *who subscribed*, as against @p link's
     * *where to deliver* (ADR-0082 §Decision 1; the two were one string until #375 Part 2).
     * EMPTY means "the same as @p link", which is every pre-split caller and is byte for byte
     * what this door did before: a FLAT listener's peers all subscribed as their shared link
     * name. A terminus that derived a per-writer subject from the frame's `peer_handle_t`
     * passes it here, and then the subscribe (READ) gate, the stored `subscriber_remote_t::caller`
     * and each delivery's WRITE re-gate all name the writer rather than the wire it used.
     * The delivery link is unaffected, which is the point of splitting them: the edge still
     * routes back over @p link (or, for a mount-routed target, over the mount).
     *
     * @p link_token is the CARRIED interned identity of @p link (#1266 / #1417) — what the
     * transport plane got back from @ref intern_link at link-up and cached in its own
     * per-link receive context. It saves the index the name hash and find — **42–56 % of the
     * whole index operation net of its control**, measured at all ten cells of #1416's own
     * harness. A token that cost NOTHING to obtain would be worth 72–82 %, so roughly two
     * thirds of that ceiling survives paying for the carry. It is an OPTIMISATION and only
     * that:
     * the default is "no token", which is byte-identical to every pre-carry caller, and a
     * token that does not name a slot holding the key the index is about to use is ignored
     * rather than trusted. That is deliberate — the key is not always @p link (a mount-routed
     * target rebinds it to the mount's), and a token
     * silently indexing under the wrong link is exactly the leaked subscriber edge #1071 exists to
     * prevent.
     *
     * @p link_pair is where the edge DELIVERS (#1941, #1622 L6): the pair of the connection
     * vertex @p link names, and of the bus peer under it when the subscribe came from one.
     * The edge stores this and not @p link, so a delivery dereferences it instead of looking
     * a name up. It is the edge's only record of where to deliver, so a call that carries none
     * is refused as `INVALID_PATH` — the same door, and the same reason, as an empty
     * @p return_route. A mount-routed target replaces it with the mount's
     * (`%wire_target_split_t::pair`), as it replaces @p link_token. @p link stays the name the
     * departure index and the session seam key the edge by.
     */
    [[nodiscard]] result_t<void> subscribe_wire(
        vertex_handle_t v, view::view_t source_view, view::view_t return_route,
        std::string_view link, view::view_t reverse_route = {}, std::string_view caller = {},
        link_id_t link_token = {}, link_pair_t link_pair = {}, subscriber_entry_t* entry = nullptr);

    /**
     * @brief Read by path — resolve the path key once (guarded map lookup), then the hot path.
     *
     * A read whose path has a field tail (e.g. `:settings.app.kp`, `:subscribers[]`,
     * `:schema`) is routed to the field surface.
     */
    [[nodiscard]] result_t<value_ref_t> read(const path_t& path) const;
    /**
     * @brief Write by path — resolve the key once, then @ref write(vertex_handle_t, view::rope_t,
     *        std::string_view, const net::link_kind_t*).
     *
     * A target below a connection vertex is written on the remote device, with no reply asked
     * for, as the path-object form does (RFC-0030 §6.1).
     */
    [[nodiscard]] result_t<void> write(const path_t& path, view::rope_t value);

    /** @brief Resolve a canonical PATH-payload @p key to its vertex handle (`nullopt` if
     *         unknown). */
    [[nodiscard]] std::optional<vertex_handle_t> find(std::span<const std::byte> key) const;

    /**
     * @brief Make a path object (RFC-0030 §5) from a canonical path string, parsed and validated
     *        once.
     *
     * The object's block (its header, inline chain cache and a copy of the canonical bytes) is
     * drawn from @ref table_source. Nothing is resolved yet: the first door that takes the
     * object learns its local pair.
     *
     * @retval INVALID_PATH @p text is not a valid path, or carries a `:field` tail: a path
     *         object names a vertex, and a field door takes the field beside it.
     * @retval BACKPRESSURE The table source refused the block; nothing was made.
     */
    [[nodiscard]] result_t<path_object_t> make_path(std::string_view text);
    /**
     * @brief Make a path object over a pre-encoded canonical `PATH` payload @p key, borrowed
     *        rather than copied (v1 §3.1.2: it may sit in read-only memory).
     *
     * @p key MUST outlive the object.
     *
     * @retval INVALID_PATH @p key is not a canonical payload (an escape record, a bad length,
     *         or more than `kMaxPathBytes`).
     * @retval BACKPRESSURE As for the string form.
     */
    [[nodiscard]] result_t<path_object_t> make_path(std::span<const std::byte> key);

    /**
     * @brief The vertex @p p names now: its element 0 when that is still current, else the
     *        canonical bytes resolved again, which re-learns element 0 (RFC-0030 §5.2).
     *
     * Both spellings give the same answer by construction; the pair is only the faster way to
     * it. A miss clears element 0. Every path-object door starts here.
     *
     * @return The vertex, or `nullopt` when @p p names nothing or no vertex has its key.
     */
    [[nodiscard]] std::optional<vertex_handle_t> resolve(const path_object_t& p) const;

    /**
     * @brief The handle read, through a path object; `NOT_FOUND` when it resolves to nothing
     *        here.
     *
     * A read whose target is below a connection vertex needs the remote's answer, and this
     * form never waits (libtracer blocks nowhere, RFC-0030 §10.3): it sends nothing and
     * answers `NOT_SUPPORTED`. The asynchronous form, which takes a @ref pending_t, reaches the
     * remote, and a platform waiter (`tr::platform::posix_waiter_t` on a POSIX host) waits on it
     * with the application's deadline.
     * @return The value; `NOT_SUPPORTED` below a door; `NOT_FOUND` when neither a local vertex
     *         nor a door is on the path.
     */
    [[nodiscard]] result_t<value_ref_t> read(const path_object_t& p,
                                             std::string_view caller = {}) const;
    /** @brief The handle field read, through a path object; local only, as the value read. */
    [[nodiscard]] result_t<value_ref_t> read(const path_object_t& p, const field_path_t& field,
                                             std::string_view caller = {}) const;
    /**
     * @brief The asynchronous read, through a path object (RFC-0030 §6.1, §10.2).
     *
     * A local target answers at once, exactly as the synchronous form, and @p pending is not
     * armed: the local path takes no slot. A target below a connection vertex (a door) is read
     * from the remote device's own root: the remainder of the path goes to the door's link as a
     * `FWD{READ}`, @p pending is armed, and the remote's answer reaches its sink. No local
     * vertex below the door is read or made (§6.2).
     *
     * @return The value when the target is local; `nullopt` when the request went through a
     *         door and its answer will reach @p pending. `NOT_FOUND` when neither a local vertex
     *         nor a door is on the path, and any refusal of @ref door_fn_t.
     */
    [[nodiscard]] result_t<std::optional<value_ref_t>> read(const path_object_t& p,
                                                            pending_t& pending,
                                                            std::string_view caller = {}) const;
    /** @brief The asynchronous field read, through a path object; through a door the
     *         `:field` rides as the request's `FIELD` selector. */
    [[nodiscard]] result_t<std::optional<value_ref_t>> read(const path_object_t& p,
                                                            const field_path_t& field,
                                                            pending_t& pending,
                                                            std::string_view caller = {}) const;
    /**
     * @brief The handle write, through a path object.
     *
     * A target below a connection vertex (a door) is written on the remote device: the
     * remainder of the path goes to the door's link as a `FWD{WRITE}` that asks for no reply,
     * and success means it was sent (RFC-0030 §6.1, §10.2). No local vertex below the door is
     * written or made (§6.2). Any other miss answers as the string form does: `NOT_FOUND`,
     * unless a parent's creation hook creates the target (§7), and then the object learns the
     * new vertex. An empty `src` stays empty at every hop (RFC-0030 §8.5), so no node answers
     * this write.
     */
    [[nodiscard]] result_t<void> write(const path_object_t& p, view::rope_t value,
                                       std::string_view caller = {});
    /** @brief The handle field write, through a path object. Through a door it is sent as
     *         the value write is; a field write never creates, so any other miss is
     *         `NOT_FOUND`. */
    [[nodiscard]] result_t<void> write(const path_object_t& p, const field_path_t& field,
                                       view::rope_t value, std::string_view caller = {});
    /**
     * @brief The asynchronous write, through a path object (RFC-0030 §6.1, §10.2): the
     *        synchronous form, except that a write through a door asks for the remote's
     *        answer, and @p pending is armed to receive it.
     * @return `false` when the write was applied here (@p pending is not armed); `true` when it
     *         went through a door and its answer will reach @p pending. Errors as the
     *         synchronous form.
     */
    [[nodiscard]] result_t<bool> write(const path_object_t& p, view::rope_t value,
                                       pending_t& pending, std::string_view caller = {});
    /** @brief The asynchronous field write, through a path object; an append through a door
     *         (`:subscribers[]`) answers its entry identity to @p pending (RFC-0030 §9.7). */
    [[nodiscard]] result_t<bool> write(const path_object_t& p, const field_path_t& field,
                                       view::rope_t value, pending_t& pending,
                                       std::string_view caller = {});
    /** @brief The callback subscribe, with the source named by a path object. */
    [[nodiscard]] result_t<subscription_t> subscribe(const path_object_t& src, subscriber_fn_t fn,
                                                     void* ctx, delivery_policy_t policy = {});
    /**
     * @brief Await the next change of the vertex @p p names: a one-shot subscription whose first
     *        delivery ends @p a with the value (RFC-0030 §10.4). Never waits.
     *
     * A local vertex gets a one-shot callback edge, judged for READ under @p caller as any
     * subscribe is. A target below a connection vertex (a door) gets a `:subscribers[]` append
     * with `delivery_policy` bit 8 (`one_shot`) and no `PATH`: its `src` ends in two tokens,
     * the value record's then the append's own, so the producer's entry targets the value
     * record and its first delivery is matched there, and the append's answer tells @p a the
     * entry's identity, which @ref await_t::cancel clears it by.
     *
     * It is a subscription, so it sees what one does: a write to a descendant of the vertex ends
     * it too (vertical bubbling, RFC-0005), and it ends with the value WRITTEN, not with what a
     * read would serve (a HANDLER's `on_read` is not asked).
     *
     * Nothing here reads a clock: a deadline is the application's, and it ends the await by
     * @ref await_t::cancel (a platform waiter such as `tr::platform::await_sync` does that at
     * the deadline it is given). A local await also ends at once, with `NOT_FOUND`, when the
     * vertex is retired. **A remote await ends only by its one delivery, a cancel, the link its
     * request left by going down, the producer refusing the append, or the router's teardown**
     * (the sink does not run for the last): a retire at the producer ends nothing here, so an
     * application that never cancels waits until the link goes down.
     * @param p      The vertex to await; it must outlive @p a while @p a is armed.
     * @param a      An unarmed record.
     * @return Success once @p a is armed. `BACKPRESSURE` when @p a is armed already, the
     *         pending index is full or a frame was refused; `NOT_FOUND` when neither a local
     *         vertex nor a door is on the path; any refusal of @ref door_fn_t or of the local
     *         subscribe. Nothing is armed on an error.
     */
    [[nodiscard]] result_t<void> await(const path_object_t& p, await_t& a,
                                       std::string_view caller = {});
    /** @brief The handle retire, through a path object. The object keeps its canonical bytes,
     *         and a later door finds whatever is registered at them then. */
    [[nodiscard]] result_t<void> retire(const path_object_t& p);

    /**
     * @brief @p v's copy-or-share hint (RFC-0022 Amendment 3): the `SHARE` or `COPY` it
     *        declared with @ref vertex_policy_t::share_hint, else the build's
     *        @ref default_config_t::kDefaultShareHint (`DEFAULT` unless the build binds another).
     *
     * The read accessor the opaque handle does not expose directly: the WRITE resolver
     * (`%op_resolve_walk.hpp`) queries it here instead of dereferencing the vertex. One
     * inline load, and nothing is inherited (RFC-0022 §3.F).
     */
    [[nodiscard]] share_hint_t share_hint(vertex_handle_t v) const noexcept;

    /**
     * @brief Resolve the target of a fieldless DATA write at @p key, creating a missing level
     *        only where a parent's creation hook opts it in (RFC-0030 §7).
     *
     * A hit returns the vertex. A miss answers `NOT_FOUND` and creates nothing, whatever the
     * write's origin, unless the build allows creation hooks (`config_t::kCreationHooks`, off
     * by default) and the parent of the first missing level carries one. Then the parent's
     * `WRITE` right is evaluated for @p caller (`PERMISSION_DENIED`: the hook does not run and
     * @p payload is not asked for), and the hook decides. A level the hook created is the parent of
     * the next, so a deeper miss is decided by that new vertex's own hook: `mkdir -p` is
     * expressible only where every level opted in.
     *
     * Only a fieldless data write may create (§7.1). Every other request (a read, a `:field`
     * write, any op without a payload) resolves with @ref find instead, so a miss is
     * `NOT_FOUND` without consulting a hook or the creation `WRITE` gate.
     *
     * @param payload Produces the written payload the hook is shown, and is called only when a
     *        hook is about to decide, after the creation `WRITE` gate admitted @p caller. It
     * returns an empty rope when the payload could not be held (`BACKPRESSURE`). It may be called
     *        more than once for one write.
     * @retval INVALID_PATH @p key is not a well-formed canonical PATH payload (checked before a
     *         hook creates anything).
     */
    [[nodiscard]] result_t<vertex_handle_t> find_or_create(
        std::span<const std::byte> key, std::string_view caller,
        function_ref_t<const view::rope_t&()> payload);

    /**
     * @brief Install @p hook as @p parent's creation hook (RFC-0030 §7.2), replacing any
     *        previous one. An empty @p hook removes it.
     *
     * Local host API only: no wire operation reaches here. The hook is a declaration of the
     * parent's current owner, so retiring @p parent drops it. Its `ctx` must outlive the
     * installation.
     *
     * @retval SCHEMA_NOT_FOUND This build does not allow creation hooks
     *         (`config_t::kCreationHooks` is `false`, the default): no vertex has the slot, so
     *         the request is refused rather than dropped.
     * @retval NOT_FOUND @p parent is retired or was never registered.
     * @retval BACKPRESSURE The graph's table source refused the declaration; nothing changed.
     */
    [[nodiscard]] result_t<void> set_creation_hook(vertex_handle_t parent, creation_hook_t hook);

    /**
     * @brief Drop @p vh out of its parent's `:children[]` listing, keeping it registered and
     *        addressable — the enumeration-hide seam
     *        [RFC-0014](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
     *        §3 requires (stage S4 of
     * [#492](https://github.com/avatarsd-llc/libtracer/issues/492)).
     *
     * The one caller today is @ref tr::net::transport_vertex_t, on the creator endpoint
     * `<net_root>/<module>/conn`: §3 reserves that name and says it is **hidden** from
     * `<net_root>/<module>:children[]`, which "returns the member connection vertices". The
     * endpoint is not one of them — it is the write-only control that CREATES them — so a
     * peer walking the listing as a topology of links descends into a vertex with no peer
     * behind it. Discovery of the endpoint is by §6's creatability probe (`read
     * <module>/conn:schema`) instead, which is why hiding must not cost addressability.
     *
     * Scope, deliberately: this changes `:children[]` (both the materialized and the folded
     * door) and nothing else. @ref find still resolves the vertex, reads and writes still
     * reach it, the RFC-0016 composed branch read still descends into it, and the owner-side
     * @ref for_each_vertex census still visits it. RFC-0014 §3's clause is about the member
     * listing; widening it to the other surfaces is not this seam's call to make.
     *
     * One-way. The bit belongs to the current occupant of the key, so a @ref retire clears it
     * along with the rest of that occupant's identity; a fresh registration is listed again
     * unless it hides itself. There is no `unhide`.
     *
     * @param vh The vertex to hide. Must be registered.
     * @retval status_t::NOT_FOUND @p vh is null or is an unregistered placeholder — hiding a
     *         vertex that is not a member yet would silently apply to whatever registers
     *         there later.
     */
    [[nodiscard]] result_t<void> hide_from_enumeration(vertex_handle_t vh);

    /**
     * @brief How many writes performed the ancestor (bubbling) walk — instrumentation.
     *
     * The near-free-when-idle observable (RFC-0005): stays 0 while no subscriber
     * exists above any written vertex, so tests and benches can assert a write
     * never walks ancestors unless someone is listening. Relaxed monotonic counter.
     *
     * Compiled in only when @ref default_config_t::kInstrumentCounters is bound `true`; on a
     * lean build (the default) the counter does not exist and this answers `0` (#1664).
     */
    [[nodiscard]] std::uint64_t ancestor_walks() const noexcept;

    /**
     * @brief How many target-edge deliveries fell back to the canonical `find_ptr` walk
     *        instead of the minted binding (#830) — instrumentation.
     *
     * The inverse of a hit counter ON PURPOSE: this is the only path #830 leaves paying the
     * O(depth) resolve, so counting it costs the fast path nothing at all — no atomic on the
     * bound leg. Non-zero means one of: the edge was admitted before its target existed (or
     * against a placeholder / saturated generation, so no mint was possible), or the binding
     * went stale and `deref_vertex_slot` refused it. Relaxed monotonic counter, and the
     * observable an ablation uses to prove the bound leg is the one actually running.
     *
     * Compiled in only when @ref default_config_t::kInstrumentCounters is bound `true`; on a
     * lean build (the default) the counter does not exist and this answers `0` (#1664).
     */
    [[nodiscard]] std::uint64_t target_canonical_resolves() const noexcept;

    /**
     * @brief Why a delivery was declined, counted per cause.
     *
     * A path-target edge — the form a wire `SUBSCRIBER` produces, naming a target PATH —
     * delivers by re-dispatching into that target. Three conditions make that impossible,
     * and all three are specified to DROP the one delivery rather than fail the write: the
     * write itself succeeded and the other legs still ran. Dropping is correct. Dropping
     * *invisibly* is what these counters fix — a node whose target was retired, or whose
     * fan-in gate denies the edge's stored caller, otherwise drops every delivery for the
     * rest of its life with nothing anywhere to say so.
     *
     * @ref denied reaches past that edge (#1068): it is counted at the graph's own WRITE
     * gate, so it is one number for every plane that writes rather than one per deliverer.
     * The net plane's own drops die before the graph is involved and are counted by the
     * router (`router_stats_t`), never here.
     *
     * The drop is not always ONE delivery, and the counters say so by counting deliveries
     * rather than events (#896): a fan-out truncated by an unreservable overflow buffer
     * sheds every edge past the inline prefix, and an `assign` whose pending mark cannot be
     * allocated sheds the vertex's WHOLE subscriber set — each shed delivery is one
     * increment, so `1` never stands in for `N`. A handler write's notify clone used to be
     * the widest of these; #1505 deleted the clone rather than the tally, so that shed is
     * now impossible rather than counted, and the width rule is unchanged by its removal.
     *
     * Counted, never enforced: nothing in the library reads them, so a deployment chooses
     * whether to alarm. Relaxed monotonic, incremented only ON a drop — the delivering path
     * pays nothing when nothing is dropped, exactly like @ref ancestor_walks.
     */
    struct delivery_drops_t {
        /** @brief A subscription edge's target PATH resolved to no live vertex (retired, or
         *         never created), or a store whose vertex was retired after the write resolved
         *         it (RFC-0009 §B.6.1): one per such store, which stores and delivers nothing. */
        std::uint64_t no_target = 0;
        /** @brief A WRITE was refused by the target's `:acl` (#81, #1068). Counted on EVERY
         *         plane the value-write path is entered from — an API `write`, a
         *         FWD{WRITE} terminus, and a subscription edge's fan-in gate — so this is
         * "refusals", not "refusals nobody was told about": an API caller both receives
         * `PERMISSION_DENIED` and counts here. Deliberately NOT counted: `assign` (the no-delivery
         * state half), a control-plane field write, and a denied READ — each a different right or
         *         a different path, and folding them in would make one number mean four
         *         things. A producer's choice between an edge's chain and its canonical return
         *         route drops nothing and counts nothing, and an edge cleared by
         *         `graph_t::expire_subscriptions` is counted as an owner's clear is: not here. */
        std::uint64_t denied = 0;
        /** @brief The nothrow delivery clone / edge-view copy could not be allocated
         *         (#477) — one count per delivery shed, whatever the fan-out width. A
         *         branch `write` or `assign` refused for a table-source draw (its decode,
         *         root key, plan or sites, #2879) answers `BACKPRESSURE` and counts ONCE
         *         here, whatever its fan-out: nothing was delivered, so one write refused is
         *         one count. Its flatten and the creation of a missing vertex are not
         *         counted here. */
        std::uint64_t out_of_memory = 0;
        /** @brief Deliveries shed because a wide fan-out's snapshot could not be widened
         *         past the inline prefix — a capacity degrade, not an allocation failure
         *         on the delivery itself (`vertex_t::snapshot_drops_t::truncated`). */
        std::uint64_t fan_out_truncated = 0;
    };

    /**
     * @brief Snapshot the per-cause delivery-drop counters (@ref delivery_drops_t).
     *
     * The loads are individually relaxed and not one atomic snapshot, so a reader
     * racing a delivering thread may see a torn total. That is deliberate: making it
     * coherent would put a lock on the drop path to serve a diagnostic, and these are
     * monotonic counters whose useful reading is "is this growing", not an instant.
     */
    [[nodiscard]] delivery_drops_t delivery_drops() const noexcept;

    /**
     * @brief The per-cause counters of this graph's reclaim refusals: each a retirement that
     *        could not be parked, answered to its caller by value (#2117).
     *
     * Every refusal on a reclaim path answers a status the caller sees and counts here, so
     * none is silent. They are sizing signals, not defects: each says the source a park draws
     * from, or the per-thread / shared slot bound, was too small at that moment. Counted,
     * never enforced, and sampled per the `cpp/core/STYLE.md` §Introspection snapshot-coherence
     * clause.
     */
    struct reclaim_refusals_t {
        /** @brief An @ref unsubscribe whose deferred release hook found no parking slot: the
         *         edge went, the hook will never run, and the call answered `BACKPRESSURE`. A
         *         non-zero reading means @ref tr::graph::default_config_t::kDeferredReleaseSlots
         *         is undersized for this node's re-entrant (or, under `reclaim_qsbr_t`,
         *         cross-thread) unsubscribes. */
        std::uint64_t release_refused = 0;
        /** @brief A @ref park_release or @ref reserve_park the park's source refused: nothing
         *         was parked or reserved, and the call answered `BACKPRESSURE`. */
        std::uint64_t park_refused = 0;
        /** @brief A @ref retire refused for want of room (its key, or the seam park): nothing
         *         was retired, and the call answered `BACKPRESSURE`. */
        std::uint64_t retire_refused = 0;
    };

    /** @brief Snapshot the reclaim-refusal counters (@ref reclaim_refusals_t). */
    [[nodiscard]] reclaim_refusals_t reclaim_refusals() const noexcept;

   private:
    friend struct graph_children_test_door_t;  // test-only: `:children` oracle, writer count.

    /**
     * @brief The `:`-field surface (#1711): one constant row per colon field, defined in
     *        `cpp/core/src/graph_fields.cpp` beside the two doors (`read_field_composed`,
     *        `field_write`) that dispatch on it. A nested type rather than a friend, so no
     *        class outside `graph_t` can claim its access.
     */
    struct field_surface_t;
    /** @brief Apply a legal @ref vertex_policy_t to @p vx all-or-nothing, skipping every
     *         member that holds. @p role is the role @p vx has, or is about to be filled with.
     *         The delivery mode is applied only when @p mode_key (@p vx's canonical key) is
     *         not empty, which the caller passes when the mode moves.
     *  @retval false The table source refused a block (#1778, #1883); no member changed. */
    [[nodiscard]] bool apply_policy(vertex_t* vx, role_t role, vertex_policy_t&& policy,
                                    std::span<const std::byte> mode_key);

    /** @brief Set @p v's propagation policy and maintain the sweep's UNCONDITIONAL membership
     *         under the sweep lock (RFC-0008 §C) — `apply_policy`'s commit point. A
     *         registration calls it under the map lock; the sweep lock never takes the map
     *         lock under it (ADR-0057). @p key is @p v's canonical key.
     *  @retval false The table source refused the set entry (#1778); nothing changed. */
    [[nodiscard]] bool apply_delivery_mode(vertex_t* v, delivery_mode_t mode,
                                           std::span<const std::byte> key);

    // Internal (raw `vertex_t*`) forms of the public handle-returning resolvers: the graph's
    // own machinery threads raw pointers (ADR-0056 — internal methods keep `vertex_t*`), and
    // the public @ref find / @ref find_or_create wrap these once at the boundary.
    [[nodiscard]] vertex_t* find_ptr(std::span<const std::byte> key) const;
    /** @brief @ref deref_vertex_slot 's whole check, answering the vertex itself: null when it
     *         refuses. The caller acts under the @p generation it passed. */
    [[nodiscard]] vertex_t* slot_vertex(std::uint32_t index,
                                        std::uint32_t generation) const noexcept;
    /** @brief The handle naming @p v 's current registration (#3428): its address and the
     *         retirement generation it carries now, which every door compares on use. A null
     *         @p v makes the one handle that names nothing, which only the edge binding's
     *         target lookup asks for and @ref vertex_slot answers with nothing. */
    [[nodiscard]] static vertex_handle_t handle_of(vertex_t* v) noexcept {
        return vertex_handle_t{v, v != nullptr ? v->retire_gen() : kGenerationSaturated};
    }
    [[nodiscard]] result_t<vertex_t*> find_or_create_ptr(
        std::span<const std::byte> key, std::string_view caller,
        function_ref_t<const view::rope_t&()> payload);
    // Offer a request whose local walk missed to the door seam (RFC-0030 §6.1): `false` when
    // no seam is installed or the path crosses no door. A `caller` that is not the local owner
    // is judged first, for the op's right, at the deepest vertex the path names here: the
    // door's connection vertex when it crosses one, as its own write there would be.
    [[nodiscard]] result_t<bool> door(const door_request_t& req, std::string_view caller) const;
    // A path write that found no vertex: the door, else creation. Out of line and cold, so the
    // hit's body is the one lookup and the write it always was.
    [[gnu::cold, gnu::noinline]] result_t<void> write_miss(const path_t& path, view::rope_t value);
    // Every path-object write form, one body: the local hit, then the door (with `pending`, or
    // asking for no reply), then creation for a value write. `true` when it went through a door.
    [[nodiscard]] result_t<bool> write_through(const path_object_t& p, const field_path_t& field,
                                               view::rope_t value, std::string_view caller,
                                               pending_t* pending);
    // The whole body of @ref register_vertex_key, over BORROWED key bytes. The descent never
    // retains the key, so the public owning-vector overload is a convenience wrapper and the
    // graph's own callers (path registration) pass a span rather than paying a
    // heap copy just to spell the call (#1139/#873).
    // @p policy is refused before the descent when it is illegal for @p role, and otherwise
    // applied to the node before it is filled, its delivery mode included, so a refused one
    // leaves it a placeholder (#1778, #1920). The default policy touches nothing on a
    // placeholder, which carries none.
    [[nodiscard]] result_t<vertex_handle_t> register_vertex_key_span(
        std::span<const std::byte> key, role_t role, const handlers_t& handlers,
        std::span<const std::byte> schema_catalog = {}, vertex_policy_t policy = {},
        retire_room_t* rollback = nullptr);
    // Update the vertex value (LKV/history/handler), then fan out to subscribers.
    // `caller` is the ACL caller context gating the WRITE right (the API caller's
    // for a direct write; a delivered subscription's stored context terminates at
    // its target instead — see dispatch_edge_target, ADR-0051).
    // `link` is the arrival link's catalog identity (#1650), null for a write no link carried;
    // it travels beside `caller` to the one place it is read — the `write_ctx_t` the admission
    // filter and the handler receive. REQUIRED on every internal leg, for `caller`'s reason:
    // a new path must say which it is, not default into "no link".
    // `gen` is the registration the write resolved (a handle's own), which every arm re-tests
    // where it lands. `rope_t&&`, for `store_value`'s reason: no temporary per write.
    [[nodiscard]] result_t<void> write_impl(vertex_t* v, std::uint32_t gen, view::rope_t&& value,
                                            std::string_view caller, const net::link_kind_t* link);
    // write_impl's `retention_t::NONE` arm (RFC-0028 §5.4): admit, bump the sequence, and
    // deliver from the stack — no block, nothing retained.
    // `gen` is write_impl's, as for `store_value`.
    [[nodiscard]] result_t<void> relay_write(vertex_t* v, std::uint32_t gen, view::rope_t value,
                                             std::string_view caller, const net::link_kind_t* link);
    // The store half of a write (LKV/history/handler + seq bump + await wake),
    // WITHOUT fan-out — shared by write_impl and the branch-write apply (RFC-0005).
    // Hands back the exact published LKV pointer (null for a Handler-role write —
    // the user handler consumed the value, nothing was stored), so the eager write
    // path delivers precisely what was stored (RFC-0008 §D) without a rope reclone.
    // Takes `rope_t&&`, NOT by value (#1116). By value, a caller holding an lvalue built
    // a move-constructed temporary at the call site and destroyed it again — on the
    // per-delivery path-target leg that is once per subscriber per publish. Whether
    // that move was a few SSE stores or an out-of-line call depended on the inliner's
    // budget for this TU, which is what made an unrelated header change measurable as
    // a latency regression (#888/#1086). An rvalue reference binds what the caller
    // already owns, so there is no temporary to build and none to destroy.
    // The Handler leg MOVES the links out of `value` into stack storage (RFC-0028 D10), so on
    // every arm the caller's rope is consumed by the call — never read it afterwards.
    // `drops` reports what the store SHED (vertex_t::store_drops_t), zeroed on entry. REQUIRED,
    // not defaulted, and that is the whole point (#1003): this is the ONE funnel every graph
    // write reaches vertex_t::store through, so a required out-param is what makes "a write
    // path that abandons a delivery without counting it" impossible to write by omission —
    // the same reason snapshot_edges takes its tally by reference. Whether a shed cost a
    // DELIVERY is the caller's call; count_store_drops is where each site records its answer.
    // `caller` is the ACL caller context this store runs under — the very value the WRITE
    // gate one frame up just evaluated — and it becomes `write_ctx_t::subject` on the
    // HANDLER leg (#375). REQUIRED, not defaulted: empty means the trusted local host, so a
    // defaulted parameter would let a new write path silently present a remote write to a handler
    // as the owner's own. It is also `write_ctx_t::subject` for the retaining roles' ADMISSION
    // filter (`handlers_t::on_admit`), which runs here — above the storing tail, so a refusal
    // never becomes state and a normalisation is the only value any reader can reach.
    // `take` is the write path's fused drain (#1713), forwarded to publish_value: non-null only
    // from write_impl's STREAM arm, which delivers what the admitting section took.
    // `role` is the caller's ONE reading of `v->role()` (#2115), REQUIRED so no store reads it
    // a second time: a retire-and-revive can flip the role between two reads, and a caller that
    // read a storing role and got the HANDLER leg's empty "consumed" result back would
    // dereference it as the stored value.
    // `gen` is the caller's reading of `v->retire_gen()`, taken when it resolved `v` and before
    // its gates: a store a retire overtook since is dropped at the slot (`vertex_t::store`).
    [[nodiscard]] result_t<value_ref_t> store_value(vertex_t* v, role_t role, std::uint32_t gen,
                                                    view::rope_t&& value,
                                                    vertex_t::store_drops_t& drops,
                                                    std::string_view caller,
                                                    const net::link_kind_t* link,
                                                    vertex_t::ring_take_t* take = nullptr);
    /**
     * @brief The ADOPTING store (RFC-0028 D2, slice 4): publish a value some other vertex
     *        already published by taking one more reference on its block — no clone, no
     *        allocation.
     *
     * The target leg of a subscription delivery lands here, so K target subscribers cost K
     * refcount bumps rather than K blocks. Same gates and same tail as the rope overload:
     * the admission filter runs over a `rope_t` of the same links (only a normalisation mints
     * a block), the ring admission charges the receiving vertex's own source, and `drops` is
     * zeroed on entry. A HANDLER target is handed @p value itself by reference (RFC-0028
     * D10) — no clone, no block. Caller-owned storage (`value.source() == nullptr`, a
     * `value_storage_t` a branch write delivers without storing — a kept reference would
     * outlive its frame) takes the rope overload instead, through one nothrow clone of the
     * links.
     * @return The published reference (the same block as @p value on the adopting arm), the
     *         empty "consumed" sentinel on a HANDLER, or the refusal by value.
     */
    [[nodiscard]] result_t<value_ref_t> store_value(vertex_t* v, std::uint32_t gen,
                                                    const value_t& value,
                                                    vertex_t::store_drops_t& drops,
                                                    std::string_view caller,
                                                    const net::link_kind_t* link);
    /**
     * @brief Run @p v's admission filter over @p value under @p caller — the one call both
     *        `store_value` overloads make, so the filter has a single spelling.
     * @return Disengaged to admit unchanged, engaged to store the normalised rope instead, or
     *         the filter's refusal. A vertex whose filter is mid-retire admits.
     */
    [[nodiscard]] admission_t admit(vertex_t* v, const value_t& value, std::string_view caller,
                                    const net::link_kind_t* link) const;
    /**
     * @brief The HANDLER leg of both `store_value` overloads and of the write arm: hand
     *        @p value to @p v's `on_write` by reference (RFC-0028 D10) and store nothing.
     * @param gen The caller's `retire_gen()` reading: the seam runs only while @p v is still
     *            that registration, so a retire and a new registration never hand this write
     *            to the next owner's `on_write`.
     * @return The `deliver_written` of the seam snapshot that ran (the write arm delivers by
     *         it), the handler's own refusal, or `NOT_FOUND` —
     *         counted as a missing target — when no `on_write` is installed or @p v is no
     *         longer the registration @p gen names.
     */
    [[nodiscard]] result_t<bool> handler_write(vertex_t* v, std::uint32_t gen, const value_t& value,
                                               const write_ctx_t& ctx);
    /**
     * @brief The rope arm's HANDLER leg: move a local write's links into stack storage (or,
     *        past `kUnstoredInline` links, one block) and run %handler_write over it.
     */
    [[nodiscard]] result_t<value_ref_t> handler_write_rope(vertex_t* v, std::uint32_t gen,
                                                           view::rope_t&& value,
                                                           std::string_view caller,
                                                           const net::link_kind_t* link);
    /**
     * @brief `write_impl`'s HANDLER arm: build ONE value from @p value (moved onto this frame,
     *        or one block past `kUnstoredInline` links), hand it to `on_write`, then deliver the
     *        same value to the vertex's own subscribers (#1505: no clone).
     */
    [[nodiscard]] result_t<void> handler_write_deliver(vertex_t* v, std::uint32_t gen,
                                                       view::rope_t&& value,
                                                       std::string_view caller,
                                                       const net::link_kind_t* link);
    /**
     * @brief The storing tail every non-HANDLER store shares: publish @p sp to @p v's slot,
     *        then admit it into @p v's ring when @p v is a STREAM.
     * @param role The store's ONE reading of `v->role()` (#2115): it alone decides whether
     *           the ring admission runs, so a write that read a storing role and raced a revive
     *           as STREAM neither queues an entry nor delivers it twice.
     * @param gen The caller's `retire_gen()` reading, handed to `vertex_t::store`.
     * @param sp The value to publish; EMPTY means the block could not be minted, and is
     *           answered as BACKPRESSURE like a declined slot.
     * @param take Optional (#1713): the stack-first buffer the ring admission takes the
     *           unflushed window into, in the SAME stripe section — the write path's one lock.
     */
    [[nodiscard]] result_t<value_ref_t> publish_value(vertex_t* v, role_t role, std::uint32_t gen,
                                                      value_ref_t sp,
                                                      vertex_t::store_drops_t& drops,
                                                      vertex_t::ring_take_t* take = nullptr);
    // Branch-write decomposition (RFC-0005): a POINT payload written to `v` lands
    // each value-carrying node at the corresponding descendant vertex as a
    // refcount SUBVIEW of the written frame (creating missing vertices, WRITE-
    // gated), then notifies each covered subscription point once with its slice. A
    // decomposable POINT is contiguous, so the walk reads the materialized head
    // (single-link: zero copy) and lands rope slices of it (ADR-0053 §6).
    // Branch-write decomposition (RFC-0005): a POINT payload written to `v` lands each
    // value-carrying node at the corresponding descendant vertex. `notify` picks the
    // half: true (the `write` path) delivers each covered site + bubbles; false (the
    // `assign` path) marks each landed vertex for the next sweep and delivers nothing.
    // `gen` is the caller's `v->retire_gen()` reading, as for `store_value`; every other
    // landing site's is read where admission resolves it.
    [[nodiscard]] result_t<void> write_branch(vertex_t* v, std::uint32_t gen,
                                              const view::rope_t& value, std::string_view caller,
                                              const net::link_kind_t* link, bool notify);
    void fan_out(vertex_t* v, const value_t& value);
    // The same fan-out over a SLICE no vertex stored (a branch write's per-site cut): the view
    // is wrapped in stack storage for the duration of the dispatch. @p caller is the branch
    // writer's subject: a HANDLER site registered `deliver_written = false` delivers a slice
    // only its local owner wrote (RFC-0008 Amendment 3, #2208).
    void fan_out_slice(vertex_t* v, const view::view_t& slice, std::string_view caller);
    // The ONE dispatch of a subscription edge's three legs (in-process callback, local
    // target re-dispatch, remote sink) — shared by fan_out and the admission durability
    // latch (ADR-0049), always called OUTSIDE the vertex lock. The target/remote legs
    // are split out so the per-edge body stays small enough to inline into the fan-out
    // loop (the wide-fan-out hot loop; the callback leg is the in-process hot case).
    void dispatch_edge(const edge_view_t& e, const value_t& value);
    // A SUBSCRIBER delivery TERMINATES at its target (ADR-0051 / RFC-0007): apply the
    // target-local effects of a write — store (LKV/history per role) + await wake + the
    // target's own handler reaction — gated by the TARGET's WRITE :acl, and NEVER
    // re-dispatch to the target's own :subscribers[]. Propagation past a target is the
    // target's own logic; a dispatch cycle is impossible by construction (no depth cap).
    void dispatch_edge_target(const edge_view_t& e, const value_t& value);
    void dispatch_edge_remote(const edge_view_t& e, const value_t& value);
    // The cause a delivery was declined for — the argument of the ONE counting door
    // below. Kept private: the enum names the internal drop sites, while the public
    // surface is delivery_drops_t, whose fields are what an operator reads.
    enum class drop_reason_t : std::uint8_t { NO_TARGET, DENIED, OUT_OF_MEMORY, FAN_OUT_TRUNCATED };
    // Count `n` declined deliveries against `why` — the SINGLE door every drop site goes
    // through (#896). It exists because the three sites that forgot to count were the
    // three that incremented nothing rather than the wrong thing: a path that abandons an
    // admitted delivery and does not call this is now the visible omission it should be.
    // `n` is a delivery count, never an event count — a shed fan-out of N counts N.
    void count_drop(drop_reason_t why, std::uint64_t n) noexcept;
    // Fold one snapshot's shed tally (vertex_t::snapshot_drops_t, reported by
    // snapshot_edges) into the per-cause counters. Called on the fan-out path, so it
    // early-outs on the clean case in one test.
    void count_snapshot_drops(const vertex_t::snapshot_drops_t& drops) noexcept;
    // Deliver @p value to each live one-shot edge on @p v, each once, ending it (RFC-0030
    // §10.4): what `fan_out` does when its copy loop counted any. Out of line and cold.
    [[gnu::noinline, gnu::cold]] void fire_one_shots(vertex_t* v, const value_t& value,
                                                     std::uint32_t lo, std::uint32_t n);
    // The generations a write's one-shot claim reaches: the 2^31 minted before it.
    static constexpr std::uint32_t kOneShotWindow = 0x8000'0000u;
    // End a live one-shot callback edge a retire detached: hand it `ERROR{tr::path::not_found}`
    // (RFC-0030 §9.4). Cold.
    [[gnu::cold]] static void end_one_shot_on_retire(const pub_edge_t& e);
    // Hand a callback edge that ended without a write `ERROR{ why }`, which no write delivers
    // (an ERROR is never a value): a retire's `tr::path::not_found`, an expiry's
    // `tr::access::denied`. Cold.
    [[gnu::cold]] static void end_callback_edge(subscriber_fn_t fn, void* ctx, wire::err_t why);
    // Fold one store's shed tally (vertex_t::store_drops_t, reported by store_value) into the
    // per-cause counters, at the width a shed STREAM ring append actually sheds: ONE PER
    // SUBSCRIBER of `v`, never one per event, matching the eager handler-clone leg. Call ONLY
    // from a site where the ring drain is the delivery — a branch NOTIFY fans its slice out
    // eagerly and flushes the cursor, so its shed costs history, not a delivery, and counting
    // it there would be an overcount. Early-outs on the clean case in one test.
    void count_store_drops(vertex_t* v, const vertex_t::store_drops_t& drops) noexcept;
    // Vertical bubbling (RFC-0005): fan `value` out to every registered ancestor's
    // subscribers. Called only when v->listeners_above_ says someone is listening.
    void bubble_up(vertex_t* v, const value_t& value);
    // Deliver an UNSTORED rope (a HANDLER write's value, a branch write's whole tree) through
    // `fn` as the `value_t` the receivers read: stack storage while the chain fits
    // kUnstoredInline links (the #1505 no-clone property, kept), else one block from the
    // graph's source whose refusal sheds the delivery — counted OUT_OF_MEMORY at `width`.
    static constexpr std::size_t kUnstoredInline = 8;
    void deliver_unstored(vertex_t* v, const view::rope_t& value,
                          void (graph_t::*fn)(vertex_t*, const value_t&), std::size_t width);
    // Deliver `value` as `v`'s value to v's full observer set: v's own edges (fan_out)
    // + every ancestor subtree subscriber (bubble_up, gated on listeners_above_). The
    // per-vertex delivery unit both `write` (eager) and `propagate` (sweep) build on.
    void deliver_vertex(vertex_t* v, const value_t& value);
    // Deliver v's CURRENT stored value (propagate reads the LKV — no value argument).
    // STORED_VALUE: the last-known-value once; STREAM: drains the ring entries appended
    // since the last flush, in order (RFC-0008 §E — a queue, not a coalesce); HANDLER /
    // never-assigned (null LKV): nothing.
    void deliver_current(vertex_t* v);
    /**
     * @brief A flat list of vertex keys drawn from one source (#1778): every key's bytes in
     *        one array plus where each ends, so collecting N keys is two growing arrays, not
     *        N owned buffers.
     */
    class key_list_t {
       public:
        /** @brief An empty list drawing from @p src. */
        explicit key_list_t(mem::block_source_t& src) noexcept : bytes_(src), ends_(src) {}
        /** @brief Append @p k. @retval false The source refused; the list is unchanged. */
        [[nodiscard]] bool push(std::span<const std::byte> k) noexcept {
            // Both arrays grow by doubling, so N pushes copy O(N) bytes (an exact
            // `reserve(size() + 1)` regrew on every push). A refused end entry takes the
            // appended bytes back off, which shrinks and so cannot fail.
            const std::size_t was = bytes_.size();
            if (!bytes_.append(k.data(), k.size())) return false;
            if (ends_.push_back(bytes_.size())) return true;
            (void)bytes_.resize_for_overwrite(was);
            return false;
        }
        /** @brief Keys held. */
        [[nodiscard]] std::size_t size() const noexcept { return ends_.size(); }
        /** @brief Key @p i (`i < size()`). */
        [[nodiscard]] std::span<const std::byte> operator[](std::size_t i) const noexcept {
            const std::size_t b = i == 0 ? 0 : ends_[i - 1];
            return {bytes_.data() + b, ends_[i] - b};
        }

       private:
        mem::bytes_t bytes_;                   /**< @brief Every key's bytes, back to back. */
        mem::block_array_t<std::size_t> ends_; /**< @brief Where each key ends. */
    };
    /** @brief A byte-ordered set of vertex keys (the sweep sets). The value is the key's vertex
     *         — null only for an UNCONDITIONAL enrollment whose registration has not created
     *         it yet — so `retire` can tell a retiree's entry from a newcomer's (#1884). */
    using key_set_t = mem::chunked_map_t<mem::bytes_t, vertex_t*, mem::bytes_less_t>;
    // The propagate(v) sweep body: delivers v then its qualifying descendants
    // (RFC-0008 §B/§C). Loop-free by construction (each delivery terminates at its
    // target — ADR-0051), so no recursion depth to thread.
    void propagate_impl(vertex_t* v);
    // The FOLD emission of the same sweep (RFC-0025 §4.1.2 clause 5): frame the selection as
    // ONE RFC-0005 §B branch-write POINT tree and deliver it, instead of one per-vertex
    // delivery each. Validates the whole selection BEFORE draining a single pending mark, so a
    // refusal is a no-op the caller can retry as PER_VERTEX. Never touches the receive path.
    result_t<void> propagate_folded_impl(vertex_t* v);
    // The selection half of a FOLD sweep: render v's key into `lo` and collect every
    // qualifying strict descendant's key into `out` — the same two sets, the same subtree
    // predicate and the same delivery_mode gating propagate_impl uses, so the two emissions
    // cannot select differently. PEEKS ONLY: nothing is drained, because the fold must be
    // able to refuse an unencodable selection without having consumed it. The marks are
    // retired afterwards by `clear_pending`, exactly as the eager branch write retires its
    // landing sites. False on an OOM key render — the sweep defers, as it does today.
    [[nodiscard]] bool select_sweep(vertex_t* v, mem::bytes_t& lo, key_list_t& out);
    // Record v as assigned-since-last-sweep so a covering propagate flushes it (RFC-0008
    // §B). No-op for EXPLICIT (never ancestor-swept), for UNCONDITIONAL (already a
    // permanent sweep member), and — the idle-write fast path — when nothing observes at
    // or above v (a sweep would deliver it nowhere; RFC-0005 listeners gate).
    void mark_pending(vertex_t* v);
    // Drop v from the pending set (an eager `write` delivered it, so a later covering
    // sweep must not re-deliver). Gated on the same listeners fast path as mark_pending.
    // `delivered` is the LKV pointer this caller's own store published (the handler leg's
    // null "consumed" sentinel included): the erase happens under the sweep lock only while
    // that is still v's CURRENT LKV, so a mark left by an assign that raced this write —
    // whose newer value this writer never delivered — survives instead of being dropped
    // (#1185, the #854-survivor locked-erase drop).
    void clear_pending(vertex_t* v, const value_t* delivered);
    // Subscribe/unsubscribe bookkeeping (RFC-0005): move v's own delivering-slot count and
    // every strict descendant's listeners_above_ by `delta` — a child-link subtree walk,
    // placeholders included — and zero moves nothing. The CALLER holds the map lock across
    // this and the slot change it counts (shared suffices; the counters are atomics): the hold
    // excludes vertex creation, so a newborn's creation-time sum and this walk never
    // double-count, and retirement, so it never sees a count and a slot table that disagree.
    static void note_subscribers(vertex_t* v, std::int32_t delta);
    // Clear subscriber slot `slot` of `v` and, iff it was active, unwind the bookkeeping above
    // and report the removal to the subscription observer under `caller` (a no-op for the
    // empty, local caller): the one clear `unsubscribe` and the wire `:subscribers[N]` clear
    // both run (#1711). False iff the slot was not active, or held another edge than the one
    // of generation `expect` (#3429). `retired_ctx` and `expect` as for vertex_t::clear_edge.
    // `link` is the name the event reports the op arrived over (@ref sub_event_t::link).
    [[nodiscard]] bool clear_subscriber_slot(vertex_t* v, std::size_t slot, std::uint32_t expect,
                                             std::string_view caller, std::string_view link,
                                             void** retired_ctx = nullptr);
    // The one SUBSCRIBER door's tail (#3447), shared by `subscribe_wire` and the
    // `:subscribers[]` field write (append and `[N]` replace), so a record means one edge
    // whichever door carried it (RFC-0021 Amendment 2). With a route in `back` the target is the
    // writer, over the link `session` names. Without one it is the record's PATH: through a mount
    // (`wire_target_`) that mount's link, an unroutable mount INVALID_PATH, else a vertex of this
    // node; no PATH is TYPE_MISMATCH. Builds the edge's cold half (routed, or made by a non-empty
    // `gate`) and admits it through @ref admit_subscriber under `gate`, the subject the READ gate
    // approves (empty: the trusted owner), with `slot` and `expect` as there. `s` is parsed, its
    // `source_view` owned. `link` is the arrival's name for the observer. `entry` is written only
    // on success.
    [[nodiscard]] result_t<void> admit_record(vertex_t* v, std::uint32_t gen, subscriber_t s,
                                              std::string_view gate, std::string_view session,
                                              const return_address_t& back, std::string_view link,
                                              std::optional<std::size_t> slot, std::uint32_t expect,
                                              subscriber_entry_t& entry);
    // The single SUBSCRIBER admission step (ADR-0049): READ gate under `caller` →
    // slot append → transient-local durability latch (delivered outside the lock, per
    // the edge's kind) → RFC-0005 bookkeeping. Every door — the two subscribe() sugars,
    // the local `:subscribers[]` field-write, and the wire subscribe_wire — ends here,
    // so gate and latch semantics cannot diverge per entry point. The slot lands only on the
    // registration the gate passed: one retired since, even if registered again, or one whose
    // retire generation is saturated, answers NOT_FOUND.
    // `link_token` is the carried interned identity (#1417), forwarded verbatim to
    // `link_index_t::index_vertex` — which ignores it unless it names a live slot spelling the key
    // this admission actually indexes under. Defaulted, so the three local doors that carry
    // none are unchanged. `expect` is the generation of the edge the `[N]` gate checked (0 for
    // a cleared slot), used with `slot` and handed to vertex_t::replace_edge so a replace lands
    // only on it (or, for a slot the gate saw cleared, only while it is still cleared). `session`
    // is the NAME the edge's stored pair stands for — the key the departure index files it under
    // and the session seam is offered (#1941): the edge itself keeps only the pair. An edge into
    // a vertex of this node stores none, so its door passes nothing, and an empty `session` is
    // never indexed. The step takes
    // the edge's charges as one admission record and gives every one back on a refusal
    // (#2814, @ref release_admission). An append whose target a live entry has installs nothing
    // and answers that entry when the options are equal too, with no observer event and no
    // replay, and else replaces it in its slot (RFC-0021 Amendment 3 rule 7). The step mints
    // every admitted edge's
    // generation (@ref mint_entry_generation, #3429), an owner's local edge included, and the
    // answered @ref subscription_t carries it. `link` is the name of the link the op arrived
    // over, which the observer reports (@ref sub_event_t::link); a local door passes none.
    // `gen` is the registration of `v` the door resolved (a handle's, #3428, or the generation a
    // path door read), and the edge lands only while `v` still holds it.
    [[nodiscard]] result_t<subscription_t> admit_subscriber(
        vertex_t* v, std::uint32_t gen, subscriber_t s, std::string_view caller,
        std::optional<std::size_t> slot = std::nullopt, link_id_t link_token = {},
        std::uint32_t expect = 0, std::string_view session = {}, std::string_view link = {});
    // Fire the subscription observer for ONE slot mutation, by any door (#3447)
    // (graph_hooks_t::subscription_observer). Returns immediately when no observer is installed.
    // `caller` is the subject the gate approved, reported as @ref sub_event_t::subject; `link`
    // is reported as given, and the session is @p edge's (@ref edge_session), the cold half of
    // the edge the event concerns. `generation` is that entry's (RFC-0030 §9.7, #3459).
    // `sub_tlv` is the slot's stored SUBSCRIBER TLV (empty for a callback-only slot); the
    // event's target key is decoded from its PATH child. Called with NO graph lock held, after
    // the mutation has landed — see sub_observer_fn_t's re-entrancy warning.
    void notify_subscription(sub_event_t::kind_t kind, const vertex_t* v, std::string_view caller,
                             std::string_view link, const remote_ptr_t& edge,
                             const view::view_t& sub_tlv, std::size_t slot,
                             std::uint32_t generation) const;
    // The session an edge is charged to, the name its RELEASE and its session's END carry: what
    // the link object names @p remote's stored pair (`graph_hooks_t::link_name`, #1941), spelled
    // in @p scratch, or its caller in a graph no transport plane serves; empty for an edge into a
    // vertex of this node. Shared by @ref release_admission and @ref notify_subscription.
    [[nodiscard]] std::string_view edge_session(const remote_ptr_t& remote,
                                                std::span<char> scratch) const;
    // Report @p n routed edges over `link` established or torn down through the
    // `link_hold` seam (#1816). A `link` that is not valid — a local edge,
    // or no edge at all — reports nothing. Called with NO graph lock held.
    // Out of line and cold on purpose: it runs on subscribe and teardown only, and letting it
    // inline at its six call sites re-partitioned this TU's budget onto the fan-out copy
    // loop (`vertex_t::copy_published` +277 B on the symbol ratchet).
    [[gnu::noinline, gnu::cold]] void hold_link(link_pair_t link, bool held,
                                                std::size_t n = 1) const;
    // The link hold and the session charge of @p n admitted edges that ended over @p link and
    // were charged to @p session: the hold each took (#1816) and the charge each made (#1841),
    // one event per edge. What a route refusal gives back for the edges it reclaimed in bulk,
    // and what @ref release_admission gives back for one edge. A session
    // departure is not one of these: `END` resets the session instead. A @p link that is not
    // valid, or an empty @p session, gives back nothing on that side. Called with NO graph lock
    // held.
    void release_edges(link_pair_t link, std::string_view session, const vertex_t* v,
                       std::size_t n = 1) const;
    // Spell the target path of a listed SUBSCRIBER with the name its peer has now (RFC-0031
    // Amendment 1 rule 6): `record`, whose edge delivers over `link`, is replaced by a copy
    // where the stored spelling is another. False: the value backend refused the copy.
    [[nodiscard]] bool respell_peer(view::view_t& record, link_pair_t link) const;
    // The lasting name a permanent edge is made through, held while it is admitted.
    struct name_hold_t;
    // The ONE release of an edge's ADMISSION RECORD (#2814) — every charge `admit_subscriber`
    // took for it, given back whole when the edge ends one at a time: refused by the admission
    // step itself, displaced by a replace, cleared, or dropped by its producer's retirement.
    // Its listener count is not here: that goes back with the slot change, under the same map
    // hold (`note_subscribers`), so this gives back the hold and the session charge. The record
    // stores nothing: the session's NAME is asked of the link object (`graph_hooks_t::link_name`,
    // #1941) for the pair the cold half @p remote stores, and only in a build that has the
    // session seam to tell. @p v is context for the session event and may be null. Called with
    // NO graph lock held. Out of line for `hold_link`'s reason, but not cold: every unsubscribe
    // runs it, and a cold callee moves its caller's path into a `.cold` clone.
    [[gnu::noinline]] void release_admission(const remote_ptr_t& remote, const vertex_t* v) const;
    // Offer one event to the session-admission seam (#1841); true = admitted, which is also the
    // answer with nothing installed and for every RELEASE / END. In a
    // build without `config_t::kSessionAdmission` this folds to `true` at compile time, so the
    // subscribe and departure paths carry no load and no branch for the seam. An empty session is
    // a peer's edge into a vertex of this node; the owner's own edge is not offered (#2814).
    [[nodiscard]] bool session_event(session_event_t::kind_t kind, std::string_view session,
                                     const vertex_t* v, std::string_view caller) const {
        if constexpr (config_t::kSessionAdmission)
            return dispatch_session_event(kind, session, v, caller);
        else
            return true;
    }
    // The installed-build leg of `session_event` for a non-empty session: one coherent slot
    // read, and the producer's key rendered on a stack frame only when a hook is there to see
    // it. Cold and out of line for `hold_link`'s reason.
    [[gnu::noinline, gnu::cold]] bool dispatch_session_event(session_event_t::kind_t kind,
                                                             std::string_view session,
                                                             const vertex_t* v,
                                                             std::string_view caller) const;
    // True iff a subscription event is worth building at all — an installed observer. Every door
    // reports (#3447). Guards the pre-reads the observer needs (the displaced slot's stored
    // SUBSCRIBER on a replace/clear) so an app that installs nothing pays exactly one relaxed
    // load. A HINT only: `notify_subscription` re-reads the slot coherently and dispatches from
    // THAT snapshot, so a clear landing between the two simply drops the event rather than
    // calling a destroyed target (#1049).
    [[nodiscard]] bool observing_subscriptions() const noexcept {
        return subscription_observer_.installed();
    }
    // Field surface: ":settings.<f>", ":settings.app.<name…>" (RFC-0010),
    // ":subscribers[]" / "[N]", ":children[]". `ctx.subject` is the ACL caller context every
    // row gates on; the whole context reaches the app-field admission filter (#1832).
    // A write that installs a `:subscribers` entry names it in `*entry` (RFC-0030 §9.7).
    [[nodiscard]] result_t<void> field_write(vertex_t* v, const field_path_t& field,
                                             const view::view_t& value, const write_ctx_t& ctx,
                                             subscriber_entry_t* entry = nullptr);
    // The ACL gate (#81, ADR-0018/0020): true iff `caller` may exercise `right` on
    // `v`. True with no resolver installed (one null check — enforcement off), for the
    // trusted EMPTY (local) caller — settled before the resolver runs, #905 — or when
    // the effective ACL (own ACEs + INHERIT-flagged ancestor ACEs) is empty. FALSE
    // outright when the resolver refuses to name the caller; otherwise the verdict of the pure
    // per-target policy over the CACHED effective-ACE merge (ADR-0050
    // effective_acl_t — own list before ancestors, pre-merged per vertex). Runs on
    // EVERY gated data op (read/write/await), and evaluates ONE list under one
    // vertex mutex — the ancestor mutex-walk happens only inside the lazy rebuild
    // of a dirty cache (after a :acl write marked the written vertex's subtree).
    //
    // A read re-tests the registration it read when it resolved `v`, so it never serves a later
    // registration at this address (RFC-0009 §B.6.1). The four-argument form fills `reg` with
    // `v->retire_gen()` and with whether a re-test is due; the read then tests `reg.holds(v)`
    // after what it read or ran. A write re-tests a reading of its own where it stores. With no
    // resolver installed the presence test is all there is, inline: nothing is read or re-tested,
    // and no call is made.
    /** @brief What the ACL gate answers for one caller, right and vertex. */
    enum class gate_verdict_t : std::uint8_t {
        REFUSED = 0, /**< @brief The right is not held. */
        ALLOWED = 1, /**< @brief The right is held. */
        /** @brief No answer was reached: the subject hook was being replaced or answered an
         *         error other than `ACCESS_DENIED`, or the table source refused the effective
         *         list. A gate refuses the operation; a later call may answer. */
        UNDECIDED = 2,
    };
    /** @brief The registration a read resolved, and whether it re-tests it before serving. */
    struct reg_read_t {
        std::uint32_t gen;    /**< @brief `retire_gen()` at resolution; set when `checked`. */
        bool checked = false; /**< @brief A re-test is due for this read. */
        /** @brief Is @p v still the registration read? Always, when no re-test is due; the
         *         root, never registered and never retired, always is. */
        [[nodiscard]] bool holds(const vertex_t* v) const noexcept {
            if (!checked) return true;
            std::atomic_thread_fence(std::memory_order_acquire);  // after the read's snapshot
            return v->same_registration(gen) || v->parent() == nullptr;
        }
    };
    [[nodiscard]] bool acl_allows(vertex_t* v, std::string_view caller, acl_right_t right,
                                  reg_read_t& reg) const {
        if (!subject_lookup_.installed()) return true;  // enforcement disabled — the hot-path check
        reg = {.gen = v->retire_gen(), .checked = !caller.empty()};
        return acl_judge(v, caller, right) == gate_verdict_t::ALLOWED;
    }
    // The form for a caller that acts on nothing after this call: it re-tests here.
    [[nodiscard]] bool acl_allows(vertex_t* v, std::string_view caller, acl_right_t right) const {
        reg_read_t reg;
        return acl_allows(v, caller, right, reg) && reg.holds(v);
    }
    // The policy itself, past the presence test. Its closing check refuses a vertex no longer
    // registered (a retire reverts the ACEs it read). Every gate acts on ALLOWED alone; only
    // `expire_subscriptions` tells the other two apart.
    [[nodiscard]] gate_verdict_t acl_judge(vertex_t* v, std::string_view caller,
                                           acl_right_t right) const;
    // The `:subscribers[N]` gate (RFC-0036 Amendment 1): the owner (an empty `caller`) passes;
    // anyone else needs READ on `v`, tested first, and then the target's right for the edge in
    // slot `slot` (@ref may_subscribe). Who made the edge plays no part. `edge` is left
    // holding the edge slot `slot` carried at the check (empty for a cleared slot), for the
    // owner too, and `generation` its generation (0 for a cleared slot, #3429); the slot verb
    // is handed the generation and lands only on that edge, so a slot cleared and reused after
    // the check is not written, whatever reused it. Runs on the `:subscribers[N]` control path
    // only, never on delivery.
    [[nodiscard]] bool may_write_slot(vertex_t* v, std::size_t slot, std::string_view caller,
                                      edge_view_t& edge, std::uint32_t& generation) const;
    // The subscription gate (RFC-0036 Amendment 1), one for every party and every
    // `:subscribers` write; who made an edge plays no part. The owner (an empty `caller`)
    // passes. Anyone else needs READ on `v` when `read` (a replace's admission was judged at its
    // `[N]` door), recorded in `reg`, then the target's right: an in-process `callback` is the
    // owner's alone; with no resolver every caller passes; otherwise WRITE on the local target
    // vertex `key` names or, for an edge with no local target, READ on the connection vertex its
    // `remote` cold half delivers through (RFC-0014 Amendment 6; refused when that vertex
    // retired). A local target that does not exist yet passes here; the admission then refuses
    // it NOT_FOUND to anyone but the owner.
    [[nodiscard]] bool may_subscribe(vertex_t* v, bool read, bool callback, const target_key_t& key,
                                     const subscriber_remote_t* remote, std::string_view caller,
                                     reg_read_t& reg) const;
    /** @brief The `tr::sink_slot_t` behind the seam whose function type is @p Fn — one slot per
     *         type, so naming a seam names its slot (#2239). A build without
     *         `config_t::kSessionAdmission` has no slot of that type, so it does not compile. */
    template <class Fn, class Self>
    [[nodiscard]] static auto& seam_slot(Self& self) noexcept {
        using slot_t =
            std::conditional_t<std::is_const_v<Self>, const seam_slot_t<Fn>, seam_slot_t<Fn>>;
        return std::get<slot_t&>(
            std::tie(self.remote_sink_, self.subject_lookup_, self.subscription_observer_,
                     self.wire_target_, self.stats_sampler_, self.link_hold_,
                     self.session_admission_, self.link_name_, self.peer_names_, self.door_));
    }
    // Subtree-precise ADR-0050 cache invalidation: mark `v` and every descendant's
    // cached effective-ACE merge stale (release stores) after a :acl write on `v`,
    // via the ADR-0057 child links — wiring-frequency. Call with map_mutex_ held
    // (shared suffices; the walk only excludes concurrent vertex creation, and a
    // vertex created after the mark starts dirty anyway).
    static void mark_subtree_acl_dirty(vertex_t* v);
    // ":children[]" append: instantiate a child from a SPEC via the type catalog (#82,
    // ADR-0017). Composes the child key (parent key + the SPEC `name` NAME), dispatches
    // on the SPEC `type`. Unknown type => SCHEMA_NOT_FOUND; duplicate name => PATH_IN_USE.
    [[nodiscard]] result_t<void> create_child(vertex_t* parent, const view::view_t& spec_value);
    /** @brief @ref read_children_folded, with the `on_children` seam run only while @p reg
     *         holds (the `:children` row). */
    [[nodiscard]] result_t<value_ref_t> read_children_folded(vertex_handle_t v,
                                                             mem::block_source_t* walk,
                                                             const reg_read_t& reg) const;
    // The HANDLER-role arm of the read contract (compose from `on_read`, else NOT_FOUND),
    // shared by BOTH read doors — `read` and, per RFC-0008 Amendment 2, `await` — so the
    // readiness form cannot drift from the form it names. ALREADY-GATED: each door checks
    // acl_right_t::READ up front and this arm does not re-check. Out of line so the
    // retaining arm of either door keeps its `read_stored()` fast path unencumbered.
    // `reg` is the read's: the seam runs only while it holds. `await` passes the registration
    // its waiter was armed under.
    [[nodiscard]] result_t<value_ref_t> read_handler_gated(vertex_t* v,
                                                           const reg_read_t& reg) const;
    // A COMPOSED read's value (a folded listing, a folded subtree, a field TLV) given a
    // published value's shape: one block from the graph's value source (#2052), whose refusal
    // is BACKPRESSURE by value (#477), never a throw.
    [[nodiscard]] result_t<value_ref_t> composed_or_backpressure(view::rope_t&& r) const noexcept;
    // The field read's composing arms — every `:field` shape but the empty one — each
    // answering the one read type (RFC-0028 D11); the public field `read` forwards to it.
    [[nodiscard]] result_t<value_ref_t> read_field_composed(vertex_handle_t v,
                                                            const field_path_t& field,
                                                            std::string_view caller,
                                                            mem::block_source_t* walk) const;
    /** @brief The source a subtree walk's tables draw from (#2872): @p walk, the receiving
     *         link's, or the graph's table source for a local read (null). */
    [[nodiscard]] mem::block_source_t& walk_tables(mem::block_source_t* walk) const noexcept {
        return walk != nullptr ? *walk : *tables_;
    }
    // ":schema" read => a POINT descriptor (name + settings).
    [[nodiscard]] result_t<view::view_t> read_schema(vertex_t* v) const;
    // ":identity" read => the node-scoped SETTINGS{kind,key} record (RFC-0011 §B), or
    // SCHEMA_NOT_FOUND when no keypair is installed. Takes no vertex: the identity is
    // the NODE's, and every vertex serves the identical bytes.
    [[nodiscard]] result_t<view::view_t> read_identity() const;
    // ":children[]" read => member enumeration (write-spec / read-members asymmetry,
    // reference 05 §SPEC): a POINT whose children are POINT{NAME} member descriptors.
    // A vertex carrying handlers.on_children serves that synthesized listing instead
    // (ADR-0044 — a transport vertex lists live bus peers, no vertices created);
    // otherwise the direct child vertices registered under v's key are enumerated.
    [[nodiscard]] result_t<view::view_t> read_children(vertex_t* v) const;
    // The MATERIALIZED `:children` listing: the flat single-link serialize of the same
    // `POINT{ POINT{NAME}… }` the fold gathers. Production serves the folded listing; this is
    // the independent oracle the tests diff it against, reached only through
    // `graph_children_test_door_t` (#2437). Out of line here on purpose: deleting it from this
    // TU re-partitions GCC's inline budget onto the fan-out copy loop
    // (`vertex_t::copy_published` +75 B on the symbol ratchet).
    [[nodiscard]] result_t<value_ref_t> read_children_materialized(vertex_handle_t v) const;
    // ":acl" read => the stored ACEs RE-ENCODED (#81-A, ADR-0018/0020, #907) — a projection
    // of the list acl_allows walks. The READ gate runs in read(v, field, caller).
    [[nodiscard]] result_t<view::view_t> read_acl(vertex_t* v) const;
    // Bare ":settings" read (RFC-0010 §A.4 as amended by RFC-0022 §4) => the settings
    // container: the reserved `app` record iff a descriptor table is installed, and
    // NOTHING else — the core knob namespace is empty. An empty SETTINGS{} is the honest
    // answer for a vertex that declares no app fields.
    [[nodiscard]] result_t<view::view_t> read_settings(vertex_t* v) const;
    // ":settings.app" read (RFC-0010 §A.4) => the app container alone: declared,
    // non-`wo` fields that hold a value, in table order, values verbatim.
    // SCHEMA_NOT_FOUND when no table is installed (the closed default).
    [[nodiscard]] result_t<view::view_t> read_settings_app(vertex_t* v) const;

    // The full canonical key of `v` — its ancestors' NAME records concatenated root-down
    // (ADR-0057 render-on-demand: vertices store one segment, not the full key) — rendered
    // into `out`, whose source the bytes come from. Walks immutable parent links, so no lock.
    // Used only at sweep/observed-write/wiring frequency (the RFC-0008 byte-keyed sweep sets,
    // `create_child` key composition). The ONE renderer since #1778 (its throwing twin
    // `build_key` is gone): false when the source refused (out is then empty), so every
    // caller drops, defers or answers BACKPRESSURE instead of aborting.
    [[nodiscard]] static bool try_build_key(const vertex_t* v, mem::bytes_t& out) noexcept;
    // RFC-0009 §B.6: pre-order re-virginize of @p v's subtree — unwind each vertex's
    // subscriber contribution to its descendants' listeners_above_, revert it to a
    // placeholder, and flip it unregistered. Parks each detached value-seam block
    // into @ref park_. Each vertex's subscriber tables (slot table and published edge
    // array) are MOVED into @p gone, which the caller reserved one entry per visited vertex, so
    // the walk cannot fail; the caller gives each routed edge's link hold back and drops the
    // tables once the locks are released (#1816, #1778, #1622). Call with map_mutex_ held UNIQUE
    // (it flips registered_ and parks into park_, both map-lock-guarded).
    /** @brief The subscriber tables a retirement moved out of its vertices. */
    using gone_edges_t = mem::block_array_t<detached_edges_t>;
    void retire_subtree(vertex_t* v, gone_edges_t& gone);

    // The graph's OWN table sub-pool (#1778). A default graph on a `kSlabPool` build derives
    // one from the platform heap instead of sharing the host root's: with one pool for every
    // graph, independent graphs written from different threads paid for each other's blocks
    // (inproc-mt4 -28%, #1882). Declared FIRST, so it is built before and destroyed after
    // every member that draws from it. Empty on an injected root, which serves every purpose.
    // Defined in graph.cpp, so this header carries no pool definition into every unit that
    // includes it (with it, the forward router's inlining moved: +319 B, symbol ratchet).
    struct own_pool_t {
        mem::block_source_t* pool = nullptr; /**< @brief The pool, or null. */
        /** @brief Derive one when @p src is the default root of a slab-pool build. */
        explicit own_pool_t(mem::block_source_t& src) noexcept;
        ~own_pool_t();
        own_pool_t(const own_pool_t&) = delete;
        own_pool_t& operator=(const own_pool_t&) = delete;
        /** @brief The pool, or @p src when there is none. */
        [[nodiscard]] mem::block_source_t& or_root(mem::block_source_t& src) const noexcept {
            return pool != nullptr ? *pool : src;
        }
    };
    own_pool_t own_tables_;

    // The graph's one park (#2118): every block a lock-free reader may still reach after it
    // was unpublished, with the QSBR epoch closed after its unpublish. collect() frees an entry
    // at the first call that no router frame open at its epoch is still inside. Appended only
    // under map_mutex_ (unique), so epochs grow along the array.
    //
    // Two kinds share it. A value seam retire() detached (RFC-0009 §B.6; read lock-free, so a
    // reader may still hold the old pointer) is an entry whose release is null: its block goes
    // back to the park's own source, the table source every seam is drawn from. A release
    // park_release or park_reserved was handed (a removed link, a creator endpoint's context)
    // runs its hook. Kept on the GRAPH, not per vertex, so an app-field or leaf vertex pays
    // nothing. Until collect() runs its size is peer-driven, hence parked_seam_count().
    //
    // Nothing appends without room: retire() reserves for its whole subtree first, and
    // reserve_park holds room for a later park_reserved, so the array always keeps capacity for
    // `size() + park_tail_.reserved` (#1778, #2117). It is drained by `park_tail_t`, at the
    // other end of the class, so the drain runs before any other member is destroyed.
    //
    // Its source is chosen in ONE place, the constructor's initializer, and it grows in ONE
    // place, `park_room`, never past `kParkEntries`; collect() is where it shrinks. A seam entry is
    // freed into that same source, so a park given a source other than the table source would have
    // to free its seams into the table source instead.
    /** @brief One parked entry and the epoch it was parked at. */
    struct parked_t {
        /** @brief A release to run, or `{seam, nullptr}` for a value seam to free. */
        retired_callback_t release;
        std::uint32_t epoch = 0; /**< @brief Ripe once every participant is past this. */
    };
    /**
     * @brief Make room in the park for every entry parked or reserved plus @p n more: the one
     *        place the park grows, drawing from the source the constructor gave it. Under
     *        `map_mutex_` (unique).
     * @retval false The source refused; the park is unchanged.
     */
    [[nodiscard]] bool park_room(std::size_t n) noexcept;
    /** @brief Free one parked entry into @p src: run its release, or free its seam. */
    static void free_parked(mem::block_source_t& src, const retired_callback_t& e) noexcept {
        if (e.release != nullptr)
            e.release(e.ctx);
        else
            mem::drop_in(src, static_cast<value_handlers_t*>(e.ctx));
    }
    mem::block_array_t<parked_t> park_; /**< @brief The parked entries, oldest first. */

    // The node-scoped vertex index (RFC-0024 §6.4) — the ONE new structure a bound path
    // needs, named honestly. The "vertex map" is a Composite tree of pointer-stable vertices
    // (each parent's `vertex_t::children_t`) with no dense index, so an element's u32 index has no
    // meaning until one exists. This is it: one slot appended per vertex_t ALLOCATION (slot 0 =
    // roots_, placeholders included), under the same unique map_mutex_ hold that links the node
    // into the tree, so slot order is allocation order and the mapping is a bijection forever.
    //
    // It is NOT a route table: its size tracks the graph, not the traffic, so it does not
    // reintroduce the per-flow state a bound path exists to avoid. 4 B/vertex on rv32, 8 on a
    // host — the figure RFC-0024 §4.4's RAM floor already charges. Appending per allocation
    // rather than per REGISTRATION is what keeps it a bijection: a retired vertex is revived
    // by a second fill() of the same object, which must not mint a second slot.
    //
    // Session identity anchors (@ref register_session_anchor, #1223) append here on the same
    // terms and for the same reason — an anchor is allocated once and revived in place, so a
    // slot handed out for one names that allocation forever. The one structural exception is
    // `anchor_root()` itself, which takes NO slot: it is a private parent, never registered,
    // never filled and never mintable, so the property this container actually owes RFC-0024
    // — "every vertex a mint may be asked for has exactly one immovable slot" — is untouched.
    //
    // CHUNKED, not a flat array, and the difference is the whole charged cost. A flat array
    // grows geometrically, so between two doublings it holds up to TWICE the pointers it
    // needs: measured on the 512-vertex heap probe (bench_forward_heap `zeroheap vertex`) a
    // vector cost 15 B/vertex live where the RFC charges 8 — the slack, not the slot, was
    // most of it. Fixed-size chunks make live bytes track the vertex count instead of the
    // last doubling: 8 B/vertex, exactly the pointer §6.4 prices. Indexing stays O(1) and
    // elements never move, which is all the deref needs.
    //
    // Its chunks and directory draw from the table source (#1778), and growth is split from
    // the append: `reserve_next` is the one failable step, taken BEFORE the vertex is
    // allocated, so `push_back` cannot fail and a refused creation leaves nothing behind.
    //
    // LOCK-FREE TO READ (#1939, the ADR-0063 pattern): appends stay under the unique
    // `map_mutex_` hold that links the vertex in, and a reader takes nothing. The size is
    // published with a release store AFTER the slot it covers is written, so a reader that
    // acquires `size()` and indexes below it reads a written slot. Nothing it can reach is
    // ever freed while the graph lives: chunks never move, and a directory that grows is
    // copied into a larger one and the old one is KEPT (chained, released by the destructor)
    // rather than freed, so a reader still standing on it reads the same chunk pointers.
    // Vertices are insert-only, so this needs no reclamation scheme; the retired directories
    // cost at most the size of the live one, which is one pointer per 64 vertices.
    class vertex_index_t {
       public:
        /** @brief Slots per chunk — 512 B of pointers on a 64-bit host. */
        static constexpr std::size_t kChunk = 64;
        /** @brief An empty index drawing from @p src. */
        explicit vertex_index_t(mem::block_source_t& src) noexcept : src_(&src) {}
        vertex_index_t(const vertex_index_t&) = delete;
        vertex_index_t& operator=(const vertex_index_t&) = delete;
        /** @brief Returns every chunk, then every directory, live and retired. */
        ~vertex_index_t() {
            dir_t* d = dir_.load(std::memory_order_relaxed);
            for (std::size_t i = 0; i < chunks_; ++i)
                src_->release(d->chunks()[i], kChunk * sizeof(vertex_t*), alignof(vertex_t*));
            while (d != nullptr) {
                dir_t* const prev = d->prev;
                src_->release(d, dir_t::bytes(d->cap), alignof(dir_t));
                d = prev;
            }
        }
        /** @brief Slots appended so far; an acquire, so every slot below it is readable. */
        [[nodiscard]] std::size_t size() const noexcept {
            return n_.load(std::memory_order_acquire);
        }
        /** @brief Slot @p i (`i < size()`, read before this). */
        [[nodiscard]] vertex_t* operator[](std::size_t i) const noexcept {
            return dir_.load(std::memory_order_acquire)->chunks()[i / kChunk][i % kChunk];
        }
        /** @brief Make room for one more slot. @retval false The source refused. */
        [[nodiscard]] bool reserve_next() noexcept {
            if (n_.load(std::memory_order_relaxed) < chunks_ * kChunk) return true;
            // The chunk first, then the directory, which grows by doubling into a fresh block
            // (an exact `chunks_ + 1` regrew it on every chunk); a refused directory gives the
            // chunk back.
            void* const c = src_->try_alloc(kChunk * sizeof(vertex_t*), alignof(vertex_t*));
            if (c == nullptr) return false;
            dir_t* d = dir_.load(std::memory_order_relaxed);
            if (d == nullptr || chunks_ == d->cap) {
                const std::size_t cap = d == nullptr ? 4 : 2 * d->cap;
                void* const raw = src_->try_alloc(dir_t::bytes(cap), alignof(dir_t));
                if (raw == nullptr) {
                    src_->release(c, kChunk * sizeof(vertex_t*), alignof(vertex_t*));
                    return false;
                }
                dir_t* const grown = ::new (raw) dir_t{.prev = d, .cap = cap};
                for (std::size_t i = 0; i < chunks_; ++i) grown->chunks()[i] = d->chunks()[i];
                dir_.store(grown, std::memory_order_release);
                d = grown;
            }
            d->chunks()[chunks_++] = static_cast<vertex_t**>(c);
            return true;
        }
        /** @brief Append @p v into the room `reserve_next` made, then publish it. */
        void push_back(vertex_t* v) noexcept {
            const std::size_t n = n_.load(std::memory_order_relaxed);
            dir_.load(std::memory_order_relaxed)->chunks()[n / kChunk][n % kChunk] = v;
            n_.store(n + 1, std::memory_order_release);
        }

       private:
        /** @brief A directory block: its header, then `cap` chunk pointers. */
        struct dir_t {
            dir_t* prev = nullptr; /**< @brief The directory this one replaced, kept alive. */
            std::size_t cap = 0;   /**< @brief Chunk pointers this block holds. */
            /** @brief Bytes of a block holding @p cap chunk pointers. */
            static constexpr std::size_t bytes(std::size_t cap) noexcept {
                return sizeof(dir_t) + cap * sizeof(vertex_t**);
            }
            /** @brief The chunk pointers, right after the header. */
            vertex_t*** chunks() noexcept { return reinterpret_cast<vertex_t***>(this + 1); }
        };
        static_assert(sizeof(dir_t) % alignof(vertex_t**) == 0);
        mem::block_source_t* src_;         /**< @brief Chunks and directories draw here. */
        std::atomic<dir_t*> dir_{nullptr}; /**< @brief The live directory. */
        std::size_t chunks_ = 0;           /**< @brief Chunks allocated (writer-only). */
        std::atomic<std::size_t> n_{0};    /**< @brief Slots published. */
    };
    vertex_index_t vertex_slots_;

    /**
     * @brief A fresh handler-less placeholder named @p record, linked under @p parent with its
     *        index slot appended and its slot memo stamped; null, with nothing changed, when
     *        the table source refuses the name, the slot, the vertex or the parent's child entry.
     *
     * The one creation both creating doors (the registration descent and
     * @ref register_session_anchor) share. Every draw comes from the injected table source,
     * the name's bytes included (#1991, #2672), and the failable steps run before anything is
     * linked in, so a refusal leaves the tree, the index and the name block as they were.
     * The slot memo is stamped before the link, so no reader ever sees it written.
     * Callers hold the unique `map_mutex_`.
     */
    [[nodiscard]] vertex_t* make_placeholder(vertex_t& parent,
                                             std::span<const std::byte> record) noexcept;

    // ---- DECLARED FIRST so it is DESTROYED LAST (#873 phase 1) -----------------------
    //
    // The graph's internal face of the one injected source for VALUE segments, and its
    // position in the object is a LIFETIME requirement, not a preference: a payload segment a
    // vertex retains still reclaims through `src_backend_` from inside `~graph_t`, when
    // `roots_`'s vertex tree is torn down. Members are destroyed in REVERSE declaration order,
    // so an adapter declared after `roots_` is already dead by then: a virtual call on a
    // destroyed object, caught by UBSan's `vptr` check across six tests. Declaring it first
    // inverts that and is robust by construction. Its pmr sibling `src_mr_` is gone (#1778):
    // no graph table draws through `std::pmr` any more.

    /** @brief The graph's OWN `mem_backend_t` over the injected source (#873 phase 1).
     *
     *         Constructed unconditionally and pointed at by `value_backend_` only when
     *         a non-default source was injected — a process-default graph keeps
     *         @ref mem::heap_backend so its value path is provably the pre-#873 one, down
     *         to the ADR-0047 §2 devirtualized `HEAP` reclaim arm. Held BY VALUE: it is
     *         three words, and making it optional would cost the same space plus a branch. */
    mem::source_backend_t src_backend_;

    mutable tr::shared_mutex_t map_mutex_;
    /**
     * @brief How many threads are blocked waiting to take `map_mutex_` exclusively (#2846).
     *
     * Every exclusive hold goes through `lock_map_exclusive`, which counts itself here while
     * it waits. A subtree walk (`:children`, the composed read, @ref for_each_vertex,
     * @ref expire_subscriptions) takes
     * its hold through `lock_map_walk`, which takes none while the count is set (#2900), and
     * reads it again after each node; seeing a writer, the walk drops what it built and
     * answers `BACKPRESSURE`. So no walk joins the read phase a writer is waiting out, and
     * that phase drains: the writer waits about one node visit per walk already inside,
     * however many walks retry. The lock itself stays reader-preferring: a writer-preferring
     * one would deadlock a resolver that re-enters a shared hold. Relaxed throughout: the
     * count is a liveness hint, never a guard of data.
     */
    mutable std::atomic<std::uint32_t> map_writers_waiting_{0};
    /**
     * @brief The next subscriber-entry generation (RFC-0030 §9.7), one counter for the whole
     *        graph: every admitted edge with a cold half takes the next value, so no two
     *        entries a slot has held share one.
     *
     * It wraps rather than saturates, skipping 0, which means "no generation". A saturated
     * graph-wide counter would hand every later entry the same generation forever, while a
     * wrap lets an identity held across 2^32 admissions on this graph name a later entry in
     * the same slot. Relaxed: the value is an identity, and the slot verb that publishes the
     * entry orders it.
     */
    std::atomic<std::uint32_t> entry_gen_{1};
    /** @brief The next entry generation: never 0. */
    [[nodiscard]] std::uint32_t mint_entry_generation() noexcept {
        std::uint32_t g = entry_gen_.fetch_add(1, std::memory_order_relaxed);
        if (g == 0) g = entry_gen_.fetch_add(1, std::memory_order_relaxed);
        return g;
    }
    /** @brief Take `map_mutex_` exclusively, counted in `map_writers_waiting_` while it
     *         waits (#2846). Every unique hold of the map lock is taken here. */
    [[nodiscard]] std::unique_lock<tr::shared_mutex_t> lock_map_exclusive() const;
    /** @brief True while some thread waits in `lock_map_exclusive`: a subtree walk yields
     *         (#2846). One relaxed load. */
    [[nodiscard]] bool map_writer_waiting() const noexcept {
        return map_writers_waiting_.load(std::memory_order_relaxed) != 0;
    }
    /** @brief A subtree walk's shared hold of `map_mutex_`, or none while a writer waits
     *         (#2900): the walk answers `BACKPRESSURE` on an empty lock without ever having
     *         joined the read phase, so walks retrying back to back cannot keep it open. */
    [[nodiscard]] std::shared_lock<tr::shared_mutex_t> lock_map_walk() const {
        if (map_writer_waiting()) return {};
        return std::shared_lock{map_mutex_};
    }
    // The Composite vertex tree's root (ADR-0057): an unregistered structural node whose
    // children container (`vertex_t::children_t`) owns every top-level vertex, each child
    // its own block, recursively. INSERT-ONLY (mutation under a unique map_mutex_ hold):
    // vertices are added, never erased. find() hands out a raw vertex_t* that callers
    // hold PAST the map lock; that is sound only because each vertex_t is pointer-stable
    // (owned by its parent's container, never moved) AND never destroyed while the graph
    // lives. Retirement (`retire_subtree`) keeps that: it reverts a vertex to an
    // unregistered placeholder in place and bumps `retire_gen_`, never detaching it from its
    // parent, so no outstanding handle dangles (the class #220 fixed). Registering the empty
    // key fills this node in place (the "root vertex" the flat map allowed).

    /** @brief The ADR-0060 byte-buffer seam the write-path copy-store draws its owned
     *         value @ref view::segment_t from (the flatten of a branch/field write,
     *         `graph_t::write_branch` and the field overload of `graph_t::write`), plus
     *         both folded READs' POINT headers (#831).
     *
     *         Since #873 phase 1 this is no longer injected either — it POINTS at
     *         @ref mem::heap_backend for a process-default graph and at the graph's own
     *         `src_backend_` wrapper over the injected source otherwise. Since phase 3 it is
     *         also where every READ-BACK encoder's segment comes from (published as
     *         @ref value_backend so the free functions in `graph.cpp` can name it), so the
     *         name is now narrower than the role: it is the graph's ONE segment seam, not
     *         only the write path's. On exhaustion
     *         it answers `nullptr` and the write BACKPRESSUREs (§3), never a silent heap
     *         fallback; thread-safety is the injected source's contract (§2), because a
     *         segment's reclaim self-routes on the last-ref thread. */
    mem::mem_backend_t* value_backend_ = &mem::heap_backend();
    /** @brief The two structural roots in ONE table-source block (#1778): the tree root and the
     *         session anchors' private root below. One owner keeps the pair at two words
     *         (its source and the block), so no member after it moves. */
    struct roots_t {
        vertex_t root;   /**< @brief The Composite tree's root. */
        vertex_t anchor; /**< @brief The session anchors' private root (#1223). */
        /** @brief Both roots, their children drawing from @p src. */
        explicit roots_t(mem::block_source_t& src) noexcept
            : root(role_t::STORED_VALUE, {}, handlers_t{}, src),
              anchor(role_t::STORED_VALUE, {}, handlers_t{}, src) {}
    };
    mem::block_ptr_t<roots_t> roots_;
    /** @brief The tree root. */
    [[nodiscard]] vertex_t* root() const noexcept { return &roots_->root; }
    /** @brief The anchors' private root. */
    [[nodiscard]] vertex_t* anchor_root() const noexcept { return &roots_->anchor; }
    // The session identity anchors' private structural root (#1223, ADR-0044 §Amendment
    // 2026-08-13). NOT reachable from roots_ — that is the whole design: an anchor gets a
    // vertex-map slot and a saturating generation without becoming an ADDRESS. `find` and
    // every `:children[]` listing walk from roots_, so they never see one; a bus mount's
    // members stay exactly what `enumerate_peers` synthesizes, and RFC-0020 §3's "MUST NOT
    // resolve the residual against its local graph" keeps its premise, because there is no
    // local graph node below the mount for a residual to land on.
    //
    // Anchors ARE ordinary vertices otherwise, which is what makes them useful: same
    // pointer-stable insert-only allocation, same vertex_slots_ append, same fill()/retire
    // revive-in-place, same saturating retire_gen_. Giving them a parent (rather than
    // leaving them free-floating) is what lets `retire` — which refuses a parentless vertex
    // — work on them unchanged.
    //
    // Anchor keys cannot collide with an addressable vertex's key: try_build_key stops at the
    // node whose parent is null, so an anchor's key is its own single NAME record, and the
    // router composes that record's content to contain `:` and `/` — two of the SEVEN
    // characters `path::valid_segment` rejects, so no registered address anywhere in this
    // graph can render the same bytes. That is what keeps retirement's sweep-set cleanup
    // (which is keyed by rendered key bytes) from ever touching a real vertex's entry.
    // (`anchor_root()`, the second half of `roots_` above.)
    // The device creation catalog (#82, ADR-0017): SPEC `type` -> factory. Populated at
    // setup (register_child_type) — configuration, per #1049's ruling, exactly like the
    // three sinks below. Looked up by string_view; drawn from the table source (#1778).
    //
    // It is a sorted table, so #1049's {fn, ctx} + slot mechanism does not reach it: there is
    // no pointer-sized word to publish, and the read walks entries an insert would be
    // moving. The lookup runs from a PEER's bytes (create_child) and is control-plane
    // cold — one vertex creation — so the arm that costs nothing where it lands is a lock,
    // and it is taken here rather than on any hot path. It buys a defined outcome for a
    // caller that violates the setup-only contract instead of a corrupted tree walk.
    mutable tr::shared_mutex_t child_types_mutex_;
    mem::sorted_map_t<mem::string_t, child_factory_t> child_types_;
    // The five CONFIGURATION sinks (#1049). Each is the ADR-0047 {fn, ctx} pair published
    // through a sink_slot_t — the mechanism #914 established for fwd_router_t's five, hoisted
    // to the layer-neutral `tr` namespace so L4 can hold one without naming the net plane.
    // The doctrine is setup-only and `set_hook` says so; the slot is
    // what makes a violation DEFINED (a skipped dispatch) rather than the use-after-free the
    // std::function predecessors had, since assigning a std::function destroys the old
    // target — freeing its captures while a reader is inside the call. An unset slot reads as
    // one relaxed load, which is what the null check on the plain member cost.
    tr::sink_slot_t<remote_delivery_fn_t> remote_sink_;  // read on the write hot path
    // The ACL gate reads `subject_lookup_` (#1781), so the disabled gate is one relaxed load.
    tr::sink_slot_t<subject_lookup_fn_t> subject_lookup_;       // read by the ACL gate
    tr::sink_slot_t<sub_observer_fn_t> subscription_observer_;  // read on subscribe/clear
    tr::sink_slot_t<wire_target_fn_t> wire_target_;             // read on a wire subscribe only
    tr::sink_slot_t<door_fn_t> door_;                           // read on a host-API miss only
    // The FIFTH (RFC-0010 Amendment 2): the net plane's `:stats` seam sampler, installed by
    // the router's constructor beside the other five it runs there. Read ONLY inside the
    // already-cold `:stats` field-read path, so it is off every hot path by construction —
    // its cost to a node that never reads the census is the three words it occupies.
    tr::sink_slot_t<stats_sampler_fn_t> stats_sampler_;  // read on a `:stats` read only
    // The routed-subscription hold (#1816): read only where a remote edge is admitted or
    // reclaimed, never on the write or delivery path.
    tr::sink_slot_t<link_hold_fn_t> link_hold_;
    /** @brief The slot of a seam this build closed out (`config_t::kSessionAdmission`,
     *         `config_t::kLastingNames`): it stores nothing and reads back as the uninstalled
     *         seam. */
    template <class Fn>
    struct no_session_slot_t {
        /** @brief Store nothing. */
        void set(Fn /*fn*/, void* /*ctx*/) noexcept {}
        /** @brief Read back as the uninstalled seam. */
        [[nodiscard]] typename tr::sink_slot_t<Fn>::snapshot_t get() const noexcept {
            return {nullptr, nullptr};
        }
    };
    // The session-admission seam (#1841): read where a session's edge is admitted and where
    // its departure evicts it, never on the write or delivery path — and zero bytes, with every
    // read folded away, in a build without `config_t::kSessionAdmission`.
    [[no_unique_address]] std::conditional_t<
        config_t::kSessionAdmission, tr::sink_slot_t<session_admission_fn_t>,
        no_session_slot_t<session_admission_fn_t>> session_admission_;
    // The link-name seam (#1941) the session seam names an edge's session through; present
    // exactly when that seam is.
    [[no_unique_address]] std::conditional_t<config_t::kSessionAdmission,
                                             tr::sink_slot_t<link_name_fn_t>,
                                             no_session_slot_t<link_name_fn_t>> link_name_;
    // The lasting-names seam (#3513): read where a permanent edge is admitted, where an append
    // looks for its duplicate, and on a `:subscribers` read; never on the write or delivery path.
    [[no_unique_address]] std::conditional_t<config_t::kLastingNames != 0,
                                             tr::sink_slot_t<peer_names_fn_t>,
                                             no_session_slot_t<peer_names_fn_t>> peer_names_;
    /** @brief The slot type behind the seam whose function type is @p Fn (#2239): a seam this
     *         build closed out has a slot that stores nothing. */
    template <class Fn>
    using seam_slot_t = std::conditional_t<
        (!config_t::kSessionAdmission &&
         (std::is_same_v<Fn, session_admission_fn_t> || std::is_same_v<Fn, link_name_fn_t>)) ||
            (config_t::kLastingNames == 0 && std::is_same_v<Fn, peer_names_fn_t>),
        no_session_slot_t<Fn>, tr::sink_slot_t<Fn>>;
    // The NODE's identity record, pre-serialized (#406, RFC-0011 §B): the complete
    // SETTINGS{kind,key} TLV, built once at install so every `:identity` read is a copy
    // of settled bytes rather than a re-emit — the "all vertices return byte-identical
    // records" invariant (§C.1) then holds by construction, not by discipline. Empty =
    // no keypair installed => SCHEMA_NOT_FOUND (§C.3). Configuration, per #1049.
    //
    // Guarded, and this is the member where that is not merely tidy (#1049): the identity
    // facet resolves ABOVE the READ gate so an unauthenticated peer can pin the key on first
    // use, so `read_identity` is reachable, by design, from a peer that has proved nothing.
    // The read tests emptiness and then MEMCPYs the buffer; install and clear both free the
    // old one. Straddling that with a reassignment is a remotely-reachable use-after-free,
    // and the read is cold (one identity read per peer per pin), so the lock costs nothing
    // anywhere that matters. Same reasoning as child_types_ above: a byte array has no
    // pointer-sized word for the slot mechanism to publish. Drawn from the table source
    // (#1778); install and clear SWAP under the lock and free after it, so no allocator call
    // runs inside this leaf.
    //
    // The reader copies these bytes out through a stack buffer and allocates only after
    // unlocking, so this mutex is a strict LEAF — acquired at three sites, holding nothing
    // else, calling no allocator. That is what keeps it free of a lock-ordering obligation
    // once #873 injects a `block_source_t` (whose `Sync` policy may take its own lock) at
    // the allocation site.
    mutable tr::shared_mutex_t identity_mutex_;
    mem::bytes_t identity_record_;
    /**
     * @brief The two test/bench instrumentation counters, present only when
     *        @ref default_config_t::kInstrumentCounters is bound `true` (#1664).
     *
     * Both this and `no_instrument_counters_t` expose the same four members, so the two
     * increment sites and the two accessors are written once and the lean build's calls
     * inline to nothing.
     */
    struct instrument_counters_t {
        // 64-bit on purpose (#1697): only a test or bench build binds this. The one MCU image
        // that does is the ESP delivery_bench example (#3185), which links the rv32 libatomic
        // call and never takes it on a timed leg; a shipped image never binds it.
        /** @brief Bubbling-walk instrumentation (RFC-0005) — see ancestor_walks(). */
        std::atomic<std::uint64_t> walks{0};
        /** @brief Canonical-fallback instrumentation (#830) — see target_canonical_resolves().
         *         Touched only when a target edge has no usable binding, so the bound leg
         *         pays nothing. */
        std::atomic<std::uint64_t> resolves{0};
        /** @brief Count one ancestor walk. */
        void tick_walk() noexcept { walks.fetch_add(1, std::memory_order_relaxed); }
        /** @brief Count one canonical-fallback resolve. */
        void tick_resolve() noexcept { resolves.fetch_add(1, std::memory_order_relaxed); }
        /** @brief Ancestor walks so far. */
        [[nodiscard]] std::uint64_t walk_count() const noexcept {
            return walks.load(std::memory_order_relaxed);
        }
        /** @brief Canonical-fallback resolves so far. */
        [[nodiscard]] std::uint64_t resolve_count() const noexcept {
            return resolves.load(std::memory_order_relaxed);
        }
    };
    /** @brief The closed-out stand-in: empty, so `[[no_unique_address]]` costs no bytes, and
     *         every member is a no-op that answers `0`. */
    struct no_instrument_counters_t {
        /** @brief Nothing to count. */
        void tick_walk() noexcept {}
        /** @brief Nothing to count. */
        void tick_resolve() noexcept {}
        /** @brief Always `0`: the counter is compiled out. */
        [[nodiscard]] static constexpr std::uint64_t walk_count() noexcept { return 0; }
        /** @brief Always `0`: the counter is compiled out. */
        [[nodiscard]] static constexpr std::uint64_t resolve_count() noexcept { return 0; }
    };
    /** @brief This build's counters — zero bytes and zero increments on a lean build. */
    [[no_unique_address]] mutable std::conditional_t<kInstrumentCounters, instrument_counters_t,
                                                     no_instrument_counters_t> instrument_;
    // Per-cause delivery-drop instrumentation — see delivery_drops(). Touched only on the
    // drop path, so the delivering path is byte-identical while nothing drops. Word-wide
    // storage behind the 64-bit snapshot (cpp/core/STYLE.md §Introspection clause 5, #1697): a
    // 64-bit atomic is a libatomic call on every rv32, the ESP32-C6 included, and costs 4 B of
    // alignment there. A 32-bit target wraps a cause after 2^32 drops; a 64-bit host is
    // unchanged.
    mutable std::atomic<std::size_t> drops_no_target_{0};
    mutable std::atomic<std::size_t> drops_denied_{0};
    mutable std::atomic<std::size_t> drops_oom_{0};
    mutable std::atomic<std::size_t> drops_truncated_{0};

    // The propagate-sweep selection sets (RFC-0008 §B), keyed on canonical PATH-payload
    // bytes and ORDERED so a subtree is a contiguous prefix range (a parent's key is a
    // byte-prefix of every descendant's — key_view_t::is_ancestor_of). `pending_` holds
    // the IF_NEWER vertices assigned since the last covering sweep (drained on sweep);
    // `unconditional_` holds every UNCONDITIONAL vertex (persistent membership, iterated
    // not drained). Both guarded by sweep_mutex_ — a distinct, coarse lock touched only
    // when a subscriber exists at/above a written vertex, so the idle write stays
    // lock-free. Snapshots are taken under it and delivered outside it (callbacks /
    // re-dispatch re-enter the graph), mirroring fan_out's discipline.
    //
    // Sorted tables of table-source keys since #1778, in leaves of at most 64 entries since
    // #1886: an insert or a single erase moves at most one leaf (a whole-array table moved the
    // tail, O(N) under this graph-wide lock on every marking assign), and the subtree range is
    // still one run in key order, found by binary search.
    key_set_t pending_;
    key_set_t unconditional_;
    tr::mutex_t sweep_mutex_;
    // pending_.size() mirrored as a relaxed atomic: the observed-write fast path
    // (clear_pending on every eager delivery) skips the key render + sweep lock while no
    // assign has marked anything — losing a race with a concurrent mark_pending leaves the
    // mark for the next sweep, an ordering the locked erase already permitted (ADR-0057).
    // The per-vertex pending-mark hint (`vertex_t` flag, #1712) is the finer gate in front of
    // it: an unmarked vertex skips the path even while OTHER vertices hold marks.
    // Word-wide, so its RMW is one `amoadd.w` on rv32imac (#1697). Every writer holds
    // sweep_mutex_, so on a core with no atomic RMW (ESP32-C3) a load + store would do in
    // place of the libatomic call. It stays an RMW: that spelling re-partitions graph.cpp's
    // inline budget (`snapshot_edges` +39 B on the symbol ratchet), and on the C3 the call
    // runs inside a section that already takes a mutex.
    std::atomic<std::size_t> pending_count_{0};
    /** @brief The #551 nothrow failable-block seam — and, since #873 phase 1, THE source:
     *         the one the constructor was handed, from which every other channel is built.
     *
     *         Defaults to `mem::default_root()` (the host slab pool, or the static arena on an MCU
     * build), so behaviour is byte-identical until a host injects a bounded source — except that
     * exhaustion is a `nullptr` return rather than the `-fno-exceptions` abort stub.
     *
     *         LAST on purpose: no hot path reads it, so declaring it here keeps
     *         every other member at the byte offset it had before this seam
     *         existed. A cold pointer inserted mid-object would shift `roots_` and
     *         everything after it, which is a layout change the forward-hop bench
     *         can see and nothing gains from.
     *
     *         The adapter built over this source — `src_backend_` — does NOT sit here for
     *         that reason: they are declared FIRST in the class (see the
     *         "DECLARED FIRST so they are DESTROYED LAST" block), because a retained payload
     *         segment reclaims through `src_backend_` while `roots_`'s vertex tree is torn
     *         down, and members die in reverse declaration order. Moving them down here to
     *         match this member's layout argument reintroduces the UBSan `vptr` lifetime
     *         bug that placement fixed.
     */
    mem::block_source_t* ctl_ = &mem::default_root();

    /** @brief The VALUE sub-pool (#1777): every published value and the graph-level DEFAULT
     *         receiver-ring admissions (RFC-0025 §4.6.1 clause 3) draw from it.
     *
     *         The root's value sub-pool on a default graph, and the injected root itself
     *         otherwise, so every graph-level byte still draws from the one store the host
     *         passed. It replaced `ring_`, which was an alias of `ctl_` (#1822, folded into
     *         #1777): rings draw from the derived layout like the values they hold. There is
     *         still no graph-level ring SEAM (#1581, 2026-09-29): divergence is per vertex,
     *         through @ref vertex_policy_t::ring_source (bound by `vertex_t::set_ring_source`)
     *         — receiver-pays, so a receiver that must not be affected by another's exhaustion
     *         brings its own source, and per-vertex isolation stays a tested property.
     *
     *         Declared beside `ctl_` for the reason that member documents — a cold pointer
     *         inserted mid-object shifts `roots_` and every hot member after it. */
    mem::block_source_t* values_ = &mem::default_root();

    /** @brief The TABLE sub-pool (#1777): registration, the control-plane containers, a branch
     *         write's failable scratch and a local read's walk tables draw from it. The root's
     *         table sub-pool on a default graph, the injected root otherwise. Declared beside
     *         `ctl_` for the reason that member documents. */
    mem::block_source_t* tables_ = &mem::default_root();

    /** @brief The @ref set_vertex_ceiling bound, charged against `vertex_slots_.size()` (#1314).
     *
     * Atomic rather than map-lock state: the charge is read on the creation path, which already
     * holds the unique map lock, but the deployer sizes and observes it from anywhere. Declared
     * beside `ctl_` for the reason that member documents — a cold word inserted mid-object shifts
     * `roots_` and every hot member after it. */
    std::atomic<std::size_t> vertex_ceiling_{kNoVertexCeiling};
    /** @brief Creations the ceiling refused — the evidence the bound bit (#838's count-then-act).
     *         Word-wide for the reason the delivery-drop counters are (#1697). */
    mutable std::atomic<std::size_t> vertex_ceiling_refusals_{0};
    /** @brief @ref subscription_refreshes's counter. */
    std::atomic<std::size_t> subscription_refreshes_{0};

    // ---- #1071: the per-link departure index. LAST, beside `ctl_`, and for the same
    // reason that member documents: no hot path reads it, so declaring it here keeps
    // `roots_`, `vertex_slots_` and every other member at the byte offset it had before this
    // index existed. Declared mid-object instead, it shifted those offsets and
    // `graph_t::fan_out` grew 48 B of wider displacement encodings — a codegen change on the
    // DELIVERY path, which the symbol ratchet caught and which nothing here gains from.
    /**
     * @brief Which vertices hold a subscriber edge for a given link name (#1071) — the index
     *        behind the link doors above and the two evictions. Its design, its carry and its
     *        locking are documented on the type (`link_index.hpp`, #1710).
     *
     * Every table it keeps draws from the graph's table source (#1778).
     */
    link_index_t link_index_{*tables_};

    /**
     * @brief An insert-only, immortal declaration list that OWNS its nodes (#1778): ONE node
     *        per vertex address that ever declared (#2032), the atomic head readers walk, and
     *        the source every node came from.
     *
     * **One node per address, so the list is bounded by population.** The vertex map is
     * insert-only and pointer-stable (ADR-0057), so a node is keyed by its vertex address. A
     * re-registration at an address that already has a node republishes INTO that node — each
     * node type says how its readers stay untorn — rather than prepending another. (Before
     * #2032 every declaring registration prepended one: churn at one path grew the list, and the
     * gate's walk, without limit while the vertex count stayed flat.)
     *
     * **Never unlinked, so the walk is lock-free.** Nodes are linked in under the unique map lock
     * and freed only by this list's destructor: a reader walks with no lock, and a node it is
     * reading is never recycled under it. Retirement does not unlink either — it clears the
     * vertex's flag bit, which is what stops a reader looking at all.
     *
     * Owning through its own destructor is what keeps `graph_t` without a user-provided one.
     * (It measured: an out-of-line `~graph_t` re-partitioned GCC's inline budget in this TU and
     * grew `dispatch_edge_remote` by 32 B — the #1223/#1250 hazard, caught by the symbol
     * ratchet.)
     */
    template <class N>
    struct immortal_list_t {
        std::atomic<N*> head{nullptr};      /**< @brief Newest node first. */
        mem::block_source_t* src = nullptr; /**< @brief Where every node came from. */
        /** @brief An empty list. */
        immortal_list_t() noexcept = default;
        immortal_list_t(const immortal_list_t&) = delete;
        immortal_list_t& operator=(const immortal_list_t&) = delete;
        /** @brief Frees every node. */
        ~immortal_list_t() {
            for (N* n = head.load(std::memory_order_relaxed); n != nullptr;) {
                N* const next = n->next;
                if constexpr (requires { n->release_storage(*src); }) n->release_storage(*src);
                mem::drop_in(*src, n);
                n = next;
            }
        }
        /** @brief @p v's node, or null when it never declared. Lock-free. */
        [[nodiscard]] N* find(const vertex_t* v) const noexcept {
            for (N* n = head.load(std::memory_order_acquire); n != nullptr; n = n->next)
                if (n->v == v) return n;
            return nullptr;
        }
        /** @brief @p v's node, made empty and linked in when it has none. Under the unique map
         *         lock. A whole-list walk, so a registration costs O(declaring addresses) — the
         *         same walk a gated write makes, over the handful of addresses that declare.
         *         @retval nullptr The source refused the node; nothing was linked. */
        [[nodiscard]] N* find_or_make(const vertex_t* v) noexcept {
            if (N* const n = find(v)) return n;
            N* const n = mem::make_in<N>(*src);
            if (n == nullptr) return nullptr;
            n->v = v;
            n->next = head.load(std::memory_order_relaxed);
            head.store(n, std::memory_order_release);
            return n;
        }
    };

    /**
     * @brief One grow-only table-source block a `:schema` catalog latch side points at: one
     *        declaration encoded as 32-bit words, rewritten in place while it is big enough.
     *
     * The words: the catalog length in bytes, then the catalog packed four bytes to a word.
     * Every word is an atomic, written and read relaxed under the node's latch. A block too
     * small for a new declaration is SUPERSEDED rather than freed, since a reader may still
     * hold it: it stays on its successor's chain until the node is destroyed. A successor is at
     * least twice its predecessor's size, so a side's chain holds fewer words than its live
     * block — bounded by the largest declaration the address ever made, never by how often it
     * made one.
     */
    struct catalog_block_t {
        std::size_t words = 0;                      /**< @brief Its capacity, fixed at birth. */
        std::atomic<std::uint32_t>* word = nullptr; /**< @brief The words, after this header. */
        catalog_block_t* superseded = nullptr;      /**< @brief The block this one replaced. */
    };

    /** @brief One side of a catalog latch: the block it reads. Stored with release once the
     *         block is built and loaded with acquire, so a reader that meets a new block also
     *         meets its construction, whichever side it is reading. */
    struct catalog_side_t {
        std::atomic<catalog_block_t*> block{nullptr}; /**< @brief The side's block, or null. */
    };

    /**
     * @brief One vertex address's declared `:schema` catalog (RFC-0014 Am. 3), as a node of
     *        `%schema_catalogs_`.
     *
     * Published through the same two-sided `tr::seq_latch_t` as the admission hooks (#2032):
     * a re-registration rewrites the inactive side's block in place, or grows it, and points
     * readers at it. A reader copies the catalog out inside one latch read, so it sees one
     * declaration whole and never a mix of two — lock-free under every slot and guard binding,
     * with no reference count and nothing freed while the graph lives.
     */
    struct schema_catalog_node_t {
        const vertex_t* v = nullptr;           /**< @brief The declaring vertex. */
        tr::seq_latch_t<catalog_side_t> decl;  /**< @brief Its current declaration. */
        schema_catalog_node_t* next = nullptr; /**< @brief The previously linked node. */

        /** @brief Publish @p catalog, growing the inactive side's block from @p src when it is
         *         too small. Under the unique map lock.
         *         @retval false @p src refused a larger block; the declaration is unchanged. */
        [[nodiscard]] bool publish(mem::block_source_t& src, std::span<const std::byte> catalog);
        /** @brief Copy the current declaration's catalog into @p out, replacing its contents.
         *         Lock-free. @retval false @p out's source refused the bytes. */
        [[nodiscard]] bool copy_catalog(mem::bytes_t& out) const noexcept;
        /** @brief Return every block either side ever held to @p src. Only when no reader can
         *         remain: the owning list's destructor. */
        void release_storage(mem::block_source_t& src) noexcept;
    };

    /**
     * @brief The `:schema` catalog declarations (RFC-0014 Amendment 3) of every vertex address
     *        that ever declared one.
     *
     * **Why the catalog is here and not on the vertex.** The declaration is control-plane data
     * on a handful of control vertices, and every candidate per-vertex home charges the
     * vertices that declare nothing: the value-seam block is allocated for any vertex with a
     * seam (a bus link's `on_children` identity vertex, every handler), the app-field group
     * for every owner-declared field table, and `vertex_ext_t` for all of them. Measured, a
     * `std::vector` on the seam block is **+16 B on every handler-bearing vertex** — the
     * `reg_escape` memory probe catches it — for a feature those vertices do not use. That is
     * exactly the trade ADR-0058 made when it split the seam block out of `vertex_t`, applied
     * one level further, so it is made the same way.
     *
     * **What it costs the rest of the graph:** two members here, and one relaxed flag-bit test
     * on a `:schema` read. A node that declares nothing allocates nothing and never walks.
     */
    immortal_list_t<schema_catalog_node_t> schema_catalogs_;

    /** @brief One vertex address's intent document (RFC-0010 Amendment 5, #2107), as a node of
     *         `%intent_documents_`. `doc` is a BORROWED view, empty once cleared, guarded by
     *         the vertex's stripe lock (`vertex_stripe_of(v)`). */
    struct intent_document_node_t {
        const vertex_t* v = nullptr;            /**< @brief The installing vertex. */
        std::string_view doc;                   /**< @brief The installed bytes, or empty. */
        intent_document_node_t* next = nullptr; /**< @brief The previously linked node. */
    };

    /**
     * @brief The intent documents (RFC-0010 Amendment 5) of every vertex address that ever
     *        installed one.
     *
     * **Why it is here and not on the vertex**, the argument `%schema_catalogs_` makes: every
     * per-vertex home charges the vertices that install none. On the app-field group it was
     * +16 B on every vertex with a field table (the `vertex_app5` memory probes). Here a vertex
     * without a document pays nothing, and a `:schema` read of one walks this list, which is
     * empty unless a document was ever installed. A vertex with a document pays one node.
     * Retirement empties the node, so the next occupant at the address inherits nothing.
     */
    immortal_list_t<intent_document_node_t> intent_documents_;

    /** @brief Set @p v's document to @p doc (empty clears it). Call with `map_mutex_` held
     *         UNIQUE. @retval false The table source refused the node; nothing changed. */
    [[nodiscard]] bool store_intent_document(const vertex_t* v, std::string_view doc) noexcept;

    /** @brief Append @p v's document, if it has one, to @p out as `NAME "doc"` → `VALUE`,
     *         copied under @p v's stripe lock. @retval false @p out's source refused. */
    [[nodiscard]] bool emit_intent_document(const vertex_t* v, mem::bytes_t& out) const noexcept;

    /** @brief Publish @p catalog as @p v's declaration and set its flag. Call with `map_mutex_`
     *         held UNIQUE (the registration hold). An empty catalog is ignored.
     *         @retval false The table source refused a block or the node; the previous
     *         declaration, if any, still stands. */
    [[nodiscard]] bool declare_schema_catalog(vertex_t* v, std::span<const std::byte> catalog);

    /** @brief Copy @p v's declared `:schema` catalog into @p out (empty unless it declared
     *         one). Lock-free, and behind the flag bit: a vertex that declared nothing, or a
     *         previous occupant's node, answers empty.
     *         @retval false @p out's source refused the bytes. */
    [[nodiscard]] bool declared_catalog(const vertex_t* v, mem::bytes_t& out) const noexcept;

    /** @brief Stage the children of @p v's `:schema` protocol-part `SETTINGS` into @p out: the
     *         declared catalog (RFC-0014 Amendment 3), then — on a HANDLER registered
     *         `deliver_written = false` — `NAME "deliver_written" VALUE <u8 0>` (RFC-0008
     *         Amendment 3, #2208). Empty for every other vertex.
     *  @retval false The table source refused the staging; @p out is partial. */
    [[nodiscard]] bool schema_protocol_part(const vertex_t* v, mem::bytes_t& out) const noexcept;

    /**
     * @brief A @ref hook_t held as two atomic words, so a reader can copy it out while the
     *        writer republishes the node it lives in (#2032).
     *
     * Every access is RELAXED: the ordering is the owning node's latch, never the words'.
     */
    template <class H>
    struct atomic_hook_t {
        std::atomic<typename H::fn_t> fn{nullptr}; /**< @brief The function half. */
        std::atomic<void*> ctx{nullptr};           /**< @brief The context half. */
        /** @brief The hook, copied out. */
        [[nodiscard]] H load() const noexcept {
            return H{fn.load(std::memory_order_relaxed), ctx.load(std::memory_order_relaxed)};
        }
        /** @brief Overwrite the hook. Only the latch's writer calls this. */
        void store(const H& h) noexcept {
            fn.store(h.fn, std::memory_order_relaxed);
            ctx.store(h.ctx, std::memory_order_relaxed);
        }
    };

    /** @brief The creation-hook slot of a build without `config_t::kCreationHooks`: it holds
     *         nothing, a store stores nothing, and it loads as the empty hook. */
    struct no_creation_hook_t {
        /** @brief Load as the empty hook. */
        [[nodiscard]] static creation_hook_t load() noexcept { return {}; }
        /** @brief Store nothing. */
        static void store(const creation_hook_t& /*hook*/) noexcept {}
    };
    /** @brief What an admission node holds for the creation hook: the hook itself when the
     *         build allows one, else an empty type that costs the node no bytes. */
    using creation_slot_t = std::conditional_t<config_t::kCreationHooks,
                                               atomic_hook_t<creation_hook_t>, no_creation_hook_t>;

    /** @brief One vertex's owner hooks that ride an admission node, as plain values — what a
     *         writer publishes into one. */
    struct admission_hooks_t {
        admit_hook_t on_admit;                     /**< @brief Value-plane pre-store filter. */
        app_field_admit_hook_t on_app_field_admit; /**< @brief App-field pre-store filter. */
        app_field_read_hook_t on_app_field_read;   /**< @brief App-field read seam (#1878). */
        creation_hook_t on_create;                 /**< @brief Creation hook (RFC-0030). */
    };

    /**
     * @brief One vertex address's ADMISSION filters (`handlers_t::on_admit` and
     *        `handlers_t::on_app_field_admit`), as a node of `%admissions_`, published
     *        through a two-sided `tr::seq_latch_t` (#2032).
     *
     * The hooks are fixed-size two-word values, so a re-registration rewrites them IN PLACE
     * and nothing is ever reclaimed — the ADR-0063 discipline. The latch is what stops a reader
     * copying a hook's `fn` from one registration and its `ctx` from the next, and its two
     * sides are what keep that read lock-free: see `seq_latch.hpp`.
     */
    struct admission_node_t {
        /** @brief One side of the latch: every hook the node carries. */
        struct side_t {
            atomic_hook_t<admit_hook_t> on_admit; /**< @brief The value plane's pre-store filter. */
            /** @brief The app-field plane's pre-store filter. */
            atomic_hook_t<app_field_admit_hook_t> on_app_field_admit;
            /** @brief The app-field plane's on-demand read seam (#1878). Not a filter, but owner
             *         control-plane data on the few vertices that install it, so it rides this
             *         node for the reason `%admissions_` states. */
            atomic_hook_t<app_field_read_hook_t> on_app_field_read;
            /** @brief The creation hook (RFC-0030 §7.2). Not a filter either, and it rides this
             *         node for the same reason. Zero bytes in a build without
             *         `config_t::kCreationHooks`. */
            [[no_unique_address]] creation_slot_t on_create{};
        };
        const vertex_t* v = nullptr;      /**< @brief The declaring vertex. */
        tr::seq_latch_t<side_t> hooks;    /**< @brief The current registration's hooks. */
        admission_node_t* next = nullptr; /**< @brief The previously linked node. */

        /** @brief Copy out the current registration's hook @p m — one untorn latch read. */
        template <class M>
        [[nodiscard]] auto read(M side_t::*m) const noexcept {
            return hooks.read([m](const side_t& side) { return (side.*m).load(); });
        }
        /** @brief Every hook of the current registration, plainly. Writer side only: under the
         *         unique map lock nothing else publishes, so no latch read is needed. */
        [[nodiscard]] admission_hooks_t current() noexcept {
            const side_t& c = hooks.current();
            return {c.on_admit.load(), c.on_app_field_admit.load(), c.on_app_field_read.load(),
                    c.on_create.load()};
        }
        /** @brief Publish @p h as the current registration's hooks. Under the unique map lock. */
        void publish(const admission_hooks_t& h) noexcept {
            (void)hooks.publish([&h](side_t& side) {
                side.on_admit.store(h.on_admit);
                side.on_app_field_admit.store(h.on_app_field_admit);
                side.on_app_field_read.store(h.on_app_field_read);
                side.on_create.store(h.on_create);
                return true;
            });
        }
    };

    /**
     * @brief The ADMISSION declarations — the pre-store filters of every vertex address that
     *        ever installed one.
     *
     * **Why the filters are here and not on the vertex**, which is the same question
     * `%schema_catalogs_` answers and the same answer, measured the same way. A filter is
     * control-plane data on the few vertices that defend an invariant; every per-vertex home
     * charges the vertices that install none. Two `std::function`s on the value-seam block cost
     * **+64 B on every seam-bearing vertex** (the `reg_escape` memory probe caught exactly
     * that), and one on the app-field group costs +32 B on every vertex that declares a field
     * (the `vertex_app5` probes caught that); as @ref hook_t pairs since RFC-0028 slice 7 it
     * would be half that, and half is still not nothing. Neither population is the one using the
     * feature. Off-vertex, a vertex that installs no filter pays one flag bit and nothing else, and
     * a vertex address that installs one pays a single node here, however often it re-registers.
     */
    immortal_list_t<admission_node_t> admissions_;

    /** @brief Publish @p h's two admission filters and its app-field read seam as @p v's hooks
     *         and set its flag. Call with `map_mutex_` held UNIQUE (the registration hold). A
     *         declaration with none of the three set is ignored.
     *         @retval false The table source refused the node. */
    [[nodiscard]] bool declare_admission(vertex_t* v, const handlers_t& h);

    /** @brief @p v's admission node, or null when it has none. Lock-free; one flag test for
     *         the vertices without one. */
    [[nodiscard]] const admission_node_t* admission_for(const vertex_t* v) const noexcept;

    /** @brief @p v's admission hook @p m, or the empty hook when it installed no admission
     *         hook — one flag test for the vertices without one, else one latch read. */
    template <class M>
    [[nodiscard]] auto admission_hook(const vertex_t* v,
                                      M admission_node_t::side_t::*m) const noexcept {
        const admission_node_t* const n = admission_for(v);
        return n != nullptr ? n->read(m) : decltype(n->read(m)){};
    }

    /** @brief @p v's app-field read seam (`handlers_t::on_app_field_read`, #1878), or an empty
     *         hook when it installed none — one flag test for the vertices without one. */
    [[nodiscard]] app_field_read_hook_t app_field_reader(const vertex_t* v) const noexcept;

    /** @brief @p v's creation hook (RFC-0030 §7.2), or an empty hook when it carries none —
     *         one flag test for the vertices without one, and always empty in a build without
     *         `config_t::kCreationHooks`. */
    [[nodiscard]] creation_hook_t creation_hook_for(const vertex_t* v) const noexcept;

    // The reclaim-refusal counters behind reclaim_refusals() (#2117). Here at the end, so they
    // move no member the write and fan-out paths address; touched only on a refusal. Word-wide
    // and relaxed (cpp/core/STYLE.md §Introspection clause 5): the unsubscribe and retire refusals
    // are counted outside the map lock.
    std::atomic<std::size_t> refused_release_{0}; /**< @brief See `release_refused`. */
    std::atomic<std::size_t> refused_park_{0};    /**< @brief See `park_refused`. */
    std::atomic<std::size_t> refused_retire_{0};  /**< @brief See `retire_refused`. */

    /**
     * @brief Every vertex's NAME record, as bump-carved chunks drawn from `tables_` (#2672):
     *        the bytes `vertex_t::name()` references, so a vertex holds 8 B (rv32) of name
     *        reference instead of a 24 B inline key.
     *
     * **Kept until the graph goes, and that is safe because a name never changes or leaves.**
     * The vertex map is insert-only and a retire re-virginizes a vertex in place, keeping its
     * name (ADR-0057), so no name is ever reclaimed before teardown: there is nothing to
     * reclaim, no pin, and a lock-free reader sees immutable bytes for the graph's whole life.
     * The one take-back is a refused creation's, rewound by `give_back` before anything saw it.
     *
     * The same canonical bytes the vertex held inline before, stored elsewhere: not a second
     * naming mechanism (#1681). Written only under the unique map lock.
     *
     * Declared here, at the end and before `park_tail_`: it moves no member the hot paths
     * address, and it outlives the park drain. The vertex tree is destroyed after it, which is
     * sound because a vertex's destructor and every member destroyed after this one read no
     * name. Owning through its own destructor keeps `graph_t` without a user-provided one (the
     * reason `immortal_list_t` gives).
     */
    struct name_block_t {
        /** @brief The bytes a chunk carves, when one record does not need more. */
        static constexpr std::size_t kChunkBytes = 128;
        /** @brief A chunk's header; its records follow it. */
        struct chunk_t {
            chunk_t* prev;     /**< @brief The chunk carved before this one. */
            std::size_t bytes; /**< @brief The whole block, header included. */
        };
        mem::block_source_t* src; /**< @brief Where every chunk comes from. */
        chunk_t* head = nullptr;  /**< @brief The chunk being carved, newest first. */
        std::byte* cur = nullptr; /**< @brief The next free byte of `head`. */
        /** @brief An empty block drawing from @p from. */
        explicit name_block_t(mem::block_source_t* from) noexcept : src(from) {}
        name_block_t(const name_block_t&) = delete;
        name_block_t& operator=(const name_block_t&) = delete;
        /** @brief Every chunk goes back to `src`. */
        ~name_block_t() {
            for (chunk_t* c = head; c != nullptr;) {
                chunk_t* const prev = c->prev;
                src->release(c, c->bytes, alignof(chunk_t));
                c = prev;
            }
        }
        /** @brief A copy of @p rec that lives as long as this block, carved from the current
         *         chunk or a new one drawn from `src`; null when `src` refuses that chunk. */
        [[nodiscard]] const std::byte* try_copy(std::span<const std::byte> rec) noexcept {
            const std::byte* const end =
                head == nullptr ? nullptr : reinterpret_cast<std::byte*>(head) + head->bytes;
            // A record that does not fit wastes the rest of the chunk. The waste is bounded:
            // less than that one record per chunk, so under 256 B (a packed record's ceiling).
            if (head == nullptr || static_cast<std::size_t>(end - cur) < rec.size()) {
                const std::size_t bytes = std::max(kChunkBytes, sizeof(chunk_t) + rec.size());
                void* const blk = src->try_alloc(bytes, alignof(chunk_t));
                if (blk == nullptr) return nullptr;
                head = ::new (blk) chunk_t{head, bytes};
                cur = reinterpret_cast<std::byte*>(head + 1);
            }
            std::byte* const at = cur;
            if (!rec.empty()) std::memcpy(at, rec.data(), rec.size());
            cur += rec.size();
            return at;
        }
        /** @brief Take back the record `try_copy` just returned at @p at, @p n bytes long:
         *         a refused creation's, which nothing has seen. The chunk it may have drawn
         *         stays for the next record. */
        void give_back(const std::byte* at, std::size_t n) noexcept {
            if (at + n == cur) cur -= n;
        }
    };
    name_block_t names_{tables_};

    /**
     * @brief The graph's own end of `park_`: the reservation count, and the drain that runs
     *        before any other member goes.
     *
     * Declared LAST, so it destructs FIRST: a release still parked when the graph goes runs
     * against a graph that is still whole, and a seam goes back to a source that is still
     * alive. The park's array itself stays where the seam park always was, so no member the
     * write and fan-out paths address moves (#2118).
     */
    struct park_tail_t {
        mem::block_array_t<parked_t>* park; /**< @brief The park it drains. */
        /** @brief Entries @ref reserve_park holds room for. Guarded by `map_mutex_`. */
        std::size_t reserved = 0;
        /** @brief Frees every entry still parked. Every reservation must have been parked
         *         or given back by now: an owner that outlives its graph is a bug. */
        ~park_tail_t() {
            assert(reserved == 0 && "graph destroyed with a park reservation outstanding");
            for (const parked_t& e : *park) free_parked(park->source(), e.release);
            park->clear();
        }
    };
    park_tail_t park_tail_{&park_}; /**< @brief See `park_tail_t`. */
};

namespace detail_qsbr {

/**
 * @brief One read-side bracket of the QSBR domain on this thread: `fwd_router_t`'s frame
 *        bracket, and `transport_vertex_t::with_link`'s.
 *
 * Nests; only the outermost announces, and its exit is a quiescent state
 * (`graph_t::thread_quiescent`, a no-op unless `reclaim_qsbr` is bound).
 */
struct frame_scope_t {
    frame_scope_t() noexcept { enter(); }
    frame_scope_t(const frame_scope_t&) = delete;
    frame_scope_t& operator=(const frame_scope_t&) = delete;
    ~frame_scope_t() {
        if (leave()) graph_t::thread_quiescent();
    }
};

}  // namespace detail_qsbr

}  // namespace tr::graph
