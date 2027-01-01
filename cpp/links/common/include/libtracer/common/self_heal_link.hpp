/**
 * @file
 * @brief The RFC-0014 link-liveness engine for an owned dial connection: dormant, dial on
 *        demand, self-heal, close.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * RFC-0014 §4 S5 — the link-liveness ENGINE for an owned, factory-constructed DIAL
 * connection (#492). The connection *vertex* is explicit and persistent (RFC-0014 §3);
 * the *link* it names is this state machine: dormant until demanded, dialed on demand,
 * self-healing with backoff while a standing binding holds it, and closed back to
 * dormant when the last binding releases. `tr::net::self_heal_link_t` IS the
 * `transport_t` the router registers for such a connection — a stable routing identity
 * whose inner socket comes and goes underneath it — so the registry never rebinds and
 * the subscriber edges bound on the link itself survive a transient loss (the soft half of
 * RFC-0014 §Teardown; eviction happens only on the hard `NAME`-remove path). What the far
 * side made over one connection (its edges, its deferred `AWAIT`s, the tokens a reply or a
 * forward carries) is that connection's: it names the connection's epoch (@ref
 * tr::net::self_heal_link_t::link_epoch), and leaves when that connection does.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/platform/thread_id.hpp"

namespace tr::net {

/** @brief The engine's own retry interval when the SPEC's `backoff` is 0/absent
 *         (RFC-0014 §4: an engine default, overridden by config — never a synthetic
 *         limit; the retry itself runs forever while a standing binding holds). It is
 *         compared against the application's `now` (#2304), so it is in `now`'s units. */
inline constexpr std::uint32_t kDefaultBackoffMs = 1000;

/** @brief The bound on a dial in flight when the SPEC's `connect_timeout` is 0/absent
 *         (RFC-0014 §4), also handed to the kind's factory in `conn_settings_t`. Nothing
 *         waits on it (Amendment 5): it is compared against the application's `now` in
 *         @ref tr::net::self_heal_link_t::sweep (#2304), so it is in `now`'s units. */
inline constexpr std::uint32_t kDefaultConnectTimeoutMs = 5000;

/**
 * @brief The RFC-0014 §4 S5 liveness engine over one owned DIAL connection — a
 *        `transport_t` whose inner socket is constructed, healed, and closed by the
 *        engine itself (#492).
 *
 * `transport_vertex_t` mints one of these instead of running the kind's factory when the
 * kind was registered with `transport_kind_traits_t::self_heal_dial` and the connection's
 * role is `DIAL`. The engine owns the factory (a copy), the parsed universal settings, and
 * the SPEC's raw config bytes, so it can re-run construction on every dial — creation
 * itself constructs NO socket (the vertex is minted `DORMANT`, RFC-0014 §4's
 * refcount-0 resting state).
 *
 * **The state machine** (DIAL subset of `link_state_t`, published to the connection
 * vertex through the installed liveness publisher — the engine is the sole writer of
 * these transitions):
 *
 * - `DORMANT` → `DIALING`: any op kicks the dial and is itself a counted drop (@ref send
 *   never waits — RFC-0014 Amendment 5), and @ref acquire kicks the same wake. A caller
 *   that must bring the link up and wait awaits `up` on the connection vertex.
 * - `DIALING` → `UP` when the dial's connection comes up: at once for a socket already up
 *   when constructed, otherwise on its up (a dial whose connect completes on the wait,
 *   #2857). → `RECONNECTING` (a standing binding holds) or back to `DORMANT` (none does — a
 *   lone one-shot's failed dial triggers NO background retry, §4's transient-hold rule) on a
 *   failed one: a refused construct, or a dial whose socket reports down before it came up.
 *   While a dial is in flight no second one starts.
 * - `UP` → `RECONNECTING` on socket loss with refcount > 0: the self-heal retry loop,
 *   FOREVER (no give-up bound and no terminal state, the §4 no-synthetic-limits ruling).
 *   The loss starts the first attempt; each later one waits for `backoff` on the
 *   application's clock (see @ref sweep). Ops on a `RECONNECTING` link fail fast
 *   (dropped and counted), never block on a dead peer.
 * - `UP` → `DORMANT` on socket loss with refcount 0, and on the LAST @ref release
 *   (§4: refcount → 0 → close socket, go dormant, stop retrying).
 *
 * **The refcount** counts STANDING bindings (@ref acquire / @ref release — the seam the
 * routing plane's subscription/await integration drives; S6 wires the callers). A
 * one-shot op's transient hold is implicit in @ref send itself: it wakes a dormant link
 * and is dropped, and its release is invisible at this seam (send is
 * fire-and-forget), so an op-woken socket with no standing binding stays up until loss
 * rather than being torn down per-op. That keep-up is the MAY of §4.1 (Amendment 1,
 * 2026-08-21): the amendment leaves the close-on-transient-release question to the
 * implementation, and this engine exercises the keep-up arm, because a dial per one-shot
 * op is exactly the hidden-handshake latency the RFC's own §Alternatives rejects. The
 * three §4.1 MUSTs are what this engine is held to, and all three hold here: no
 * background retry at refcount 0, re-dormant with no retry on loss (or on a failed
 * wake-dial) at refcount 0, and close-plus-re-dormant on the last STANDING release.
 *
 * **Time.** The engine reads no clock and arms no timer (#2304). Its only time is the
 * `now` the application passes to @ref sweep, and the retry spacing is `backoff` compared
 * against it. A link whose application never calls @ref sweep still heals, on events
 * instead of time: each op, each @ref acquire, starts one attempt while the link is
 * `RECONNECTING`, and absent traffic nothing does (no spin, no background retry). Once
 * @ref sweep has run, those events no longer start retries, so traffic cannot bypass the
 * spacing.
 *
 * **Threading.** The engine owns no thread (#2304). Whichever thread makes a transition
 * runs what it released, on the spot: an op, a binding, @ref sweep, or a socket's own
 * report on the wait module (#2147). A dial does not block that thread: the factory starts a
 * connect and returns, and the connect concludes on the wait (#2857). One thread at a time
 * drives the engine, its dials and its publishes. A thread that finds another driving
 * leaves what it released to that one, so transitions publish in order. A dormant or
 * backing-off link costs no wakeup at all. A dead socket is shut down and parked; its
 * destruction, which waits out its receive callback, runs in @ref sweep or at teardown,
 * never on a thread that runs link callbacks. The engine takes no lock of
 * `transport_vertex_t` or the router. The owner, which calls @ref acquire, @ref release and
 * @ref born under its control mutex, writes the states those hand back itself, after that
 * mutex is down, so the declared lock order is never entered backwards.
 * A binding that takes or gives back its hold in answer to its own link's liveness drives
 * that loop on the publishing thread; the engine does not damp it.
 *
 * **Lifetime.** Every call into the engine, a @ref send made from another thread included,
 * must have returned before the engine is destroyed, as with any C++ object. A frame the
 * router routes has returned by then, because the engine is destroyed where no frame can
 * reach it. A send the application makes directly on the engine is the application's to
 * finish first: the destructor does not wait out a call another thread is still making.
 *
 * @note Engine-managed kinds are POINT-TO-POINT: @ref bus is nullptr by construction
 *       (there is no socket to ask at creation, and a bus kind must not be registered
 *       `self_heal_dial` — its peer facet would be invisible to the router's bus wiring).
 */
class self_heal_link_t final : public transport_t {
   public:
    /** @brief The liveness sink the engine publishes every transition through —
     *         installed once by the owner (a write of the 1-byte `link_state_t` VALUE
     *         to the connection vertex), before the link is wired into the router. It
     *         answers false when it cannot write on the calling thread (the thread holds
     *         the owner's lock): the engine then keeps the state for its next publish. */
    using liveness_publish_fn_t = inline_fn_t<bool(link_state_t)>;

    /**
     * @brief Bind the engine over @p factory with the connection's creation-time config.
     *
     * @param factory        The kind's transport factory (copied; re-run on every dial).
     * @param settings       The parsed universal settings. `backoff_ms` /
     *                       `connect_timeout_ms` of 0 are resolved to the engine defaults
     *                       HERE, so the factory and the engine see the same effective
     *                       values (RFC-0014 §4: config overrides the engine's defaults).
     * @param raw_config     The SPEC's `config` SETTINGS TLV as contiguous bytes (empty = the
     *                       SPEC carried none): the kind-private keys the factory re-parses
     *                       on each dial. BORROWED: the owner keeps them, and the text views
     *                       in @p settings, alive until this engine is destroyed —
     *                       `transport_vertex_t` holds them as the connection's config copy
     *                       and drops that copy only after the engine (#1780).
     * @param inner_delivers_ropes The kind's delivery capability
     *                       (`transport_kind_traits_t::delivers_ropes`): the engine must
     *                       answer @ref delivers_ropes BEFORE any socket exists, because
     *                       `fwd_router_t::add_child` installs the matching receiver on
     *                       the ENGINE exactly once, at registration.
     * @param src            The store each dial's socket, and the engine's record of it, is
     *                       drawn from — the factory's third argument (receiver pays).
     */
    self_heal_link_t(transport_factory_t factory, conn_settings_t settings,
                     std::span<const std::byte> raw_config, bool inner_delivers_ropes,
                     mem::block_source_t& src);

    /** @brief Stops the engine (see @ref stop) and destroys every socket it holds. Runs off
     *         every callback thread. It waits out the receive threads of those sockets, and
     *         any dial those threads have in flight. It does not wait out a call another
     *         thread is still making into the engine (a hold that call has on a socket is
     *         waited for, the rest of the call is not): every @ref send must have returned
     *         first (see the class's lifetime note). */
    ~self_heal_link_t();

    /** @brief See @ref transport_t::shut_down. */
    void shut_down() override;

    self_heal_link_t(const self_heal_link_t&) = delete;
    self_heal_link_t& operator=(const self_heal_link_t&) = delete;

    /**
     * @brief Install the liveness publisher — call after the connection vertex exists and
     *        BEFORE the engine is wired into the router (no transition can fire earlier).
     *
     * The engine invokes it with no engine lock held, so the sink may take graph locks
     * freely; it must tolerate a write to an already-retired vertex.
     */
    void set_liveness_publisher(liveness_publish_fn_t fn);

    /**
     * @brief The owner has written the state it holds: the birth state (#2353), or one that
     *        @ref acquire, @ref release or this call handed back. Answers the next state to
     *        write, if any.
     *
     * A new engine dials nothing and publishes nothing before its birth, so nothing it
     * reports can be lost before the owner's `DORMANT` birth write or overwritten by it. A
     * demand that arrives first (a frame routed to the just-wired link, a binding) is still
     * answered at once and still recorded; it dials from here.
     *
     * While it hands a state back the engine publishes nothing itself: the owner writes that
     * state, then calls this again, until it answers none. So the owner's writes and the
     * engine's own stay in order.
     */
    [[nodiscard]] std::optional<link_state_t> born();

    /**
     * @brief A STANDING binding takes its hold (RFC-0014 §4: a routed subscription or
     *        `await` that needs the peer reachable).
     *
     * Non-blocking: a dormant link is kicked toward `UP`, and so is a `RECONNECTING` one whose
     * application has not called @ref sweep; the caller that must WAIT for `UP` uses `await`
     * on the connection vertex (S6's verb). While refcount > 0 the engine self-heals on loss,
     * forever.
     *
     * @return The state the caller writes to the connection vertex once its own lock is
     *         down, then calls @ref born for the next one; none when nothing changed.
     */
    [[nodiscard]] std::optional<link_state_t> acquire();

    /**
     * @brief The standing binding releases its hold.
     *
     * The LAST release closes the socket, `UP` or still dialing, re-dormants the link and
     * stops a self-heal (§4: refcount → 0 → close socket, go dormant, stop retrying). A dial
     * another thread is still building parks its socket when it returns, and never comes
     * `UP`. Unbalanced releases are ignored.
     *
     * @return As for @ref acquire.
     */
    [[nodiscard]] std::optional<link_state_t> release();

    /**
     * @brief Stop the engine: shut every socket down. Idempotent.
     *
     * The same disarm as every link's @ref shut_down (#2813), on any thread: it waits for
     * nothing and frees nothing. `transport_vertex_t::remove_connection` runs it through
     * @ref shut_down once its own locks are released. After it returns @ref send drops
     * everything, the peer sees each connection close, and a liveness publish still in
     * flight finds the connection gone. A dial another thread is building parks its socket
     * when it returns. The shut-down sockets, their records and their file descriptors, are
     * held until @ref sweep reaps the ones no send holds, or until the destructor frees
     * them all: a stopped engine that is never swept holds them until it is destroyed.
     */
    void stop();

    /** @brief The engine's current liveness state (the owner/test introspection door). */
    [[nodiscard]] link_state_t state() const;

    /**
     * @brief Emit one frame — the §4 op door. `UP` sends on the inner socket; any other
     *        state drops the frame at once, never waiting, and a `DORMANT` link is kicked
     *        toward `UP` (RFC-0014 Amendment 5). Every drop counts in @ref drop_stats.
     *        It must return before the engine is destroyed, whichever thread makes it.
     */
    void send(std::span<const std::byte> frame) override;

    /** @brief Scatter-gather twin of @ref send(std::span<const std::byte>) — same gate. */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Retained twin of @ref send(std::span<const std::byte>) — same gate. The inner
     *        socket gets the delivery unchanged: @p lane picks its per-vertex ring and a frame
     *        that waits keeps @p value by reference (ADR-0087 §2).
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;

    /** @brief @ref send(std::span<const std::span<const std::byte>>) in the connection @p to
     *         names (@ref link_epoch): a frame for a connection that has gone is dropped and
     *         counted, and 0 is the connection now. */
    void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) override;

    /** @brief The reply twin of @ref self_heal_link_t::send_on . @p reply_to is a token @ref
     * inbound_reply_to answered. */
    void send_to(std::uint64_t reply_to, std::span<const std::span<const std::byte>> iov) override;

    /** @brief The retained twin of @ref self_heal_link_t::send_on . A subscription push to the
     * connection @p to names, or for 0 to the connection now. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                 const graph::value_t& value, const graph::delivery_lane_t& lane) override;

    /**
     * @brief The connection a frame came in on, while the engine delivers it: the epoch the
     *        engine drew for that socket. Elsewhere not valid, the link itself, whose edges
     *        outlive its connections (RFC-0014 §Teardown).
     */
    [[nodiscard]] peer_handle_t link_epoch() const noexcept override;

    /** @brief @ref link_epoch as a token: the connection a reply goes back to. */
    [[nodiscard]] std::uint64_t inbound_reply_to() const noexcept override {
        return link_epoch().bits();
    }

    /**
     * @brief Report each connection's departure as a session's (`transport_t`): the handle is
     *        that connection's @ref link_epoch.
     *
     * Fired by the driving thread after the socket left (a loss, or the last @ref release),
     * with no lock of the engine held. Not by @ref self_heal_link_t::stop , as the link's
     * removal from the router, which comes first, takes every connection's edges. So
     * @ref shut_down reports no departure: an embedder that drives the link itself removes it
     * from the router (`fwd_router_t::remove_child`) before it shuts the link down, as
     * `transport_vertex_t` does.
     */
    void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept override;

    /** @brief The kind's delivery capability, answered for the router at registration
     *         time (see the constructor's `inner_delivers_ropes`). */
    [[nodiscard]] bool delivers_ropes() const override { return inner_ropes_; }

    /** @brief Runtime liveness (#1059): true iff the engine is `UP`. */
    [[nodiscard]] bool link_up() const noexcept override;

    /** @brief The CURRENT socket's counters plus the engine's own drops: its fail-fast sends
     *         (`dropped_tx`), the frames its slot could not hand up (`dropped_rx`, #2504), and
     *         the counts of every socket it retired, so they survive a re-dial (#2788). */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override;

    /**
     * @brief The application's clock (#2481): spaces the heal's attempts by `backoff`, bounds
     *        a dial in flight by `connect_timeout`, and forwards to the CURRENT socket
     *        (#2198), whose frozen peer goes down as any other.
     *
     * While the link is `RECONNECTING` under a standing binding, the first call stamps the
     * wait at `now + backoff` and answers it; a call at or past the stamp starts the next
     * attempt and answers `now + backoff` again (#2304). So a pending reconnect always
     * answers a time after `now`, never 0, and an application that sleeps until the answer
     * wakes for its retry. The heal's first attempt after a loss is started by the loss, so
     * between that loss and the next call the link has nothing to answer yet: an
     * application that wants a lost link retried within a bound caps its sleep at that
     * bound, as it does for a peer that starts owing bytes (@ref transport_vertex_t::sweep).
     * A dial in flight is timed the same way: the first call that finds it stamps
     * `now + connect_timeout`, and a call at or past that abandons it as a failed attempt,
     * then waits `backoff` for the next. Both keys are read in @p now's units: they are
     * spelled in milliseconds, so a node with self-heal links passes `now` in milliseconds.
     *
     * The first call also hands the retry spacing to the application for good: from then on
     * an op or an @ref acquire no longer starts a retry on a `RECONNECTING` link.
     *
     * Off a callback thread it also destroys the dead sockets the engine parked, which waits
     * out each one's receive callback: the call from the application's own thread is where
     * that wait belongs.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override;

   private:
    /** @brief One constructed socket plus the identity its down-notifier reports with:
     *         the ctx handed to `transport_t::set_link_state_notifier` must outlive every
     *         notification, so it lives WITH the socket it names.
     *
     *  Shared by count, not by `std::shared_ptr` (#1780): the record is one block from the
     *  engine's store, the count is in the block, and the corpse list threads through it,
     *  so parking a dead socket can never fail for want of memory. */
    struct sock_t {
        /** @brief Set in `refs` by the engine's destructor while it waits for a hold to go:
         *         one an engine thread (mainly a dial in flight) or a send still has on the
         *         socket. The release that leaves only the list's hold wakes it (#2813). It
         *         covers the hold, not the whole call that took it. */
        static constexpr std::uint32_t kHoldWaiting = 1U << 31;
        transport_ptr_t link;               /**< @brief The factory-constructed socket. */
        self_heal_link_t* self = nullptr;   /**< @brief Back-pointer for the receive sinks
                                                        and the notifier: valid until the
                                                        engine shuts the socket down. */
        mem::block_source_t* src = nullptr; /**< @brief Where this record came from, so the
                                                        last hold frees it without the engine,
                                                        which may be gone by then. */
        std::uint32_t epoch = 0;            /**< @brief The connection's epoch (@ref
                                                        link_epoch), drawn per dial. */
        std::atomic<std::uint32_t> refs{1}; /**< @brief Holders: `inner_`, the corpse list,
                                                        and each in-flight send, plus
                                                        `%kHoldWaiting` while the
                                                        engine's destructor waits. */
        /** @brief The socket reported down (#2857): set by its notifier before the engine
         *         adopts it too, so an adoption that the report raced still sees it. */
        std::atomic<bool> went_down{false};
        sock_t* next_corpse = nullptr; /**< @brief The corpse list's link. */
        /** @brief The share of this socket's drop counts already in the engine's tally
         *         (#2788): taken when it is retired, topped up when its last hold goes. */
        transport_drop_stats_t folded{};
    };

    /**
     * @brief One counted hold on a `sock_t` — what `inner_` and an in-flight send keep.
     *        The last hold to go destroys the socket (joining its receive thread) and
     *        returns its block. That last hold is always the corpse list's, dropped by
     *        @ref sweep or the destructor, never a send's: the list lets go only of
     *        a corpse no one else holds.
     */
    class sock_ref_t {
       public:
        /** @brief An empty hold. */
        sock_ref_t() noexcept = default;
        /** @brief Adopt one count already taken on @p s (a fresh record starts at one). */
        explicit sock_ref_t(sock_t* s) noexcept : s_(s) {}
        /** @brief Take one more count on @p o's socket. */
        sock_ref_t(const sock_ref_t& o) noexcept : s_(o.s_) {
            if (s_ != nullptr) s_->refs.fetch_add(1, std::memory_order_relaxed);
        }
        /** @brief Take over @p o's count; @p o is left empty. */
        sock_ref_t(sock_ref_t&& o) noexcept : s_(o.s_) { o.s_ = nullptr; }
        /** @brief Drop this hold, then take @p o's (copy-and-swap). */
        sock_ref_t& operator=(sock_ref_t o) noexcept {
            sock_t* const t = s_;
            s_ = o.s_;
            o.s_ = t;
            return *this;
        }
        /** @brief Drops the hold. */
        ~sock_ref_t() { reset(); }
        /** @brief Drop the hold; the last one destroys the socket and frees its record. */
        void reset() noexcept;
        /** @brief Give the count up without dropping it (the corpse list adopts it). */
        [[nodiscard]] sock_t* detach() noexcept {
            sock_t* const s = s_;
            s_ = nullptr;
            return s;
        }
        /** @brief The socket record, or null. */
        [[nodiscard]] sock_t* get() const noexcept { return s_; }
        /** @brief Member access. Precondition: not empty. */
        [[nodiscard]] sock_t* operator->() const noexcept { return s_; }
        /** @brief True when a socket is held. */
        [[nodiscard]] explicit operator bool() const noexcept { return s_ != nullptr; }

       private:
        sock_t* s_ = nullptr; /**< @brief The held record, or null. */
    };

    /**
     * @brief The engine's state: the published `link_state_t` it shows, plus what the machine
     *        does next. The first four values are the DIAL subset of `link_state_t`, with the
     *        same numbers.
     *
     * The order is load-bearing: `shown` indexes a table by it, `drive_locked` casts a due
     * state's shown value back to a state, and the due test reads `DIAL_DUE` as a floor. A new
     * state goes before `COUNT`, with its row in `shown`'s table.
     */
    enum class engine_state_t : std::uint8_t {
        DORMANT = 0,      /**< @brief No socket, nothing due (refcount 0, or a one-shot's dial
                                      failed). */
        DIALING = 1,      /**< @brief A dial is being built or is in flight. */
        RECONNECTING = 2, /**< @brief Healing: waiting for the next attempt, or one is being
                                      built or is in flight. */
        UP = 3,           /**< @brief The socket is up. */
        STOPPED = 4,  /**< @brief Terminal, set by @ref self_heal_link_t::stop ; shows `DORMANT`. */
        DIAL_DUE = 5, /**< @brief Shows `DIALING`: an attempt is released. With a dial in
                                  flight (#2857) it is owed if that dial fails: the event
                                  that asked would have started it. */
        HEAL_DUE = 6, /**< @brief Shows `RECONNECTING`, as `DIAL_DUE` shows `DIALING`. */
        COUNT,        /**< @brief The number of states; not a state. */
    };

    /** @brief The `link_state_t` that @p s shows. */
    [[nodiscard]] static link_state_t shown(engine_state_t s) noexcept;

    /** @brief Marks `owed_` empty: every state is published. */
    static constexpr link_state_t kNothingOwed = static_cast<link_state_t>(0xFF);
    /** @brief Marks `owed_` before @ref self_heal_link_t::born : the owner's birth write is what is
     * owed, so the engine dials and publishes nothing (#2353). */
    static constexpr link_state_t kBirthOwed = static_cast<link_state_t>(0xFE);
    /** @brief `retry_at_` once @ref sweep has run, with no wait stamped. */
    static constexpr std::uint64_t kUnstamped = 1;

    /**
     * @brief Run what the last transitions released, on this thread, unless a thread drives
     *        the engine already (that one runs it): publish the owed states in order, and dial
     *        a released attempt. Nothing before @ref born.
     *
     * @p hand_out (the owner's calls) publishes nothing: the first owed state is answered
     * instead, and this thread keeps the seat until it calls @ref born. A departed connection
     * is reported after the owed states and before the next dial. Caller holds `m_`; it is
     * released around each dial, report and publish.
     */
    std::optional<link_state_t> drive_locked(std::unique_lock<tr::mutex_t>& l, bool hand_out);

    /** @brief `state_` becomes @p s ; the publish owes what it shows unless an earlier state
     *         is still owed (that one goes first). Caller holds `m_`. */
    void set_state_locked(engine_state_t s) noexcept;

    /** @brief Park @p dead and shut it down with `m_` released, so a socket no longer
     *         wanted closes now rather than at its reap. Caller holds `m_`. */
    void close_locked(std::unique_lock<tr::mutex_t>& l, sock_ref_t dead);

    /** @brief One dial: run the factory (UNLOCKED; it starts a connect and returns),
     *         wire the socket's sinks, adopt it as `inner_`. A socket not adopted is closed,
     *         and fails the attempt (`lose_locked`) unless the link was released or stopped
     *         meanwhile. @p l is held on entry and exit. */
    void attempt_locked(std::unique_lock<tr::mutex_t>& l);

    /** @brief Install the engine's trampolines on a fresh socket and start it receiving
     *         (frames land in this engine's `rx_`, i.e. whatever the router installed).
     *  @return True iff the socket went down before its notifier was in (a QUIC dial whose
     *          handshake failed at once, #2306): the attempt failed. */
    [[nodiscard]] bool wire_socket(sock_t& sock);

    /** @brief The inner socket's down event, on the socket's own thread — flags the loss
     *         (or the failed dial, #2857), parks the corpse and runs the heal's first
     *         attempt. Never destroys. */
    void on_socket_down(sock_t& sock);
    /** @brief The live socket is gone — lost, failed before it came up, or abandoned by the
     *         app's clock — or an attempt failed before it had one: what there is is parked,
     *         and the link heals or goes dormant. Caller holds `m_` and runs what that
     *         released (`drive_locked`). */
    void lose_locked();
    /** @brief The live socket's connection came up (#2857): a dial the engine adopted while
     *         it was in flight is `UP` from here. */
    void on_socket_up(sock_t& sock);

    /** @brief Destroy parked corpses with the lock RELEASED (each destruction joins a
     *         receive thread that may itself be blocked reporting down against `m_`). */
    void reap_locked(std::unique_lock<tr::mutex_t>& l);

    /** @brief The op-side gate: the §4 transient hold. Returns the socket to send on, or
     *         nullptr = drop: any state but `UP` (the link is kicked first, see
     *         `demand_locked`), or a token @p to whose epoch is not the live socket's. */
    [[nodiscard]] sock_ref_t ready_socket(std::uint64_t to);

    /** @brief An op or a standing binding demands the link: start an attempt on a `DORMANT`
     *         link, or on a `RECONNECTING` one that no app clock drives. Caller holds `m_`. */
    void demand_locked();

    /** @brief Park @p dead on the corpse list (it adopts the hold); caller holds `m_`. */
    void park_locked(sock_ref_t dead) noexcept;

    /** @brief Add what @p s has dropped since its last fold to the engine's tally (#2788): at
     *         its retirement, under `m_`, and once more when its last hold goes, when nothing
     *         can count on it any more. */
    void fold(sock_t& s) noexcept;

    /** @brief Shut every corpse from @p head down and drop the list's hold on each one that
     *         no send still holds (every one when @p all); call with `m_` RELEASED.
     *  @return The corpses kept, for `keep_corpses`. */
    static sock_t* drop_corpses(sock_t* head, bool all = false) noexcept;

    /** @brief Put a detached list of corpses back on the list; caller holds `m_`. */
    void keep_corpses(sock_t* kept) noexcept;

    /** @brief Serializes every engine transition. Ordering: `m_` is taken AFTER the
     *         owner's control mutex (acquire/release under `ctl_m_`) and never before it;
     *         nothing under `m_` calls back into `transport_vertex_t` or the router. */
    mutable tr::mutex_t m_;

    const transport_factory_t factory_;           /**< @brief Re-run per dial. */
    const conn_settings_t settings_;              /**< @brief Universal keys, defaults resolved. */
    const std::span<const std::byte> raw_config_; /**< @brief The SPEC's config TLV bytes
                                                              (borrowed, see the ctor). */
    const bool inner_ropes_;                      /**< @brief The kind's delivery capability. */
    mem::block_source_t& src_; /**< @brief Where each socket and its record come from. */
    /** @brief Set once, before @ref born; until then a publish goes nowhere. */
    liveness_publish_fn_t publish_ = [](link_state_t) { return true; };

    engine_state_t state_ = engine_state_t::DORMANT; /**< @brief The machine. */
    std::uint32_t refs_ = 0;                         /**< @brief Standing bindings (§4). */
    /** @brief The app's `now` at which the engine's timed step is due (#2304): the heal's
     *         next attempt, or the abandoning of the dial in flight. 0 until @ref sweep has
     *         run (no app clock spaces the retries), then `kUnstamped` while no wait is
     *         stamped. */
    std::uint64_t retry_at_ = 0;
    /** @brief The first state not yet published, `kNothingOwed`, or `kBirthOwed` before
     *         @ref born. A later one follows from `state_` once it is out, so `DIALING` is
     *         published even when the dial is up before anyone publishes. */
    link_state_t owed_ = kBirthOwed;
    /** @brief The epoch of the connection that left and is not reported yet, or 0. One at a
     *         time: no dial starts while it is owed (`drive_locked`). */
    std::uint32_t departed_ = 0;
    /** @brief Where a departure is reported: nowhere until the router installs it. */
    session_down_fn_t down_fn_ = [](void*, peer_handle_t, std::string_view, std::uint32_t) {};
    void* down_ctx_ = nullptr; /**< @brief Passed back to `down_fn_`. */

    sock_ref_t inner_;          /**< @brief The live socket: `UP`, or a dial in flight. A
                                            socket's report counts only while it is this
                                            one. */
    sock_t* corpses_ = nullptr; /**< @brief Dead sockets awaiting reap — an intrusive list
                                            through `sock_t::next_corpse`, one hold each. */
    /** @brief The thread driving the engine (`drive_locked`), or none. Also the re-entrancy
     *         guard: its own publish fan-out must not kick a dial (see `ready_socket`). */
    tr::detail::thread_id_t driver_{};
    /** @brief The engine's own drops (#2482): its fail-fast sends, the frames its slot could
     *         not hand up — a span-only sink whose materialize was refused, or no sink (#2504)
     *         — and the shed counts of every socket it retired, so a re-dial keeps them
     *         (#2788). Added to the current socket's counters by @ref drop_stats. */
    drop_tally_t<> engine_drops_;
};

}  // namespace tr::net
