/**
 * @file
 * @brief An L4 graph vertex: a named, addressable position holding a value, a bounded history
 *        or a handler.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * An L4 graph vertex: a named, addressable position holding a value, a bounded
 * history, or a user handler (docs/reference/11 §roles). Pinned in place (the
 * atomic LKV slot is non-movable, and the address indexes the lock-stripe
 * table); always handled via a
 * vertex_handle_t returned by graph_t::register_vertex (ADR-0056). The read/write LKV hot path is
 * lock-free (an atomic shared_ptr swap, the orderings M2 already pays for); the
 * shared lock STRIPE (#361 §2, `vertex_stripe_of`) guards only the history ring,
 * the subscriber list (M3b), the ACL state, and the await waiter accounting.
 *
 * This header is the vertex CORE and nothing else (#868). It used to fuse five concerns into
 * one 3421-line hub that `graph.hpp` — and therefore every net-plane TU — pulled whole, so a
 * change to any one of them re-read all five. They now sit where they belong and are included
 * back here, because `vertex_t` embeds or owns each of them:
 *
 *   - libtracer/core/app_fields.hpp    — the RFC-0010 field tables (ADR-0058 storage classes)
 *   - libtracer/core/subscriber.hpp    — the subscription edges: slots, snapshots, published array
 *   - libtracer/core/vertex_stripe.hpp — the process-global lock-stripe table
 *   - libtracer/core/acl_ace.hpp       — the ACE records, which `vertex_ext_t` stores by value
 *
 * The ACE records get their own header rather than joining `security_acl.hpp`: the records
 * are UPSTREAM of this file and the evaluation/codec that reads them is DOWNSTREAM, so
 * fusing the two would pull the codec into every net-plane TU. See `acl_ace.hpp`.
 *
 * Including this header therefore still declares everything it declared before EXCEPT the
 * ACL policies and codec: the split is a code MOVE, and the re-includes above are what keeps
 * it one.
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "libtracer/core/acl_ace.hpp"
#include "libtracer/core/app_fields.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/edge_pin.hpp"
#include "libtracer/core/guard.hpp"
#include "libtracer/core/guard_mutex.hpp"
#include "libtracer/core/hook.hpp"
#include "libtracer/core/link_id.hpp"
#include "libtracer/core/link_kind.hpp"
#include "libtracer/core/lkv_slot.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/sink_slot.hpp"
#include "libtracer/core/status.hpp"
#include "libtracer/core/subscriber.hpp"
#include "libtracer/core/tlv.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/core/vertex_handle.hpp"
#include "libtracer/core/vertex_stripe.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::graph {

/**
 * @brief A build that binds `%hazard_slot_t` must be on a target whose claim table is
 *        lock-free (#899).
 *
 * This is the one place both halves of the question are visible: `%lkv_slot_t` (the binding,
 * from the generated `%config.hpp`) and `detail_hp::claim_word_t` (the table's word, from
 * `%lkv_slot.hpp`). Asserting it inside `%lkv_slot.hpp` instead is what broke both esp32c3
 * legs — that header is pulled in by every consumer of a vertex, including `rv32imc` targets
 * that have no atomic instructions at all and never bind `%hazard_slot_t`, and a
 * `static_assert` is evaluated when the header is PARSED, not when the domain is emitted.
 *
 * A thread that failed to claim re-probes this table on every operation, so a probe that took
 * a libatomic lock would serialize the very readers `%hazard_slot_t` exists to keep
 * lock-free — the binding would be actively worse than `single_writer_slot_t` rather than
 * merely no better.
 */
static_assert(!std::is_same_v<lkv_slot_t, hazard_slot_t> || detail_hp::kClaimWords == 0 ||
                  std::atomic<detail_hp::claim_word_t>::is_always_lock_free,
              "this target binds hazard_slot_t but cannot claim a hazard index without taking "
              "a lock — bind single_writer_slot_t here, or build for a target with lock-free "
              "atomics of pointer width");

/**
 * @brief The host guard is a one-word lock-free flag, or it is not the host guard (#1628).
 *
 * The host guard's whole point (`basic_mutex_guard_t`, at any sizing) is one RMW to take a
 * stripe; on a target whose `atomic<bool>` is not lock-free that RMW is a libatomic lock, and the
 * target should bind an interrupt-masked `guard_t` instead (every ESP chip target does). Asserted
 * here, beside the binding, for the reason the hazard assertion above is: `%lkv_slot.hpp` is
 * included on targets that never bind the guard, and esp32c3 (rv32imc) has no lock-free atomic of
 * any width.
 */
static_assert(!::tr::is_mutex_guard_v<guard_t> || std::atomic<bool>::is_always_lock_free,
              "this target binds basic_mutex_guard_t, the host guard, but has no lock-free bool "
              "atomic — its one-word lock would take a libatomic lock; bind an interrupt-masked "
              "guard_t here (the ESP-IDF component's tr::critical_guard_t)");

/**
 * @brief The bound slot models `lkv_slot` (RFC 0028 §5.6), whose `may_spin` declaration is
 *        mandatory (#1618) — a new policy cannot slip past the assertion below by forgetting it.
 */
static_assert(lkv_slot<lkv_slot_t>,
              "the bound lkv_slot_t does not model tr::graph::lkv_slot: either it does not "
              "declare `static constexpr bool may_spin` (every slot policy must say whether it "
              "can spin-wait), or its store(value_t*) / load() are not noexcept (see "
              "lkv_slot.hpp)");

/**
 * @brief The bound guard models `tr::guard` — the one critical-section trait the slot and the
 *        pool share (RFC 0028 §5.5).
 */
static_assert(::tr::guard<guard_t>,
              "the bound guard_t does not model tr::guard (lock()/unlock(), for_address(), "
              "is_isr_safe, is_nonblocking, may_spin, name; see guard.hpp)");

/**
 * @brief No slot policy that can spin-wait may be bound where spin-waiting hangs (#1618).
 *
 * The pool guard in `%mem_pool.hpp` has the same shape. It lives here, beside the binding, for
 * the reason the hazard assertion above does: this is where `%lkv_slot_t` and the policy's
 * declaration are both visible.
 */
static_assert(config_t::kSpinWaitSafe || !lkv_slot_t::may_spin,
              "this target sets kSpinWaitSafe = false, and the bound lkv_slot_t declares "
              "may_spin = true: a high-priority reader could spin on a window a preempted "
              "writer never leaves, and the target hangs in the watchdog — bind "
              "single_writer_slot_t with an interrupt-masked guard_t");

/**
 * @brief The memory order of the DELIVERY-SKIP Dekker pair (#635, #1140) — the one order in
 *        this library whose value is a correctness precondition on the TARGET rather than a
 *        local choice, so it is named once instead of spelled at each of its two sites.
 *
 * The pair is `vertex_t::own_subs_ordered` / `vertex_t::bump_own_subs`, and the argument for
 * `seq_cst` is written out at the former: a publisher that SKIPS a delivery on a zero count
 * must be in one total order with a subscriber that is concurrently taking ADR-0049's
 * durability latch, or the new subscriber latches the pre-write value and the publish that
 * raced it reaches nobody. Both halves take this order, so the pairing has one spelling and
 * cannot be half-weakened by an edit that reaches only one site.
 *
 * It is `constexpr` and it is asserted below because relaxing it is UNTESTABLE where CI
 * mostly runs: on x86-64 the `seq_cst` LKV store lowers to a locked `xchg`, so even a relaxed
 * load of zero cannot observe the pre-store world and the suite stays green through the
 * ablation. No CI leg now runs on a weakly-ordered machine (the arm64 leg (#1140) was
 * dropped 2026-10-29), so this constant and the assertion below are the only guard: they
 * refuse the weakening rather than detect it.
 */
inline constexpr std::memory_order kDeliverySkipOrder = std::memory_order_seq_cst;

/**
 * @brief No target may weaken the delivery-skip pair (#1143, #1717).
 *
 * The precondition #1140 could previously only state in prose, now compiler-checked: on a
 * target that reorders a later relaxed load ahead of an earlier `seq_cst` store — every
 * shipped MCU target, and any many-core aarch64 host — the skip gate's two halves must share
 * one total order, which nothing weaker than `seq_cst` gives them. Ablating
 * `kDeliverySkipOrder` fails the BUILD instead of passing the suite on a TSO host and shipping
 * a lost delivery to the targets CI cannot run.
 *
 * The assertion is unconditional. Until #1717 a build could set `kWeaklyOrdered = false` to
 * claim a TSO target and waive it; nothing in-tree did, and the order is `seq_cst` everywhere,
 * so the waiver bought nothing a build could use and the trait was removed.
 */
static_assert(kDeliverySkipOrder == std::memory_order_seq_cst,
              "the delivery-skip gate vertex_t::own_subs_ordered and its subscriber-side bump "
              "must both be seq_cst: anything weaker leaves a publisher's skip and a concurrent "
              "subscriber's ADR-0049 latch load out of one total order on a weakly-ordered "
              "target, and the racing publish reaches nobody (#635, #1140). Restore "
              "kDeliverySkipOrder to std::memory_order_seq_cst.");

/** @brief A vertex's behavioral role (docs/reference/11 §roles). Byte-wide: it packs
 *         into `vertex_t`'s flag byte group (#361 diet — 3 values need no int). */
enum class role_t : std::uint8_t {
    STORED_VALUE, /**< @brief Role 1: last-writer-wins; holds the last-written value. */
    STREAM,       /**< @brief Role 2: the CONSUMER's bounded history ring — a queue the
                       RECEIVING vertex owns (RFC-0025 §4.6.1 Amendment 2: "a producer
                       never queues"), bounded in BYTES by that vertex's own injected
                       `tr::mem::block_source_t` and retained to a depth declared
                       owner-side as `retention_t::N` by `graph_t::set_retention`
                       (RFC-0028 §5.4; RFC-0022 §3.C). */
    HANDLER,      /**< @brief Roles 3-7: user `on_read` / `on_write` supplies the behavior. */
};

/**
 * @brief Where a request a link carried came from, in the producer's frame, as the edge that
 *        answers a `SUBSCRIBER` record with no `PATH` keeps it (RFC-0021 Amendment 2 rule 2).
 *
 * The record it travels with already spells the same address as its `PATH`: @ref link's mount
 * run, the peer's segment and @ref route. This is that path resolved, by the link that carried
 * the request rather than by a walk, so it also reaches a peer that has no name. The views are
 * owning, and the record's own bytes are too, so the entry keeps all three as they are.
 */
struct return_address_t {
    view::view_t route{};      /**< @brief The request's `src`, a `PATH` TLV; empty when the
                                *         record names its own target. */
    view::view_t reverse{};    /**< @brief The reverse bound route (RFC-0029 §7.1), or empty. */
    link_pair_t link{};        /**< @brief The link the request arrived on. */
    link_id_t token{};         /**< @brief That link's carried index token (#1417). */
    bool unnamed_peer = false; /**< @brief It is a listener whose peers have no names. */
};

/**
 * @brief The per-call context a write carries into a HANDLER's `on_write` (#375).
 *
 * A HANDLER is the one seam where application code REACTS to a write, so it is the one
 * seam that needs to know WHO wrote. The graph already resolved that identity one stack
 * frame earlier — the ACL gate (`graph_t::acl_allows`) runs immediately before the handler,
 * on the same value — so this type hands the handler the datum the gate just used rather
 * than making it re-derive one. It is the ACL subject-table integration point (ADR-0018 —
 * authorization over a pluggable subject token; ADR-0082 for why the subject is a claim of
 * its own and not a spelling of `peer_named`): a handler that keys its own policy off
 * @ref subject keys it off exactly what the vertex's `:acl` was evaluated against.
 *
 * @note This sentence used to cite **RFC-0010**, which is the wrong document — RFC-0010 is
 *       *owner-writable application property fields* (the field descriptor table, the
 *       reserved `settings.app` namespace and owner-defined `:schema`) and says nothing
 *       about subjects or access control. The subject-token model is ADR-0018's; the
 *       decoupling of that token from peer addressing is ADR-0082's, which itself points
 *       back at this comment as the integration point it feeds. Corrected with #375 Part 2.
 *
 * @warning LIFETIME — @ref subject is BORROWED for the duration of the call, the SAME
 *          contract the `rope_t&` alongside it carries: COPY IF RETAINED. It views bytes
 *          owned by the router's inbound frame or by the caller's own storage, and both are
 *          gone the moment `on_write` returns. Stashing the `string_view` in a member, a
 *          map key, or a queued work item is a DANGLING read, not merely a stale one. Take
 *          a `std::string` (or the token's bytes) if the identity must outlive the call.
 */
struct write_ctx_t {
    /**
     * @brief The resolved SUBJECT token of the writer — the ACL model's `subject → rights`
     *        principal (CONTEXT.md §Access control, ADR-0018).
     *
     * EMPTY means the LOCAL HOST: the owner's own in-process write through the graph API.
     * That is not a magic string but the very discriminator the ACL gate runs on — the empty
     * caller context is the trusted-by-convention channel `graph_t::acl_allows` short-circuits
     * BEFORE any resolver runs (#905), and a remote writer, which always carries a non-empty
     * context, cannot spell it. Prefer @ref is_local_owner to comparing against `""`.
     *
     * @note There is no `OWNER@` sentinel and there must not be one: ADR-0020's erratum
     *       (#1033) withdrew that name because no evaluator ever special-cased it, so an
     *       `OWNER@` ACE matched nobody and LOCKED the vertex it was written to delegate.
     *       The owner sentinel here is the EMPTY token, which no ACE can spell.
     *
     * @note Non-empty, this is the operation's caller context exactly as the gate saw it.
     *       The token is PLUGGABLE (ADR-0018, ADR-0045 raw-key ed25519 TOFU) — a stronger
     *       credential slots in without changing this seam or the ACL model.
     */
    std::string_view subject;

    /** @brief True iff this write came from the LOCAL HOST (the owner's own API call) —
     *         i.e. @ref subject is the empty owner token. */
    [[nodiscard]] constexpr bool is_local_owner() const noexcept { return subject.empty(); }

    /**
     * @brief The transport-catalog `(kind, role)` of the LINK this write arrived on (#1650);
     *        null when it arrived over none.
     *
     * @ref subject says WHO wrote; this says over WHAT. A policy that must treat a session a
     * `ws` listener accepted differently from a peer link this node dialled — the same write,
     * the same vertex — tests `link->is("ws", net::conn_role_t::LISTEN)` rather than inferring
     * the kind from a link name. It is fixed once per link at registration and costs a frame
     * one pointer, read from the router's per-link context the subject is derived from.
     *
     * NULL means no catalogued link carried THIS write, which is three cases a filter tells
     * apart through the subject (@ref subject):
     * - the owner's own API write (@ref is_local_owner);
     * - a delivery landing here from a SUBSCRIPTION EDGE (a fan-in write). Such a write runs
     *   under the edge's stored subject, which was gated when the edge was admitted; the edge
     *   does not carry its creator's link kind (the edge record does not grow for it);
     * - a write over a link registered without a catalog identity (a link added to the router
     *   directly rather than through `transport_vertex_t`).
     *
     * A filter whose policy depends on the link kind therefore decides the null case
     * explicitly for a non-owner subject, rather than reading null as either kind.
     *
     * @warning BORROWED for the call, like the subject — copy the pair out if the decision
     *          must be remembered past the return.
     */
    const net::link_kind_t* link = nullptr;

    /**
     * @brief This node's NAME for the link a FIELD write arrived over — the writer's SESSION
     *        (CONTEXT.md §Session), the key its departure evicts by (#2135); empty when no
     *        link carried it.
     *
     * @ref subject says WHO wrote and is what the ACL gates; this says which session, and is
     * what a `:subscribers[N]` replace stores so the edge leaves with that session. The two
     * are the same string until a link binds a subject of its own (#1846), and then they are
     * not: two sessions signed in as one subject are two sessions.
     *
     * Set by the router on a field write it carries (`graph_t::write`'s field overload). A
     * value write leaves it empty, so a HANDLER's `on_write` and an admission filter see it
     * empty; key a policy off @ref subject, not this.
     *
     * @warning BORROWED for the call, like @ref subject.
     */
    std::string_view session;

    /**
     * @brief The way back to the writer of a `:subscribers` record, or null: the target of a
     *        record that names none (RFC-0021 Amendment 2 rule 2). Set beside @ref session, by
     *        the router, on such a write only.
     */
    const return_address_t* back = nullptr;
};

/**
 * @brief What an ADMISSION filter decided about one write, BEFORE it becomes state.
 *
 * Three outcomes in one value, and no fourth:
 *
 * - a value holding `std::nullopt` — **accept as written**. The rope the writer handed in is
 *   stored unchanged; this is the zero-work answer and the one a pure validator gives.
 * - a value holding a rope — **accept, normalised**. THAT rope is stored instead, and it is
 *   what every later reader sees: the last-known-value, an `await` wake, a composed read, and
 *   every subscriber delivery. The filter owns the canonical form; the writer's spelling never
 *   lands anywhere.
 * - `std::unexpected(status)` — **refuse**. Nothing is stored, no subscriber is delivered, the
 *   prior last-known-value stands, and @p status reaches the writer exactly as a HANDLER's
 *   `on_write` refusal does (`TYPE_MISMATCH` for a value the vertex cannot represent,
 *   `PERMISSION_DENIED` for a policy the ACL cannot express, etc.).
 */
using admission_t = result_t<std::optional<view::rope_t>>;

/** @brief The @ref hook_t shape of `handlers_t::on_admit` (RFC-0028 D10). */
using admit_hook_t = hook_t<admission_t(const value_t& value, const write_ctx_t& ctx)>;
/** @brief The @ref hook_t shape of `handlers_t::on_app_field_admit` (RFC-0028 D10). */
using app_field_admit_hook_t = hook_t<result_t<view::view_t>(
    std::string_view name, const view::view_t& value, const write_ctx_t& ctx)>;
/**
 * @brief The @ref hook_t shape of `handlers_t::on_app_field_read` (#1878): the field's key in,
 *        the owner's live value out — or `std::nullopt` to decline.
 */
using app_field_read_hook_t = hook_t<std::optional<value_ref_t>(std::string_view name)>;

/**
 * @brief User behavior for a Handler-role vertex — seven @ref hook_t seams, 112 B on the host
 *        (RFC-0028 D10: one callback idiom).
 *
 * `on_children` additionally applies to ANY role: when set, a read of the vertex's
 * `:children[]` field serves this synthesized member listing (a complete POINT TLV view)
 * INSTEAD of enumerating registered child vertices — the ADR-0044 seam by which a
 * transport/connection vertex lists its live bus peers without ever creating a vertex for
 * them. `on_read` supplies the vertex value as a @ref value_ref_t (RFC-0028 D11, one read
 * type): a handler that holds a value already (a cached reading, a value it kept with
 * `value_ref_t::keep`) answers a reference to it at no allocation, and one that computes a
 * scalar mints it with `value_ref_t::copy` — one block, the bytes inline. The graph hands the
 * reference back from `graph_t::read` / `graph_t::await` unchanged; `on_write` and `on_admit`
 * receive the written value as the @ref value_t the write path already holds — by reference, with
 * no clone of its links.
 *
 * Every seam is a `{fn, ctx}` pair whose `ctx` the CALLER keeps alive for as long as the
 * vertex is registered (see `libtracer/core/hook.hpp` for the two idiomatic spellings and
 * @ref tr::graph::thunk). An empty hook is an uninstalled seam.
 *
 * The RFC-0014 Amendment 3 `:schema` catalog is not a seam and is not carried here: it is the
 * trailing `schema_catalog` argument of `graph_t::register_vertex_key`.
 */
struct handlers_t {
    /**
     * @brief Supplies the vertex value on read, as an owning reference (RFC-0028 D11).
     *
     * An empty reference on success is read as a refused allocation and answers
     * `BACKPRESSURE`, the same answer a `value_t::make*` that returned `nullptr` deserves.
     */
    hook_t<result_t<value_ref_t>()> on_read;
    /**
     * @brief Receives the written value and the writer's @ref write_ctx_t (#375).
     *
     * @warning Both arguments are BORROWED for the call. The value is the one the write path
     *          holds — for a delivery from a subscription edge, the very block the source
     *          published (RFC-0028 D2: a HANDLER target adopts like a stored target, no
     *          per-handler copy); for a relay or a local write it may be storage on the
     *          writer's stack. A handler that keeps the value past its return takes
     *          `value_ref_t::keep(value)` — a refcount share of a published block, or of the
     *          one block stack storage is promoted to, drawn from the graph's value source on
     *          the first keep — and NEVER keeps the reference or its address.
     */
    hook_t<result_t<void>(const value_t& value, const write_ctx_t& ctx)> on_write;
    /** @brief Synthesized `:children[]` listing. */
    hook_t<result_t<view::view_t>()> on_children;
    /**
     * @brief Whether a HANDLER delivers a value a PEER wrote (RFC-0008 Amendment 3, #2208);
     *        `true`, the default, is the behaviour every handler had before.
     *
     * `false` stops a write that is NOT the local owner's (`write_ctx_t::is_local_owner`) from
     * being delivered: neither to this vertex's own subscribers nor, by bubbling, to its
     * ancestors'. `on_write` still runs and the writer still gets its acknowledgement exactly
     * as before; only the echo of the raw input is gone. A write by the local owner delivers as
     * always, own and ancestors, and is how the handler publishes the value it actually
     * applied (`assign`/`propagate` refuse at a HANDLER, RFC-0008 Amendment 2).
     *
     * A FWD{WRITE} arriving at this vertex as its terminus is a peer write and is suppressed;
     * transit hops are unaffected. A peer sees the setting read-only in this vertex's
     * `:schema` protocol part (`NAME "deliver_written" VALUE <u8 0>`), so it can tell
     * suppression from no write. Read only on a HANDLER-role vertex, and only when `on_write`
     * is installed — a HANDLER without one refuses every write.
     */
    bool deliver_written = true;
    /**
     * @brief The ADMISSION seam of a RETAINING vertex: runs BEFORE the write becomes state,
     *        and decides whether — and in what form — it does (`admission_t`).
     *
     * The gap it closes. `on_write` is the HANDLER role's seam, and a HANDLER retains nothing:
     * choosing it to validate a write meant giving up the last-known-value, the `await` wake and
     * the whole composed-read surface that make a `STORED_VALUE` the graph-authoritative form of
     * a datum. So a consumer had to pick RETENTION or VALIDATION and could not have both. This
     * seam is the same refusal power on the storing roles, taken at the one place every store
     * goes through (`graph_t::store_value`) rather than bolted onto one door.
     *
     * WHERE it runs, exactly: after the write gate's ACL decision, before `vertex_t::store`,
     * therefore before the sequence bump, before any `await` wake, before a STREAM ring
     * admission and before ANY subscriber delivery — local, bubbled or remote. A refused write
     * is unobservable except as the writer's error; a normalised one is observable ONLY in its
     * normalised form.
     *
     * WHICH writes it sees: every write that would STORE at this vertex, whatever the door.
     * `write` and `assign` alike, a `FWD{WRITE}` terminus, a delivery landing here from an
     * inbound edge (the fan-in write), and this vertex's own slice of a branch-POINT
     * decomposition. Admission is a property OF THE VERTEX, not of a channel — a vertex whose
     * invariant only held against remote writers would not hold. The owner's own writes are
     * included and are told apart by `write_ctx_t::is_local_owner`, which is what a filter that
     * wants to admit the owner unconditionally tests.
     *
     * WHICH it does NOT see: a HANDLER-role vertex (`on_write` is its seam and already has this
     * power — installing both, the role's `on_write` runs and this does not), and the app-field
     * plane, which is a different plane with its own seam (@ref on_app_field_admit).
     *
     * COST. Unset ⇒ **nothing**: the store path tests one bit of a flags word the write path
     * already holds and never loads the seam block. That bit is the whole per-vertex cost.
     *
     * @warning Both arguments are BORROWED for the call — the same contract `on_write` carries,
     *          including `value_ref_t::keep` for a filter that retains the value. The seam runs
     *          on the WRITER's thread with no vertex lock held, so it may re-enter the graph,
     *          and it is on the hot write path: a filter that blocks blocks the writer.
     */
    admit_hook_t on_admit;
    /**
     * @brief The app-field plane's admission seam (RFC-0010 §A.3), the field-shaped twin of
     *        @ref on_admit — runs BEFORE a declared `:settings.app.<name>` write stores its
     *        bytes, and may refuse it or normalise it.
     *
     * Called with the field's key (below `settings.app.`), the written TLV and the writer's
     * @ref write_ctx_t, after the ACL gate and after the RFC-0010 §A.3 writability check, before
     * `app_field_store`. The context is the one @ref on_admit receives (#1832): the subject the
     * ACL gate ran on, and the arrival link's `(kind, role)` — null for the owner's own write
     * and for a field write no catalogued link carried. Return the
     * view handed in to store it verbatim (the pre-existing behaviour), a DIFFERENT view to
     * store those bytes instead, or `std::unexpected(status)` to refuse — in which case nothing
     * is stored, the field keeps its prior bytes, @ref on_app_field_write does NOT fire, and the
     * status is the writer's answer.
     *
     * @warning A returned view is READ during the call that returned it — the store copies the
     *          bytes out before returning — so it may point at storage the filter owns, but that
     *          storage must outlive the return. The value and the context are BORROWED for the
     *          call. The value's view may reference a segment on the writer's stack (a
     *          `FWD{WRITE}` terminus lends a field write its payload, #3297), so copying the
     *          view does NOT keep it: a filter that keeps the value copies its bytes, for
     *          example with `value_ref_t::copy(value.bytes(), src)`. Unset ⇒ bytes store
     *          verbatim, as before.
     * @note "Nothing is stored" binds the field, not the owner's state. An owner whose admit
     *       ACTS on the write may refuse after acting in part, and then says so: the
     *       subscription selector (#2024, RFC-0034 §2.1) answers a BACKPRESSURE to an `active`
     *       write with the new option active and the switch partly applied, and the same
     *       write, repeated, completes it.
     */
    app_field_admit_hook_t on_app_field_admit;
    /**
     * @brief The owner apply seam (RFC-0010 §A.3): fires after a declared
     *        `:settings.app.<name>` field write stored its bytes, with the field's key
     *        (below `settings.app.`) and the written TLV — OUTSIDE the vertex lock, so it
     *        may re-enter the graph (apply the config, restructure children, then ANNOUNCE
     *        the change with an ordinary data write per §C — the field write itself never
     *        wakes `await` and never propagates). Unset ⇒ the bytes just store (a passive
     *        metadata field).
     *
     * @warning The key and the value are BORROWED for the call. The value's view may reference
     *          a segment on the writer's stack (a `FWD{WRITE}` terminus lends a field write its
     *          payload, #3297), so copying the view does NOT keep it: a seam that applies the
     *          value later copies its bytes, for example with
     *          `value_ref_t::copy(value.bytes(), src)`.
     */
    app_field_write_hook_t on_app_field_write;
    /**
     * @brief The app-field plane's ON-DEMAND read seam (#1878): answers a declared
     *        `:settings.app.<name>` read with the owner's LIVE value instead of the bytes a
     *        field write stored.
     *
     * For an owner that keeps a field's state in its own struct and changes it by paths other
     * than field writes (a restore at startup, another subsystem): without this seam a read
     * can only answer the last stored write. Called with the field's key (below
     * `settings.app.`) after the READ gate and the RFC-0010 §A.3 checks — an undeclared or
     * `wo` field is answered SCHEMA_NOT_FOUND without asking it — and on every read that
     * serves the field: the named read, and each field the `:settings` and `:settings.app`
     * container reads list.
     *
     * Return a value holding the field's TLV, the same shape a field write stores (mint it
     * with `value_ref_t::copy`), to answer it; `std::nullopt` to DECLINE, in which case the
     * read falls through to the stored bytes, or NOT_FOUND when nothing is stored. An engaged
     * but empty reference is a refused allocation and answers BACKPRESSURE, as for `on_read`.
     * Nothing the seam returns is stored.
     *
     * CONTEXT. It runs on the READER's thread — the local caller of `graph_t::read`, or the
     * receive context of the link a `FWD{READ}` arrived on — with no vertex lock held, so it
     * may re-enter the graph, the same context `on_read` documents. It lives with the
     * admission filters on the graph's declaration list (`graph_t::admissions_`), so a vertex
     * that installs none pays nothing for it. Unset ⇒ reads serve the stored bytes, as before.
     */
    app_field_read_hook_t on_app_field_read;
};

/**
 * @brief The internal, lazily-allocated STORAGE of a vertex's VALUE seam (ADR-0058 Step 2)
 *        — the seams `handlers_t` carries minus the app-field ones and the admission filter:
 *        three @ref hook_t pairs and the `deliver_written` flag, 56 B on the host.
 *
 * Split off from the public @ref handlers_t input so a vertex that installs none of the
 * three never allocates this block: it lives behind a lazily
 * published pointer in the extension block, null unless at least one of `on_read`,
 * `on_write`, `on_children` was given. Allocation is keyed on
 * that PRESENCE, not on `role_t` — `adopt_identity` never consults the role — so a `STORED_VALUE`
 * vertex given an `on_children` (the `/net/<module>/<name>` identity vertex of a bus link) does
 * carry one, and a `HANDLER` vertex registered with an empty @ref handlers_t does not.
 * Which of the three is ever CONSULTED is a separate, per-seam question: `on_read` /
 * `on_write` run only on a HANDLER-role target, while `on_children` serves the
 * synthesized listing whatever the role. `on_app_field_write`
 * co-occurs with app fields, not the value seam, so it moved to @ref app_field_group_t.
 * The two ADMISSION filters live on the GRAPH, not here, for the reason
 * `graph_t::admissions_` states — the same reason the `:schema` catalog does.
 * Set once at registration (`vertex_t::adopt_identity`), read lock-free thereafter.
 */
struct value_handlers_t {
    /** @brief Supplies the vertex value on read — the @ref handlers_t::on_read contract. */
    hook_t<result_t<value_ref_t>()> on_read;
    /** @brief Receives the written value and the writer's @ref write_ctx_t (#375) — the
     *         @ref handlers_t::on_write contract, verbatim. */
    hook_t<result_t<void>(const value_t& value, const write_ctx_t& ctx)> on_write;
    hook_t<result_t<view::view_t>()> on_children; /**< @brief Synthesized `:children[]` listing. */
    /** @brief @ref handlers_t::deliver_written, verbatim: `false` delivers only the local owner's
     *         writes (RFC-0008 Amendment 3, #2208). */
    bool deliver_written = true;
};

/**
 * @brief Per-VERTEX propagation policy (value-agnostic; RFC-0008 §C).
 *
 * Governs whether an ANCESTOR's propagate sweep includes this vertex — NOT a
 * per-subscriber value filter (there is no byte comparison; ADR-0053 §1, a vertex never
 * parses its bytes). `assign` and a DIRECT propagate on the vertex itself are never gated
 * by it. Held as vertex state (default IF_NEWER); wire config via the vertex `:settings`
 * is deferred. Numeric filtering (deadband) remains an application filter vertex (ADR-0021
 * sibling), never a field here.
 */
enum class delivery_mode_t : std::uint8_t {
    /** @brief Default: an ancestor sweep includes this vertex only if it was assigned since
     *         the last covering sweep — the structural coalescing flush (RFC-0008 §B). */
    IF_NEWER = 0,
    /** @brief An ancestor sweep ALWAYS includes this vertex's current value (a sweep-driven
     *         keepalive; the producer's timer sets the rate). */
    UNCONDITIONAL = 1,
    /** @brief An ancestor sweep NEVER includes it; deliverable only by a direct propagate
     *         on the vertex itself. */
    EXPLICIT = 2,
};

/**
 * @brief How a `graph_t::propagate` sweep EMITS what it selected (RFC-0025 §4.1.2, Amendment 3
 *        clause 5) — a producer-side choice about framing, never a subscription negotiation.
 *
 * Orthogonal to `%delivery_mode_t` — that mode decides WHICH vertices a sweep selects,
 * this one decides how the selection reaches the wire. Neither is a per-subscriber knob, and
 * neither is readable or writable by a peer — the producer owns cadence and framing (RFC-0005
 * §Motivation-3, RFC-0025 §3).
 */
enum class emission_mode_t : std::uint8_t {
    /** @brief The DEFAULT, unchanged: one `FWD{WRITE}` per selected vertex (RFC-0008 §D). */
    PER_VERTEX = 0,
    /** @brief ONE branch-write frame for the swept subtree — the RFC-0016 `POINT` tree, node
     *         shape byte-for-byte RFC-0005 §B's, root carrying its leading `NAME`. One frame
     *         per SUBTREE and never a container across several (the retired-LIST ban,
     *         RFC-0005 §E). */
    FOLD = 1,
};

/**
 * @brief One entry of a receiving vertex's STREAM ring: the value, LIVING IN the RESERVATION
 *        it was admitted under (RFC-0025 §4.6.1 clause 3).
 *
 * The reservation is the whole point, and the thing most easily misread. Admission calls
 * `tr::mem::block_source_t::try_alloc(retained_bytes)` on the RECEIVING vertex's own source
 * and holds the block until the entry retires (trim, drain-past, revert, destruction), at
 * which point it is released. That bounds **admission**, in bytes, against a budget the
 * receiver injected.
 *
 * The entry is placed at the FRONT of that block (RFC-0028 slice 6): the ring is an intrusive
 * doubly-linked list of its own reservations, so the queue's bookkeeping draws from the same
 * injected source the byte bound charges and from nowhere else. The `std::deque` this
 * replaced put its ~512 B map node and its chunks on the global heap, where no injected
 * source ever saw them. %kRingEntryOverhead is `sizeof` this struct, so every
 * reservation is wide enough to hold it.
 *
 * It does **NOT** bound PLACEMENT of the payload. The payload never moves: @ref value stays
 * exactly the `value_t` block the publish minted, its links in whatever backend gave them, so
 * the zero-copy handoff is preserved and a ring append is still a refcount bump. Physical
 * placement migration is the later #873 family, explicitly out of scope here. A reader who
 * assumes the ring's payload bytes physically move into the injected source will be wrong,
 * and the wrongness is expensive.
 */
struct ring_entry_t {
    /** @brief The published value — a refcount share of the LKV, never a byte copy. */
    value_ref_t value;
    /** @brief The reserved width, as passed to `try_alloc` — required to release the block
     *         this entry lives in (the sized-reclaim contract). */
    std::size_t bytes = 0;
    /** @brief The next-older entry, or null at the head (the oldest). */
    ring_entry_t* prev = nullptr;
    /** @brief The next-newer entry, or null at the tail (the newest). */
    ring_entry_t* next = nullptr;
    /** @brief True iff a shed happened immediately BEFORE this entry: the in-order
     *         `tr::flow::address_shift_gap` marker of RFC-0025 §4.4/§4.5, so a consumer
     *         draining the ring learns where the discontinuity is, not merely that one
     *         happened. */
    bool gap_before = false;
    /** @brief The alignment every reservation is taken and released at. */
    static constexpr std::size_t kAlign = alignof(std::max_align_t);
};
static_assert(alignof(ring_entry_t) <= ring_entry_t::kAlign,
              "a reservation must be aligned for the entry placed at its front");

/**
 * @brief The per-entry ring overhead charged ON TOP of the payload bytes: the entry itself,
 *        which lives at the front of its own reservation.
 *
 * Named, not a magic constant at the call site, and — unlike the `kRingAppendProbe = 1024`
 * guess it replaces (RFC-0025 §4.6.2) — it prices the ENTRY rather than a container's
 * internals, and it is charged against a source the embedder actually injected instead of
 * against the global heap nobody was watching. It is also the floor every reservation must
 * clear, since the entry is placed in it.
 */
inline constexpr std::size_t kRingEntryOverhead = sizeof(ring_entry_t);

/** @brief Destroy @p e and release the reservation it lives in back to @p src (sized reclaim).
 *         The ONE spelling of the release half of the charge/release pair; the caller unlinks
 *         @p e first. */
inline void release_reservation(tr::mem::block_source_t& src, ring_entry_t* e) noexcept {
    const std::size_t bytes = e->bytes;
    e->~ring_entry_t();  // drops the value's reference before its block goes back
    src.release(e, bytes, ring_entry_t::kAlign);
}

/**
 * @brief A receiving vertex's whole STREAM-ring state, LAZILY allocated as one block
 *        (RFC-0025 §4.6.1 clause 3) — the entries, the injected source they are charged
 *        against, the pressure arm, and the gap census.
 *
 * Grouped behind ONE pointer on purpose, and that is the difference between a seam every
 * ext-bearing vertex pays for and one only the receivers do. `%vertex_ext_t` already held a
 * lazy pointer for the ring's entries; hanging the source, the arm and the two counters off
 * that same pointer keeps `sizeof(vertex_ext_t)` EXACTLY where it was, so a vertex with app
 * fields, an `:acl` or a handler — which allocates the cold block for reasons of its own and
 * will never admit a stream entry — pays **zero** additional bytes. The RAM census
 * (`vertex_app5`, `vertex_app5_static`, `reg_escape`) is the gate that says so, and it caught
 * the four-loose-members spelling of this at +32 B.
 *
 * The entries are an intrusive list of their own reservations (@ref ring_entry_t): a push or
 * a pop is a pointer swap, and the ring allocates nothing beyond what it charges.
 */
struct ring_state_t {
    /** @brief The oldest queued entry, or null when the ring is empty. */
    ring_entry_t* head = nullptr;
    /** @brief The newest queued entry, or null when the ring is empty. */
    ring_entry_t* tail = nullptr;
    /** @brief How many entries are queued. */
    std::size_t count = 0;
    /** @brief This receiver's OWN injected source — the seam admissions are charged against.
     *
     *         Null until the first admission or an explicit `graph_t::set_ring_source`, at
     *         which point the graph-level default (itself defaulting to
     *         `tr::mem::heap_source()`) is BOUND here and stays bound: the destructor and
     *         every trim release against this exact source, and a sized reclaim cannot be
     *         served by a source that did not hand the block out. Per-injection-point, never
     *         a shared pool — ADR-0079's amendment measured a folded source collapsing to
     *         0.01x of its own single-thread rate at T=24. */
    tr::mem::block_source_t* source = nullptr;
    /** @brief Shed points on this ring since it was created — each one a
     *         `tr::flow::address_shift_gap` (RFC-0025 §4.5: "a detected discontinuity in an
     *         ordered flow"), surfaced to the consumer IN ORDER through
     *         `vertex_t::drain_unflushed`'s gap out-param and kept here for the census. */
    std::uint64_t gaps = 0;
    /** @brief How much of @ref gaps a consumer has already been told about, so
     *         `vertex_t::drain_unflushed` reports each shed point EXACTLY ONCE, in order, at
     *         the drain that follows it. */
    std::uint64_t gaps_drained = 0;
    /** @brief The §4.4 pressure arm this receiver binds under: `false` (the default) is
     *         BEST-EFFORT — a refused admission sheds the oldest entry whole, accounts the
     *         loss and raises a gap; `true` is RELIABLE — the admission is refused outright
     *         and the local producer is answered `BACKPRESSURE`, with nothing shed and no
     *         growth past the byte bound. Declared owner-side through
     *         `graph_t::set_ring_source`; it is NOT a new knob on the wire. This declaration
     *         IS the ruled selector: RFC-0025's 2026-08-24 §4.4 selector erratum (#1204) makes
     *         the receiving vertex's own arm the one §4.4 binds, and demotes the subscription's
     *         `reliability` bits to carried-verbatim-read-by-nothing. Receiver-pays (Amendment
     *         2, §4.6.1): the party that funds the ring's bytes declares what its overflow
     *         means. */
    bool reliable = false;
    /** @brief STREAM drain cursor (RFC-0008 §E): ring APPENDS not yet flushed, so a
     *         propagate drains only what was appended; guarded by the vertex mutex. NOT a
     *         count of writes (#925) — a write lands on a SHED append too, fabricating a tail.
     *
     *         Lives here, not on `%vertex_ext_t`, because it counts entries of THIS ring: it
     *         dies with the ring and @ref release_all zeroes it, so "a non-zero cursor implies
     *         a ring" holds by construction and a vertex that never receives pays nothing for
     *         it (#1640). */
    std::uint64_t appended_since_flush = 0;

    /** @brief Link @p n in as the newest entry. */
    void push_back(ring_entry_t* n) noexcept {
        n->prev = tail;
        n->next = nullptr;
        (tail != nullptr ? tail->next : head) = n;
        tail = n;
        ++count;
    }

    /** @brief Unlink and return the oldest entry (the ring must not be empty). Its block is
     *         still reserved: the caller releases or reuses it. */
    [[nodiscard]] ring_entry_t* pop_front() noexcept {
        ring_entry_t* const n = head;
        head = n->next;
        (head != nullptr ? head->prev : tail) = nullptr;
        --count;
        return n;
    }

    /** @brief Release every held reservation, empty the ring and reset the drain cursor —
     *         the ONE place the charge/release pairing is closed, shared by the destructor, a
     *         `retention_t::NONE` declaration and `graph_t::set_ring_source`'s rebind.
     *         Idempotent. A non-empty ring always has a bound source: an entry exists only
     *         once a source served it. */
    void release_all() noexcept {
        while (head != nullptr) release_reservation(*source, pop_front());
        appended_since_flush = 0;
    }

    /** @brief Hand every reservation back before the block dies. Dropping the list without
     *         releasing them would leak the whole ring's byte budget on every teardown. */
    ~ring_state_t() { release_all(); }
    ring_state_t() = default;
    ring_state_t(const ring_state_t&) = delete;
    ring_state_t& operator=(const ring_state_t&) = delete;
};

/**
 * @brief One PUBLISHED effective-ACE merge (ADR-0050): immutable once published, read with no
 *        lock by @ref vertex_t::with_effective_aces under an edge pin (`%edge_pin.hpp`), and
 *        freed only once no pin announces it (#3281).
 *
 * A rebuild never edits a published merge; it builds the next one and swaps the pointer, so
 * an unlocked reader sees a whole merge or none. The merge it displaced is freed at once
 * unless a reader on another thread is evaluating it at that instant; such a merge hangs off
 * the published one through @ref prior until the next gate or rebuild on this vertex finds it
 * unpinned. Only this library type is freed there, so no embedder code runs on the gate.
 * Every block is drawn from the vertex extension's source, the graph's injected table
 * source, so a leftover merge is charged to the node that owns the vertex.
 */
struct acl_merge_t {
    /** @brief Take @p merged whole; its block and its source change hands. */
    explicit acl_merge_t(ace_table_t&& merged) noexcept : aces(std::move(merged)) {}

    /** @brief The merge: own ACEs, then the ancestors' INHERIT-flagged ones, nearest first. */
    ace_table_t aces;
    /** @brief Displaced merges a reader still pinned when they were swept, not yet freed.
     *         Written only under the vertex stripe lock (or on a chain no other thread can
     *         reach); a lock-free reader loads it only to learn whether there is anything to
     *         free. */
    std::atomic<acl_merge_t*> prior{nullptr};

    /**
     * @brief Free every merge on the detached chain @p chain that no edge pin announces, and
     *        hand back the rest. Call with no lock held, after the displacing store: the
     *        reclaimer's fence (`%detail_ep::gate_barrier`, a `membarrier` under the gate pin's
     *        plain announce) runs first, so a scan that finds a merge unpinned is final.
     * @return The merges still pinned, chained through @ref prior; all of @p chain when the
     *         fence failed, because no announcement could then be trusted.
     */
    static acl_merge_t* sweep(acl_merge_t* chain) noexcept {
        if (chain == nullptr || !detail_ep::gate_barrier()) return chain;
        acl_merge_t* kept = nullptr;
        while (chain != nullptr) {
            acl_merge_t* const next = chain->prior.load(std::memory_order_relaxed);
            if (detail_ep::is_pinned(chain)) {
                chain->prior.store(kept, std::memory_order_relaxed);
                kept = chain;
            } else {
                tr::mem::drop_in(chain->aces.source(), chain);
            }
            chain = next;
        }
        return kept;
    }

    /** @brief Free @p m and every merge on its @ref prior chain. Null-safe. */
    static void drop(acl_merge_t* m) noexcept {
        while (m != nullptr) {
            acl_merge_t* const next = m->prior.load(std::memory_order_relaxed);
            tr::mem::drop_in(m->aces.source(), m);
            m = next;
        }
    }
};

/**
 * @brief A vertex's `:acl` state — its parsed ACEs, the published effective merge and the cache
 *        word — LAZILY allocated on the first `:acl` write (#1640).
 *
 * Split off `%vertex_ext_t` so the extension block holds only what an ext-bearing vertex of
 * any kind can need: a HANDLER that installs a value seam, or a vertex carrying an app-field
 * table, allocated these 56 B (host) without ever being given an `:acl`. Drawn from the
 * extension block's own source, published once with a release CAS, and never freed before the
 * vertex — so the lock-free invalidator (@ref vertex_t::mark_acl_cache_dirty) can load it
 * without a pin. The ADR-0078 protocol is unchanged; only the word's home moved.
 */
struct acl_state_t {
    /** @brief Empty ACE tables drawn from @p src — the extension block's own source. */
    explicit acl_state_t(tr::mem::block_source_t& src) noexcept : aces(src) {}
    /** @brief Free the published merge and every merge still waiting on its chain; the vertex
     *         outlives every thread that evaluated it (the ADR-0069 §6 contract). */
    ~acl_state_t() { acl_merge_t::drop(eff.load(std::memory_order_acquire)); }
    acl_state_t(const acl_state_t&) = delete;
    acl_state_t& operator=(const acl_state_t&) = delete;

    /** @brief The `:acl` parsed into core-subset ACEs at write time (#81) — the ONLY stored
     *         ACL state (#907); guarded by the vertex mutex. `graph_t::acl_allows` evaluates
     *         this list and `graph_t::read_acl` RE-ENCODES it, so read-back is canonical by
     *         construction and cannot describe something other than what is enforced. The
     *         retired verbatim byte copy could: a shape that parsed to no ACEs cleared
     *         enforcement while still reading back as a payload — ACEs apparently present
     *         (⇒ closed) on an open vertex. One table block, subjects included (#2287). */
    ace_table_t aces;
    /** @brief The ADR-0050 cached effective-ACE merge (own + INHERIT-flagged ancestor ACEs,
     *         pre-merged in evaluation order), null until the first rebuild. Read LOCK-FREE
     *         (#3281); stored only under the vertex mutex, by a rebuild, while `acl_gen` is
     *         ODD. One pointer where the merge's table used to sit inline, so the state is
     *         smaller and the merge's header moves into its own block. Only the MERGE is
     *         cached, never a verdict — expiry evaluates at check time against the caller's
     *         now. */
    std::atomic<acl_merge_t*> eff{nullptr};
    /** @brief `:acl`-invalidation counter AND cache-validity stamp in ONE word (ADR-0078):
     *         ODD ⇒ `eff` is stale, EVEN ⇒ it is the merge published for exactly this
     *         value. Every invalidator (@ref vertex_t::set_acl, the placeholder revert,
     *         @ref vertex_t::mark_acl_cache_dirty) advances it lock-free to the next ODD
     *         value; a rebuilder publishes by CAS-ing the value it snapshotted BEFORE its walk
     *         to that value + 1, so an invalidation landing anywhere in the rebuild defeats
     *         the CAS — there is no second word whose store could be lost. Folding the stamp
     *         into the counter keeps the gate's fast path at ONE atomic load, exactly what the
     *         retired dirty flag cost; a separate stamp word measured ~1% on `acl-inherit-d4`.
     *         32-bit: a wrap onto a stale-but-EVEN value needs 2^31 `:acl` writes on ONE
     *         vertex, unreachable at control-plane rates. Starts at 1 — never built ⇒ stale. */
    std::atomic<std::uint32_t> acl_gen{1};
    /** @brief True once an `:acl` has been written here; guarded by the vertex mutex and read
     *         only by the `:acl` read-back (#907). The one fact @ref aces cannot carry: an
     *         EMPTY container ACL is the sanctioned clear-enforcement write, and it must keep
     *         reading back as an empty ACL rather than as the NOT_FOUND of a vertex that was
     *         never given one — a distinction the retired byte copy drew implicitly, by being
     *         non-empty. Lands in the padding beside `%acl_gen`: zero extra bytes. */
    bool acl_present = false;
};

/**
 * @brief The lazily-allocated COLD half of a vertex (issue #361 §1): every member a plain
 *        STORED_VALUE leaf with default storage policy, no handlers, and no `:acl` never touches.
 *
 * ADR-0021 rule 2 ("the machinery is pay-for-what-you-use") applied to RAM: the common
 * MCU leaf keeps no such block and pays nothing here. Allocated at most once —
 * at registration when the identity needs it (STREAM role or user handlers), or later
 * under the vertex mutex on the first `:acl` write or owner-side storage declaration —
 * and never freed before the vertex (the insert-only ADR-0057 lifetime), so a published
 * pointer stays valid for every reader.
 */
struct vertex_ext_t : cold_block_t {
    /** @brief What the vertex's cold word carries in its low bit when this block is the newer
     *         one (`vertex_t::cold_`). */
    static constexpr std::uintptr_t kColdTag = 1;

    /** @brief The VALUE seam (on_read/on_write/on_children), LAZILY allocated (ADR-0058
     *         Step 2) iff one of the three was installed at registration — handler
     *         PRESENCE, not role — so a plain leaf / app-field vertex keeps this null
     *         and never pays its 48 B (host).
     *
     *         **Read lock-free** (@ref vertex_t::handlers loads it with no stripe lock,
     *         on the hot path). It is therefore an ATOMIC pointer, not a `unique_ptr`:
     *         registration publishes with `store(release)` and retirement
     *         (`vertex_t::revert_to_placeholder`) swaps it to `nullptr` with
     *         `exchange(acq_rel)`. A swapped-out
     *         block is **never freed under a concurrent reader** — the graph parks it, and
     *         the embedder frees the park through `graph_t::collect()` (#576; ADR-0057's
     *         insert-only discipline extended to the seam: emptied, never dangled). Keeping
     *         the park OFF the per-vertex block costs an app-field / leaf vertex zero extra
     *         bytes. The live block here is freed by this ext's destructor. */
    std::atomic<value_handlers_t*> handlers{nullptr};
    /** @brief The RECEIVER's STREAM ring state (docs/reference/11 role 2), LAZILY allocated on
     *         the first append or the first `graph_t::set_ring_source` (#388): when the
     *         entries were a `std::deque`, its ~512 B map node was allocated at CONSTRUCTION,
     *         which every ext-bearing vertex (handlers, app fields, `:acl`, an owner-declared
     *         storage magnitude) paid even though only the STREAM role ever appends. Null ⇒
     *         no ring. Guarded by the vertex mutex.
     *
     *         ONE pointer for the whole of @ref ring_state_t — the entries, the injected
     *         source, the pressure arm and the gap census — so RFC-0025 §4.6.1's byte bound
     *         moves `sizeof(vertex_ext_t)` by NOTHING and a non-receiving ext-bearing vertex
     *         pays nothing for it. */
    ring_state_t* ring = nullptr;
    /** @brief The vertex's `:acl` state (@ref acl_state_t), LAZILY allocated on the first
     *         `:acl` write and never freed before the vertex (insert-only, like this block).
     *         Null ⇒ no `:acl` was ever written, so there is no list to enforce and no cached
     *         merge to invalidate. ATOMIC because @ref vertex_t::mark_acl_cache_dirty loads it
     *         with no lock; every other reader holds the stripe lock.
     *
     *         Behind a pointer since #1640: the two ACE lists and the cache word were 56 B of
     *         every ext-bearing vertex, and most of those (a HANDLER, an app-field vertex)
     *         never carry an `:acl`. */
    std::atomic<acl_state_t*> acl{nullptr};
    /**
     * @brief STREAM ring depth — how many entries the receiver's @ref ring retains under
     *        `retention_t::N` (RFC-0028 §5.4; RFC-0022 §3.C).
     *
     * OWNER-SIDE state, not protocol QoS: it encodes what the APPLICATION wants retained,
     * which no peer can supply. It is the retention INTENT; the BOUND is the bytes the
     * receiving vertex's injected source will fund (RFC-0025 §4.6), and the two compose —
     * the intent retires an entry before the bound charges the next one, and a shortfall
     * surfaces through §4.4's pressure contract rather than as a silent shrink. Declared
     * host-side through `graph_t::set_retention`, exactly like the delivery mode; it has
     * **no wire surface at all** — neither readable nor writable remotely. Guarded by the
     * vertex mutex, which already guards the ring it bounds, and re-read on every append
     * (the `%store` verb) under that same hold. Costs a retaining STREAM zero extra bytes:
     * `retention_t::N` is what draws this block, and a STREAM declared `NONE` keeps none.
     */
    std::uint32_t retention_depth = 1;
    /**
     * @brief This vertex's copy-or-share hint (RFC-0022 Amendment 3), a @ref share_hint_t.
     *
     * Owner-side like @ref retention_depth, and for the same reason: it is a deployment
     * copy/share trade, not a quality-of-service property, so it has no wire surface.
     * Declared through @ref vertex_policy_t::share_hint; a vertex that never declared one
     * answers the build's @ref default_config_t::kDefaultShareHint, and this member starts at
     * `DEFAULT`. Read on every view-delivered write (`%op_resolve_walk.hpp`) with no lock, so it
     * stays ONE inline load off this block, a relaxed atomic one because a retire or a declaration
     * stores it under that read. One byte, in the word it shares with @ref retention_depth.
     */
    std::atomic<std::uint8_t> share_hint{0};
    /** @brief The RFC-0010 APP-FIELD group (ADR-0058 Step 2) — the descriptor table plus
     *         its `on_app_field_write` apply seam, LAZILY allocated: a vertex with no app
     *         fields and no apply seam keeps this null. Guarded by the vertex mutex,
     *         insert-only. Null ⇒ the closed `ENOTTY` default (pre-RFC `:schema` shape). */
    app_field_group_t* app = nullptr;

    /** @brief An empty block drawn after @p older, or first and from @p src (the graph's table
     *         source). Every block hung off it (the value seam, @ref ring, @ref app and the app
     *         table) is drawn from its source and returned there (#1778). */
    vertex_ext_t(cold_block_t* older, tr::mem::block_source_t& src) noexcept
        : cold_block_t(older, src) {}
    /** @brief Free the live handler block, the ring state and the app group to the source.
     *         `handlers` is a raw atomic pointer (for lock-free reads) so it does not
     *         self-free. Blocks parked by retirement live on the graph, not here. The ring's
     *         reservations go back through `~ring_state_t`, which owns that pairing. */
    ~vertex_ext_t() {
        tr::mem::block_source_t& src = source();
        tr::mem::drop_in(src, handlers.load(std::memory_order_acquire));
        tr::mem::drop_in(src, ring);
        tr::mem::drop_in(src, acl.load(std::memory_order_acquire));
        tr::mem::drop_in(src, app);
    }
};

/**
 * @brief An L4 graph vertex: a named, addressable position holding a value, a bounded
 *        history, or a user handler (docs/reference/11 §roles).
 *
 * Pinned in place (the atomic last-known-value slot + mutex + condvar are non-movable) and
 * always handled via a `vertex_handle_t` returned by `graph_t::register_vertex` (ADR-0056). The
 * read/write hot path takes no vertex lock (an atomic shared_ptr swap); the mutex guards only the
 * history ring, the subscriber list, and the await waiter accounting. Non-copyable.
 *
 * The public surface is a VERB interface — reading the stored value (@ref read_stored),
 * readiness (@ref wake_waiters / @ref wait_for_change), edges
 * (@ref add_edge / @ref clear_edge / @ref snapshot_edges), and ACL state (@ref set_acl /
 * @ref with_acl / @ref with_aces / @ref with_effective_aces) — each verb taking the vertex mutex
 * internally (the LKV slot stays
 * lock-free). `graph_t` keeps what SPANS vertices: routing, ancestor walks, fan-out
 * dispatch legs, the effective-ACL walk, admission, and the field surface.
 *
 * The PUBLISHING half of storage is not on that surface: `%store`, like the map-lock mutators,
 * is private with `graph_t` as its sole friend (#867, #1300), because every publish must pass
 * `graph_t::store_value` — the one seam that gates the write, injects the ADR-0039 resource and
 * counts what the publish shed. Owners reach the stored value's queue semantics through
 * `graph_t::history` / `graph_t::drain_unflushed` / `graph_t::mark_flushed` instead.
 */
class vertex_t {
   public:
    /** @brief The no-heap small-fan-out snapshot width (@ref snapshot_edges buffer size). */
    static constexpr std::size_t kInlineFanout = edge_snapshot_t::kCapacity;

    /**
     * @brief What @ref add_edge answers when the edge could NOT be admitted — the injected
     *        resource is exhausted (#477: the writer soft-fails by value; a `bad_alloc` under
     *        `-fno-exceptions` would be an `abort()`, and admission is reachable from a peer's
     *        bytes since RFC-0014).
     *
     * A caller that sees it must NOT count a listener: nothing was appended and nothing was
     * published, so the vertex is exactly as it was.
     */
    static constexpr std::size_t kNoSlot = static_cast<std::size_t>(-1);

    /** @brief The longest NAME record a vertex can reference: what `%name_len_`'s bits hold.
     *         A packed record is one length byte plus at most 255 segment bytes (RFC-0018), so
     *         every record the graph mints fits with room to spare. */
    static constexpr std::size_t kMaxNameBytes = (std::size_t{1} << 9) - 1;

    /** @brief Construct a vertex with its role, own canonical NAME record (ADR-0057 — one
     *         segment, not the full key), and handlers. The cold extension block is
     *         allocated, from @p src, only if this identity needs one (#361 §1).
     *
     *  The vertex REFERENCES @p name and copies nothing (#2672): the bytes must stay valid,
     *  unchanged, for the vertex's whole life. The graph keeps every name in its own name
     *  block, which lives as long as the graph; a vertex built outside a graph names bytes
     *  that outlive it. A record longer than @ref kMaxNameBytes is a caller bug and stops the
     *  node.
     *
     *  The graph builds every vertex as a handler-less placeholder (no allocation) and
     *  installs an identity through `%fill`, whose refusal is a value. A standalone
     * vertex built WITH handlers whose @p src refuses the extension block stops the node
     *  (`%mem::exhausted_at_init`): a constructor has no other way to answer. */
    vertex_t(role_t role, std::span<const std::byte> name, handlers_t handlers,
             tr::mem::block_source_t& src = tr::mem::table_source())
        : name_(name.data()), role_(role), name_len_(static_cast<std::uint32_t>(name.size())) {
        if (name.size() > kMaxNameBytes) std::abort();
        if (!adopt_identity(handlers, src)) tr::mem::exhausted_at_init(src, "vertex_t");
    }

    vertex_t(const vertex_t&) = delete;
    vertex_t& operator=(const vertex_t&) = delete;

    /** @brief Free the cold extension block (allocated at most once, ADR-0057 lifetime) and
     *         flush the edge block's published + parked arrays (`edge_block_t`'s destructor
     *         states the outlive-the-publishers contract that makes this safe). */
    ~vertex_t() {
        if (children_ != nullptr) tr::mem::drop_in(children_->sorted.source(), children_);
        const std::uintptr_t w = cold_.load(std::memory_order_acquire);
        if (w == 0) return;
        // The newer cold block goes first: it reads its source through the older one (#2675).
        tr::mem::block_source_t& src = newer_cold(w)->source();
        vertex_ext_t* const e = cold_as<vertex_ext_t>(w);
        edge_block_t* const b = cold_as<edge_block_t>(w);
        const bool ext_first = (w & 1) == vertex_ext_t::kColdTag;
        if (ext_first) tr::mem::drop_in(src, e);
        tr::mem::drop_in(src, b);
        if (!ext_first) tr::mem::drop_in(src, e);
    }

    /**
     * @brief This vertex's behavioral role.
     *
     * A RELAXED atomic load (#1477). The read is lock-free and on the write hot path, while
     * the writers (`%fill`, @ref revert_to_placeholder) run under the graph's unique map
     * lock — so the load is unordered by construction and may observe either the retiring
     * occupant's role or the placeholder default. What the atomic buys is that the race is
     * WELL-DEFINED rather than UB; it does NOT serialise a write against a retire (see the
     * doctrine note at `graph_t::write`).
     */
    [[nodiscard]] role_t role() const noexcept { return role_.load(std::memory_order_relaxed); }
    /** @brief This vertex's own canonical NAME record (its single path segment, ADR-0057);
     *         empty at the root. The full key is a parent-walk concatenation
     *         (`graph_t`'s `try_build_key`). */
    [[nodiscard]] std::span<const std::byte> name() const noexcept { return {name_, name_len_}; }
    /**
     * @brief Whether the lazily-allocated cold extension block EXISTS on this vertex (#361 §1).
     *
     * A RAM-census observable, not a data-plane predicate: it is the one fact about the
     * pay-for-what-you-use split that no functional surface reveals, and `bench_qos_census`
     * plus the RFC-0022 host tests are its only callers. It used to be spelled by comparing
     * `settings()`'s returned ADDRESS against the shared `kDefaultSettings` constant; RFC-0022
     * deleted both, so the question needs a name of its own rather than an idiom.
     */
    [[nodiscard]] bool has_extension_block() const noexcept { return ext_block() != nullptr; }

    /**
     * @brief This vertex's copy-or-share hint (RFC-0022 Amendment 3): the build's
     *        @ref default_config_t::kDefaultShareHint unless it declared `SHARE` or `COPY`.
     *
     * ONE inline load and nothing more: it is read on EVERY view-delivered write
     * (`%op_resolve_walk.hpp`), so it may never become an ancestor walk. Nothing is
     * inherited (RFC-0022 §3.F) — a vertex that was never given a hint answers the build's
     * default, whatever its ancestors hold. At the stock `DEFAULT` the mapping folds away.
     */
    [[nodiscard]] share_hint_t share_hint() const noexcept {
        const vertex_ext_t* e = ext_block();
        if (e == nullptr) return kDefaultShareHint;
        return effective_share_hint(
            static_cast<share_hint_t>(e->share_hint.load(std::memory_order_relaxed)));
    }
    /**
     * @brief Whether this vertex bears a value seam: the block retirement detaches and parks.
     *
     * Stable only under the graph's unique map lock, which every writer of the seam holds;
     * the graph counts it there to size the park before a retirement.
     */
    [[nodiscard]] bool has_value_seam() const noexcept {
        const vertex_ext_t* e = ext_block();
        return e != nullptr && e->handlers.load(std::memory_order_relaxed) != nullptr;
    }
    /** @brief This vertex's user handlers (Handler role behavior + the `on_children` seam);
     *         an all-empty shared constant when no extension block. */
    [[nodiscard]] const value_handlers_t& handlers() const noexcept {
        static const value_handlers_t kNoHandlers{};
        const vertex_ext_t* e = ext_block();
        if (e == nullptr) return kNoHandlers;
        // Lock-free acquire load of the atomic seam pointer. It is published once at
        // registration and, on retirement, swapped to nullptr — the swapped-out block is
        // parked (never freed) so the reference we return here stays valid even if a
        // concurrent retire fires between this load and the caller's deref. A load that
        // races the swap sees either the old block (still alive, parked) or nullptr; both
        // are safe.
        const value_handlers_t* h = e->handlers.load(std::memory_order_acquire);
        return h != nullptr ? *h : kNoHandlers;
    }

    // -- Composite tree links (ADR-0057) -------------------------------------------------
    //
    // The graph is a Composite of vertices: each node owns its children (one non-moving
    // unique_ptr allocation per child, so vertex_t* stay stable for the graph's lifetime)
    // and points at its parent. Children/registered are guarded by graph_t's map lock
    // (unique for mutation, shared for walks); the parent pointer and name bytes are
    // immutable after construction, so parent-chain walks (bubbling, the ACL inheritance
    // walk) run LOCK-FREE.

    /** @brief The owning parent node (`nullptr` only at the graph root).
     *  @note Immutable once linked — safe to walk without any lock. */
    [[nodiscard]] vertex_t* parent() const noexcept { return parent_; }

    /** @brief True once a registration filled this node; false for a placeholder — a
     *         structural intermediate level that `find` / `read_children` must not surface
     *         (matching the flat-map behavior where missing intermediates did not exist).
     *  @note Written under the graph's map lock. Read under it, or lock-free by the access
     *        check's recheck (`graph_t::acl_allows`) and the slot deref (#1939), each of
     *        which follows this relaxed load with an acquire fence. */
    [[nodiscard]] bool registered() const noexcept {
        return registered_.load(std::memory_order_relaxed) != kPlaceholder;
    }

    /** @brief True while a registration below this vertex is refused (`seal`). Read under
     *         the graph's map lock. */
    [[nodiscard]] bool sealed() const noexcept {
        return registered_.load(std::memory_order_relaxed) == kSealed;
    }

    /**
     * @brief True iff this vertex is a `:children[]` MEMBER of its parent — registered and
     *        not enumeration-hidden (RFC-0014 §3, S4).
     *
     * The enumeration-hide seam RFC-0014 §3 says "the implementation must add": the RFC-0014
     * creator endpoint `<net_root>/<module>/conn` is a real, registered, addressable vertex —
     * `find` resolves it, a `SPEC`/`NAME` write executes on it, `conn:schema` reads it — but
     * it is NOT one of the module's connections, and a topology walker that treats every
     * `:children[]` member as a link descends into a control vertex with no peer behind it
     * (the concrete bug the TypeScript client had to work around in #1302).
     *
     * Deliberately NARROWER than "invisible": hiding is a member-listing property only.
     * `registered()` — which governs `find`, retirement walks, the branch/leaf fork
     * (@ref has_registered_child) and the owner-side `for_each_vertex` census — is untouched,
     * because RFC-0014 §6 makes `read <module>/conn:schema` the *sanctioned* creatability
     * probe: the endpoint has to stay addressable precisely BECAUSE it is unlisted.
     *
     * @note Read/written under the graph's map lock, like @ref registered.
     */
    [[nodiscard]] bool enumerable_member() const noexcept {
        return registered() && !test_flag(flag_t::ENUM_HIDDEN, std::memory_order_relaxed);
    }

    /**
     * @brief This vertex's retirement generation (ADR-0062).
     *
     * Bumped every time retirement re-virginizes this object, so a holder of a CACHED
     * resolution can tell "the same vertex" from "the same address, a new occupant". A
     * @ref vertex_handle_t carries the generation it was minted under and every graph door
     * compares the two (#3428), so a stale handle never addresses the revived path's new
     * owner.
     */
    [[nodiscard]] std::uint32_t retire_gen() const noexcept {
        return retire_gen_.load(std::memory_order_acquire);
    }

    /**
     * @brief Is this still the registration whose @ref retire_gen was @p gen?
     *
     * False once the vertex is unregistered, and once a retire moved its generation even if a
     * new registration has since filled the address. Both loads are relaxed: every caller
     * orders the test after whatever it read of the registration (a fence, an acquire load, or
     * a lock a retire also takes), and a retire unregisters and bumps before it clears anything.
     */
    [[nodiscard]] bool same_registration(std::uint32_t gen) const noexcept {
        return registered_.load(std::memory_order_relaxed) != kPlaceholder &&
               retire_gen_.load(std::memory_order_relaxed) == gen;
    }

   private:
    friend class graph_t;  // sole caller of the map-lock mutators below (#867).

    /**
     * @brief Fill this node with a registration's identity: set the role and handlers, and
     *        mark it @ref registered.
     *
     * Called under the graph's UNIQUE map lock — either on a freshly constructed node or on
     * a placeholder being registered in place (the allocation never moves, ADR-0057).
     *
     * @param src The graph's table source, which the extension block is drawn from when this
     *            identity needs one.
     * @retval false @p src refused the identity's blocks (#1778): nothing was installed and
     *         the node is still an unregistered placeholder.
     */
    [[nodiscard]] bool fill(role_t role, const handlers_t& handlers, tr::mem::block_source_t& src) {
        if (!adopt_identity(handlers, src)) return false;
        role_.store(role, std::memory_order_relaxed);  // atomic since #1477 — see @ref role
        registered_.store(kRegistered, std::memory_order_release);
        // Maintain the parent's lock-free fork bit (#652). Setting is unconditional and
        // idempotent; the root has no parent, and nothing asks about the root's parent.
        if (parent_ != nullptr) parent_->set_flag(flag_t::REGISTERED_CHILD, true);
        return true;
    }

    /** @brief Flip this vertex back to a placeholder (invisible to `find`) — retirement's
     *         inverse of the `registered_ = true` in `fill`. Map-lock state; the caller
     *         (`graph_t::retire`) MUST hold the graph map lock, same as `fill`'s writer.
     *         Pairs with @ref revert_to_placeholder, which clears the vertex's own state,
     *         and runs BEFORE it: a release store, so an access check that read the cleared
     *         ACEs sees the flag down (`graph_t::acl_allows`). */
    void mark_unregistered() noexcept {
        if (registered_.load(std::memory_order_relaxed) == kPlaceholder)
            return;                                                  // placeholders too
        registered_.store(kPlaceholder, std::memory_order_release);  // a seal goes with it
        // Clearing needs to know whether any SIBLING is still registered, so it recomputes
        // rather than decrementing. That is a walk of the parent's children — but only at
        // retirement, under the unique map lock the caller already holds, and only for a
        // vertex that was actually registered. A counter would avoid the walk and cost four
        // bytes of `vertex_t`, which the size gate does not have to spare.
        if (parent_ != nullptr) parent_->refresh_registered_child();
    }

    /** @brief With @p on, refuse every registration below this just-filled vertex until
     *         `unseal` or its retirement; without, leave it registered. Map-lock state,
     *         written under the unique map lock. */
    void seal(bool on) noexcept {
        // Release, as `fill`'s own store: a lock-free reader that sees this value and fences
        // (`graph_t::registered_vertex_at`) is ordered after the registration it completes.
        registered_.store(static_cast<std::uint8_t>(kRegistered + std::uint8_t{on}),
                          std::memory_order_release);
    }

    /** @brief Lift `seal`; a vertex retired meanwhile stays a placeholder. */
    void unseal() noexcept {
        std::uint8_t sealed = kSealed;
        (void)registered_.compare_exchange_strong(sealed, kRegistered, std::memory_order_relaxed);
    }

    /**
     * @brief Drop this vertex out of its parent's `:children[]` listing without touching
     *        @ref registered — the RFC-0014 §3 hide seam. Unique-map-lock callers only
     *        (@ref graph_t::hide_from_enumeration is the sole one).
     *
     * One-way on purpose: the only unhide is retirement, which re-virginizes the vertex and
     * clears the bit with the rest of its identity. A vertex whose listing status could flip
     * back and forth would be a second, mutable source of truth about what a module contains.
     */
    void mark_enumeration_hidden() noexcept { set_flag(flag_t::ENUM_HIDDEN, true); }

    /**
     * @brief Record that this vertex DECLARED a `:schema` catalog (RFC-0014 Amendment 3).
     *
     * The catalog itself is the graph's — see `graph_t::declare_schema_catalog` for why it is
     * not here. This bit is the whole of the per-vertex cost, and it is why a vertex that
     * declares nothing pays not one byte and not one dereference for the feature: a `:schema`
     * read tests this already-hot flags word and stops.
     * Set by the graph under the map lock at registration; cleared by
     * @ref revert_to_placeholder, so a retired vertex's catalog is never served for its
     * successor.
     */
    void mark_schema_catalog() noexcept { set_flag(flag_t::SCHEMA_CATALOG, true); }

    /** @brief True iff this vertex declared a `:schema` catalog (RFC-0014 Amendment 3) — the
     *         one-load precondition for consulting the graph's catalog nodes. */
    [[nodiscard]] bool has_schema_catalog() const noexcept {
        return test_flag(flag_t::SCHEMA_CATALOG, std::memory_order_relaxed);
    }

    /**
     * @brief Record that this vertex installed an ADMISSION filter (@ref handlers_t::on_admit /
     *        @ref handlers_t::on_app_field_admit) or the app-field read seam
     *        (@ref handlers_t::on_app_field_read), which rides the same declaration node.
     *
     * The filters themselves are the graph's — see `graph_t::admissions_` for why they are not
     * here — and this bit is the whole of the per-vertex cost. Set by the graph under the map
     * lock at registration; cleared by @ref revert_to_placeholder, so a retired vertex's filter
     * can never judge its successor's writes.
     */
    void mark_admission() noexcept { set_flag(flag_t::ADMISSION, true); }

    /**
     * @brief True iff this vertex installed an admission filter (@ref handlers_t::on_admit) —
     *        the store path's one-load precondition for consulting the graph's filter list.
     *
     * The same shape, and the same argument, as `has_schema_catalog`: a vertex that installed
     * no filter pays one relaxed test of an already-hot word and no dereference, so the seam
     * costs the plain leaf write nothing — and, the point of the placement, it costs the
     * SEAM-BEARING vertices nothing either.
     */
    [[nodiscard]] bool has_admission() const noexcept {
        return test_flag(flag_t::ADMISSION, std::memory_order_relaxed);
    }

    /**
     * @brief Record that this vertex carries a CREATION HOOK (RFC-0030 §7.2). The hook rides
     *        the graph's admission node, like the app-field read seam; this bit is what keeps a
     *        miss under a parent with no hook from walking the graph's list. Set by the graph
     *        under the map lock; cleared with the other declarations.
     */
    void mark_creation_hook() noexcept { set_flag(flag_t::CREATION_HOOK, true); }

    /** @brief True iff this vertex carries a creation hook (RFC-0030 §7.2). */
    [[nodiscard]] bool has_creation_hook() const noexcept {
        return test_flag(flag_t::CREATION_HOOK, std::memory_order_relaxed);
    }

   public:
    /** @brief Recompute `flag_t::REGISTERED_CHILD`. Unique-map-lock callers only. */
    void refresh_registered_child() noexcept {
        bool any = false;
        for_each_child([&any](const vertex_t& c) { any = any || c.registered(); });
        set_flag(flag_t::REGISTERED_CHILD, any);
    }

    /**
     * @brief True iff at least one DIRECT child is registered — the branch/leaf fork of the
     *        plain read surface, answered without taking the graph's map lock (#652).
     *
     * This used to be `graph_t::has_registered_child`, which took `map_mutex_` shared and
     * walked the child list to compute the same predicate. That lock was the single largest
     * term on the read path and, being process-wide, it capped **every** read in the process
     * at roughly 20 M/s no matter how many cores or how disjoint the vertices: short-circuit
     * it and twenty-four readers on distinct vertices go from 19.7 to 165.3 M ops/s. A
     * blocking lock does not collapse the way a spin lock does — it plateaus — which is
     * exactly why this was invisible for so long: a flat aggregate reads like "scales fine"
     * until you notice that flat across a 24x thread range means each thread is 24x slower.
     *
     * The counter is mutated only by `fill` and `mark_unregistered`, both of which run
     * under the graph's UNIQUE map lock, so mutations are already serialized; the atomic is
     * what makes the *read* race-free. A reader concurrent with a registration may observe
     * either side of it — exactly as it could when the fork took a shared lock, since the
     * API orders a `read` against a concurrent `register_vertex` no more strongly than this.
     * The composed branch read re-acquires the map lock for its own walk, so the ordering
     * that walk depends on is not this counter's to provide. One observable follows from
     * that gap: a read racing the retirement of the LAST registered child may see the bit
     * set here and then find no registered child under the walk's lock, composing the
     * root alone — a POINT with zero child records. That reply is LEGAL, byte-identical
     * to the fully READ-ACL-pruned reply RFC-0016 §B produces deterministically (erratum
     * 2026-08-13, #1030) — a transient in frequency, not a new shape.
     */
    [[nodiscard]] bool has_registered_child() const noexcept {
        return test_flag(flag_t::REGISTERED_CHILD, std::memory_order_acquire);
    }

   private:
    /**
     * @brief Adopt @p child into this node's child list and link its parent pointer.
     *
     * The list block is lazily allocated on the FIRST child (#380 §1): a leaf — the
     * common MCU vertex — keeps `children_` null and pays exactly one pointer. The
     * list stays sorted by name record, so a wide composite resolves a child in
     * O(log children); each entry carries the child's `%name_prefix` beside its pointer,
     * which is the whole of the sync this insert-only list needs: a name is written once,
     * before the link, and never renamed. The `vertex_t` itself never moves (only owning
     * pointers do).
     * The list and @p child must both come from @p src (`graph_t::table_source`, #1778):
     * on success the list OWNS @p child and returns its block to that source when this
     * vertex is destroyed.
     * @note Called under the graph's UNIQUE map lock.
     * @return The adopted child (its stable address), or null when @p src refused the list's
     *         growth — then nothing changed and @p child is still the caller's.
     */
    [[nodiscard]] vertex_t* add_child(vertex_t* child, tr::mem::block_source_t& src) noexcept {
        if (children_ == nullptr) {
            children_ = tr::mem::make_in<children_t>(src, src);
            if (children_ == nullptr) return nullptr;
        }
        // The list grows by 4 up to 16, then by a quarter (#2676), not by the array's default
        // doubling: an entry is a pointer and a prefix, so doubling's up-to-half slack
        // costs a wide parent up to one more entry per child, and a parent holds most of a node's
        // vertices. Growth stays geometric, so an insert is still amortized O(1) copies on top of
        // its shift.
        const std::size_t n = children_->sorted.size();
        if (n == children_->sorted.capacity() &&
            !children_->sorted.reserve(n + std::max<std::size_t>(n / 4, 4)))
            return nullptr;
        const name_prefix_t prefix = name_prefix(child->name());
        const child_entry_t* const pos = children_->find(child->name(), prefix).at;
        const child_entry_t entry{.child = child, .prefix = prefix};
        if (children_->sorted.emplace_at(static_cast<std::size_t>(pos - children_->sorted.begin()),
                                         entry) == nullptr)
            return nullptr;
        child->parent_ = this;
        return child;
    }

   public:
    /**
     * @brief The child whose own NAME record equals @p record byte-for-byte, or `nullptr` —
     *        one level of the O(segments) resolution walk (ADR-0057).
     * @note Called under the graph's map lock (shared suffices).
     */
    [[nodiscard]] vertex_t* child_by_record(std::span<const std::byte> record) const noexcept {
        if (children_ == nullptr) return nullptr;
        return children_->find(record, name_prefix(record)).child;
    }

    /**
     * @brief Run @p f over every child (placeholders included), in sorted name-record
     *        order — member enumeration and the RFC-0005 subtree-counter walks.
     * @note Called under the graph's map lock (shared suffices); @p f must not mutate
     *       the tree.
     */
    template <typename F>
    void for_each_child(F&& f) const {
        if (children_ == nullptr) return;
        for (const child_entry_t& e : children_->sorted) f(*e.child);
    }

    /**
     * @brief Run @p f over every DESCENDANT (this vertex excluded), pre-order, **iteratively**.
     *
     * The subtree counterpart of @ref for_each_child, and the reason it exists is stack safety:
     * the four subtree walks in `graph.cpp` were **self-recursion**, one frame per graph level at
     * 32–208 B a level, and graph depth is a vertex's path segment count — which nothing on the
     * wire path bounds. `kMaxSegments` is enforced only in `path_t::parse`, the *local* string
     * builder; `graph_t::register_vertex_key` takes raw key bytes and counts nothing, so a
     * registration (a creation hook's, driven by a peer) can make a vertex deep enough to
     * overflow the stack of a walk it then triggers
     * (`:subscribers[]`, RETIRE, `:acl`). See #690.
     *
     * **Descends with no auxiliary storage at all** — no explicit stack, so nothing to allocate
     * and nothing to fail. It ascends via the parent link and re-finds its position among its
     * siblings by binary search on its own NAME record, which the `sorted` list already supports
     * (the same search `child_by_record` uses). That costs O(log children) per ascent
     * instead of the O(1) an explicit stack would give, and buys back an error channel the two
     * `void` callers could not have carried without a signature change.
     *
     * @note Same contract as @ref for_each_child — called under the graph's map lock, and @p f
     *       MUST NOT mutate the tree — the walk holds no snapshot and re-reads `sorted` on every
     *       ascent, so an insertion mid-walk would move the position it is about to resume from.
     */
    template <typename F>
    void for_each_descendant(F&& f) {
        vertex_t* cur = first_child();
        if (cur == nullptr) return;
        for (;;) {
            f(*cur);
            if (vertex_t* const down = cur->first_child(); down != nullptr) {
                cur = down;
                continue;
            }
            // Leaf: climb until some ancestor has a next sibling. `this` is the sentinel and is
            // never visited — but the sibling test must come FIRST even when the parent IS
            // `this`, or the walk returns at the end of the leftmost spine and never reaches
            // this vertex's second child. (It did exactly that; `edge_eviction` caught it.)
            for (;;) {
                vertex_t* const up = cur->parent_;
                if (up == nullptr) return;
                if (vertex_t* const sib = up->next_sibling_of(*cur); sib != nullptr) {
                    cur = sib;
                    break;
                }
                if (up == this) return;  // no sibling left at the top level — subtree exhausted
                cur = up;
            }
        }
    }

    // -- storage & readiness ----------------------------------------------------------

    /**
     * @brief What a `%store` SHED under allocation pressure — reported BY REFERENCE,
     *        never counted here (#1003).
     *
     * The same division of labour @ref snapshot_drops_t states for the fan-out plane, for the
     * same reason: `vertex_t` is the storage layer and owns no counters, so it reports the
     * tally and `graph_t` folds it through the single exhaustive counting door. A shed the
     * storage layer knows about and the graph never hears of is exactly the defect — a whole
     * STREAM fan-out was abandoned under memory pressure while `graph_t::delivery_drops()`,
     * the one observable, read zero.
     *
     * The width is the CALLER's call, not this struct's: whether a shed append cost a
     * delivery depends on whether the ring drain *was* the delivery (it is for the write and
     * sweep paths; it is not for a branch notify, which fans the slice out eagerly and then
     * flushes the cursor). See `graph_t::count_store_drops`.
     */
    struct store_drops_t {
        /** @brief The RECEIVER's STREAM ring could not admit: its injected source declined the
         *         reservation and the ring had nothing left to shed, so the entry never
         *         entered the ring. The LKV publish ABOVE it still landed — the write succeeds
         *         (RFC-0008 §E, bounded-lossy history), and what is lost is the delivery a
         *         later drain would have made. */
        bool ring_append = false;
        /** @brief How many queued entries the best-effort arm SHED to make room (RFC-0025
         *         §4.4: "shed the oldest, whole, never partial"). Each one is both a lost
         *         delivery and a `tr::flow::address_shift_gap` point; silence here is the one
         *         behaviour the RFC forbids. */
        std::uint64_t ring_shed = 0;
        /** @brief Did this store shed anything? The ONE test a clean write pays. */
        [[nodiscard]] bool any() const noexcept { return ring_append || ring_shed != 0; }
    };

    /**
     * @brief The STACK-FIRST buffer a STREAM ring's unflushed window is taken into (#1713):
     *        the first @ref kInline entries live in the caller's frame, a wider window spills
     *        once to the heap.
     *
     * The write path fills it in the SAME stripe-lock section that admits the entry
     * (`%ring_admit`'s take out-param), and the sweep path through %take_unflushed, so a
     * STREAM write is one lock section and — in the common case, where the window is the
     * write's own entry — no allocation at all. The heap `std::vector` it replaces cost a
     * malloc/free per write on a host, and two pairs on a `-fno-exceptions` target, where the
     * nothrow reserve probes before it commits.
     *
     * It is transient caller storage, never a library-held buffer: it lives for one delivery and
     * holds refcount shares of entries the ring already owns. The spill keeps the old drain's
     * contract exactly — a window that cannot be snapshotted is NOT taken, so the cursor stays
     * put and the next covering flush re-takes it (deferred, never lost, #477).
     */
    class ring_take_t {
       public:
        /**
         * @brief The in-frame width: 4 entries — 32 B on a 64-bit host, 16 B on rv32.
         *
         * A STREAM write's window is its OWN entry (the fused take empties the cursor every
         * write, so a concurrent writer takes its own entries too); a wider window only comes
         * from `assign`s queued without a flush. Four covers a write behind a short burst of
         * those, and the slots cost less than one `%edge_view_t` of frame. A strategy knob, not
         * a limit: a wider window spills and is delivered whole (STYLE.md, counting doctrine 6).
         */
        static constexpr std::size_t kInline = 4;

        /** @brief An empty take whose spill, if one is ever needed, draws from @p src (the
         *         graph's value source, #1778); nothing allocated. */
        explicit ring_take_t(tr::mem::block_source_t& src) noexcept : spill_(src) {}
        /** @brief Non-copyable — transient delivery storage, never a value. */
        ring_take_t(const ring_take_t&) = delete;
        /** @brief Non-assignable — transient delivery storage, never a value. */
        ring_take_t& operator=(const ring_take_t&) = delete;

        /** @brief The taken entries, oldest first. */
        [[nodiscard]] std::span<const value_ref_t> entries() const noexcept {
            return spill_.empty() ? std::span<const value_ref_t>(inline_.data(), n_)
                                  : std::span<const value_ref_t>(spill_.data(), spill_.size());
        }
        /** @brief Did a ring admission run the take at all? False only when the store never
         *         reached a STREAM ring (a role that changed under a racing retire), which
         *         is the one case the caller falls back to a separate drain for. */
        [[nodiscard]] bool engaged() const noexcept { return engaged_; }

       private:
        friend class vertex_t;
        /**
         * @brief Make room for @p n entries: in-frame when they fit, else ONE nothrow spill.
         * @return false iff the spill could not be allocated (nothing taken; retry later).
         */
        [[nodiscard]] bool reserve(std::size_t n) noexcept {
            return n <= kInline || spill_.reserve(n);
        }
        /** @brief Append one refcount share; %reserve has made room. */
        void push_back(const value_ref_t& v) {
            if (spill_.capacity() != 0)
                (void)spill_.push_back(v);  // within capacity — no allocation, cannot fail
            else
                inline_[n_++] = v;
        }

        std::array<value_ref_t, kInline> inline_{}; /**< @brief The in-frame slots. */
        tr::mem::block_array_t<value_ref_t> spill_; /**< @brief The overflow; empty ⇒ unused. */
        std::size_t n_ = 0;                         /**< @brief In-frame entries taken. */
        bool engaged_ = false;                      /**< @brief See @ref engaged. */
    };

   private:
    // #1300: the storage funnel is graph_t's, for the same reason the map-lock mutators above
    // are — `store()` is reachable ONLY through `graph_t::store_value`, the one seam that
    // gates the write, injects the ADR-0039 resource, and folds `store_drops_t` into
    // `delivery_drops()`. A caller that reached it directly would publish a value the graph
    // never counted, never gated and never marked pending. The RFC-0008 §E coverage that used
    // to need it on a bare vertex is now `graph_t::drain_unflushed` / `mark_flushed` /
    // `history`, handle-based. The `friend class graph_t` above is the sole exemption; no new
    // friend was added, deliberately — a friend named in an installed public header is
    // claimable by any user who defines a class of that name.
    /** @brief What `store()` did with the value it was handed. */
    enum class store_result_t : std::uint8_t {
        DECLINED,  /**< @brief The slot could not take it; the reference is the caller's. */
        DROPPED,   /**< @brief A retire overtook the store; nothing is held. */
        PUBLISHED, /**< @brief It is the vertex's last-known value. */
    };
    /**
     * @brief Publish @p value as this vertex's state: swap the last-known-value (lock-free),
     *        and wake awaiters. **A PRODUCER NEVER QUEUES.**
     *
     * ONE tail, for every role (RFC-0025 §4.6.1 Amendment 2, clause 1). The producer-side ring
     * machinery this verb used to run — the `kRingAppendProbe = 1024` heuristic, the deque
     * append under the stripe mutex, and the second stripe acquisition the drain then paid —
     * is GONE, not made optional: §4.6.2 measured it at a **fixed +29 ns (+54 %) per write,
     * independent of depth**, and four writers on one vertex at **1.73 M/s against 4.59 M/s**
     * lock-free. A tax that every producer pays for a service only some consumers want belongs
     * to the consumer, so the queue moved to the RECEIVING vertex (%ring_admit) and is
     * bounded there in BYTES by that vertex's own injected source.
     *
     * Zero allocations here: the caller minted the one `value_t` block the publish costs
     * (RFC-0028 §5.1; `graph_t::store_value` draws it from the graph's source) and this verb
     * only publishes it. Not for Handler-role writes — the graph runs `handlers().on_write`
     * and calls @ref wake_waiters instead.
     *
     * @note **Cross-writer total order is no longer implied here.** The stripe mutex used to
     *       serialize STREAM appends, so ring order doubled as a global order across writers.
     *       It does not any more: order across producers is ADR-0019's per-producer HLC
     *       stamp, read off the value, and a receiver ring fed by N producers
     *       orders by stamp rather than minting a sequence of its own. An embedder that read a
     *       global order off append order must read it off the stamp instead.
     * @param value The value to publish. The slot takes ONE reference of its own; the
     *              caller keeps the one it holds, which is exactly what a concurrent
     *              @ref read_stored observes — so the write path can deliver the stored value
     *              (RFC-0008 §D "deliver exactly what was stored") without recloning anything.
     *              Its block must have been drawn from a source that outlives every reference
     *              obtained from this vertex — the same "handles do not outlive the graph's
     *              memory" contract the injection seam already imposes.
     * @param gen   The @ref retire_gen the writer read before it started. A store that a
     *              retire overtook is dropped rather than published (RFC-0009 §B.6.1): it is
     *              ordered before the retire, whose clear would have removed it. Without this,
     *              a store landing after the clear survived into the next registration at this
     *              address. Checked inside the slot's own ordering against that clear, so the
     *              check and the clear cannot interleave.
     * @retval PUBLISHED Published.
     * @retval DROPPED   A retire overtook the store: the slot released the value and nothing is
     *         held. Awaiters are still woken (RFC-0009 §B.6.2: a waiter stays armed on the
     *         address, and answers `NOT_FOUND` once its registration is gone), and the graph
     *         counts the store and delivers nothing.
     * @retval DECLINED  The slot declined (a lazily-reclaiming policy could not obtain its
     *         node): NOTHING was published and @p value is still only the caller's (#477 nothrow
     *         soft-fail — the graph maps this to `BACKPRESSURE`; the store verb never aborts
     *         the node).
     */
    [[nodiscard]] store_result_t store(const value_ref_t& value, std::uint32_t gen) noexcept {
        // Publish the new last-known-value through the bound slot policy (see lkv_). The slot
        // adopts the reference handed to it, so take one for it here; a slot that reclaims
        // lazily has to allocate to publish, so this can decline — and when it does, NOTHING
        // was published: give the reference back and fail, rather than report a write the
        // vertex is not actually holding.
        //
        // Relaxed loads suffice: retirement unregisters and bumps the generation BEFORE it
        // clears the slot, and the slot orders this check after that clear or the clear after
        // this store. Unregistered covers a store whose writer started after the retire, which
        // the generation alone cannot tell apart.
        //
        // What the check does not cover, accepted:
        // - Under `hazard_slot_t` the take-back runs after the exchange, so a node reclaimed and
        //   republished by the next occupant inside that window can be taken back too: that
        //   occupant's value reads NOT_FOUND until its next write, never the old one.
        // - A retire and a new registration that both complete before the writer reads `gen`
        //   are invisible here; a holder of a cached handle checks the generation itself
        //   (ADR-0062).
        // - A saturated generation (RFC-0024 §4.4 rule 3) no longer moves, so a retire and a new
        //   registration after 2^32 retirements of this vertex are told apart only while the
        //   vertex is unregistered.
        // - A branch write's bubbled tree and its root/interior notifies still carry a slice whose
        //   landing store was overtaken; they reach exactly the audience the write would have
        //   reached had it landed before the retire.
        auto* v = const_cast<value_t*>(value.get());
        v->retain();
        bool kept = true;  // what the predicate last answered
        const auto current = [this, gen, &kept]() noexcept {
            return kept = same_registration(gen);
        };
        if (!lkv_.store_if(v, current)) {  // #477 soft-fail — the graph maps it to BACKPRESSURE
            value_t::release(v);
            return store_result_t::DECLINED;
        }
        wake_waiters();
        return kept ? store_result_t::PUBLISHED : store_result_t::DROPPED;
    }

    /**
     * @brief Admit @p sp into this RECEIVING vertex's STREAM ring, charging the admission
     *        against @p src — the byte bound of RFC-0025 §4.6.1 clause 3.
     *
     * Charging is **reservation ADMISSION, not payload placement**. `try_alloc(retained_bytes)`
     * on @p src reserves a block that holds the entry itself at its front and is held until
     * the entry retires; the payload stays exactly where the publish put it and the append is
     * still a refcount bump (@ref ring_entry_t). What the injected source therefore bounds is
     * how much this receiver may have OUTSTANDING, in bytes, on a budget it chose — which is
     * the thing the retired `kRingAppendProbe = 1024` guess could not do: it priced libstdc++'s
     * deque internals against the global heap, and no injected source ever saw it.
     *
     * The §4.4 pressure contract, binding HERE (clause 4), selected by the receiver's own
     * declared arm (`ring_state_t::reliable`, set through `graph_t::set_ring_source`):
     *
     * - **best-effort** — a refused reservation SHEDS THE OLDEST entry, whole and never
     *   partial, releases its reservation and retries; each shed accounts a lost delivery
     *   (@ref store_drops_t::ring_shed) and marks a `tr::flow::address_shift_gap` IN ORDER at
     *   the shed point (@ref ring_entry_t::gap_before). A ring that cannot fund even an empty
     *   admission declines it and says so (@ref store_drops_t::ring_append). Latency stays
     *   bounded; completeness is sacrificed knowingly.
     * - **reliable** — the admission is refused, NOTHING is shed and the ring does not grow
     *   past its byte bound; the caller answers `BACKPRESSURE` to the rate-aware producer,
     *   which slows. LOCAL producers only in v1: there is no wire carrier for backpressure,
     *   which waits on the credit window §4.6.1 clause 7 parks as the v2 escalation.
     *
     * @param sp       The published value to queue (refcount share; the caller keeps its own).
     * @param bytes    The retained width to reserve — payload plus %kRingEntryOverhead.
     * @param src      The graph's DEFAULT source. A source already bound in
     *                 `%ring_state_t::source` (declared through `%graph_t::set_ring_source`, or
     *                 bound by an earlier admission) wins; otherwise @p src is BOUND on first
     *                 use, so every later release reaches the source that served it. Resolved
     *                 here, under the lock, because the bound source lives in ring state the
     *                 first admission creates.
     * @param drops    Out: what this admission SHED — set, never cleared, so the caller owns
     *                 the zeroing. `graph_t::count_store_drops` is the seam that must not forget.
     * @param take     Optional out (#1713): when non-null, the unflushed window is taken into
     *                 it IN THE SAME lock section — exactly what %take_unflushed would take
     *                 right after — so the write path pays one stripe section, not two. Not
     *                 filled on the reliable refusal, which delivers nothing.
     * @return true iff the entry was queued. False is the RELIABLE refusal — and only that, so
     *         a caller can map it straight to `BACKPRESSURE` without re-deriving the arm.
     */
    bool ring_admit(const value_ref_t& sp, std::size_t bytes, tr::mem::block_source_t& src,
                    store_drops_t& drops, ring_take_t* take = nullptr) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        // The caller decided STREAM from its own role reading, taken before this lock (#2115).
        // The ring teardown runs under this same lock and after the vertex is marked
        // unregistered, so a vertex retired since that reading fails `registered()` here, and
        // one revived as another role fails the role test: either way nothing is pushed, and
        // no ring is lazily created on a vertex that no longer receives. The take stays
        // disengaged, so the write falls back to delivering what is current. Only the STREAM
        // arm pays these two relaxed loads, inside a section it already holds.
        //
        // A retire-then-REVIVE as STREAM passes both tests and pushes onto the new occupant's
        // ring. That is a legal outcome of an unordered write/retire pair: under the #1477
        // write-vs-retire ruling the calling plane serialises the two, not the graph.
        if (!registered() || role() != role_t::STREAM) return true;
        vertex_ext_t* e = ext_block();
        if (take != nullptr) take->engaged_ = true;
        if (e == nullptr) return true;  // no ext, no ring — nothing to admit into, nothing shed
        const bool admitted = admit_locked(e, sp, bytes, src, drops);
        if (admitted && take != nullptr) take_locked(*e, *take);
        return admitted;
    }

    /**
     * @brief The body of %ring_admit, under the stripe lock the caller holds, on the
     *        vertex's non-null extension @p e.
     * @return As %ring_admit.
     */
    bool admit_locked(vertex_ext_t* e, const value_ref_t& sp, std::size_t bytes,
                      tr::mem::block_source_t& src, store_drops_t& drops) {
        if (e->ring == nullptr) {  // first append (#388 lazy)
            e->ring = tr::mem::make_in<ring_state_t>(e->source());
            if (e->ring == nullptr) {
                // No ring state, so no bound arm either: the best-effort default holds, and
                // the loss is accounted like any refused admission (#1778).
                drops.ring_append = true;
                return true;
            }
        }
        ring_state_t& r = *e->ring;
        // Bind the source ONCE. A release must reach the source that served the block (sized
        // reclaim), so a vertex that has already charged keeps charging the same seam even if
        // the graph default is later re-injected; `graph_t::set_ring_source` is the only
        // rebind, and it drains the ring first.
        if (r.source == nullptr) r.source = &src;
        tr::mem::block_source_t& source = *r.source;

        // The DEPTH intent retires BEFORE the byte bound charges. Order matters: a ring already
        // at its declared depth is going to drop its oldest entry for this append either way,
        // so releasing that reservation FIRST is what funds the new one out of the receiver's
        // own steady-state budget. Charging first and trimming after would make a source sized
        // for exactly N entries refuse the N+1th and shed under §4.4 — pressure behaviour on a
        // ring that was never actually over its bound. Both bounds compose (RFC-0025 §4.6);
        // this is the composition.
        //
        // And the retiring entry's reservation is HANDED STRAIGHT ON when it is the same shape
        // the new one needs. A reservation is fungible bytes at a fixed size and alignment, so
        // releasing a block of exactly `bytes` only to ask the same source for a block of
        // exactly `bytes` is a round trip that buys nothing. Carrying it over makes a
        // steady-state uniform stream cost the source ZERO calls per write — where the
        // `kRingAppendProbe` heuristic this replaces did an allocate-and-free on EVERY write,
        // forever, and told nobody anything.
        //
        // The entry LIVES in its reservation (@ref ring_entry_t), so a reservation narrower than
        // the entry cannot exist: the width is floored at %kRingEntryOverhead.
        bytes = std::max(bytes, kRingEntryOverhead);
        const std::size_t keep = e->retention_depth != 0 ? e->retention_depth : 1;
        void* carried = nullptr;
        while (r.count >= keep) {
            ring_entry_t* const oldest = r.pop_front();
            if (carried == nullptr && oldest->bytes == bytes) {
                oldest->~ring_entry_t();  // its value goes; its block is handed straight on
                carried = oldest;
            } else {
                release_reservation(source, oldest);
            }
        }

        const bool arm_reliable = r.reliable;
        void* token = carried != nullptr ? carried : source.try_alloc(bytes, ring_entry_t::kAlign);
        std::uint64_t shed = 0;
        if (token == nullptr && !arm_reliable && r.head != nullptr) {
            // Best-effort: shed **THE OLDEST** whole entry — §4.4's word is singular and it is
            // load-bearing. Shedding in a loop until the source relents would empty the whole
            // ring on a source that has gone to zero, destroying every queued delivery to fund
            // an admission that still fails. One per admission bounds the damage to what the
            // pressure actually cost, and a source that stays dead converges the ring to empty
            // one write at a time instead of in one stroke.
            release_reservation(source, r.pop_front());
            ++shed;
            token = source.try_alloc(bytes, ring_entry_t::kAlign);
        }
        // The shed is accounted on BOTH outcomes, so once, here. Under the reliable arm `shed`
        // is always zero (only best-effort sheds), so this is a no-op there.
        drops.ring_shed += shed;
        r.gaps += shed;
        if (token == nullptr) {
            // Nothing admitted. Under the reliable arm nothing was shed either, and the caller
            // turns our `false` into BACKPRESSURE. Under best-effort the ring was already
            // emptied above, so the loss is real and is accounted rather than silent.
            if (!arm_reliable) drops.ring_append = true;
            return !arm_reliable;
        }
        // Placed at the front of its own reservation: the queue's bookkeeping is charged to the
        // same injected source as the byte bound, and to nothing else.
        r.push_back(new (token) ring_entry_t{.value = sp,  // refcount bump — caller keeps `sp`
                                             .bytes = bytes,
                                             .gap_before = shed != 0});
        ++r.appended_since_flush;  // the drain counts APPENDS, not seq (#925)
        return true;
    }

    /**
     * @brief Take @p e's unflushed window into @p out and advance the cursor, under the stripe
     *        lock the caller holds — the one body %ring_admit's fused take and
     *        %take_unflushed share.
     *
     * The window is the newest `min(appended_since_flush, count)` entries: APPENDS, never a
     * count of writes (#925), and never more than the ring still holds (entries trimmed
     * before the take are bounded history). The cursor advances only once @p out has room, so
     * a refused spill defers the window to the next flush instead of losing it (#477).
     * @return The number of entries taken.
     */
    static std::size_t take_locked(vertex_ext_t& e, ring_take_t& out) {
        if (!e.ring || e.ring->appended_since_flush == 0) return 0;
        ring_state_t& r = *e.ring;
        const auto take =
            static_cast<std::size_t>(std::min<std::uint64_t>(r.appended_since_flush, r.count));
        if (!out.reserve(take)) return 0;  // deferred, never lost — the cursor stays
        r.appended_since_flush = 0;
        if (take == 0) return 0;
        // The newest `take` entries: step back from the tail, then walk forward in order.
        const ring_entry_t* it = r.tail;
        for (std::size_t i = 1; i < take; ++i) it = it->prev;
        for (; it != nullptr; it = it->next) out.push_back(it->value);  // refcount shares
        return take;
    }

    /**
     * @brief Take the unflushed window into @p out (stack-first, #1713) and
     *        advance the cursor — the sweep path's drain, one stripe section.
     *
     * The same window and the same cursor rule as @ref drain_unflushed, which keeps the
     * caller-vector shape for the public `%graph_t::drain_unflushed`. A window @p out cannot
     * hold (its spill refused) is NOT taken: the cursor stays and the next flush re-takes it.
     * The gap census is left alone, exactly as a drain without a gap out-param leaves it.
     * @return The number of entries taken.
     */
    std::size_t take_unflushed(ring_take_t& out) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        vertex_ext_t* e = ext_block();
        out.engaged_ = true;
        return e != nullptr ? take_locked(*e, out) : 0;
    }

   public:
    /**
     * @brief Wake this vertex's awaiters after a write: the blocking ones, and the armed
     *        one-shot ones (ADR-0084), which fire on this thread.
     *
     * Every write calls it once, after its effect: `%store()` after the publish, and the
     * graph after a Handler-role write or a write to a vertex that retains nothing. There is
     * no write sequence (#2655): a waiter wakes because a write unlinks it.
     *
     * WAITERLESS: nobody in `await` on this stripe ⇒ one load and no lock at all (#555).
     * Measured, the stripe mutex here sat immediately downstream of the `lkv_` publish, so the
     * two serializing regions landed back-to-back on the critical dependency chain and cost
     * ~38 cycles of the write's ~335.
     *
     * Why this cannot lose a wakeup. A waiter raises `waiters` (seq_cst) under the stripe
     * mutex, in @ref arm_waiter, before it blocks, and it blocks until a write or an expiry
     * UNLINKS it: it reads nothing of the vertex to decide. This load is seq_cst too, so the
     * two share one total order. If it reads 0, the arm is ordered after it, so this write
     * preceded the wait and is not the waiter's to see. Otherwise the slow path takes the
     * stripe mutex the arm held, finds the waiter linked and unlinks it. Neither interleaving
     * leaves a sleeper that this write should have woken.
     *
     * A spurious slow path is harmless: `waiters` is per STRIPE, so an unrelated vertex's
     * awaiter makes this write take the lock needlessly. The slow path unlinks only THIS
     * vertex's waiters; the collision costs a notify and a re-check (`vertex_stripe_t`).
     *
     * The fired waiters are unlinked under the stripe mutex and called AFTER it is released,
     * so a fire that sends a reply, or arms a fresh waiter on this very stripe, cannot
     * deadlock against it. `next` is read before each call because the callee owns its
     * waiter and may release it.
     */
    void wake_waiters() noexcept {
        vertex_stripe_t& st = vertex_stripe_of(this);                 // one lookup per verb (#370)
        if (st.waiters.load(std::memory_order_seq_cst) == 0) return;  // waiterless (#555)
        await_waiter_t* fired = nullptr;
        {
            const std::lock_guard lock(st.m);
            vertex_stripe_cv(vertex_stripe_index(this)).notify_all();
            for (await_waiter_t** p = &st.armed; *p != nullptr;) {
                await_waiter_t* const w = *p;
                if (w->vertex != this) {
                    p = &w->next;
                    continue;
                }
                *p = w->next;
                w->armed = false;
                w->next = nullptr;
                st.waiters.fetch_sub(1, std::memory_order_seq_cst);
                // A blocking await's waiter (no fire) only leaves the list: the notify above
                // wakes its thread, which owns it from here and may already be returning.
                if (w->fire == nullptr) continue;
                w->next = fired;
                fired = w;
            }
        }
        while (fired != nullptr) {
            await_waiter_t* const next = fired->next;
            fired->next = nullptr;
            fired->fire(fired->ctx, *fired);
            fired = next;
        }
    }

    /**
     * @brief Arm the one-shot waiter @p w on this vertex (ADR-0084): it fires on the next
     *        change, on the writer's thread, instead of blocking the caller.
     *
     * The non-blocking twin of @ref wait_for_change, and the waiter's half of the ordering
     * argued on @ref wake_waiters. The waiter count is raised (seq_cst) under the stripe mutex
     * before this returns, so a write ordered after the arm takes the slow path and finds
     * @p w, and a write ordered before it is a change that preceded the wait.
     * @param w   An unarmed waiter whose `fire` is set; it must stay alive until it fires or
     *            @ref disarm_waiter returns true for it.
     * @param gen The @ref retire_gen the caller read when the await began, before anything it
     *            decided about this vertex (its gate included). Recorded in @p w: a woken await
     *            is answered only while that registration holds (RFC-0009 §B.6.2).
     */
    void arm_waiter(await_waiter_t& w, std::uint32_t gen) noexcept {
        vertex_stripe_t& st = vertex_stripe_of(this);
        const std::lock_guard lock(st.m);
        w.vertex = this;
        w.gen = gen;
        w.next = st.armed;
        w.armed = true;
        st.armed = &w;
        st.waiters.fetch_add(1, std::memory_order_seq_cst);
    }

    /**
     * @brief Unlink @p w if it has not fired yet (a timeout or a cancel).
     *
     * Needs no live vertex: the stripe is derived from the address @p w recorded.
     * @retval true  @p w was still armed and is now the caller's; the waiter's fire callback
     *               will never be called for it.
     * @retval false A publish already took it: its fire runs (or ran) on the writer's thread.
     */
    [[nodiscard]] static bool disarm_waiter(await_waiter_t& w) noexcept {
        vertex_stripe_t& st = vertex_stripe_of(w.vertex);
        const std::lock_guard lock(st.m);
        if (!w.armed) return false;
        for (await_waiter_t** p = &st.armed; *p != nullptr; p = &(*p)->next) {
            if (*p == &w) {
                *p = w.next;
                break;
            }
        }
        w.armed = false;
        w.next = nullptr;
        st.waiters.fetch_sub(1, std::memory_order_seq_cst);
        return true;
    }

    /** @brief The stored last-known-value (lock-free; null ⇒ never assigned / Handler role). */
    [[nodiscard]] value_ref_t read_stored() const { return lkv_.load(); }

    /**
     * @brief Block until a write unlinks the ARMED blocking waiter @p w, or until
     *        `graph_t::expire_awaits` is passed a `now` that reaches its deadline.
     *
     * The caller arms @p w first (@ref arm_waiter, no `fire`, `ctx` pointing at its
     * `%await_deadline_t`) and disarms it on every exit (@ref disarm_waiter). Between the two
     * it may do anything: a write that lands after the arm has already unlinked @p w, so this
     * returns at once and nothing is lost. That is why `graph_t::await` arms BEFORE its gate
     * (#2655): the arm is where the wait begins, and no write after it can be missed. No timed
     * wait runs: the deadline is the application's, and an expiry unlinks @p w the same way a
     * write does, marking its deadline expired.
     * @param w An armed blocking waiter whose `ctx` is its `%await_deadline_t`.
     * @return true iff a write ended the wait; false on expiry.
     */
    [[nodiscard]] static bool wait_for_change(await_waiter_t& w) {
        const std::size_t idx = vertex_stripe_index(w.vertex);
        std::unique_lock lock(vertex_stripe_at(idx).m);
        vertex_stripe_cv(idx).wait(lock, [&] { return !w.armed; });
        return !static_cast<const await_deadline_t*>(w.ctx)->expired;  // written under this mutex
    }

    /**
     * @brief Advance the STREAM drain cursor to "now" WITHOUT draining (RFC-0008 §E):
     *        an eager delivery already flushed the ring, so a later sweep must not
     *        re-deliver.
     */
    void mark_flushed() {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const vertex_ext_t* e = ext_block();
        if (e != nullptr && e->ring != nullptr) e->ring->appended_since_flush = 0;
    }

    /**
     * @brief Drain the STREAM ring entries appended since the last flush, in order —
     *        a queue, not a coalesce (RFC-0008 §E) — and advance the drain cursor.
     *
     * Snapshots under the lock into @p out (caller storage; overwritten); the caller
     * delivers OUTSIDE the lock. Entries trimmed out of the keep-last ring before this
     * drain are lost (bounded history). The snapshot growth is NOTHROW (#477): on OOM
     * the drain returns 0 WITHOUT advancing the cursor, so the entries re-drain on the
     * next covering flush — deferred, never lost, never an abort.
     *
     * @note #981 residual: "never an abort" holds where the growth THROWS. Under
     *       `-fno-exceptions` `%tr::detail::try_reserve` degrades to probe-then-commit — the
     *       probe block is freed before `reserve` takes one and a context switch in that
     *       window makes the `reserve` abort() the node (#850). The snapshot cannot take the
     *       ADR-0065 `%tr::mem::block_array_t` seam: its element is a `std::shared_ptr`,
     *       which the seam's memcpy relocation would tear, and @p out is caller storage of a
     *       type this signature fixes.
     * @note Counts ring APPENDS, never writes (#925): a write lands on a SHED append too, so
     *       the surplus would re-take an ALREADY-FLUSHED entry — a drain removes nothing from
     *       the ring.
     * @param out       Caller storage the drained entries are assigned into (overwritten).
     * @param gap_before Optional out: shed points observed on this ring since the previous
     *                  drain — the in-order `tr::flow::address_shift_gap` signal of RFC-0025
     *                  §4.4/§4.5. Non-zero means entries the consumer would have seen are
     *                  MISSING immediately before this batch. Written unconditionally when
     *                  non-null, including on the zero-drain returns, so a consumer that
     *                  polls a quiet ring still learns about a shed.
     * @return The number of entries drained (0 ⇒ nothing appended since the last flush,
     *         or the snapshot could not be allocated — retry on the next flush).
     */
    std::size_t drain_unflushed(std::vector<value_ref_t>& out,
                                std::uint64_t* gap_before = nullptr) {
        return drain_unflushed_into(out, gap_before);
    }

    /** @brief @ref drain_unflushed into a core array (#1781) — the same contract, with the
     *         snapshot drawn from @p out's own source: a refused reservation drains nothing and
     *         leaves the appends owed to the next flush. */
    std::size_t drain_unflushed(tr::mem::block_array_t<value_ref_t>& out,
                                std::uint64_t* gap_before = nullptr) {
        return drain_unflushed_into(out, gap_before);
    }

   private:
    /** @brief Reserve a drain snapshot in a `std::vector` without throwing (#477). */
    [[nodiscard]] static bool reserve_drain(std::vector<value_ref_t>& out, std::size_t n) noexcept {
        return tr::detail::try_reserve(out, n);
    }
    /** @brief Reserve a drain snapshot in a core array; its source may refuse. */
    [[nodiscard]] static bool reserve_drain(tr::mem::block_array_t<value_ref_t>& out,
                                            std::size_t n) noexcept {
        return out.reserve(n);
    }

    /** @brief The one body of both @ref drain_unflushed spellings. */
    template <class Out>
    std::size_t drain_unflushed_into(Out& out, std::uint64_t* gap_before) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        vertex_ext_t* e = ext_block();
        if (e == nullptr) {
            if (gap_before != nullptr) *gap_before = 0;
            return 0;  // no ring — nothing was ever appended
        }
        if (gap_before != nullptr) {
            *gap_before = e->ring ? e->ring->gaps - e->ring->gaps_drained : 0;
            if (e->ring) e->ring->gaps_drained = e->ring->gaps;
        }
        if (!e->ring || e->ring->appended_since_flush == 0) return 0;
        ring_state_t& r = *e->ring;
        const auto take =
            static_cast<std::size_t>(std::min<std::uint64_t>(r.appended_since_flush, r.count));
        // Nothrow-reserve BEFORE the cursor reset: a failed snapshot leaves the appends
        // marked un-flushed (deferred delivery), instead of a throwing assign (#477).
        if (!reserve_drain(out, take)) return 0;
        r.appended_since_flush = 0;
        out.clear();
        if (take == 0) return 0;
        // The newest `take` entries: step back from the tail, then walk forward in order.
        const ring_entry_t* it = r.tail;
        for (std::size_t i = 1; i < take; ++i) it = it->prev;
        for (; it != nullptr; it = it->next)
            (void)out.push_back(it->value);  // within capacity — refcount shares, no byte copy
        return out.size();
    }

   public:
    /**
     * @brief Copy the NEWEST `min(out.size(), ring count)` STREAM ring entries into @p out,
     *        oldest first — each a `value_ref_t` share of the entry's block (one refcount bump,
     *        no byte copy, no allocation; RFC-0028 D11).
     * @return The number of entries written; `out[0, n)` holds them, the rest is untouched.
     */
    [[nodiscard]] std::size_t history_into(std::span<value_ref_t> out) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const vertex_ext_t* e = ext_block();
        if (e == nullptr || !e->ring || out.empty()) return 0;
        const std::size_t take = std::min<std::size_t>(out.size(), e->ring->count);
        if (take == 0) return 0;
        // The newest `take` entries: step back from the tail, then walk forward in order.
        const ring_entry_t* it = e->ring->tail;
        for (std::size_t i = 1; i < take; ++i) it = it->prev;
        std::size_t n = 0;
        for (; it != nullptr; it = it->next) out[n++] = it->value;
        return n;
    }

    /** @brief Total bytes this receiver currently holds RESERVED against its injected ring
     *         source — the byte bound's observable (RFC-0025 §4.6.1 clause 3). Zero on a
     *         vertex that has never admitted an entry. */
    [[nodiscard]] std::size_t ring_reserved_bytes() const {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const vertex_ext_t* e = ext_block();
        if (e == nullptr || !e->ring) return 0;
        std::size_t n = 0;
        for (const ring_entry_t* it = e->ring->head; it != nullptr; it = it->next) n += it->bytes;
        return n;
    }

    /** @brief Shed points on this receiver's ring since registration — the cumulative
     *         `tr::flow::address_shift_gap` census (RFC-0025 §4.4: a shed with no accounting
     *         is non-conforming). */
    [[nodiscard]] std::uint64_t ring_gap_count() const {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const vertex_ext_t* e = ext_block();
        return e != nullptr && e->ring ? e->ring->gaps : 0;
    }

    // -- subscription edges -----------------------------------------------------------

    /**
     * @brief Whether a live entry's retained SUBSCRIBER record carries the delivery policy an
     *        offered one does, `suspended` aside (RFC-0021 Amendment 3 rule 7).
     *
     * Supplied by the graph, which owns the record grammar: the vertex compares the resolved
     * target itself and asks this for the options.
     */
    using same_subscription_fn_t = bool (*)(const view::view_t& live,
                                            const view::view_t& offered) noexcept;
    /** @brief What an append found instead of a free target: the one live entry with its target,
     *         which it either duplicates or replaced (RFC-0021 Amendment 3 rule 7). */
    struct edge_match_t {
        bool found = false;           /**< @brief A live entry has this target. */
        bool same = false;            /**< @brief ... and these options, so nothing changed. */
        bool was_suspended = false;   /**< @brief The entry replaced was suspended (#1533). */
        std::uint32_t generation = 0; /**< @brief Its generation (#3429: never 0 for an edge). */
        remote_ptr_t remote;          /**< @brief The cold half of the entry it replaced. */
        view::view_t record;          /**< @brief The record of the entry it replaced. */
        /** @brief The installed lasting-names seam and its context. */
        using names_ask_t = tr::sink_slot_t<peer_names_fn_t>::snapshot_t;
        /** @brief Asked: the lasting name a link's pair stands for (`peer_names_seam_t::entry`),
         *         which two pairs of one target share (RFC-0031 Amendment 1). Nothing is stored
         *         in a build without lasting names. */
        struct names_t {
            names_ask_t seam{}; /**< @brief The ask. */
            names_t() = default;
            /** @brief Ask @p s. */
            explicit(false) names_t(const names_ask_t& s) noexcept : seam(s) {}
            /** @brief True iff @p a and @p b deliver to one lasting name by one route. */
            [[nodiscard]] bool same_target(const subscriber_remote_t& a,
                                           const subscriber_remote_t& b) const {
                if (seam.fn == nullptr || a.link.conn != b.link.conn ||
                    !std::ranges::equal(a.return_route.bytes(), b.return_route.bytes()))
                    return false;
                const link_pair_t name = seam.fn->entry(seam.ctx, a.link);
                return name.named() && name == seam.fn->entry(seam.ctx, b.link);
            }
        };
        /** @brief The type of @ref names in a build without lasting names: no name is shared. */
        struct no_names_t {
            no_names_t() = default;
            /** @brief Nothing to ask. */
            explicit(false) no_names_t(const names_ask_t&) noexcept {}
            /** @brief No. */
            [[nodiscard]] static constexpr bool same_target(const subscriber_remote_t&,
                                                            const subscriber_remote_t&) noexcept {
                return false;
            }
        };
        /** @brief See @ref names_t; set by the graph before the append. */
        [[no_unique_address]] std::conditional_t<kLastingNames != 0, names_t, no_names_t> names{};
    };

    /**
     * @brief The live entry an append of @p s duplicates (RFC-0030 §9.7 rule 2), read under the
     *        vertex lock: its slot, with @p match filled, or @ref kNoSlot.
     *
     * For an append refused before @ref add_edge runs: a retry of a live subscription still
     * answers that entry's identity. A null @p same looks nothing up. Cold, like the check
     * @ref add_edge makes.
     */
    [[nodiscard, gnu::noinline, gnu::cold]] std::size_t duplicate_of(const subscriber_t& s,
                                                                     same_subscription_fn_t same,
                                                                     edge_match_t& match) noexcept {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        return live_duplicate(edges_locked(), s, same, &match);
    }

    /**
     * @brief Append a subscription edge; atomically snapshot the transient-local
     *        durability latch when @p latch is non-null.
     *
     * Under ONE lock hold: the slot is appended, and — iff THIS subscriber requested
     * durability (`policy.durability_request()`, RFC-0022 §3.A) and the vertex already
     * holds an LKV — the value plus the new edge's dispatch view are snapshotted into
     * @p latch, so a concurrent `clear_edge` can never slip between append and latch. The
     * caller dispatches the latch OUTSIDE the lock (RFC-0004 §D / ADR-0049).
     *
     * The predicate is the SUBSCRIBER's, not the vertex's: before RFC-0022 one
     * `settings.durability` flag latched for every subscriber of a vertex, including the
     * ones that never asked.
     *
     * An INACTIVE slot is REUSED before the list grows (RFC-0009 §D.2: "a cleared
     * slot MAY be reused by a later append") — the reclamation half of eviction:
     * a churning link (unsubscribe / peer departure, then re-subscribe) reoccupies
     * its freed slots instead of growing `subs_` without bound. Slot indices of
     * ACTIVE edges are never renumbered (§D.2 stability); only a slot already
     * cleared can come to mean a new edge.
     * The edge is PUBLISHED under the same lock hold, in the position the slot append itself
     * holds (#635): the caller's own-subs seq_cst bump still precedes this whole verb, so
     * ADR-0049's Dekker pairing against a skipping publisher is byte-for-byte the one #708
     * landed. Displaced arrays are scanned AFTER the lock is dropped, on this thread.
     *
     * With @p same given, one target has one entry (RFC-0021 Amendment 3 rule 7). An append
     * whose target a live entry already has answers that entry's slot and fills @p match, which
     * must then be non-null. With the same options it installs nothing and takes no latch; with
     * others it replaces the entry in its slot, exactly as @ref replace_edge does, and
     * @p match carries what it displaced.
     *
     * @return The occupied slot's index (the `:subscribers[N]` slot number), or @ref kNoSlot
     *         when the edge array could not be allocated, or when every slot up to
     *         `pub_edge_t::kMaxSlot` is taken (65,536 on every target, #3509) — nothing was
     * admitted and the previously published array is untouched, so the vertex is unchanged (an
     * append may leave one more cleared slot at the end of the table).
     */
    std::size_t add_edge(subscriber_t s, edge_latch_t* latch = nullptr,
                         tr::mem::block_source_t& tables = tr::mem::table_source(),
                         same_subscription_fn_t same = nullptr, edge_match_t* match = nullptr) {
        edge_block_t* b = nullptr;
        std::size_t idx = kNoSlot;
        {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            b = ensure_edges(tables);
            if (b == nullptr) return kNoSlot;  // OOM on the block itself: admit nothing
            // A duplicate append installs nothing and answers the live entry (RFC-0030 §9.7
            // rule 2), decided under this lock so two identical appends cannot both land.
            idx = live_duplicate(b, s, same, match);
            if (idx != kNoSlot && match->same) return idx;
            // The slot of the entry this replaces, else the lowest free one: the first index the
            // live entries, in slot order, skip — or one past the end of the table (#2737: there
            // is no table to search).
            if (idx == kNoSlot) {
                idx = 0;
                for (const pub_edge_t& e : b->published()) {
                    if (e.cleared) continue;
                    if (e.slot != idx) break;
                    ++idx;
                }
            } else {
                // Read BEFORE the republish retires its array, as `replace_edge` does.
                const std::size_t at = live_entry(*b, idx);
                const pub_edge_t& old = b->published()[at];
                match->was_suspended = !old.active.load(std::memory_order_relaxed);
                match->remote = old.remote;
                match->record = b->published_views()[at];
            }
            // A published entry names its slot in 16 bits (#3509), so the slot it could not name
            // is refused. The table grows only once the edge is published, so a refused add
            // leaves it as it was.
            if (idx > pub_edge_t::kMaxSlot || !try_publish_edges(*b, &s, idx)) return kNoSlot;
            b->slot_count = std::max(b->slot_count, static_cast<std::uint32_t>(idx + 1));
            if (latch != nullptr && s.policy.durability_request()) {
                if (value_ref_t lkv = lkv_.load()) {
                    latch->value = std::move(lkv);
                    latch->edge = edge_view_of(s);
                }
            }
        }
        scan_retired_edges(*b);  // outside the lock, on the mutator's thread — never waits
        return idx;
    }

    /**
     * @brief Deactivate the edge slot @p idx (unsubscribe — a cleared `:subscribers[N]`).
     * @param retired_ctx Optional out-parameter receiving the slot's `callback_ctx` — the one
     *        leg of a dispatch snapshot the library holds no owning copy of, so ADR-0080's
     *        reclamation seam needs it back to hand to a release hook. Read UNDER the lock,
     *        before the shell displaces the slot, because after that the pair is gone. Written
     *        only on the `true` return; left untouched when nothing was cleared.
     * @param retired_remote Optional out-parameter receiving the cleared edge's cold `remote`
     *        half (#1816) — moved out under the lock, so the caller can name the link the
     *        edge was routed through after releasing it. Same write rule as @p retired_ctx.
     * @param was_suspended Optional out-parameter: whether the cleared edge was suspended
     *        (#1533), in which case it was not counted and the caller owes the RFC-0005
     *        bookkeeping nothing. Same write rule as @p retired_ctx.
     * @param expect The generation of the edge the caller names in slot @p idx (#3429): the
     *        one its subscription handle carries, or the one a check read with @ref edge_at.
     *        The clear lands only on that edge, compared under this lock, so a slot cleared and
     *        reused since is left alone, whatever reused it. No edge is minted generation 0, so
     *        0 matches no live slot.
     * @return true iff the slot existed, was active and still carried that edge (the caller
     *         then adjusts the RFC-0005 listener bookkeeping, unless @p was_suspended).
     */
    bool clear_edge(std::size_t idx, std::uint32_t expect, void** retired_ctx = nullptr,
                    remote_ptr_t* retired_remote = nullptr, bool* was_suspended = nullptr) {
        edge_block_t* b = nullptr;
        {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            b = edges_locked();
            if (b == nullptr) return false;
            const std::size_t at = live_entry(*b, idx);
            if (at == kNoSlot) return false;
            edge_pub_t* const p = b->pub.load(std::memory_order_relaxed);
            pub_edge_t& e = p->entries()[at];
            if (e.generation != expect) return false;
            if (retired_ctx != nullptr) *retired_ctx = e.callback_ctx;
            if (retired_remote != nullptr) *retired_remote = e.remote;  // a share of the record
            if (was_suspended != nullptr)
                *was_suspended = !e.active.load(std::memory_order_relaxed);
            // RECLAIM in place, not merely deactivate: the slot's retained view's segment pin is
            // released here, so an unsubscribed edge keeps no frame segment alive. The slot
            // stays in the table — RFC-0009 §D.2 makes `:subscribers[]` indices stable, so
            // `slot_count` never shrinks.
            e.cleared = true;
            p->views()[at] = {};
            // Stop delivering to it AT ONCE and unconditionally (#635): the monotone bit is
            // allocation-free, so an unsubscribe can never fail to take effect. Republishing
            // is what releases the entry's target key and cold half, and it is allowed to
            // fail: the dead entry waits for the next one, and an @ref edge_view_t snapshot
            // HOLDS both by refcount anyway (ADR-0041 §2, #1448).
            e.active.store(false, std::memory_order_release);
            (void)try_publish_edges(*b);
        }
        scan_retired_edges(*b);
        return true;
    }

    /** @brief Outcome of @ref replace_edge — tells the caller which bookkeeping it owes. The
     *         outcomes that wrote nothing come first, in this order: `graph_t::admit_subscriber`
     *         tests them with one comparison and indexes its answers by them. */
    enum class edge_replace_t {
        OUT_OF_RANGE,    /**< @brief No slot @p idx exists; nothing was written. */
        REFUSED,         /**< @brief The array carrying the replacement could not be published; the
                          *   slot and its edge are exactly as they were (#1622). */
        EDGE_CHANGED,    /**< @brief The slot no longer carries the edge the write was checked
                          *   against (RFC-0036 §3.4, Amendment 1); nothing was written. */
        DUPLICATE,       /**< @brief An append's alone: a live entry is already this one, and
                          *   nothing was written. */
        FILLED_EMPTY,    /**< @brief The slot existed but was cleared — this is an ADD. */
        REPLACED_ACTIVE, /**< @brief A live edge was swapped out; the listener count is unchanged.
                          */
        REPLACED_SUSPENDED, /**< @brief A suspended edge was swapped out (#1533). It was not
                             *   counted, so for the listener count this is an ADD; for an
                             *   observer it is still a removal. */
    };

    /**
     * @brief Replace the edge occupying slot @p idx (RFC-0009 §D.1), snapshotting the
     *        transient-local durability latch under the SAME single lock hold as
     *        @ref add_edge.
     *
     * §D.1 makes an indexed `:subscribers[N]` write of a `SUBSCRIBER` *replace* that
     * slot rather than destroy it. The latch is taken here, not by the caller, for the
     * reason @ref add_edge gives: a concurrent @ref clear_edge must not be able to slip
     * between the write and the snapshot. The caller dispatches OUTSIDE the lock.
     *
     * All or nothing (#1622): ONE republish installs the replacement and drops the displaced
     * edge together, so a refused one changes nothing and answers @ref edge_replace_t::REFUSED.
     * Overwriting the slot then releases the displaced edge's `source_view` segment pin in place,
     * exactly as @ref clear_edge does — a replace must not leak the frame segment the old edge
     * pinned.
     *
     * **This never grows `subs_`.** An out-of-range @p idx is refused rather than
     * back-filled with inactive shells: the index arrives off the wire, so growing on
     * demand would let a peer allocate an arbitrary number of slots with a single
     * `:subscribers[65535]` write. Slot indices are stable per §D.2, so a slot that does
     * not exist yet is not addressable.
     *
     * @param idx   The `:subscribers[N]` slot number.
     * @param s     The replacing edge.
     * @param expect The generation of the edge the `[N]` check saw in slot @p idx (from
     *              @ref edge_at, #3429), 0 for a cleared slot. The replace lands only while the
     *              slot still carries that edge, compared under this lock, and a 0 lands only
     *              while the slot is still cleared; otherwise it answers
     *              @ref edge_replace_t::EDGE_CHANGED.
     * @param latch Optional durability latch; snapshotted iff the REPLACING subscriber
     *              requested durability (RFC-0022 §3.A) and the vertex holds an LKV.
     * @param displaced Optional out-parameter receiving the displaced edge's cold half (#1816),
     *              its record and its generation. Untouched by a refusal; empty for a cleared
     *              slot.
     * @return Which case applied — see @ref edge_replace_t.
     */
    // Inlined into its one caller (`graph_t::admit_subscriber`) on every build: GCC 15 outlined
    // it once the #1533 suspended case grew its result, which makes the slot reclaim's heap
    // reach a NEW function to the MCU link check rather than the pinned caller it was (#1783).
    [[gnu::always_inline]] edge_replace_t replace_edge(std::size_t idx, subscriber_t s,
                                                       std::uint32_t expect,
                                                       edge_latch_t* latch = nullptr,
                                                       edge_match_t* displaced = nullptr) {
        edge_block_t* b = nullptr;
        edge_replace_t result = edge_replace_t::OUT_OF_RANGE;
        {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            b = edges_locked();
            if (b == nullptr) return edge_replace_t::OUT_OF_RANGE;
            if (idx >= b->slot_count) return edge_replace_t::OUT_OF_RANGE;
            const std::size_t at = live_entry(*b, idx);
            const bool was_active = at != kNoSlot;
            // Read the displaced entry BEFORE the republish retires its array: once retired,
            // another mutator's scan may free it.
            bool was_suspended = false;
            edge_match_t old_edge;
            // A cleared slot holds generation 0, the one no edge is minted with.
            if ((was_active ? b->published()[at].generation : 0U) != expect)
                return edge_replace_t::EDGE_CHANGED;
            if (was_active) {
                const pub_edge_t& old = b->published()[at];
                was_suspended = !old.active.load(std::memory_order_relaxed);
                old_edge = {
                    .generation = expect, .remote = old.remote, .record = b->published_views()[at]};
            }
            if (!try_publish_edges(*b, &s, idx)) return edge_replace_t::REFUSED;
            if (displaced != nullptr) *displaced = std::move(old_edge);
            if (latch != nullptr && s.policy.durability_request()) {
                if (value_ref_t lkv = lkv_.load()) {
                    latch->value = std::move(lkv);
                    latch->edge = edge_view_of(s);
                }
            }
            result = !was_active     ? edge_replace_t::FILLED_EMPTY
                     : was_suspended ? edge_replace_t::REPLACED_SUSPENDED
                                     : edge_replace_t::REPLACED_ACTIVE;
        }
        scan_retired_edges(*b);
        return result;
    }

    /** @brief Outcome of @ref set_edge_suspended. */
    enum class edge_suspend_t {
        NOT_FOUND, /**< @brief No active slot @p idx; nothing changed. */
        CHANGED,   /**< @brief The slot moved to the requested state. */
        UNCHANGED, /**< @brief The slot already held the requested state. */
    };

    /**
     * @brief Suspend or resume the edge in slot @p idx IN PLACE (#1533).
     *
     * The slot keeps everything its admission decided — index, target, minted binding, cold
     * half, the subscribe (READ) gate's verdict — and only its `suspended` flag and its published
     * entry's liveness bit move. Nothing is republished and nothing is allocated, either way:
     * the suspended slot keeps its entry, clear, and the copy loop skips it. Every snapshot
     * taken after this returns sees the new state; a snapshot already taken still delivers
     * once (not a grace point — see `%graph_t::set_suspended`). Neither direction can fail:
     * an occupied slot's entry is always its own occupant's, even after a refused republish,
     * because an add or a replace publishes or changes nothing (#1622).
     *
     * The RFC-0005 counts are the CALLER's
     * (`%graph_t::set_suspended` moves them), so that a vertex with only suspended edges also
     * skips the fan-out bracket. A resume replays nothing: the edge delivers from the next
     * propagated value on, and the durability latch stays a join-time property.
     *
     * @param idx       The `:subscribers[N]` slot number.
     * @param expect    The generation of the edge the caller names there (#3429): another
     *                  edge in the slot is NOT_FOUND, as a cleared slot is.
     * @param suspended The state to set.
     */
    edge_suspend_t set_edge_suspended(std::size_t idx, std::uint32_t expect, bool suspended) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        edge_block_t* const b = edges_locked();
        const std::size_t at = b == nullptr ? kNoSlot : live_entry(*b, idx);
        if (at == kNoSlot || b->published()[at].generation != expect)
            return edge_suspend_t::NOT_FOUND;
        std::atomic<bool>& live = b->published()[at].active;
        if (live.load(std::memory_order_relaxed) != suspended) return edge_suspend_t::UNCHANGED;
        live.store(!suspended, std::memory_order_release);
        return edge_suspend_t::CHANGED;
    }

    /** @brief How many entries this vertex's published edge array holds — the entries one
     *         write walks (#1533: one per ACTIVE slot; a cleared slot has none, a suspended one
     *         keeps a skipped entry). A diagnostic, read under the stripe lock; 0 when nothing
     *         was ever subscribed. */
    [[nodiscard]] std::size_t published_edges() const {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        const edge_pub_t* p = b == nullptr ? nullptr : b->pub.load(std::memory_order_relaxed);
        return p == nullptr ? 0 : p->count;
    }

    /** @brief Is the edge of generation @p expect in active slot @p idx suspended? `nullopt`
     *         when slot @p idx holds no active edge of that generation (#3429). */
    [[nodiscard]] std::optional<bool> edge_suspended(std::size_t idx, std::uint32_t expect) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        const std::size_t at = b == nullptr ? kNoSlot : live_entry(*b, idx);
        if (at == kNoSlot || b->published()[at].generation != expect) return std::nullopt;
        return !b->published()[at].active.load(std::memory_order_relaxed);
    }

    /**
     * @brief Deactivate AND reclaim every active subscriber edge stored against the
     *        link @p link — the per-vertex half of peer-departure eviction (RFC-0009
     *        §D, extended to link teardown).
     *
     * Matches each active slot on the link it DELIVERS over (`subscriber_remote_t::link`, asked
     * of @p pair by `belongs_to`, #1941): the one connection in its target's path. An edge into
     * a vertex of this node stores none, so no departure takes it, whoever wrote it (RFC-0021
     * Amendment 3 rule 5). An edge made on a flat link may carry that link's epoch, and the
     * departure of the link as a whole takes it whichever epoch it is.
     *
     * A permanent edge stays (rule 4) and delivers over the link's next connection, unless
     * @p removed: the link itself is gone from this node, so nothing brings it back.
     *
     * Unlike @ref clear_edge, a matched slot is RECLAIMED, not just flagged: the stored
     * SUBSCRIBER view, the return-route refcount pin, the target key, and the whole
     * `subscriber_remote_t` block are released in place (the slot shell stays — §D.2 index
     * stability — and @ref add_edge reuses it). An in-flight delivery is unaffected: its
     * @ref edge_view_t snapshot HOLDS the whole `subscriber_remote_t` by refcount (ADR-0041 §2,
     * #1448), so releasing the slot's pin here never dangles a dispatch — the record it reads
     * outlives this eviction by construction.
     * @param pair    The departed link's pair — what a stored link is compared to. One that is
     *        not valid matches nothing.
     * @param removed Whether the link was removed rather than disconnected.
     * @param kept    Incremented once per permanent edge that stays.
     * @param suspended Incremented once per evicted edge that was suspended (#1533), which the
     *        RFC-0005 bookkeeping never counted.
     * @return The number of edges evicted, which is also the count of link holds the eviction
     *         gives back (#1816); the caller unwinds this many, less @p suspended, from the
     *         RFC-0005 listener bookkeeping.
     */
    std::size_t evict_link_edges(link_pair_t pair, bool removed, std::size_t& kept,
                                 std::size_t& suspended) {
        edge_block_t* b = nullptr;
        std::size_t n = 0;
        {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            b = edges_locked();
            if (b == nullptr) return 0;
            // The edges' dispatch fields live in the published entries (#1622), one per
            // occupied slot; a cleared slot's dead entry is skipped by its slot's flag.
            edge_pub_t* const p = b->pub.load(std::memory_order_relaxed);
            for (pub_edge_t& e : b->published()) {
                if (e.cleared || e.remote == nullptr) continue;
                if (!e.remote->link.belongs_to(pair)) continue;
                if (e.remote->permanent && !removed) {
                    ++kept;
                    continue;
                }
                suspended += static_cast<std::size_t>(!e.active.load(std::memory_order_relaxed));
                e.cleared = true;
                p->views()[&e - p->entries()] = {};  // frees the retained view in place
                e.active.store(false, std::memory_order_release);  // the departed peer stops
                ++n;
            }
            if (n != 0) (void)try_publish_edges(*b);
        }
        if (n != 0) scan_retired_edges(*b);
        return n;
    }

    /**
     * @brief Reclaim the remote edges whose delivery @p link AND stored return @p route both
     *        match — the per-vertex half of `graph_t::evict_route_edges` (#1223 step 5).
     *
     * The narrow sibling of @ref evict_link_edges — where that one reclaims EVERY edge a
     * departed link admitted, this one reclaims exactly the edge(s) whose next hop refused
     * the stored route with an addressed `tr::path::invalid` (RFC-0020) — the one wire
     * observation a producer gets about a route whose terminal session departed. Matching
     * `link` alone would evict every edge sharing the mount; matching the route alone would
     * let any link speak for another's edges — both keys are required, and the route compare
     * is BYTE-equal on the stored PATH TLV (the same bytes `deliver_remote` emits as the
     * delivery `dst`, which are the bytes the refusing hop echoes back — see
     * `reject_bus_name_hop`'s swap). Only routed edges qualify: an edge into this node
     * stores no route, and `route` never compares equal to its empty view. A @p link
     * that is not valid, or an EMPTY @p route, matches nothing, as in @ref evict_link_edges
     * (#1056).
     *
     * @param link  The pair of the link the refusal arrived on (the edge's
     *              delivery link `belongs_to` it, whichever epoch of a flat link it carries).
     * @param route The refused route — the whole TLV bytes echoed by the rejecting hop: a
     *              canonical PATH, or (RFC-0024 §7.1 amendment 1) the PAIR-spelled `PATH` a
     *              reverse-list delivery was refused as (RFC-0029 §4.2).
     * @param bound_echo True ⇔ @p route is the element-spelled form — the caller classified the
     *              echo's type byte (this header stays wire-type-agnostic), and the match
     *              runs against the stored reverse list's emitted suffix instead of the
     *              canonical return route.
     * @param suspended Incremented once per evicted edge that was suspended (#1533), as in
     *        @ref evict_link_edges.
     * @return The number of edges evicted (the caller unwinds this many, less
     *         @p suspended, from the RFC-0005 listener bookkeeping).
     */
    std::size_t evict_route_edges(link_pair_t link, std::span<const std::byte> route,
                                  bool bound_echo, std::size_t& suspended) {
        if (route.empty()) return 0;
        edge_block_t* b = nullptr;
        std::size_t n = 0;
        {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            b = edges_locked();
            if (b == nullptr) return 0;
            edge_pub_t* const p = b->pub.load(std::memory_order_relaxed);
            for (pub_edge_t& e : b->published()) {
                if (e.cleared || e.remote == nullptr) continue;
                // `belongs_to` is false for a pair that names no link (#1056). A permanent edge is
                // ended by no refusal: the hop that answered may only have lost its own next
                // connection (RFC-0021 Amendment 3 rule 4).
                if (e.remote->permanent || !e.remote->link.belongs_to(link)) continue;
                bool hit = false;
                if (!bound_echo) {
                    const std::span<const std::byte> stored = e.remote->return_route.bytes();
                    hit = stored.size() == route.size() &&
                          std::equal(stored.begin(), stored.end(), route.begin());
                } else if (!e.remote->reverse_route.empty()) {
                    // The BOUND twin (RFC-0024 §7.1 amendment 1): a delivery that rode the
                    // reverse chain is refused as a PAIR-spelled `PATH` echo — the emitted
                    // `dst`, which is the stored chain MINUS the element this node consumed
                    // locally. Matched on the BODY against the stored suffix rather than
                    // whole-TLV byte-equal, because the refusing hop re-encodes the echo and
                    // only the element records are canonical; comparing re-encoded header
                    // bytes would couple eviction to an encoder detail. Both bodies sit
                    // behind fixed 4-byte headers for the same grammar reason.
                    const std::span<const std::byte> rev = e.remote->reverse_route.bytes();
                    const std::span<const std::byte> echo_body =
                        route.size() > 4 ? route.subspan(4) : std::span<const std::byte>{};
                    const std::span<const std::byte> rev_tail =
                        rev.size() > 4 + wire::kPathPairRecordBytes
                            ? rev.subspan(4 + wire::kPathPairRecordBytes)
                            : std::span<const std::byte>{};
                    hit = !rev_tail.empty() && echo_body.size() == rev_tail.size() &&
                          std::equal(rev_tail.begin(), rev_tail.end(), echo_body.begin());
                }
                if (!hit) continue;
                suspended += static_cast<std::size_t>(!e.active.load(std::memory_order_relaxed));
                e.cleared = true;
                p->views()[&e - p->entries()] = {};  // frees the retained view in place
                e.active.store(false, std::memory_order_release);  // the refused route stops
                ++n;
            }
            if (n != 0) (void)try_publish_edges(*b);
        }
        if (n != 0) scan_retired_edges(*b);
        return n;
    }

    /**
     * @brief What a snapshot DECLINED to hand back: the deliveries a vertex shed before
     *        the graph could dispatch them (#896).
     *
     * `snapshot_edges` is allowed to come back short, and the way it can is a specified
     * drop rather than an abort (#477). A drop nobody counts, though, is indistinguishable
     * from a delivery that never had to happen — which is how a whole fan-out could be
     * shed under memory pressure while `graph_t::delivery_drops()`, the one observable,
     * read zero. `vertex_t` owns no counters (it is the storage layer, not the
     * instrumentation layer): it reports the tally by reference and `graph_t::fan_out`
     * folds it into the graph's per-cause counters at the frame that owns them.
     *
     * **There used to be a second cause, and #1448 deleted the failure, not the report.**
     * A per-edge `out_of_memory` counted the edges whose owning link / caller copies could
     * not be allocated. @ref edge_view_t no longer copies them — it takes a refcount share
     * of the immutable cold half — so the per-edge snapshot reaches no allocator on any
     * edge shape and cannot fail. What remains is the capacity degrade: a fan-out wider
     * than the inline snapshot, on a heap that would not lend it a buffer. The
     * OUT_OF_MEMORY *delivery* cause is untouched and still counted from the legs that can
     * still hit it (`graph_t::dispatch_edge_target`'s store — a declined slot, ring or clone).
     */
    struct snapshot_drops_t {
        /** @brief Edges past the inline prefix, abandoned because the overflow buffer for a
         *         wide fan-out could not be reserved — the capacity degrade. */
        std::uint32_t truncated = 0;
        /** @brief Did this snapshot shed anything? The ONE test a clean fan-out pays. */
        [[nodiscard]] bool any() const noexcept { return truncated != 0; }
    };

    /**
     * @brief Snapshot every ACTIVE edge's dispatch view into caller storage — the
     *        snapshot-under-pin half of the snapshot/dispatch-after-release discipline.
     *
     * Small fan-out (the common case, ≤ `kInlineFanout`) placement-constructs into
     * @p inline_buf — no allocation AND no dead stack zeroing per publish; a
     * larger subscriber list reserves @p overflow once and fills it instead (then
     * @p overflow is non-empty and holds ALL views). @p overflow draws from whatever source
     * the caller built it over — `graph_t::fan_out` gives it the writing call's own stack
     * frame first and the graph's table source past it (#1885).
     *
     * The ONE way this can come back short is a refusal by value: an unreservable
     * @p overflow degrades the snapshot to the first `kInlineFanout` views in
     * @p inline_buf, and the rest of this delivery is dropped. It is TALLIED into @p drops
     * (@ref snapshot_drops_t) so the caller can report it; it is not silent (#896).
     * The per-edge copy itself cannot fail at all since #1448 — it is two pointer copies
     * and two refcounts on EVERY edge shape, remote included — so the whole snapshot
     * reaches an allocator only for that one overflow reservation.
     * **NO LOCK (#635).** The source is the vertex's PUBLISHED, immutable-after-publish edge
     * array, read under a bounded per-participant EDGE PIN (`%edge_pin.hpp`) whose scope is
     * this copy loop and nothing else — released before the caller's first `dispatch_edge`, so
     * a subscriber callback that re-enters the graph always finds this thread's cell empty
     * (`pin_t` asserts it). What this deletes is the stripe mutex, which serialised the
     * publishes of every vertex that merely HASHED to the same stripe: measured at ×16.6 with
     * NEGATIVE scaling past four threads. What it does not add is any shared-cacheline RMW —
     * the announcement is a `seq_cst` store to this thread's own isolated cell, which is the
     * whole reason a refcounted published array was rejected instead.
     *
     * Fallback: a thread that cannot claim a pin (more publishers than
     * `kEdgePinSlots`) copies the CURRENT array under the stripe mutex — safe
     * because displacing an array requires that same lock. Correctness never depends on the
     * constant; only scaling does.
     * @param inline_buf The caller's raw stack buffer (cleared on entry).
     * @param overflow   The fallback for large fan-out, over the caller's source (cleared
     *                   on entry).
     * @param drops      Out: what this snapshot SHED (@ref snapshot_drops_t), zeroed on
     *                   entry. By reference, not optional — a caller that may not see the
     *                   shed count is the #896 defect itself.
     * @return The number of views snapshotted (into whichever buffer was used).
     */
    std::size_t snapshot_edges(edge_snapshot_t& inline_buf,
                               mem::block_array_t<edge_view_t>& overflow, snapshot_drops_t& drops) {
        return snapshot_block(edge_block(), inline_buf, overflow, drops);
    }
    /** @brief @ref snapshot_edges of this vertex's edge block @p b, which the caller already
     *         read (@ref own_subs_ordered): a block is never displaced, so it is still ours. */
    std::size_t snapshot_block(edge_block_t* b, edge_snapshot_t& inline_buf,
                               mem::block_array_t<edge_view_t>& overflow, snapshot_drops_t& drops) {
        inline_buf.clear();
        overflow.clear();
        drops = snapshot_drops_t{};
        if (b == nullptr) return 0;  // never subscribed: no block was ever allocated
        detail_ep::pin_t pin;
        if (!pin.valid()) {  // domain exhausted: the pre-#635 path, for these threads only
            const std::lock_guard lock(vertex_stripe_of(this).m);
            return copy_published(b->pub.load(std::memory_order_acquire), inline_buf, overflow,
                                  drops);
        }
        // The pin ends with this scope, BEFORE the caller dispatches (`pin_t` asserts it).
        return copy_published(pin.acquire(b->pub), inline_buf, overflow, drops);
    }

    /**
     * @brief The stored SUBSCRIBER TLV view of the active slot @p idx (a `:subscribers[N]`
     *        read) — a refcount clone, no byte copy; `nullopt` for a missing / inactive /
     *        TLV-less (in-process sugar) slot, and, when @p generation is given, for an entry
     *        whose generation is another (RFC-0030 §9.7), compared under the same lock.
     *        @p link receives the link the edge delivers over; none for a local edge.
     */
    [[nodiscard]] std::optional<view::view_t> edge_source(
        std::size_t idx, std::optional<std::uint32_t> generation = std::nullopt,
        link_pair_t* link = nullptr) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        if (b == nullptr) return std::nullopt;
        const std::size_t at = live_entry(*b, idx);
        if (at == kNoSlot) return std::nullopt;
        const edge_pub_t* const p = b->pub.load(std::memory_order_relaxed);
        // No entry is minted generation 0, so an address carrying 0 names nothing.
        if (generation && p->entries()[at].generation != *generation) return std::nullopt;
        const view::view_t& v = p->views()[at];
        if constexpr (kLastingNames != 0)
            if (link != nullptr) *link = link_of(p->entries()[at]);
        if (v.owner) return v;  // clone (refcount bump)
        return std::nullopt;
    }

    /**
     * @brief The dispatch view of the edge in active slot @p idx: where it delivers (its
     *        callback, its local target key, or the link its cold half names) and that cold
     *        half itself. The `:subscribers[N]` gate judges the right to write the edge's
     *        target from it (RFC-0036 Amendment 1), the expiry sweep reads the subject the
     *        edge was admitted under from the cold half's `caller`. Every member is a refcount
     *        share of an immutable record, so it is read after the lock is released.
     * @param generation Receives the edge's generation (#3429), the identity
     *        @ref replace_edge and @ref clear_edge compare against, read under the same lock;
     *        0 for a slot past the end and a cleared slot.
     * @return An all-empty view for a slot past the end and a cleared slot. Its `remote` is
     *         empty for an edge the owner made in process too.
     */
    [[nodiscard]] edge_view_t edge_at(std::size_t idx, std::uint32_t& generation) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        const std::size_t at = b == nullptr ? kNoSlot : live_entry(*b, idx);
        edge_view_t out;
        generation = 0;
        if (at != kNoSlot) {
            copy_entry(b->published()[at], out);
            generation = b->published()[at].generation;
        }
        return out;
    }

    /** @brief The link @p e delivers over; none for a local edge. */
    [[nodiscard]] static link_pair_t link_of(const pub_edge_t& e) noexcept {
        return e.remote == nullptr ? link_pair_t{} : e.remote->link;
    }

    /** @brief Call @p fn with the published entries, cleared ones included, under the vertex
     *         lock: for a question about several of them at once. @p fn takes no graph lock. */
    template <class Fn>
    void with_edges(Fn&& fn) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        fn(b == nullptr ? std::span<const pub_edge_t>{}
                        : std::span<const pub_edge_t>(b->published()));
    }

    /** @brief The generation of the edge in active slot @p idx (#3429), 0 for a slot past the
     *         end and a cleared one: what a handle built from a slot number names. */
    [[nodiscard]] std::uint32_t edge_generation(std::size_t idx) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        const std::size_t at = b == nullptr ? kNoSlot : live_entry(*b, idx);
        return at != kNoSlot ? b->published()[at].generation : 0U;
    }

    /** @brief How many `:subscribers[N]` slots this vertex has handed out: one past the highest
     *         slot ever occupied. Cleared slots are counted, because the count never shrinks.
     *         0 when nothing was ever subscribed. */
    [[nodiscard]] std::size_t edge_slots() {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        return b == nullptr ? 0 : b->slot_count;
    }

    /** @brief Every active slot's stored SUBSCRIBER view, in slot order (the
     *         `:subscribers[]` array read) — each a refcount clone. */
    [[nodiscard]] std::vector<view::view_t> edge_sources() {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        std::vector<view::view_t> out;
        const edge_block_t* b = edges_locked();
        if (b == nullptr) return out;
        const std::span<pub_edge_t> all = b->published();
        out.reserve(all.size());
        const view::view_t* const views = b->published_views();
        for (std::size_t i = 0; i < all.size(); ++i) {
            const view::view_t& v = views[i];
            if (!all[i].cleared && v.owner) out.push_back(v);
        }
        return out;
    }

    /** @brief @ref edge_sources into a core array (#1781): @p out is replaced by every active
     *         slot's SUBSCRIBER view, in slot order, and @p links, when given, by the link each
     *         delivers over (none for a local edge).
     *  @retval false The array's source refused the table; @p out is left empty. */
    [[nodiscard]] bool edge_sources(tr::mem::block_array_t<view::view_t>& out,
                                    tr::mem::block_array_t<link_pair_t>* links = nullptr) {
        out.clear();
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const edge_block_t* b = edges_locked();
        if (b == nullptr) return true;
        const std::span<pub_edge_t> all = b->published();
        if (!out.reserve(all.size()) ||
            (kLastingNames != 0 && links != nullptr && !links->reserve(all.size())))
            return false;
        const view::view_t* const views = b->published_views();
        for (std::size_t i = 0; i < all.size(); ++i) {
            const view::view_t& v = views[i];
            if (all[i].cleared || !v.owner) continue;
            (void)out.push_back(v);  // reserved
            if constexpr (kLastingNames != 0)
                if (links != nullptr) (void)links->push_back(link_of(all[i]));
        }
        return true;
    }

    // -- ACL state (#81, ADR-0018/0020) -------------------------------------------------

    /**
     * @brief Take back everything a registration DECLARES, to an unregistered placeholder's
     *        default: the policy members (retention by role with no `RETAIN_NONE`, depth 1, no
     *        ring so no ring source and best-effort, the default share threshold, no
     *        app-field group) and the schema-catalog and admission flags.
     *
     * The flags belong to the occupant, not to the address (RFC-0014 Amendment 3): the
     * graph's catalog and filter nodes for this vertex stay parked and unreachable while the bits
     * are clear, and a re-registration that declares again prepends its own, newer node.
     *
     * Retirement calls it, and so does a registration refused after its declarations landed on
     * the placeholder (#1778), so a later registration through a door that brings no policy
     * (a creation hook's own registration) inherits none of it. The caller MUST hold the graph
     * map lock; the stripe lock is taken here. Allocates nothing.
     */
    void clear_declarations() noexcept {
        set_flag(flag_t::RETAIN_NONE, false);
        set_flag(flag_t::SCHEMA_CATALOG, false);
        set_flag(flag_t::ADMISSION, false);
        set_flag(flag_t::CREATION_HOOK, false);
        vertex_ext_t* const e = ext_block();
        if (e == nullptr) return;
        const std::lock_guard lock(vertex_stripe_of(this).m);
        // `~ring_state_t` hands every held reservation back to the source that served it, so
        // dropping the block here cannot leak the ring's byte budget.
        tr::mem::drop_in(e->source(), e->ring);
        e->ring = nullptr;
        e->retention_depth = 1;
        e->share_hint.store(0, std::memory_order_relaxed);
        tr::mem::drop_in(e->source(), e->app);
        e->app = nullptr;
    }

    /**
     * @brief Restore this vertex to the state an unregistered PLACEHOLDER carries — the
     *        `unregistered ⇒ carries no state` invariant retirement re-establishes
     *        (RFC-0009
     *        §B.6). Clears **everything a `fill()` installs plus everything it leaves
     *        behind**, so a later revive of this address inherits nothing of the retired
     *        owner: the value seam (swap-and-park, never freed — a lock-free reader may
     *        still hold the old pointer), the stored value and history, the `:acl` (own
     *        ACEs + the cached merge), the app-field table, the storage policy, the role,
     *        and the delivery mode. **Survives** by design: `listeners_above_` (counts ANCESTOR
     * subscribers, which retiring THIS vertex never touched — the graph adjusts it for cleared
     * descendant edges), and the allocation / name / links (ADR-0057 insert-only — emptied, never
     * freed or detached).
     *
     * @note `registered_` is NOT touched here — it is map-lock state the graph flips, and it
     *       flips it for the whole subtree BEFORE calling this, so an access check that
     *       reads the ACEs this clears also sees the vertex gone. The caller MUST hold the
     *       graph map lock. This RETURNS the swapped-out value-seam
     *       block (or nullptr) rather than freeing it: a lock-free reader may still hold
     *       the old pointer, so the graph parks it and the embedder frees the park through
     *       `graph_t::collect()` (#576). The per-vertex stripe lock is taken internally.
     *
     * @param gone Receives this vertex's whole subscriber table — its published edge array,
     *        MOVED out, never copied, and the table emptied (#2737), so it cannot fail: the graph
     *        gives each ROUTED edge's link hold back and drops the record once its locks are
     *        released (#1816, #1778, #1622). Left empty when this vertex has no edge block.
     * @return the detached seam block to park, or nullptr if this vertex had none.
     */
    [[nodiscard]] value_handlers_t* revert_to_placeholder(detached_edges_t& gone) {
        // Atomics first — no lock needed, and clearing own ACEs before anything else is
        // fail-closed: the graph's bearing-ancestor walk (the OWN_ACES bit) skips this vertex
        // immediately, so a concurrent gated op on a descendant stops seeing the retired
        // owner's policy at once (it climbs to the live ancestor instead).
        // Bump BEFORE anything else is torn down (ADR-0062): a holder comparing generations
        // must see the invalidation no later than it could observe the reverted state, so a
        // cached resolution can never be used against a vertex already mid-revert.
        //
        // SATURATING, never wrapping (RFC-0024 §4.4 rule 3, normative in §9.3). A wrapped
        // generation is #603's misroute with the guard instead of the address: a stale
        // bound-path element would compare EQUAL again and the operation would land on the
        // vertex's successor. The CAS loop is the whole of the rule — at the ceiling the
        // counter stops, the vertex becomes permanently unbindable, and every mint for it
        // falls back to the canonical form (the same degrade the label allocator takes at
        // exhaustion). Contended only against another retire of the SAME vertex, which the
        // map lock already excludes, so the loop is uncontended in practice.
        for (std::uint32_t g = retire_gen_.load(std::memory_order_relaxed);
             g != kGenerationSaturated;) {
            if (retire_gen_.compare_exchange_weak(g, saturating_next_generation(g),
                                                  std::memory_order_release,
                                                  std::memory_order_relaxed))
                break;
        }
        set_flag(flag_t::OWN_ACES, false);
        // The hide bit is part of the retiring occupant's identity, not of the address: the
        // next registration at this key is a different vertex kind and must be listed unless
        // it asks not to be (RFC-0014 §3 / S4).
        set_flag(flag_t::ENUM_HIDDEN, false);
        // The same argument for everything the occupant declared: its `:schema` catalog, its
        // admission filters and its policy (RFC-0028 §5.4 retention, the ring, the threshold,
        // the app fields). The next occupant starts from its own role's defaults.
        clear_declarations();
        // And the pending-mark hint (#1712): the retire erases the occupant's key from the
        // sweep set right after the map lock drops — every key whose hint is still down by
        // then (#1884) — so the next occupant starts unmarked.
        set_flag(flag_t::PENDING_MARK, false);
        lkv_.clear(std::memory_order_release);  // a mid-read reader holds its own
                                                // reference — safe under either policy.
        // The count lives in the edge block (#2673); a vertex never subscribed has none.
        if (edge_block_t* const b = edge_block(); b != nullptr)
            b->own_subs.store(0, std::memory_order_relaxed);
        // The placeholder default (see graph.cpp). Relaxed, and atomic since #1477: the
        // lock-free readers on the write path (`write_impl`'s role forks) run with no map
        // lock, so a plain byte store here was a data race — UB, exactly like the
        // `delivery_mode_` byte #895 had to move for the same reason.
        role_.store(role_t::STORED_VALUE, std::memory_order_relaxed);
        // graph drops the unconditional_ entry (graph_t::retire, once the map lock is out).
        delivery_mode_.store(delivery_mode_t::IF_NEWER, std::memory_order_relaxed);
        value_handlers_t* detached = nullptr;
        if (vertex_ext_t* e = ext_block(); e != nullptr) {
            // The value seam is read lock-free — swap it out atomically and hand the old
            // block back to the caller to PARK (never free it under a possible concurrent
            // reader). The remaining ext fields are mutated under the stripe lock.
            detached = e->handlers.exchange(nullptr, std::memory_order_acq_rel);
            if (acl_state_t* a = e->acl.load(std::memory_order_acquire); a != nullptr) {
                const std::lock_guard lock(vertex_stripe_of(this).m);
                a->acl_present = false;
                a->aces.clear();
                // The published merge stays: a lock-free gate may be reading it, and the odd
                // counter already keeps every later gate off it until a rebuild replaces it.
                invalidate_acl_cache(*a);  // ADR-0078: nothing here a rebuilder can clobber
            }
        }
        // The edge block is stripe-guarded; clear it in its own critical section (both it and
        // the ext block may be absent). The graph has already adjusted descendant
        // listeners_above_ for these edges before calling us. Detaching the published array
        // leaves null on the slot and allocates nothing, so retirement can never fail to stop
        // delivering. Both tables are MOVED out rather than released in place, so the routed
        // edges can be sorted from the rest after the stripe lock is down — nothing allocates or
        // frees under it; `gone` retires the array through this block's list when dropped.
        {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            if (edge_block_t* const b = edges_locked(); b != nullptr) gone.take(*b);
        }
        return detached;
    }

    /**
     * @brief Store this vertex's `:acl` as typed ACEs — the ONLY stored ACL state (#907).
     *
     * Storing replaces, and marks the ACL PRESENT: an empty list is the sanctioned
     * clear-enforcement write (⇒ no restrictions) and still reads back as an empty ACL,
     * not as the NOT_FOUND of a vertex that never had one. Takes no raw bytes, because
     * there is no second copy to fall out of step with the list evaluation walks — an
     * `:acl` read re-encodes from here.
     *
     * @p aces is copied, subjects included, into a table drawn from the extension block's
     * source (#2287), so it may view bytes the caller is about to drop (a parsed `:acl`
     * value). The copy is built before the stripe lock and the replaced table is given back
     * after it, so nothing allocates or frees under the lock.
     * @retval false The extension block, the `:acl` state or the table was refused; the
     *               stored ACL is unchanged.
     */
    [[nodiscard]] bool set_acl(std::span<const ace_t> aces, tr::mem::block_source_t& tables) {
        vertex_ext_t* const ext = ensure_ext(tables);
        if (ext == nullptr) return false;
        acl_state_t* const state = ensure_acl(*ext);
        if (state == nullptr) return false;
        acl_state_t& e = *state;
        ace_table_t next(ext->source());
        if (!next.append(aces)) return false;
        const std::lock_guard lock(vertex_stripe_of(this).m);
        std::swap(e.aces, next);
        e.acl_present = true;
        // Lock-free bearing flag (#361 §3): the graph's nearest-bearing-ancestor walk
        // reads it without touching any stripe. Publish under the lock, before the
        // generation bump, same ordering discipline as the ACE list itself.
        set_flag(flag_t::OWN_ACES, !e.aces.empty());
        // Publish-then-invalidate (ADR-0050 cache protocol, ADR-0078 counter): the new ACEs
        // are visible under m_ BEFORE the counter turns odd, so a rebuild that observes the
        // new value always reads the new list. Turning it odd is the WHOLE invalidation —
        // there is no second flag a concurrent rebuilder could clear over it — and it also
        // defeats the publish CAS of any rebuild already in flight over the OLD list, which
        // is what stops a stale merge being stamped current.
        invalidate_acl_cache(e);
        return true;
    }

    /**
     * @brief Run @p f over this vertex's whole `:acl` state — the presence bit and the
     *        parsed ACE list, read together under ONE hold — the read-back accessor (#907).
     *
     * The caller re-encodes the list it is handed (`graph::encode_acl` lives a layer up and
     * cannot be named from here), which is what makes an `:acl` read canonical: it serves a
     * projection of the SAME list `acl_allows` evaluates, so the two can no longer disagree.
     * Presence and list travel together because a clear that landed between two accessors
     * would otherwise be served as an ACL that no longer exists.
     *
     * @p f must not re-enter this vertex — the lock is held.
     * @return Whatever @p f returns.
     */
    template <typename F>
    auto with_acl(F&& f) -> decltype(f(false, std::span<const ace_t>{})) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const acl_state_t* a = acl_state();
        if (a == nullptr) return f(false, std::span<const ace_t>{});
        return f(a->acl_present, std::span<const ace_t>(a->aces));
    }

    /**
     * @brief Run @p f over this vertex's parsed ACE list under the vertex lock — the
     *        zero-copy evaluation accessor (`graph_t::acl_allows` hands the list to the
     *        pure ADR-0050 policy without snapshotting subject bytes per gated op).
     *
     * @p f must not re-enter this vertex (the lock is held) — it is a pure evaluation
     * over the list, per the ADR-0050 policy contract (no locks/clock/graph inside).
     * @return Whatever @p f returns.
     */
    template <typename F>
    auto with_aces(F&& f) -> decltype(f(std::span<const ace_t>{})) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const acl_state_t* a = acl_state();
        return f(a != nullptr ? std::span<const ace_t>(a->aces) : std::span<const ace_t>{});
    }

    /**
     * @brief Mark this vertex's cached effective-ACE merge stale (ADR-0050/0078).
     *
     * Raised by the graph on every `:acl` write for the WRITTEN vertex's whole
     * subtree (subtree-precise invalidation via the ADR-0057 child links —
     * wiring-frequency); @ref set_acl raises it for the written vertex itself.
     * The next @ref with_effective_aces on a marked vertex rebuilds lazily.
     * @note Lock-free (one uncontended CAS) — callable under the graph's map lock
     *       during the subtree walk without touching any vertex mutex.
     */
    void mark_acl_cache_dirty() noexcept {
        // No `:acl` state ⇒ no cached merge exists to invalidate; a state created
        // later starts stale, so a concurrent first-gated-op cannot miss this mark
        // (its rebuild reads ancestor ACEs already published before this walk).
        if (acl_state_t* a = acl_state()) {
            // ADR-0078: advancing the counter is the ENTIRE mark. The
            // `acl_cache_dirty.store(true)` that used to follow it could be clobbered by a
            // rebuilder clearing that same flag, pinning a stale merge as clean FOREVER (#880).
            invalidate_acl_cache(*a);
        }
    }

   private:
    /**
     * @brief Advance @p e's ACL-cache counter to the next ODD value — the whole of an
     *        invalidation, and the only write to it outside a publish (ADR-0078).
     * @note Lock-free and callable with NO vertex mutex held; that is the point, since the
     *       subtree fan-out from an ancestor `:acl` write runs under only the graph's map lock.
     */
    static void invalidate_acl_cache(acl_state_t& e) noexcept {
        // ALWAYS advance, even when the counter is already odd (already stale): a rebuilder
        // that snapshotted the current odd value would otherwise still win its publish CAS and
        // stamp a merge assembled BEFORE this mark as current. +1 from even, +2 from odd.
        for (std::uint32_t g = e.acl_gen.load(std::memory_order_relaxed);;) {
            if (e.acl_gen.compare_exchange_weak(g, g + 1 + (g & 1u), std::memory_order_release,
                                                std::memory_order_relaxed))
                break;
        }
    }

    /** @brief This vertex's `:acl` state, or null when no `:acl` was ever written here. */
    [[nodiscard]] acl_state_t* acl_state() const noexcept {
        const vertex_ext_t* e = ext_block();
        return e != nullptr ? e->acl.load(std::memory_order_acquire) : nullptr;
    }

    /**
     * @brief @p e's `:acl` state, creating it on first need — drawn from @p e's own source and
     *        published by CAS exactly as `ensure_ext` publishes the block itself, so it is
     *        never allocated under the stripe lock.
     * @return The state, or null when the source refused it — nothing changed.
     */
    [[nodiscard]] static acl_state_t* ensure_acl(vertex_ext_t& e) noexcept {
        acl_state_t* a = e.acl.load(std::memory_order_acquire);
        if (a != nullptr) return a;
        acl_state_t* const fresh = tr::mem::make_in<acl_state_t>(e.source(), e.source());
        if (fresh == nullptr) return nullptr;
        if (e.acl.compare_exchange_strong(a, fresh, std::memory_order_acq_rel,
                                          std::memory_order_acquire))
            return fresh;
        tr::mem::drop_in(e.source(), fresh);  // another thread won the publish
        return a;
    }

    /** @brief What @ref with_effective_aces answers for an @p Eval: its verdict, or nullopt.
     *         A named type rather than a trailing return, which the complexity gate's parser
     *         reads as the end of the function. */
    template <class Eval>
    using acl_verdict_t = std::optional<std::invoke_result_t<Eval&, std::span<const ace_t>>>;

   public:
    /**
     * @brief Evaluate against this vertex's cached effective-ACE merge, rebuilding
     *        it first iff it is stale — the ADR-0050 cached-merge verb.
     *
     * Staleness is ONE bit of ONE word (ADR-0078): `%acl_state_t::acl_gen` is odd.
     *
     * **A current merge is read with no lock** (#3281). The verb loads the counter, PINS the
     * published @ref acl_merge_t with this thread's edge pin (`%detail_ep::pin_t`, the
     * announce-and-validate protocol #635 introduced for the edge array), and loads the counter
     * again: an even value seen twice names the merge published for exactly that value, which
     * @p eval reads under the pin. The pair is sound because a rebuilder stores the pointer
     * only while the counter is ODD and before its publish CAS makes it even, so a pointer
     * newer than the reader's counter value was stored after that value was left, and the
     * second load sees it moved. The pin is the only shared write a read makes, to this
     * thread's own cache line; it joins no grace period, so nothing a gate does can hold back
     * another thread's reclamation. A thread that could not claim a pin cell evaluates under
     * the stripe lock instead, which is safe because displacing a merge takes that lock.
     *
     * When the counter is odd, that odd value and this vertex's own parsed ACEs are
     * SNAPSHOTTED under the stripe lock and @p rebuild runs with the lock RELEASED (#361 §2)
     * — the graph's rebuild walks the immutable parent chain taking each ancestor's
     * @ref with_aces one stripe lock at a time, never nested, so an ancestor sharing this
     * vertex's stripe cannot self-deadlock. The merge is moved into its own block outside the
     * lock; back under it, if the counter is still odd, the rebuilder stores the pointer and
     * publishes by CAS-ing the snapshot to snapshot + 1 (even), and then evaluates under the
     * lock. A counter found even there means another rebuild published first, and this merge
     * goes on that one's chain to be swept.
     *
     * Race resolution (rebuild vs concurrent `:acl` write): every invalidator — @ref set_acl,
     * the placeholder revert, the subtree mark an ancestor `:acl` write fans out (@ref
     * mark_acl_cache_dirty) — advances that one counter via `%invalidate_acl_cache` after
     * publishing its ACEs, lock-free, and does NOTHING else. The recheck and the publish are
     * therefore the SAME atomic operation, so an invalidation landing anywhere in the rebuild
     * defeats the CAS. That is the whole of the coherence argument, and it is what the retired
     * `{acl_gen, acl_cache_dirty}` pair could not give: there they were two ops, and a mark
     * landing between them was overwritten by `dirty = false`, pinning a stale merge as clean
     * FOREVER (#880) — a revoked policy still enforced. A merge stored before a failed CAS may
     * be TORN across the write, and no reader answers from it: the counter stays odd. The one
     * premise left is that the counter does not WRAP onto a stale-but-even value
     * (`%acl_state_t::acl_gen`).
     *
     * Reclamation: a publish hangs the merge it displaces on the new merge's
     * @ref acl_merge_t::prior chain. The evaluation under the lock detaches that chain, and
     * after the lock @ref acl_merge_t::sweep frees every merge on it that no pin announces.
     * Where the gate pin announces with a plain store (`%detail_ep::kGateAsym`: more than one
     * core, `membarrier`, not ThreadSanitizer), the sweep issues one `membarrier` first, so the
     * reader pays no fence on any gated operation and the reclaimer pays it once per displaced
     * merge; elsewhere the `seq_cst` announce pairs with the `seq_cst` store above. The fence
     * argument is at `%detail_ep::pin_t::acquire_gate`. The rebuilding thread holds no pin by
     * then, so without a second core or preemption the merge is always freed at once. One that
     * another thread was evaluating at that instant goes back on the chain until the next gate
     * on this vertex sees it non-empty and sweeps it the same way, or the next rebuild, or
     * teardown. A task preempted inside `eval` on one core keeps its pin, and its merge becomes
     * such a leftover. Nothing waits and nothing is refused.
     *
     * @param src     Draws the one merge that is not cached: a vertex with no `:acl` state
     *                (never a bearer) is merged afresh on every call.
     * @param rebuild `bool(ace_table_t& merged)` — completes the fresh merge, which arrives
     *                seeded with a copy of this vertex's own ACEs taken under the lock, so the
     *                snapshot IS the merge's first part and costs no second copy; runs
     *                UNLOCKED (it may take other vertices' stripes freely). False when a
     *                source refused the table (#2287).
     * @param eval    Pure evaluation over the cached merge, run under the pin or the stripe
     *                lock. A BARE descendant evaluates the merge's `kAceInherit`
     *                **subsequence**, which `eval` selects with `effective_acl_t::allows`'s
     *                `required_flags` rather than receiving a second, pre-projected list —
     *                filtering in place is order-identical and costs no storage. ADR-0050
     *                policy contract: no locks/clock/graph inside, so it never reaches a second
     *                pin.
     * @return Whatever @p eval returns, or nullopt when the merge could not be built — the
     *         cache stays stale, so the next call tries again, and the caller fails closed.
     */
    template <typename Rebuild, typename Eval>
    acl_verdict_t<Eval> with_effective_aces(tr::mem::block_source_t& src, Rebuild&& rebuild,
                                            Eval&& eval) {
        // The lock-free read of a current merge with nothing left to sweep, and nothing else:
        // every other case is `effective_aces_locked`, out of line, so the gated path's code
        // stays this short where it is inlined (#3281). On a target that runs from a flash
        // cache (the ESP32-C6) a gate that carried its rebuild inline spread the read over
        // more cache lines and cost a remote gated write more than the lock it replaced.
        // One exit from the pin's scope, so its release is emitted once.
        acl_verdict_t<Eval> verdict;
        if (acl_state_t* const e = acl_state(); e != nullptr) {
            detail_ep::pin_t pin;  // released before the locked arm takes the stripe lock
            const std::uint32_t gen = e->acl_gen.load(std::memory_order_acquire);
            const acl_merge_t* const m = pin.valid() ? pin.acquire_gate(e->eff) : nullptr;
            if (m != nullptr && (gen & 1u) == 0 &&
                m->prior.load(std::memory_order_relaxed) == nullptr &&
                e->acl_gen.load(std::memory_order_relaxed) == gen)
                verdict.emplace(eval(std::span<const ace_t>(m->aces)));
        }
        if (verdict) return verdict;
        return effective_aces_locked(src, rebuild, eval);
    }

   private:
    /**
     * @brief @ref with_effective_aces under the stripe lock: no `:acl` state, a stale merge,
     *        merges left to sweep, or no pin cell.
     *
     * A stale merge is rebuilt as the verb's comment says. A publish hangs the merge it
     * displaces off the new one's @ref acl_merge_t::prior, and so does a merge that lost the
     * publish to another rebuilder, so the current-merge arm is the one place that sweeps: it
     * detaches the chain under the lock, evaluates the published merge (which the lock keeps
     * from being displaced), and sweeps the chain once the lock is released.
     */
    // A PLACEMENT split (maintainer decision 2026-12-26, #3281), not a complexity one: it keeps
    // the gate's inlined read short on a flash-cached target.
    template <typename Rebuild, typename Eval>
    [[gnu::noinline, gnu::cold]] acl_verdict_t<Eval> effective_aces_locked(
        tr::mem::block_source_t& src, Rebuild& rebuild, Eval& eval) {
        // A BEARER (the only vertex the graph evaluates here) always has `:acl` state, since its
        // own ACEs live there, so this never allocates (#1778); a vertex without one evaluates a
        // fresh merge over no own ACEs, uncached.
        acl_state_t* const state = acl_state();
        if (state == nullptr) {
            ace_table_t merged(src);
            if (!rebuild(merged)) return std::nullopt;
            return eval(std::span<const ace_t>(merged));
        }
        acl_state_t& e = *state;
        std::unique_lock lock(vertex_stripe_of(this).m);
        while (true) {
            const std::uint32_t gen = e.acl_gen.load(std::memory_order_acquire);
            if ((gen & 1u) == 0) {
                acl_merge_t* const cur = e.eff.load(std::memory_order_relaxed);
                acl_merge_t* const left = cur->prior.exchange(nullptr, std::memory_order_relaxed);
                const auto verdict = eval(std::span<const ace_t>(cur->aces));
                lock.unlock();
                if (acl_merge_t* const kept = acl_merge_t::sweep(left)) {
                    // Merges a pin still announces go back on the published merge's chain, for
                    // the next gate or rebuild here to sweep again. A failed `membarrier` keeps
                    // the whole chain, so every gate on this vertex takes this locked path until
                    // one succeeds.
                    acl_merge_t* tail = kept;
                    while (acl_merge_t* const n = tail->prior.load(std::memory_order_relaxed))
                        tail = n;
                    lock.lock();
                    acl_merge_t* const now = e.eff.load(std::memory_order_relaxed);
                    tail->prior.store(now->prior.load(std::memory_order_relaxed),
                                      std::memory_order_relaxed);
                    now->prior.store(kept, std::memory_order_relaxed);
                }
                return verdict;
            }
            ace_table_t merged(e.aces.source());
            if (!merged.append(e.aces)) return std::nullopt;  // snapshot; rebuild runs unlocked
            lock.unlock();
            if (!rebuild(merged)) return std::nullopt;
            acl_merge_t* const fresh =
                tr::mem::make_in<acl_merge_t>(merged.source(), std::move(merged));
            if (fresh == nullptr) return std::nullopt;
            lock.lock();
            acl_merge_t* const cur = e.eff.load(std::memory_order_relaxed);
            if ((e.acl_gen.load(std::memory_order_relaxed) & 1u) == 0) {
                // Another rebuild published first: this merge goes on its chain, unpinned, and
                // the sweep above frees it.
                fresh->prior.store(cur->prior.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
                cur->prior.store(fresh, std::memory_order_relaxed);
                continue;
            }
            // Only a rebuilder holding this lock makes the counter even, so odd here stays odd
            // until the CAS below: the pointer is never stored while a reader may trust it. The
            // displaced merge (null before the first publish) rides on the new one's chain.
            fresh->prior.store(cur, std::memory_order_relaxed);
            // seq_cst: the pin's `seq_cst` announce pairs with this store and the sweep's scan;
            // the plain announce pairs with the sweep's `membarrier` instead.
            e.eff.store(fresh, std::memory_order_seq_cst);
            // An :acl write that raced the walk defeats this, and the loop rebuilds.
            std::uint32_t expected = gen;
            (void)e.acl_gen.compare_exchange_strong(expected, gen + 1, std::memory_order_release,
                                                    std::memory_order_relaxed);
        }
    }

   public:
    // -- application property fields (RFC-0010) ------------------------------------------

    /** @brief The declared access of the app field @p name (`nullopt` ⇒ undeclared —
     *         the graph's `SCHEMA_NOT_FOUND`). */
    [[nodiscard]] std::optional<app_access_t> app_field_access(std::string_view name) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        vertex_ext_t* e = ext_block();
        const std::ptrdiff_t i = find_app_slot(e, name);
        if (i < 0) return std::nullopt;
        return e->app->table.slots[static_cast<std::size_t>(i)].access;
    }

    /**
     * @brief Store @p bytes verbatim into the DECLARED app field @p name (RFC-0010 §D —
     *        bytes in, bytes out; no dtype/range validation, the descriptor is consumer
     *        self-description) — or store nothing, if the field retains nothing (`wo`, or
     *        declared @ref retention_t::NONE; RFC-0028 §5.4). The caller's apply seam fires
     *        either way.
     * @param gen The @ref retire_gen the caller read when it resolved this vertex.
     * @return The apply seam to fire, read under the same lock as the store; `NOT_FOUND` when
     *         the vertex is no longer the registration @p gen names (RFC-0009 §B.6.1),
     *         `SCHEMA_NOT_FOUND` iff @p name is not declared (e.g. a concurrent table
     *         replacement removed it between the caller's gate and this store), and
     *         `BACKPRESSURE` when the table source could not hold the bytes (#1778) — the
     *         field keeps its previous bytes.
     */
    [[nodiscard]] result_t<app_field_write_hook_t> app_field_store(std::string_view name,
                                                                   std::span<const std::byte> bytes,
                                                                   std::uint32_t gen) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        // Under the lock retirement's `clear_declarations` takes: the write re-tests the
        // registration it resolved, so it never stores into, or fires the apply seam of, a later
        // registration at this address. The retire bumped the generation before it took this
        // lock.
        if (!same_registration(gen)) return std::unexpected(status_t::NOT_FOUND);
        vertex_ext_t* e = ext_block();
        const std::ptrdiff_t i = find_app_slot(e, name);
        if (i < 0) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
        app_field_table_t& t = e->app->table;
        // A field that retains nothing (`wo`, or declared `NONE` — RFC-0028 §5.4) stores
        // nothing: the caller still fires `on_app_field_write` with the bytes, and `values`
        // is never allocated on its account. Declared and admitted, so this is a success.
        // Class-③ value store otherwise: allocated on the FIRST write to a retaining field on
        // this vertex (#389 lazy pattern) — a declared-but-never-written table never pays for
        // it.
        if (!t.slots[static_cast<std::size_t>(i)].retains_nothing() &&
            (!t.ensure_values() ||
             !tr::mem::assign_bytes(t.values[static_cast<std::size_t>(i)], bytes)))
            return std::unexpected(status_t::BACKPRESSURE);
        return e->app->on_app_field_write;  // the apply seam of the registration just stored
    }

    /** @brief One app-field read outcome — the graph maps these onto the RFC-0002
     *         identities (`SCHEMA_NOT_FOUND` / `NOT_FOUND`). The two outcomes with no read
     *         surface come first; the `:settings` reader tests them as one range. */
    enum class app_read_t {
        UNDECLARED, /**< @brief No such field in the table (or no table) — `ENOTTY`. */
        WRITE_ONLY, /**< @brief Declared `wo` — no read surface (RFC-0010 §A.4). */
        UNSET,      /**< @brief Declared but never written and no initial value. */
        OK,         /**< @brief Value copied out. */
        REFUSED,    /**< @brief Set, but @p backend refused the value block — BACKPRESSURE. */
    };

    /**
     * @brief Read the app field @p name into @p out: the stored TLV bytes, verbatim, copied
     *        once into one value block drawn from @p backend (#3284).
     *
     * The copy is the read's only one: the block it lands in is the value the read answers,
     * so no intermediate copy holds a second block of the field's size. The draw happens
     * under the vertex lock, as the store's own `assign_bytes` does. @p out is written only
     * on @ref app_read_t::OK.
     *
     * @warning @p backend is called with this vertex's stripe lock held, so it must never
     *          take a vertex stripe lock (or call back into the graph): a backend that did
     *          could deadlock on the stripe it is called under. The graph's value backend, a
     *          block source behind a plain lock of its own, never does.
     */
    [[nodiscard]] app_read_t app_field_get(std::string_view name, tr::mem::mem_backend_t& backend,
                                           view::view_t& out) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        vertex_ext_t* e = ext_block();
        const std::ptrdiff_t i = find_app_slot(e, name);
        if (i < 0) return app_read_t::UNDECLARED;
        const app_field_table_t& t = e->app->table;
        const std::size_t idx = static_cast<std::size_t>(i);
        if (t.slots[idx].access == app_access_t::WO) return app_read_t::WRITE_ONLY;
        if (t.values == nullptr || t.values[idx].empty()) return app_read_t::UNSET;
        // The stored bytes are a non-empty TLV, so `nullopt` is exactly a refused block.
        std::optional<view::view_t> copy =
            view::over_bytes(tr::mem::as_span(t.values[idx]), backend);
        if (!copy) return app_read_t::REFUSED;
        out = std::move(*copy);
        return app_read_t::OK;
    }

    /**
     * @brief A consistent copy of the whole descriptor table, in install order, values
     *        included — the container-read / `:schema` snapshot (control-plane cold).
     *
     * The copy is ONE block drawn from @p src under the lock (#2288): the resident table is
     * view-slots, but the emit/`:schema` path uses the snapshot AFTER releasing the lock (an
     * owner's read seam may run there), so it must own its bytes.
     * @return Empty when no table is installed; @ref app_fields_decl_t::failed when @p src
     *         refused the block.
     */
    [[nodiscard]] app_fields_decl_t app_fields_snapshot(tr::mem::block_source_t& src) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        const vertex_ext_t* e = ext_block();
        app_fields_decl_t out;
        if (e == nullptr || e->app == nullptr || e->app->table.slots.empty()) return out;
        const app_field_table_t& t = e->app->table;
        const auto field = [&t](std::size_t i) {
            const app_field_slot_t& s = t.slots[i];
            return app_field_t{
                s.name, s.access, s.retention, s.descriptor,
                t.values != nullptr ? tr::mem::as_span(t.values[i]) : std::span<const std::byte>{}};
        };
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < t.slots.size(); ++i) {
            const app_field_t f = field(i);
            bytes += f.name.size() + f.descriptor.size() + f.value.size();
        }
        if (!out.reserve(t.slots.size(), bytes, src)) return out;
        for (std::size_t i = 0; i < t.slots.size(); ++i) out.push(field(i));
        return out;
    }

    // -- owner-side storage declarations & propagation policy ----------------------------

    /**
     * @brief Declare what this vertex retains (RFC-0028 §5.4, D4) — owner-side, never over the
     *        wire. The role/retention pairing is `graph_t::set_retention`'s to validate.
     *
     * - @ref retention_t::NONE sets the one flag bit the write path tests, and DROPS whatever
     *   is already held — the last-known value and every queued ring entry (their
     *   reservations back to the source that served them) — so `read` answers `NOT_FOUND`
     *   from the call on. Zero bytes: the bit lives in the flag byte `%vertex_t` already has.
     * - @ref retention_t::LAST clears the bit.
     * - @ref retention_t::N clears the bit and records @p depth, allocating the extension block
     *   if this vertex has none (a retaining STREAM has one already), under the vertex
     *   mutex the ring append re-reads it under — so a depth change and a concurrent append
     *   cannot interleave halfway. The next append trims to it.
     *
     * Wiring-time, like `set_ring_source` — a store racing a switch to `NONE` may land the
     * one value the switch was meant to drop.
     * @param r     The retention.
     * @param depth Entries to retain under @ref retention_t::N; 0 is normalised to 1 by the
     *              ring trim. Ignored otherwise.
     */
    [[nodiscard]] bool set_retention(retention_t r, std::uint32_t depth,
                                     tr::mem::block_source_t& tables) {
        if (r == retention_t::N) {
            vertex_ext_t* const e = ensure_ext(tables);
            if (e == nullptr) return false;
            const std::lock_guard lock(vertex_stripe_of(this).m);
            e->retention_depth = depth;
        }
        set_flag(flag_t::RETAIN_NONE, r == retention_t::NONE);
        if (r != retention_t::NONE) return true;
        lkv_.clear(std::memory_order_release);  // a mid-read reader holds its own reference
        if (vertex_ext_t* e = ext_block(); e != nullptr) {
            const std::lock_guard lock(vertex_stripe_of(this).m);
            if (e->ring) e->ring->release_all();  // the drain cursor goes with the entries
        }
        return true;
    }

    /** @brief True iff this value vertex was declared @ref retention_t::NONE — the write
     *         path's one relaxed test of the flag byte it already reads for admission. A
     *         `HANDLER` retains nothing by role and does not carry the bit. */
    [[nodiscard]] bool retains_none() const noexcept {
        return test_flag(flag_t::RETAIN_NONE, std::memory_order_relaxed);
    }

    /** @brief What this vertex retains: `NONE` for a `HANDLER` or a vertex declared so, `N`
     *         for a `STREAM` (its ring), else `LAST`. */
    [[nodiscard]] retention_t retention() const noexcept {
        const role_t r = role();
        if (r == role_t::HANDLER || retains_none()) return retention_t::NONE;
        return r == role_t::STREAM ? retention_t::N : retention_t::LAST;
    }

    /** @brief The ring depth a `STREAM` retains under @ref retention_t::N (1 when never
     *         declared). */
    [[nodiscard]] std::uint32_t retention_depth() const noexcept {
        const vertex_ext_t* e = ext_block();
        return e != nullptr ? e->retention_depth : 1;
    }

    /**
     * @brief Bind this RECEIVING vertex's own ring source and §4.4 pressure arm — the seam of
     *        RFC-0025 §4.6.1 clause 3, owner-side and with no wire surface.
     *
     * Sited on `%vertex_ext_t`'s lazily-allocated ring block, never on `%vertex_t` itself: a
     * retaining STREAM already has the extension block, and the whole of the ring's state
     * hangs off the one lazy pointer that block already held — so `sizeof(%vertex_t)` does not
     * move, `sizeof(%vertex_ext_t)` does not move either, and a vertex that never receives
     * pays nothing. The RAM census is untouched.
     *
     * REBINDING DRAINS. Reservations are released to the source that served them (sized
     * reclaim), so a rebind first hands every queued entry's block back to the OLD source and
     * empties the ring; the queue restarts on the new budget. Wiring-time by intent — the
     * "configure before frames flow" contract `set_retention` and `set_delivery_mode`
     * already carry.
     *
     * @param src      The source this receiver's admissions are charged against. `nullptr`
     *                 unbinds, so the next admission re-resolves the graph-level default.
     * @param reliable The §4.4 arm: false (default) best-effort — shed oldest, account the
     *                 loss, raise a gap; true reliable — refuse the admission and answer the
     *                 local producer `BACKPRESSURE`, shedding nothing.
     */
    [[nodiscard]] bool set_ring_source(tr::mem::block_source_t* src, bool reliable,
                                       tr::mem::block_source_t& tables) {
        vertex_ext_t* const ext = ensure_ext(tables);
        if (ext == nullptr) return false;
        vertex_ext_t& e = *ext;
        const std::lock_guard lock(vertex_stripe_of(this).m);
        // Nothing declared and no ring yet ⇒ nothing to record: do not allocate the ring block
        // for a call that restores the default. The whole point of hanging this state off the
        // lazy pointer is that a vertex which never receives never pays for it.
        if (e.ring == nullptr) {
            if (src == nullptr && !reliable) return true;
            e.ring = tr::mem::make_in<ring_state_t>(e.source());
            if (e.ring == nullptr) return false;
        }
        e.ring->release_all();  // reservations go back to the source; the cursor resets
        e.ring->source = src;
        e.ring->reliable = reliable;
        return true;
    }

    /** @brief This receiver's §4.4 arm: `true` once declared RELIABLE (see
     *         @ref set_ring_source); `false` by default. */
    [[nodiscard]] bool ring_reliable() const noexcept {
        const vertex_ext_t* e = ext_block();
        return e != nullptr && e->ring ? e->ring->reliable : false;
    }

    /** @brief The installed app-field slots (empty when none) — what `graph_t::set_policy`
     *         compares a borrowed declaration against, so re-applying it keeps the values. */
    [[nodiscard]] std::span<const app_field_slot_t> app_field_slots() const {
        const vertex_ext_t* e = ext_block();
        if (e == nullptr) return {};
        const std::lock_guard lock(vertex_stripe_of(this).m);
        return e->app ? e->app->table.slots : std::span<const app_field_slot_t>{};
    }

    /** @brief This receiver's bound ring source, or `nullptr` while it still draws the
     *         graph-level default (nothing admitted and nothing declared). */
    [[nodiscard]] tr::mem::block_source_t* ring_source() const noexcept {
        const vertex_ext_t* e = ext_block();
        return e != nullptr && e->ring ? e->ring->source : nullptr;
    }

    /**
     * @brief Set this vertex's copy-or-share hint (RFC-0022 Amendment 3) — owner-side, never
     *        over the wire.
     *
     * Published under the vertex mutex; the write-path reader (@ref share_hint) takes no
     * lock, because a hint changing under a concurrent write only decides WHICH correct store
     * shape that write takes.
     */
    [[nodiscard]] bool set_share_hint(share_hint_t hint, tr::mem::block_source_t& tables) {
        vertex_ext_t* const e = ensure_ext(tables);
        if (e == nullptr) return false;
        const std::lock_guard lock(vertex_stripe_of(this).m);
        e->share_hint.store(static_cast<std::uint8_t>(hint), std::memory_order_relaxed);
        return true;
    }

    /**
     * @brief How this vertex participates in an ANCESTOR's propagate sweep (RFC-0008 §C).
     *
     * Relaxed, and deliberately racy against a concurrent `set_delivery_mode`: the assign
     * path reads it lock-free as a FAST PATH only (`graph_t::mark_pending`), and whichever
     * of the two values it observes there, the decision that actually places the vertex in
     * a sweep set is re-taken under the graph's sweep lock. ATOMIC because
     * `set_delivery_mode` may run concurrently on another thread (#895) while this read holds
     * NO lock — which is the whole reason it needs to be atomic, and what distinguishes it
     * from the other plain members of the same byte group: `registered_` is map-lock state on
     * both sides (see `mark_unregistered`), so a plain `bool` is correct there.
     */
    [[nodiscard]] delivery_mode_t delivery_mode() const noexcept {
        return delivery_mode_.load(std::memory_order_relaxed);
    }
    /** @brief Set the propagation policy — wiring-time, via `graph_t::set_delivery_mode`
     *         (which also maintains the sweep's UNCONDITIONAL membership, and holds its
     *         sweep lock across this store so the two stay one decision). */
    void set_delivery_mode(delivery_mode_t mode) noexcept {
        delivery_mode_.store(mode, std::memory_order_relaxed);
    }

    // -- RFC-0005 listener bookkeeping (lock-free counters) ------------------------------

    /** @brief True iff this vertex has its OWN parsed ACEs (#361 §3) — the lock-free
     *         predicate of the graph's nearest-bearing-ancestor walk. Relaxed read: a
     *         racing `:acl` write is observed by the next gated op at worst, the same
     *         window the dirty-flag protocol already tolerates. */
    [[nodiscard]] bool has_own_aces() const noexcept {
        return test_flag(flag_t::OWN_ACES, std::memory_order_relaxed);
    }

    /** @brief This vertex's own DELIVERING-slot count — active and not suspended (#1533) —
     *         which is what a subtree walk sums. Zero when nothing was ever subscribed: the
     *         count lives in the edge block (#2673), and such a vertex has none. */
    [[nodiscard]] std::uint32_t own_subs() const noexcept {
        const edge_block_t* const b = edge_block();
        return b == nullptr ? 0 : b->own_subs.load(std::memory_order_relaxed);
    }
    /**
     * @brief The same count under `seq_cst` — the SUBSCRIBE half of a Dekker pair, and the
     *        only read that may be used to SKIP a DELIVERY (#635, #1140).
     *
     * A relaxed read is fine for every consumer that only decides how much work to do
     * (@ref own_subs above). It is NOT fine for one that decides whether to deliver at all:
     * a publisher that skips `snapshot_edges` on a zero count must be ordered against a
     * subscribe that is concurrently taking ADR-0049's durability latch, or the new
     * subscriber gets the latch's OLD value and never sees the publish that raced it.
     *
     * "Skip a delivery" covers both halves of the write path, EAGER and DEFERRED. #635 fixed
     * the eager one (`graph_t::fan_out`'s snapshot skip); #1140 fixed the deferred one
     * (`graph_t::mark_pending`, where a skipped mark leaves the vertex in no sweep set, so
     * the next covering `propagate` delivers it nowhere). The distinction between skipping a
     * fan-out and skipping a mark is bookkeeping — the lost delivery is the same, so the same
     * read is required. Only the OWN half; the ancestor count keeps its relaxed load, see
     * @ref listeners_above.
     *
     * The pairing is the one `%store` already documents for `waiters`. PUBLISHER: store
     * the LKV, THEN load this count. SUBSCRIBER: bump this count, THEN load the LKV into
     * the latch. Both sides `seq_cst`, so they share one total order: a publisher that
     * reads zero is ordered before the subscriber's bump, hence before the subscriber's
     * latch load — so the latch carries the value the skipped fan-out would have delivered.
     * The other interleaving (count already bumped, slot not yet appended) costs one
     * pointless lock acquisition that snapshots nothing, never a lost delivery.
     *
     * Both halves take `kDeliverySkipOrder`, which every build `static_assert`s is still
     * `seq_cst` — so the argument above is a build failure when it stops holding, not only a
     * paragraph (#1143).
     *
     * The count lives in the edge block (#2673), so the gate is two reads, and a vertex never
     * subscribed to stops at the first: no edge block. That read is in the same total order
     * too. The subscriber STORES the block pointer (`ensure_edges`, `kDeliverySkipOrder`)
     * before it raises the count, so a publisher that reads null is ordered before that store,
     * hence before the raise and the latch load after it, exactly as a publisher that reads a
     * zero count is. The edgeless write, the commonest there is, still pays one ordered load.
     */
    [[nodiscard]] std::uint32_t own_subs_ordered() const noexcept {
        edge_block_t* b = nullptr;
        return own_subs_ordered(b);
    }
    /** @brief @ref own_subs_ordered, handing back the edge block it read in @p b (null when
     *         there is none), so the fan-out that goes on to snapshot finds it once (#2675). */
    [[nodiscard]] std::uint32_t own_subs_ordered(edge_block_t*& b) const noexcept {
        b = cold_as<edge_block_t>(cold_.load(kDeliverySkipOrder));
        return b == nullptr ? 0 : b->own_subs.load(kDeliverySkipOrder);
    }
    /**
     * @brief Make sure the edge block, which holds the own-subs count (#2673), exists before
     *        the count is first raised. Takes the stripe lock; control-plane cold.
     * @param src The source a new block is drawn from (the graph's table source).
     * @return False when @p src refused the block: nothing changed, admit nothing.
     */
    [[nodiscard]] bool reserve_edges(tr::mem::block_source_t& src) noexcept {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        return ensure_edges(src) != nullptr;
    }
    /** @brief True iff this vertex has an edge block, i.e. was ever subscribed to (or
     *         reserved). A `:subscribers[N]` replace needs one to name any slot. */
    [[nodiscard]] bool has_edges() const noexcept { return edge_block() != nullptr; }
    /**
     * @brief Adjust the own delivering-slot count by @p delta (subscribe/unsubscribe, and a
     *        suspend/resume toggle, #1533).
     * @note `seq_cst`, not relaxed: this is the subscriber's half of the pair
     *       @ref own_subs_ordered describes. Subscribe is control-plane-cold, so the
     *       stronger order costs nothing that is measured.
     * @pre  The edge block exists (@ref reserve_edges): a raise is preceded by one, and a
     *       lowering by the raise it undoes.
     */
    void bump_own_subs(std::int32_t delta) noexcept {
        edge_block()->own_subs.fetch_add(static_cast<std::uint32_t>(delta), kDeliverySkipOrder);
    }
    /** @brief The active subscriber slots on strict ancestors — the one relaxed load the
     *         write hot path pays before deciding whether to walk ancestors at all.
     *  @note  Relaxed BY RULING even where it gates a SKIP, so there is no `_ordered` twin
     *         (#854, measured and REFUTED): a stale zero here is indistinguishable from the
     *         write linearizing before the racing subtree subscribe, because ADR-0049's latch
     *         snapshots the subscribed ANCESTOR's own LKV (@ref add_edge) and never a
     *         descendant's — so unlike @ref own_subs_ordered's near-axis pair there is no
     *         forbidden observation to exclude, and the `seq_cst` candidate doubled the idle
     *         write's rv32 fence count to exclude nothing. */
    [[nodiscard]] std::uint32_t listeners_above() const noexcept {
        return listeners_above_.load(std::memory_order_relaxed);
    }
    /** @brief Adjust the ancestor-listener count by @p delta (an ancestor's edge came/went). */
    void bump_listeners_above(std::int32_t delta) noexcept {
        listeners_above_.fetch_add(static_cast<std::uint32_t>(delta), std::memory_order_relaxed);
    }
    /** @brief Seed the ancestor-listener count at creation (the newborn's O(depth) sum). */
    void init_listeners_above(std::uint32_t count) noexcept {
        listeners_above_.store(count, std::memory_order_relaxed);
    }

   private:
    /** @brief Bits packed into `flags_` — see its declaration for why they share a byte. */
    enum class flag_t : std::uint8_t {
        OWN_ACES =
            1U << 0, /**< @brief The `:acl` state holds a non-empty own-ACE list (#361 §3). */
        REGISTERED_CHILD = 1U << 1, /**< @brief At least one DIRECT child is registered (#652). */
        ENUM_HIDDEN = 1U << 2,      /**< @brief Registered, addressable, but NOT a `:children[]`
                                     *          member (RFC-0014 §3, S4). */
        SCHEMA_CATALOG = 1U << 3,   /**< @brief This vertex DECLARED a `:schema` catalog
                                     *          (RFC-0014 Am. 3). The catalog lives on the
                                     *          graph, not here; this bit is what keeps a
                                     *          `:schema` read from looking for it on the
                                     *          vertices that declared none. */
        ADMISSION = 1U << 4,        /**< @brief This vertex installed an `on_admit` filter. The
                                     *          seam lives in the value-seam block; this bit is
                                     *          what keeps the store path from loading that
                                     *          block on the vertices that installed none. */
        RETAIN_NONE = 1U << 5,      /**< @brief This value vertex retains NOTHING
                                     *          (`retention_t::NONE`, RFC-0028 §5.4): a write
                                     *          is delivered and released, and `read` answers
                                     *          `NOT_FOUND`. A bit, not a member, so the
                                     *          policy costs `%vertex_t` zero bytes. */
        PENDING_MARK = 1U << 6,     /**< @brief This vertex MAY hold an IF_NEWER mark in the
                                     *          graph's sweep set (RFC-0008 §B, #1712). A
                                     *          hint, not the truth — the set is. Set under
                                     *          the sweep lock when a mark is inserted; a
                                     *          clear bit lets an eager write skip the key
                                     *          render and the graph-wide sweep lock its
                                     *          mark retirement would otherwise take. */
        CREATION_HOOK = 1U << 7,    /**< @brief This vertex carries a creation hook (RFC-0030
                                     *          §7.2) on the graph's admission list. Never set
                                     *          in a build without `kCreationHooks`. */
    };

    /** @brief Set or clear @p f. An RMW, because the bits have different writers. */
    void set_flag(flag_t f, bool on) noexcept {
        const auto bit = static_cast<std::uint8_t>(f);
        if (on) {
            flags_.fetch_or(bit, std::memory_order_release);
        } else {
            flags_.fetch_and(static_cast<std::uint8_t>(~bit), std::memory_order_release);
        }
    }

    /** @brief Read @p f under @p order. */
    [[nodiscard]] bool test_flag(flag_t f, std::memory_order order) const noexcept {
        return (flags_.load(order) & static_cast<std::uint8_t>(f)) != 0;
    }

    /**
     * @brief Raise or drop the pending-mark hint (#1712) — `graph_t` only.
     *
     * Raised under the sweep lock by the mark that inserts the vertex's key; dropped under
     * the same lock, and only once the key is gone (an eager write's retire, a covering
     * sweep's re-check, a mode flip). So a key in the sweep set always has its hint up; the
     * converse may lag — a raised hint over an absent key costs one slow-path probe that
     * erases nothing. Retirement drops it under the map lock instead, and its sweep-set
     * cleanup then erases exactly the keys whose hint is still down (#1884).
     */
    void set_pending_mark(bool on) noexcept { set_flag(flag_t::PENDING_MARK, on); }

    /** @brief The pending-mark hint, relaxed — the eager write's skip gate (#1712). */
    [[nodiscard]] bool has_pending_mark() const noexcept {
        return test_flag(flag_t::PENDING_MARK, std::memory_order_relaxed);
    }

    // The dispatch view of one slot; call with m_ held. Every field is a pointer copy or a
    // refcount: the target key and the cold half are both immutable shared records, so the
    // view keeps each alive across a concurrent unsubscribe without owning any bytes
    // (ADR-0041 §2's "one copy at subscribe, rope it thereafter", now for the whole half).
    //
    // The cold branch is GONE with #1448 — a null handle assigns as cheaply as a populated
    // one, so there is nothing left to predicate. That also retires the NRVO hazard this
    // comment used to carry: the earlier two-branch double-return brace-initialized the
    // empty cold members and cost ~7 ns/edge (~+7 µs/publish at fan-out 1024, the #385
    // subscriber-cold-split regression). The single named return stays anyway — it is the
    // shape `try_copy_published`'s successor shares.
    [[nodiscard]] edge_view_t edge_view_of(const subscriber_t& s) const {
        edge_view_t e;
        e.callback = s.callback;
        e.callback_ctx = s.callback_ctx;
        e.target_key = s.target_key;
        e.binding = s.binding;
        e.remote = s.remote;
        return e;
    }

    // -- the published edge array (#635) ------------------------------------------------
    //
    // Everything below runs with the stripe lock held EXCEPT copy_published, which is the
    // pinned reader's copy loop.

    /** @brief This vertex's edge block, or null when nothing was ever subscribed. Call with
     *         the stripe lock held: only ensure_edges ever publishes it, under the same lock.
     *         The extension block may be published beside it with no lock, so the load stays
     *         an acquire one. */
    [[nodiscard]] edge_block_t* edges_locked() const noexcept { return edge_block(); }

    /** @brief This vertex's edge block, allocating it on first subscribe. Call with the
     *         stripe lock held.
     *  @return Null on OOM (#477 — the caller soft-fails; the vertex is unchanged). */
    [[nodiscard]] edge_block_t* ensure_edges(tr::mem::block_source_t& src) noexcept {
        return ensure_cold<edge_block_t>(src);
    }

    /** @brief The block the cold word @p w points at, whatever its kind, or null (#2675). */
    [[nodiscard]] static cold_block_t* newer_cold(std::uintptr_t w) noexcept {
        return reinterpret_cast<cold_block_t*>(w & ~std::uintptr_t{1});
    }
    /** @brief Where this vertex's next block comes from: the source of the one it has, @p older,
     *         else @p src. */
    [[nodiscard]] static tr::mem::block_source_t& cold_source(
        const cold_block_t* older, tr::mem::block_source_t& src) noexcept {
        return older != nullptr ? older->source() : src;
    }
    /** @brief The block of kind @p B that the cold word @p w leads to, or null (#2675): the
     *         newer block, or the one drawn before it. */
    template <class B>
    [[nodiscard, gnu::always_inline]] static B* cold_as(std::uintptr_t w) noexcept {
        if ((w & 1) == B::kColdTag)
            return static_cast<B*>(reinterpret_cast<cold_block_t*>(w - B::kColdTag));
        return w == 0 ? nullptr : static_cast<B*>(newer_cold(w)->older());
    }

    /** @brief This vertex's edge block, or null when nothing was ever subscribed. */
    [[nodiscard]] edge_block_t* edge_block() const noexcept {
        return cold_as<edge_block_t>(cold_.load(std::memory_order_acquire));
    }
    /** @brief This vertex's extension block (#361 §1), or null for a plain leaf. */
    [[nodiscard]] vertex_ext_t* ext_block() const noexcept {
        return cold_as<vertex_ext_t>(cold_.load(std::memory_order_acquire));
    }

    /**
     * @brief This vertex's block of kind @p B, drawn and published on first need.
     *
     * Callable under any lock regime: the word only ever gains a block, so a thread that loses
     * the publish finds either the kind it wanted or a block of the other kind to draw the next
     * attempt after, and never loops a third time. The publish pairs with every lock-free reader's
     * acquire, and for the edge block it is the subscriber's first step in the delivery-skip
     * total order (#2673, see own_subs_ordered): once per block, cold.
     * @return The block, or null when the source refused it (#1778): nothing changed.
     */
    template <class B>
    [[nodiscard]] B* ensure_cold(tr::mem::block_source_t& src) noexcept {
        std::uintptr_t w = cold_.load(std::memory_order_acquire);
        for (;;) {
            if (B* const b = cold_as<B>(w)) return b;
            cold_block_t* const older = newer_cold(w);
            tr::mem::block_source_t& from = cold_source(older, src);
            B* const fresh = tr::mem::make_in<B>(from, older, from);
            if (fresh == nullptr) return nullptr;
            if (cold_.compare_exchange_strong(w,
                                              reinterpret_cast<std::uintptr_t>(fresh) | B::kColdTag,
                                              kDeliverySkipOrder, std::memory_order_acquire))
                return fresh;
            tr::mem::drop_in(from, fresh);  // another thread published first
        }
    }

    /**
     * @brief Where in the published array slot @p idx's LIVE entry sits — the one place its
     *        dispatch fields and retained view live (#1622, #2737) — or @ref kNoSlot when the
     *        slot is not occupied (past the table, never filled, or cleared). Call with the
     *        stripe lock held.
     *
     * Its liveness bit is what an unsubscribe, an eviction, a suspend and a resume flip, and
     * that flip is allocation-free and therefore infallible, which is the point: an unsubscribe
     * must stop a delivery even when the compacting republish behind it cannot allocate. The
     * array is in slot order with at most one entry per slot, so the entry is found by a binary
     * search on its index; an occupied slot always has one, because an add or a replace
     * publishes its edge or changes nothing. The answer indexes `entries()` and `views()` of the
     * current array alike.
     */
    [[nodiscard]] static std::size_t live_entry(const edge_block_t& b, std::size_t idx) noexcept {
        const std::span<pub_edge_t> all = b.published();
        const auto e = std::partition_point(all.begin(), all.end(),
                                            [idx](const pub_edge_t& x) { return x.slot < idx; });
        return e != all.end() && e->slot == idx && !e->cleared
                   ? static_cast<std::size_t>(e - all.begin())
                   : kNoSlot;
    }

    /**
     * @brief Rebuild and PUBLISH this block's edge array from the array it displaces, retiring
     *        that one. Call with the stripe lock held; the caller runs `scan_retired_edges`
     *        afterwards, outside the lock.
     *
     * The published array is where the slots' dispatch fields live (#1622), so the rebuild
     * copies them out of the current one: every entry whose slot is still occupied keeps its
     * fields and its liveness bit (a suspended slot's stays clear, so a later resume is a flip),
     * and a cleared slot's dead entry is dropped. With @p at a slot index (and @p fill then
     * non-null), the new edge @p fill becomes slot @p at's entry, in slot order, in place of
     * whatever entry that slot had: an add into a free slot, or a replace whose displaced edge
     * leaves in the same exchange. Sized for the surviving live entries plus @p fill, so a
     * cleared slot costs no capacity, and a rebuild that leaves no entry publishes no array.
     *
     * **ONE allocation total** (#1442): the array itself. The rebuild is O(edges) and always
     * will be — #635 bought lock-free fan-out with an immutable published array, so appending
     * the k-th subscriber rebuilds k+1 entries and retires k, and that is arithmetic rather
     * than a defect. Per entry the loop copies four words and takes two refcounts (the target
     * key and the cold half), which are shares, nothrow: no previous value is released, so the
     * rebuild reaches no deallocator.
     * @retval false The array could not be allocated — NOTHING was published and the array on
     *         the slot is exactly as it was. That is the only way a rebuild fails: the cold
     *         half's one allocation happens at ADMISSION, behind the door's own `BACKPRESSURE`.
     */
    [[nodiscard]] bool try_publish_edges(edge_block_t& b, const subscriber_t* fill = nullptr,
                                         std::size_t at = kNoSlot) noexcept {
        const std::span<pub_edge_t> old = b.published();
        // Sized by what survives: every live entry other than the one being replaced, plus
        // the fill. Cleared entries are dropped here, so a vertex whose last edge was cleared
        // publishes no array at all.
        std::size_t n = static_cast<std::size_t>(at != kNoSlot);
        for (const pub_edge_t& e : old) n += static_cast<std::size_t>(e.slot != at && !e.cleared);
        edge_pub_t* np = nullptr;
        if (n != 0) {
            np = alloc_edge_pub(b.source(), n);
            if (np == nullptr) return false;
            pub_edge_t* const dst = np->entries();
            view::view_t* const dst_views = np->views();
            // Every field COPY-CONSTRUCTED in place, never assigned over a default (see above).
            // The cold half is SHARED, not copied (#1442): the entry names the admitting
            // door's record instead of reproducing it. The retained view is a refcount clone.
            const auto put = [np, dst, dst_views](const auto& e, const view::view_t& v, bool live,
                                                  std::size_t slot) noexcept {
                ::new (static_cast<void*>(dst_views + np->count)) view::view_t(v);
                ::new (static_cast<void*>(dst + np->count)) pub_edge_t{
                    .callback = e.callback,
                    .callback_ctx = e.callback_ctx,
                    .target_key = e.target_key,
                    .binding = e.binding,
                    .remote = e.remote,
                    .active{live},
                    .slot = static_cast<pub_edge_t::slot_index_t>(slot),
                    .generation = e.generation,
                };
                ++np->count;  // constructed ⇒ destroy_edge_pub can always unwind it
            };
            // `pending` is the fill's slot until it is placed, then (or with no fill) a value no
            // entry's slot reaches, so the one test both places it and stops.
            std::size_t pending = at;
            const view::view_t* const old_views = b.published_views();
            for (std::size_t i = 0; i < old.size(); ++i) {
                const pub_edge_t& e = old[i];
                if (e.slot >= pending) {
                    put(*fill, fill->source_view, true, at);
                    pending = kNoSlot;
                }
                if (e.slot != at && !e.cleared)
                    put(e, old_views[i], e.active.load(std::memory_order_relaxed), e.slot);
            }
            if (pending != kNoSlot) put(*fill, fill->source_view, true, at);
        }
        // seq_cst, not release: this exchange and the pinned reader's validating load must
        // share ONE total order for the announce/scan protocol to hold (see pin_t::acquire).
        if (edge_pub_t* old_p = b.pub.exchange(np, std::memory_order_seq_cst); old_p != nullptr)
            retire_push(b.retired, old_p);
        return true;
    }

    /**
     * @brief Copy every ACTIVE entry of @p p into the caller's buffers — the pinned reader's
     *        whole critical section, and the only work an edge pin covers.
     *
     * Bounded, provably non-re-entrant and — since #1448 — reaching an allocator at exactly
     * ONE place, the wide-fan-out overflow reservation below. The per-entry copy is four
     * words and two refcounts on EVERY edge shape (`%copy_entry`): the remote edge's two
     * `std::string` copies are gone, so there is no per-edge probe left to fail and no
     * per-edge OOM leg to take.
     *
     * The one remaining shed TALLIES into @p drops at the site the delivery is actually
     * abandoned — not at the caller's frame, which cannot tell a truncated snapshot from a
     * short subscriber list (#896).
     */
    [[nodiscard]] static std::size_t copy_published(const edge_pub_t* p,
                                                    edge_snapshot_t& inline_buf,
                                                    mem::block_array_t<edge_view_t>& overflow,
                                                    snapshot_drops_t& drops) noexcept {
        if (p == nullptr) return 0;
        // The wide-fan-out buffer is ONE reservation of the exact published width, so the
        // fills below never grow it, and a refused one is a value — the #981 probe window
        // `try_reserve` left over a `std::vector` is gone with the vector (#1885). A fan-out
        // up to `kCapacity` reaches no source at all, whatever the edges are (#1448).
        const bool use_heap = p->count > edge_snapshot_t::kCapacity && overflow.reserve(p->count);
        const pub_edge_t* src = p->entries();
        std::size_t n = 0;
        for (std::uint32_t i = 0; i < p->count; ++i) {
            if (!src[i].active.load(std::memory_order_acquire)) continue;
            // OOM fallback (reserve failed on a wide list): the inline prefix delivers,
            // the remainder of this fan-out is dropped — never an abort. Walk the tail
            // rather than breaking blind: the abandoned edges are N deliveries, and a
            // counter that said "1" for a truncated fan-out of N would be its own defect.
            if (!use_heap && n == edge_snapshot_t::kCapacity) {
                for (; i < p->count; ++i)
                    if (src[i].active.load(std::memory_order_acquire)) ++drops.truncated;
                break;
            }
            // The wide arm fills its slot IN PLACE (reserved above, so it cannot be refused).
            // Built on the stack and moved in, the view is stored as words and read back as
            // wider loads: a store-forwarding stall on every edge, +10-17 % per delivery on the
            // wide fan-out rows (measured on #1885).
            if (use_heap) {
                const pub_edge_t& in = src[i];  // the fields `copy_entry` copies, built in place
                (void)overflow.emplace_back(in.callback, in.callback_ctx, in.target_key, in.binding,
                                            in.remote);
            } else {
                edge_view_t e;
                copy_entry(src[i], e);
                inline_buf.push_back(std::move(e));
            }
            ++n;
        }
        return n;
    }

    /**
     * @brief The slot of the live entry that has the target of @p s, with @p match filled, or
     *        @ref kNoSlot (RFC-0021 Amendment 3 rule 7).
     *
     * The RESOLVED target is compared, whoever wrote either record: the key of a vertex on this
     * node, or the link address and the route below it. On a listener whose peers have no names
     * the route does not tell them apart, so there the caller is compared as well. An in-process
     * callback has no target and matches nothing; a suspended entry is live and matches; a
     * cleared one does not. `same` is set only when @p same judges the options equal and the
     * entry was made in the connection @p s was: an entry of a connection that has gone waits for
     * its eviction, and the append takes its slot instead of being answered with it. Nothing is
     * looked up without a table or @p same. Out of line and cold: it walks every entry.
     */
    [[nodiscard, gnu::noinline, gnu::cold]] static std::size_t live_duplicate(
        const edge_block_t* b, const subscriber_t& s, same_subscription_fn_t same,
        edge_match_t* match) noexcept {
        if (b == nullptr || same == nullptr || s.callback != nullptr) return kNoSlot;
        const std::span<const pub_edge_t> live = b->published();
        const auto at = std::ranges::find_if(live, [&s, match](const pub_edge_t& e) {
            if (s.target_key)
                return !e.cleared && e.target_key &&
                       std::ranges::equal(*e.target_key, *s.target_key);
            return !e.cleared && e.remote != nullptr &&
                   (s.remote->same_target(*e.remote.get()) ||
                    match->names.same_target(*s.remote.get(), *e.remote.get()));
        });
        if (at == live.end()) return kNoSlot;
        match->found = true;
        match->generation = at->generation;
        match->same = (s.target_key || at->remote->link.belongs_to(s.remote->link) ||
                       ((kLastingNames != 0) & at->remote->permanent & s.remote->permanent) != 0) &&
                      same(b->published_views()[at - live.begin()], s.source_view);
        return at->slot;
    }

    /**
     * @brief Copy one published entry into a dispatch view — the DELIVERY hot path's whole
     *        per-edge cost, and it cannot fail (#1448).
     *
     * Two pointer copies and two refcounts, with **no branch on the edge shape**: the cold
     * half is a share, so a remote edge costs a relaxed increment where it used to cost two
     * probe-guarded `std::string` copies plus two `view_t` clones, per edge, PER DELIVERY.
     * The predecessor was `try_copy_published`, and its `false` leg — the one thing on this
     * path that could allocate — is what disappeared; `copy_published` therefore has no
     * per-edge OOM tally left to keep.
     *
     * Named `copy_entry` rather than anything prefixed `copy_published`:
     * `cpp/bench/symbol_ratchet.py` matches its pins by demangled PREFIX, and a sibling called
     * `copy_published_entry` would be silently summed into the `vertex_t::copy_published` pin.
     */
    static void copy_entry(const pub_edge_t& in, edge_view_t& out) noexcept {
        out.callback = in.callback;
        out.callback_ctx = in.callback_ctx;
        out.target_key = in.target_key;  // refcount clone — nothrow
        out.binding = in.binding;        // two words, trivially copyable
        out.remote = in.remote;          // refcount clone of the shared cold half — nothrow
    }

    /** @brief The slot index of the descriptor-table entry named @p name, or `-1` (no
     *         entry / no extension block). Call with the stripe lock held. Linear: an
     *         owner's table is small (RFC-0010 targets MCU vertices), field ops are
     *         control-plane. */
    [[nodiscard]] static std::ptrdiff_t find_app_slot(vertex_ext_t* e, std::string_view name) {
        if (e == nullptr || e->app == nullptr) return -1;
        const std::span<const app_field_slot_t> slots = e->app->table.slots;
        for (std::size_t i = 0; i < slots.size(); ++i)
            if (slots[i].name == name) return static_cast<std::ptrdiff_t>(i);
        return -1;
    }

    /** @brief Install @p built as this vertex's descriptor table (ADR-0058 Step 2). Call
     *         with the stripe lock held. Allocates the lazy app-field group iff needed —
     *         an empty table on a vertex with no group is a no-op (nothing to uninstall),
     *         so a group is never created just to hold an empty table; an existing group's
     *         `on_app_field_write` apply seam is preserved across a table replacement. */
    [[nodiscard]] static bool install_app_table(vertex_ext_t& e, app_field_table_t built) {
        if (built.slots.empty() && e.app == nullptr) return true;
        if (e.app == nullptr) {
            e.app = tr::mem::make_in<app_field_group_t>(e.source(), e.source());
            if (e.app == nullptr) return false;
        }
        e.app->table = std::move(built);
        return true;
    }

    /**
     * @brief Draw, ahead of a `graph_t::set_policy`, every block its members can be refused
     *        (#1883): the extension block, a default ring state when @p ring, and an empty
     *        app-field group when @p app.
     *
     * None of them is observable: a default ring state reads back as no ring and is the state
     * the first admission draws anyway, and an empty group reads back as no table. So a
     * refusal here, or at any later step of the policy, leaves every member as it was.
     * @return The extension block, or null when the source refused one of the blocks.
     */
    [[nodiscard]] vertex_ext_t* stage_policy(bool ring, bool app, tr::mem::block_source_t& tables) {
        vertex_ext_t* const e = ensure_ext(tables);
        if (e == nullptr) return nullptr;
        const std::lock_guard lock(vertex_stripe_of(this).m);
        if (ring && e->ring == nullptr) e->ring = tr::mem::make_in<ring_state_t>(e->source());
        if (app && e->app == nullptr)
            e->app = tr::mem::make_in<app_field_group_t>(e->source(), e->source());
        return (ring && e->ring == nullptr) || (app && e->app == nullptr) ? nullptr : e;
    }

    /** @brief Install a pre-built field table — the step of a staged policy that can no longer
     *         be refused, because the staging step drew the group it lands in (#1883). */
    void install_app_fields(vertex_ext_t& e, app_field_table_t built) {
        const std::lock_guard lock(vertex_stripe_of(this).m);
        (void)install_app_table(e, std::move(built));
    }

    /** @brief Pack an owning @p table into one @ref app_field_table_t (ADR-0058): the slot
     *         array and the name+descriptor bytes share a single `owned` block (one
     *         allocation for the whole table), the slots viewing the bytes after them; any
     *         initial values are copied into the lazy value store. The block's address is
     *         stable across the table's moves, so the slot views stay valid. Every block comes
     *         from @p t's source (#1778); false when it refused one, and @p t is then
     *         discarded. */
    [[nodiscard]] static bool build_owning_table(std::span<const app_field_t> table,
                                                 app_field_table_t& t) {
        std::size_t off = table.size() * sizeof(app_field_slot_t);
        std::size_t total = off;
        for (const app_field_t& f : table) total += f.name.size() + f.descriptor.size();
        // No table leaves @p t's slots as they are: a borrowed declaration set them already.
        if (table.empty()) return true;
        if (!t.own(total)) return false;
        auto* const slots = reinterpret_cast<app_field_slot_t*>(t.owned);
        for (std::size_t i = 0; i < table.size(); ++i) {
            const app_field_t& f = table[i];
            char* const name = reinterpret_cast<char*>(t.owned + off);
            std::copy(f.name.begin(), f.name.end(), name);
            std::byte* const desc = t.owned + off + f.name.size();
            std::copy(f.descriptor.begin(), f.descriptor.end(), desc);
            off += f.name.size() + f.descriptor.size();
            ::new (slots + i)
                app_field_slot_t{std::string_view(name, f.name.size()), f.access, f.retention,
                                 std::span<const std::byte>(desc, f.descriptor.size())};
        }
        t.slots = std::span<const app_field_slot_t>(slots, table.size());
        // An initial value on a field that retains nothing is dropped, like any write to it:
        // a `wo` field has no read surface to serve it through (RFC-0028 §5.4). The value
        // store is drawn on the first value that needs it, so a table of none draws nothing.
        for (std::size_t i = 0; i < table.size(); ++i)
            if (!slots[i].retains_nothing() && !table[i].value.empty() &&
                (!t.ensure_values() || !tr::mem::assign_bytes(t.values[i], table[i].value)))
                return false;
        return true;
    }

    /**
     * @brief The extension block, creating it on first need (race-free CAS publish).
     *
     * Callable under any lock regime: allocation races between the registration path
     * (graph map lock) and the field-write verbs (vertex mutex) resolve by
     * compare-exchange — the loser frees its candidate and adopts the winner's block.
     * The pointer is never cleared once published (ADR-0057 insert-only lifetime), so
     * lock-free readers (@ref share_hint / @ref handlers) stay valid forever.
     * @return The block, or null when @p src refused it (#1778) — nothing changed.
     */
    [[nodiscard]] vertex_ext_t* ensure_ext(tr::mem::block_source_t& src) noexcept {
        return ensure_cold<vertex_ext_t>(src);
    }

    /**
     * @brief Install a registration's handlers (constructor + `fill`): allocate the extension
     *        block iff a user handler needs one, and store the cold members there. A plain
     *        leaf allocates nothing (#361 §1).
     *
     * RFC-0022 §3.B dropped the condition "a non-default storage policy", along with the
     * parameter that carried it, and #2001 dropped "a STREAM role": a STREAM's ring depth is
     * its retention policy's, so `graph_t::register_vertex` draws the block when it applies
     * `retention_t::N` (the role default), and a STREAM declared `NONE` keeps none. The role
     * is never consulted here, so registration can no longer force the cold block onto a
     * vertex; only a handler or an owner declaration materialises it.
     */
    [[nodiscard]] bool adopt_identity(const handlers_t& handlers,
                                      tr::mem::block_source_t& src) noexcept {
        const bool has_seam = handlers.on_read || handlers.on_write || handlers.on_children;
        // Nothing to install, so nothing to draw (an existing extension block needs nothing).
        if (!has_seam && !handlers.on_app_field_write) return true;
        // Split the public input into its two lazy groups (ADR-0058 Step 2): the value
        // seam only when one of its three is set; the app-field group's apply seam only
        // when given. Registration is single-threaded for this vertex, so no lock here.
        // Every block, the extension block last, is drawn BEFORE anything is published
        // (#1778), so a refusal installs nothing and the node stays the placeholder it was.
        // The groups come from the source the extension block draws from: that of the cold block
        // the vertex already has, else @p src, which the block about to be made records.
        vertex_ext_t* e = ext_block();
        tr::mem::block_source_t& from =
            cold_source(newer_cold(cold_.load(std::memory_order_acquire)), src);
        value_handlers_t* const seam =
            has_seam ? tr::mem::make_in<value_handlers_t>(
                           from, value_handlers_t{handlers.on_read, handlers.on_write,
                                                  handlers.on_children, handlers.deliver_written})
                     : nullptr;
        const bool need_app = handlers.on_app_field_write && (e == nullptr || e->app == nullptr);
        app_field_group_t* const app =
            need_app ? tr::mem::make_in<app_field_group_t>(from, from) : nullptr;
        // One check for every block: as many drawn as were wanted, and the extension block
        // (an existing one comes straight back).
        e = ensure_ext(src);
        if (e == nullptr ||
            int{seam != nullptr} + int{app != nullptr} != int{has_seam} + int{need_app}) {
            tr::mem::drop_in(from, seam);
            tr::mem::drop_in(from, app);
            return false;
        }
        if (need_app) e->app = app;
        // Publish the seam atomically, null included. `fill` only ever runs on an UNREGISTERED
        // node (register_vertex_key returns PATH_IN_USE otherwise), and such a node's seam is
        // null — a fresh placeholder never had one, and retirement already swapped a retired
        // node's out. So the prior is provably null, storing null over it changes nothing, and
        // a plain release store suffices; the store races only the lock-free reader, which the
        // release ordering covers.
        e->handlers.store(seam, std::memory_order_release);
        if (handlers.on_app_field_write) e->app->on_app_field_write = handlers.on_app_field_write;
        return true;
    }

    // Members are laid out in descending-alignment groups (#361 diet: zero interior
    // padding — 8-byte, then 4-byte, then flag bytes), with everything the write hot
    // path touches (LKV slot, subs, ext, seq, counters, mode flags) in the first ~96
    // bytes and the wide Composite child storage at the tail.
    //
    // The LKV slot is one word under both policies since RFC-0028 slice 3 (`value_t*` /
    // `node_t*`), and an 8-aligned word cannot straddle a cache line, so its place in the
    // leading 8-byte group is ordered for padding only. (#1285 pinned it to offset 0 while the
    // slot was a two-word `std::atomic<std::shared_ptr>`; that slot and its gate are gone.)

    // The stored value is one `value_t` block (RFC-0028 §5.1): its refcount and its link
    // chain together, a single-link scalar and a chunked stream alike (ADR-0053 §6).
    /** @brief The last-known value, held through the slot policy this target bound
     *         (`tr::graph::lkv_slot_t` in `%config.hpp`; ADR-0069 §1):
     *         `single_writer_slot_t` by default, `hazard_slot_t` as a host opt-in.
     *         `%lkv_slot.hpp` documents both and the contract any policy must satisfy. */
    lkv_slot_t lkv_{};

    /** @brief This vertex's own canonical NAME record (one segment; empty at the root),
     *         REFERENCED, not held (#2672): the bytes live in the graph's name block, drawn
     *         from its table source and kept until the graph is destroyed. The full key is
     *         rendered on demand by walking `parent_` (ADR-0057). Set once, before the node
     *         is linked, and never written again, so a lock-free parent walk reads it plainly.
     *         Its length is `%name_len_`, which packs beside `retire_gen_`. */
    const std::byte* name_ = nullptr;

    // The vertex's lazy blocks, behind ONE word (#2675): the fan-out edges (`edge_block_t`,
    // #635) and the cold half (`vertex_ext_t`, #361 §1: handlers, STREAM ring, ACL state, the
    // owner-side declarations, the app fields). Null until the first of them is drawn, which on
    // an MCU node is most vertices. It points at the block drawn LAST, with that block's
    // `kColdTag` in the low bit; a block drawn second leads to the first (`cold_block_t`).
    // `ensure_cold` publishes each with a seq_cst exchange, ~vertex_t frees them, and neither is
    // ever displaced, which is why the publish path may read it with a plain acquire and no pin.
    // The edge block also holds the own-subs count (#2673), so its absence is the fan-out's
    // zero-subscriber gate.
    std::atomic<std::uintptr_t> cold_{0};
    // Subtree-subscription bookkeeping (RFC-0005): every subscription observes its
    // vertex AND all descendants, so a write must fan out to ancestor subscribers
    // too ("vertical bubbling"). These lock-free counters keep the idle write path
    // near-free: `listeners_above_` counts ACTIVE subscriber slots on strict
    // ancestors (maintained by graph_t at subscribe/unsubscribe — a subtree walk at
    // control-plane frequency — and summed from ancestors at vertex creation), so
    // the write hot path pays exactly one relaxed load before deciding whether to
    // walk ancestors at all. The vertex's OWN delivering-slot count lives in the edge
    // block (`edge_block_t::own_subs`, #2673), which exists only once subscribed.
    std::atomic<std::uint32_t> listeners_above_{0};

    // -- flag bytes (one 4-byte group; all byte-wide by design) ------------------------
    // The behavioral role (byte-wide enum).
    // ATOMIC (#1477), for the same reason `delivery_mode_` below is (#895) and with the same
    // shape: the write path forks on `role()` with NO map lock held, while `fill` and
    // `revert_to_placeholder` store to it under the graph's unique map lock. A plain byte
    // there was a data race — UB, not a benign stale read — and it was the LAST plain member
    // of this four-byte group that a lock-free reader touches. Byte-wide as an atomic too,
    // so the group stays four bytes and `sizeof(vertex_t)` does not move.
    // Relaxed on both ends: making the race defined is the whole of the fix. Ordering a
    // write against a concurrent retire is the CALLING PLANE's job (the doctrine note at
    // `graph_t::write`), which is why no map lock appears on the hot path here.
    std::atomic<role_t> role_;
    // How this vertex participates in an ANCESTOR's propagate sweep (RFC-0008 §C).
    // Set at wiring time via graph_t::set_delivery_mode (the "configure before frames
    // flow" contract, like the storage policy); read on the assign path. Default IF_NEWER.
    // ATOMIC (#895): the assign path reads it with no lock held while set_delivery_mode
    // writes it under the graph's sweep lock, so a plain byte here was a data race — UB,
    // not a benign torn read. Byte-wide as an atomic too, so the group stays four bytes.
    std::atomic<delivery_mode_t> delivery_mode_{delivery_mode_t::IF_NEWER};
    // Lock-free predicates (see flag_t), packed into ONE byte so the flag group stays exactly four
    // bytes wide and `sizeof(vertex_t)` stays at the size the ratchets pin (72 B on x86-64,
    // 48 B on rv32, #2672) — the size
    // gate's own failure message says to put a new member behind vertex_ext_t rather than
    // inline it, and a bit costs less than either. (`ENUM_HIDDEN`, the RFC-0014 §3 hide seam,
    // is the third: it went here rather than beside `registered_` for exactly that reason.)
    // Written under a lock (a different one per bit), read lock-free off hot paths, so the
    // writes are RMWs and compose.
    std::atomic<std::uint8_t> flags_{0};
    // false => placeholder intermediate (invisible to find). Written under the unique map lock,
    // read with NONE by the access check's recheck and the lock-free slot deref (#1939), hence
    // atomic; one byte either way.
    // kPlaceholder, kRegistered, or kSealed (registered, refusing registrations below it,
    // `graph_t::register_vertex_key`'s rollback room): one byte either way.
    static constexpr std::uint8_t kPlaceholder = 0;
    static constexpr std::uint8_t kRegistered = 1;
    static constexpr std::uint8_t kSealed = kRegistered + 1;  // `seal`'s arithmetic
    std::atomic<std::uint8_t> registered_{kPlaceholder};
    /**
     * @brief Bumped every time this vertex is re-virginized by retirement (ADR-0062).
     *
     * A `vertex_handle_t` never dangles — the vertex map is pinned and insert-only — but
     * `retire()` RE-VIRGINIZES the object in place, so a handle cached across a retire+revive
     * would address the path's NEW occupant while believing it holds the old one. That is a
     * confused deputy across an ownership boundary, not a stale read. A holder that caches a
     * resolution stamps this counter alongside it and compares before use; a mismatch is
     * handled exactly as a stale route-handle label (drop, observe, NACK, re-advertise), so
     * no second invalidation mechanism exists.
     *
     * Read lock-free off the delivery path while `revert_to_placeholder` writes it, hence
     * atomic. Placed here rather than in `%vertex_ext_t` deliberately: the ext block is
     * LAZILY allocated, so a generation living there would be absent for exactly the plain
     * leaves that retire most often. 32-bit wrap needs 2^32 retirements of one vertex.
     */
    std::atomic<std::uint32_t> retire_gen_{0};

    /** @brief `%slot_memo_`'s "no memo recorded" value: the top of its 23 bits. It cannot
     *         name a real slot below it, and a graph past it falls back to the scan. */
    static constexpr std::uint32_t kNoSlotMemo = (std::uint32_t{1} << 23) - 1;
    /** @brief `name_`'s byte length. Set by the constructor and never written again. */
    std::uint32_t name_len_ : 9;
    /**
     * @brief The index of the `graph_t::vertex_slots_` entry that names this vertex (#1486),
     *        or `%kNoSlotMemo` for a vertex no graph slotted.
     *
     * It makes `graph_t::vertex_slot` a load instead of an O(N) scan of the index under the
     * shared map lock (450 ns at 10^3 resident vertices, 410 us at 10^6). The graph stamps it
     * once, before the vertex is linked into the tree, so no reader can see it change; the slot
     * index is immortal (the index is insert-only and a retire re-virginizes in place), so
     * nothing invalidates it. `vertex_slot` re-validates it against the index before trusting
     * it. It shares a word with `%name_len_` (#2672): a record is at most
     * @ref kMaxNameBytes, so 23 bits remain, and a graph with more slots than that resolves the
     * rest by the scan. Internal: no accessor exists, and it is not a second staleness signal.
     */
    std::uint32_t slot_memo_ : 23 = kNoSlotMemo;

    // Composite tree links (ADR-0057) at the cold tail. parent_ is immutable once the
    // node is linked (lock-free parent walks); children/registered_ are guarded by
    // graph_t's map lock. Children are owned via non-moving unique_ptr allocations —
    // vertex_t* stay stable for the graph's lifetime (the insert-only invariant
    // vertex_handle_t relies on) — in ONE sorted heap list (O(log children)
    // resolution), whose block is lazily allocated on the first child so a LEAF pays
    // exactly one null pointer (#380 §1). Vertices are never erased (retire-LIST
    // deferred; see ADR-0057 lifetime).
    vertex_t* parent_ = nullptr;

    /**
     * @brief A child's name prefix: the first `sizeof(name_prefix_t)` record bytes, big-endian,
     *        zero-padded past a shorter record (#2672).
     *
     * Pointer-wide: 4 B on a 32-bit target, 8 B on a 64-bit host, where an entry is 16 B either
     * way, since a 4 B prefix would leave the other four as padding. A packed
     * record `[u8 len][bytes]` of up to three segment bytes on 32-bit (seven on 64-bit) is
     * then told apart by its prefix alone.
     */
    using name_prefix_t = std::uintptr_t;

    /**
     * @brief `%name_prefix_t` of @p record.
     *
     * Monotone in the record order: for any byte strings `a <= b` lexicographically gives
     * `name_prefix(a) <= name_prefix(b)`, because a big-endian load compares as the leading
     * bytes do and a zero pad sorts a proper prefix first. So unequal prefixes decide a
     * comparison, and only equal ones need the records themselves.
     *
     */
    [[nodiscard]] static name_prefix_t name_prefix(std::span<const std::byte> record) noexcept {
        name_prefix_t p = 0;
        const std::size_t n = std::min(record.size(), sizeof(name_prefix_t));
        for (std::size_t i = 0; i < n; ++i)
            p |= std::to_integer<name_prefix_t>(record[i]) << (8 * (sizeof(name_prefix_t) - 1 - i));
        return p;
    }

    /**
     * @brief The order of two records whose prefixes are equal: negative, zero or positive.
     *
     * Length first, then the bytes past the prefix, in one `memcmp`. A well-framed record's
     * first byte is its length, so a tie there already means equal lengths; the length test is
     * for a ragged record, which a raw key can carry: its length byte overruns it, and
     * `{9, a..g}` ties with the well-framed `{9, a..i}` on a 64-bit prefix. Zero means the two
     * records are the same bytes, since equal prefixes and equal lengths cover the head. On
     * well-framed records this is exactly the record order; only ragged ties sort by length.
     */
    [[nodiscard]] static int tie_order(std::span<const std::byte> a,
                                       std::span<const std::byte> b) noexcept {
        if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
        if (a.size() <= sizeof(name_prefix_t)) return 0;
        return std::memcmp(a.data() + sizeof(name_prefix_t), b.data() + sizeof(name_prefix_t),
                           a.size() - sizeof(name_prefix_t));
    }

    /** @brief One child-list entry: the owned child and its `%name_prefix`, kept beside the
     *         pointer so a lookup compares in the array (#2672). */
    struct child_entry_t {
        vertex_t* child;      /**< @brief The owned child. */
        name_prefix_t prefix; /**< @brief `name_prefix(child->name())`, set once at insert. */
    };

    /** @brief The lazily-allocated child list (null for every leaf): the owned children,
     *         sorted by their canonical NAME record bytes. */
    struct children_t {
        /** @brief An empty list drawing from @p src, which also served every child in it. */
        explicit children_t(tr::mem::block_source_t& src) noexcept : sorted(src) {}
        /** @brief Destroy every child and return its block to the list's source. */
        ~children_t() {
            for (const child_entry_t& e : sorted) tr::mem::drop_in(sorted.source(), e.child);
        }
        children_t(const children_t&) = delete;            /**< @brief Owns its children. */
        children_t& operator=(const children_t&) = delete; /**< @brief Owns its children. */

        /** @brief Where a record sits in the list, and the child that carries it. */
        struct place_t {
            const child_entry_t* at; /**< @brief Its entry, else where it would be inserted. */
            vertex_t* child;         /**< @brief The child of exactly this record, or null. */
        };
        /**
         * @brief Where @p record sits: the one binary search insert, lookup and sibling ascent
         *        share. It stops on an equal record (#2676), which siblings never share, so a
         *        lookup compares its hit once.
         *
         * A probe compares the in-array prefixes first, so a search over distinct prefixes
         * touches no child but the hit (#2672). A tie reads the child's length, and its
         * name bytes only past the prefix (`%tie_order`), so a hit on a short name never loads
         * the out-of-line record.
         */
        [[nodiscard]] place_t find(std::span<const std::byte> record,
                                   name_prefix_t p) const noexcept {
            const child_entry_t* lo = sorted.begin();
            for (std::size_t n = sorted.size(); n != 0;) {
                const std::size_t half = n / 2;
                const child_entry_t* const mid = lo + half;
                const std::strong_ordering head = mid->prefix <=> p;
                const auto order = head != 0 ? head : tie_order(mid->child->name(), record) <=> 0;
                if (order == 0) return {mid, mid->child};
                // Two selects, not a branch: either half is as likely.
                lo = order < 0 ? mid + 1 : lo;
                n = order < 0 ? n - half - 1 : half;
            }
            return {lo, nullptr};
        }

        tr::mem::block_array_t<child_entry_t> sorted; /**< @brief Sorted owned children (#1778). */
    };
    /** @brief The child list, or null for a leaf; drawn from, and freed to, the source its
     *         own `sorted` array names (`graph_t::table_source`). */
    children_t* children_ = nullptr;

    /** @brief First child in sorted name-record order, or null for a leaf (@ref
     * for_each_descendant). */
    [[nodiscard]] vertex_t* first_child() const noexcept {
        if (children_ == nullptr || children_->sorted.empty()) return nullptr;
        return children_->sorted.front().child;
    }

    /**
     * @brief The child that follows @p c among THIS vertex's children, or null if @p c is last.
     *
     * Finds @p c by binary search on its own NAME record rather than by a stored index, which is
     * what lets @ref for_each_descendant ascend with no auxiliary storage. The list is kept
     * sorted by that record (`add_child`), so this is the same search @ref
     * child_by_record performs — O(log children).
     *
     * Siblings never share a record (a child is added only after a lookup misses, under the same
     * unique map lock), so the search lands on @p c itself.
     */
    [[nodiscard]] vertex_t* next_sibling_of(const vertex_t& c) const noexcept {
        if (children_ == nullptr) return nullptr;
        const children_t::place_t own = children_->find(c.name(), name_prefix(c.name()));
        if (own.child != &c) return nullptr;  // not our child — caller error, walk stops
        return own.at + 1 == children_->sorted.end() ? nullptr : own.at[1].child;
    }
};

/**
 * @brief The RAM-diet gate (#361 §8), enforced beside the type it constrains.
 *
 * This is the whole of the diet's enforcement, and it is deliberately HERE rather than in a
 * test. A `static_assert` in the header is evaluated by every translation unit that includes it
 * — so every target, every configuration, every consumer's build checks its OWN binding, for
 * free, with no CI job to remember to add. It previously lived in `vertex_size_test.cpp`, where
 * it gated exactly one configuration: the 32-bit arm was never evaluated at all, because no CI
 * leg cross-compiled that test, while the ESP-IDF legs compiled `vertex_t` itself on every PR.
 *
 * The bounds are members of @ref config_t, so a target that must carry a bigger vertex says so
 * in its configuration, where the change is visible in a diff, rather than by editing a test
 * until it passes.
 *
 * They are RATCHETS, not ceilings: each is pinned to the size actually measured, so the gate
 * catches the next added byte instead of the next 24. A ceiling held above the measurement
 * answers only "did you regress past a fixed point" and is silent on whether the type got
 * leaner — which let 16 B reclaimed on the 64-bit arm, and 8 B on the 32-bit one, sit
 * unnoticed and re-spendable. Pinning keeps every reclaimed byte by construction, at the cost
 * of one number to lower in whichever commit shrinks the struct.
 */
static_assert(sizeof(void*) != 8 || sizeof(vertex_t) <= config_t::kMaxVertexBytes64,
              "vertex_t grew past the 64-bit RAM-diet ratchet (#361) — move the new member "
              "behind vertex_ext_t, don't inline it. The ratchet is PINNED to the measured "
              "size, so it has no headroom by construction: any added member fails here by "
              "design, and shrinking vertex_t means lowering the number in the same commit");
static_assert(sizeof(void*) != 4 || sizeof(vertex_t) <= config_t::kMaxVertexBytes32,
              "vertex_t grew past the 32-bit RAM-diet ratchet (#361) — move the new member "
              "behind vertex_ext_t, don't inline it. Same pinned-to-measurement rule as the "
              "64-bit arm, and this is the target where the bytes actually matter");

/** @brief The vertex while it still holds the registration @p this was minted for (#3428):
 *         a handle from an earlier registration, retired since and perhaps reused by another
 *         registration at the same path, answers null, and so does one whose generation
 *         saturated. Acquire, as @ref vertex_t::retire_gen reads it. Always inlined (#3508):
 *         called, it made a door write its two-word handle to the stack to pass its address,
 *         and at -Os it had a frame of its own. */
[[gnu::always_inline]] inline vertex_t* vertex_handle_t::get() const noexcept {
    return ptr_ != nullptr && bound_generation_matches(ptr_->retire_gen(), gen_) ? ptr_ : nullptr;
}

}  // namespace tr::graph
