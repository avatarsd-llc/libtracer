/**
 * @file
 * @brief A reliable TCP stream transport with a 4-byte little-endian length prefix per frame.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * transport_tcp — a reliable stream transport_t (M6). TCP is a byte stream with
 * no message boundaries, so each libtracer frame rides behind a 4-byte u32
 * little-endian LENGTH PREFIX. The prefix is TRANSPORT framing, not part of the
 * TLV: a TLV's own length field cannot delimit a stream read without peeking at
 * (and buffering across) a variable-width header, while a fixed prefix keeps the
 * reader trivial — read 4 bytes, then read exactly `len` bytes — and robust
 * against partial reads at every boundary. Frames above kMaxFrame are malformed
 * (a corrupt or hostile prefix): counted and the connection is torn down, since a
 * stream that has lost framing sync cannot be resynchronized.
 *
 * Three shapes: tcp_transport_t DIAL (connect out to host:port; the connect starts at
 * construction and completes on the wait, #2857), tcp_transport_t LISTEN (accept ONE inbound peer
 * at a time, re-accepting after a peer departs), and tcp_server_transport_t (the MULTI-peer
 * listener — the shared slot_server_t slot/poll machinery (`%posix_endpoint.hpp`,
 * one home with ws_server_transport_t since #871) over raw length-prefix framing,
 * with the ADR-0044 bus_link_t facet; the `kind=tcp` listener factory builds
 * this one). POSIX sockets; a receive thread reassembles each frame and
 * delivers it. Per ADR-0042 §4 a stream frame is reassembled into ONE contiguous
 * segment (the rope overload arrives with rope-aware decode, not before).
 * Reconnect is out of scope — link-down is a torn or failed connection reported through the
 * link-state notifier and link_up() (#66 owns lifecycle).
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/common/frame_ingress.hpp"
#include "libtracer/common/length_prefix_framer.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::net {

namespace detail {

/**
 * @brief TEST SEAM: run by the shared accept path (`slot_server_t::accept_peer`, through
 *        this server's `on_slot_publishing` override) at the exact instant a new
 *        peer's fd has been published and its slot is not yet open.
 *
 * The fd goes first, then the session's egress opens, then `open`, so "open ⇒ fd valid"
 * holds for every sender: a sender reads the fd only inside the egress role, which cannot be
 * claimed before the egress opens (#891, #2144). Open the session first and a broadcast can
 * write the frame to fd -1. That is not observable from the outside by racing: the window is
 * two instructions wide. This hook is where a test HOLDS the mid-publish instant open,
 * broadcasts into it, and checks the broadcast neither blocks nor writes to a closed
 * descriptor, and that the peer then takes the next frame.
 *
 * Same shape and same rules as `ws_peer_published_hook_t::hook`: install it before the peer that
 * should trip it connects, and clear it before the test returns; consulted only when the build
 * binds `%tr::graph::default_config_t::kFaultInjection` (#1719).
 */
struct tcp_peer_publishing_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() = nullptr;
};

}  // namespace detail

/**
 * @brief Suggested module name for a DIAL `tcp` connection (ADR-0073 §4).
 *
 * A *suggestion*, never a registration: the library auto-registers no module names — the
 * application passes this (or any name it prefers) to
 * `transport_vertex_t::register_module("tcp-client", "tcp", conn_role_t::DIAL)`.
 */
inline constexpr std::string_view kTcpClientSuggestedModule = "tcp-client";

/** @brief Suggested module name for a LISTEN `tcp` connection (see
 *         `kTcpClientSuggestedModule`; the application registers it, or any name it
 *         prefers). */
inline constexpr std::string_view kTcpServerSuggestedModule = "tcp-server";

/**
 * @brief `tcp_transport_t`'s knobs as one aggregate (#1593): what both its constructors take
 *        after the peer address, in place of positional, defaulted parameters.
 *
 * Every member defaults to the historical default, so `tcp_config_t{}` is the unconfigured
 * link and a caller names only what it sets: `{.memory = {.rx = &pool}, .max_frame = 4096}`.
 */
struct tcp_config_t {
    /**
     * @brief The link's memory (@ref link_memory_t). `rx`: each inbound frame is read into a
     *        fresh exactly-`len`-byte segment from it (ADR-0042 §2); exhaustion is
     *        backpressure — the frame is drained off the stream, dropped, and
     * `drop_stats().dropped_rx` ticks; never an OOM.
     */
    link_memory_t memory{};
    /**
     * @brief Receive cap, bytes (0 → @ref tcp_transport_t::kMaxFrame). TIGHTEN-ONLY: a value
     *        above `kMaxFrame` is clamped to it (`length_prefix_framer_t::configured_cap`,
     *        #1035); a frame inside the cap the backend cannot hold is shed as backpressure,
     *        not treated as malformed (#932).
     */
    std::size_t max_frame = 0;
    /** @brief Fallback-thread stack size in bytes, 0 = platform default
     *         (`posix_endpoint_t::start`). Non-zero right-sizes the driving thread on an MCU. */
    std::size_t recv_stack = 0;
    /** @brief The node's wait module (#2147): the link puts its sockets on it and owns no
     *         thread, and the application drives it (`wait_module_t::run`). Null: a thread of
     *         the link's own drives a private one, sized by `recv_stack`, on a host; a build
     *         without link threads (`%tr::net::kLinkThreads`: lwIP #2148, one executor #2596,
     *         `reclaim_strict_t` #3383) refuses the link instead, with `ok()` false and no
     *         thread started. Under `reclaim_strict_t` a link thread would be a second thread
     *         inside a dispatch frame, which that policy forbids, so such a build names its
     *         module here and drives it from the application's one thread. Must outlive the
     *         link. */
    wait_module_t* wait = nullptr;
};

/**
 * @brief `tcp_server_transport_t`'s knobs as one aggregate (#1593), after the bind port.
 */
struct tcp_server_config_t {
    /** @brief The link's memory (@ref link_memory_t); `rx` is the per-connection receive
     *         seam — see @ref tcp_config_t::memory. */
    link_memory_t memory{};
    /** @brief Per-connection receive cap (0 → @ref tcp_transport_t::kMaxFrame);
     *         tighten-only — see @ref tcp_config_t::max_frame. */
    std::size_t max_frame = 0;
    /**
     * @brief Concurrent-peer admission cap (RFC-0006) — a connection beyond it is accepted
     *        and immediately closed. `0` takes `%kDefaultMaxPeers`; any other value is
     *        enforced as given. Read the enforced value back from `slot_server_t::max_peers`.
     */
    std::size_t max_peers = 0;
    /** @brief Expose the @ref bus_link_t facet (see @ref transport_t::bus) — the board↔board
     *         wiring choice, same contract as `ws_server_transport_t`'s. */
    bool peer_named = false;
    /** @brief Fallback-thread stack size in bytes, 0 = platform default. One thread serves every
     *         peer, so this is the whole server's recv-stack knob. */
    std::size_t recv_stack = 0;
    /** @brief The node's wait module (#2147): the link puts its sockets on it and owns no
     *         thread, and the application drives it (`wait_module_t::run`). Null: a thread of
     *         the link's own drives a private one, sized by `recv_stack`, on a host; a build
     *         without link threads (`%tr::net::kLinkThreads`: lwIP #2148, one executor #2596,
     *         `reclaim_strict_t` #3383) refuses the link instead, with `ok()` false and no
     *         thread started. Under `reclaim_strict_t` a link thread would be a second thread
     *         inside a dispatch frame, which that policy forbids, so such a build names its
     *         module here and drives it from the application's one thread. Must outlive the
     *         link. */
    wait_module_t* wait = nullptr;
};

/**
 * @brief A TCP stream transport_t (M6) — length-prefix framing over one peer.
 *
 * Every frame is sent as `u32-LE length ++ frame bytes`; the receive thread
 * reads the prefix (reassembling it across TCP segment boundaries), then reads
 * exactly `len` bytes straight into a refcounted segment drawn from the injected
 * `mem_backend_t` (ADR-0042 §2 — no library buffer beyond the per-frame
 * segment). With a view receiver installed the frame is handed up OWNING; the
 * span receiver otherwise gets a borrowed span over the same segment bytes.
 */
class tcp_transport_t final : public transport_t, private stream_endpoint_t {
   public:
    /** @brief The largest frame the length prefix may announce — the shared
     *         length_prefix_framer_t::kDefaultMaxFrame (16 MiB) unless `:settings
     *         max_frame` tightens it. A larger prefix is malformed — counted via
     *         `drop_stats().malformed_rx` and the connection is closed (a desynced stream
     *         cannot be trusted again). */
    static constexpr std::size_t kMaxFrame = length_prefix_framer_t::kDefaultMaxFrame;

    /**
     * @brief DIAL mode: start connecting to @p peer_host:@p peer_port; never waits (#2857).
     *
     * The constructor begins a nonblocking connect and returns. ok() says the dial started;
     * the connect completes on the wait once @ref start_receiving puts the socket there, and
     * @ref link_up rises with it, reported through the link-state notifier as an up. A connect
     * that fails, or that the application's @ref sweep abandons, is a link-down. A send before
     * then is a counted drop (`dropped_tx`). The owner installs its receivers,
     * then calls @ref start_receiving, so no frame can land in an empty sink (#1045, #2247).
     *
     * @param peer_host Dotted-quad IPv4 address of the peer (e.g. "127.0.0.1").
     * @param peer_port TCP port of the peer (host byte order).
     * @param config    The link's knobs (@ref tcp_config_t): memory, receive cap, recv-thread
     *                  stack, wait module.
     */
    tcp_transport_t(std::string_view peer_host, std::uint16_t peer_port,
                    const tcp_config_t& config = {});

    /**
     * @brief LISTEN mode: bind+listen on @p bind_port, accept ONE inbound peer.
     *
     * The same one-peer model as ws_server_transport_t: one connected client at a
     * time; after a peer departs the accept loop resumes for the next. Use ok()
     * to confirm the listen socket bound; the bound port (an ephemeral 0
     * request resolved) is observable via local_port().
     *
     * @param bind_port TCP port to listen on (host byte order; 0 → ephemeral).
     * @param config    The link's knobs (@ref tcp_config_t).
     */
    explicit tcp_transport_t(std::uint16_t bind_port, const tcp_config_t& config = {});

    /** @brief Stop the receive thread and close all sockets. */
    ~tcp_transport_t();

    /** @brief See @ref transport_t::shut_down. */
    void shut_down() override;

    tcp_transport_t(const tcp_transport_t&) = delete;
    tcp_transport_t& operator=(const tcp_transport_t&) = delete;

    /**
     * @brief Send @p frame as one length-prefixed record on the stream.
     *
     * Writes `u32-LE frame.size()` then the frame bytes — one writev, partial
     * writes resumed until complete. No-op until a peer is connected (and after
     * the connection is torn down). Thread-safe (writes are serialized, so two
     * senders can never interleave records on the stream).
     *
     * @param frame A complete TLV's bytes.
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Scatter-gather send: the prefix + every span as ONE record, no
     *        gather copy — the length prefix rides as the first iovec entry and
     *        the rope's spans follow, lowered to writev (partials resumed).
     *
     * @param iov The frame's spans (a rope's `to_iovec()`), concatenated on the
     *            wire as one length-prefixed frame.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Retained send (RFC-0028 §6.9): one length-prefixed record of @p head then
     *        @p value — written in-call when no write is in flight, and otherwise QUEUED as the
     *        prefix and head bytes plus one reference to @p value, never as a copy of it.
     *
     * The queued form is the one this override exists for: the enqueue-then-write queue used
     * to copy the whole record into its slot, so a large value published while another write
     * was in flight cost a payload copy. The writer that drains the record gathers the head
     * and the value's links into one `sendmsg` record under the same write lock and bound as
     * any other record, so the two-frame race on one socket (RFC-0028 §9 item 6) stays
     * whole: a record is written entirely, or a partial write condemns the peer.
     *
     * @param head  The record's leading spans (borrowed for the call).
     * @param value The payload (kept by reference only if the record is queued).
     * @param lane  The vertex's ring the record waits in, if it waits (ADR-0087 §2).
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;

    /** @brief The gathered @ref send for the connection token @p to names
     *         (@ref inbound_reply_to), 0 for the one the call is made in: a frame whose
     *         connection has departed is dropped and counted. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> iov) override;

    /** @brief The retained @ref send, for the connection token @p to names, as above. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                 const graph::value_t& value, const graph::delivery_lane_t& lane) override;

    /** @brief A frame forwarded for the epoch @p to: as the gathered @ref send_to. */
    void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) override {
        send_to(to, iov);
    }

    /** @brief The connection delivering now: this link carries one at a time. */
    [[nodiscard]] std::uint64_t inbound_reply_to() const noexcept override {
        return link_epoch().bits();
    }

    /** @brief The link's epoch: it moves when the one connection departs. */
    [[nodiscard]] peer_handle_t link_epoch() const noexcept override { return epoch_.handle(); }

    /**
     * @brief Put the connection on the wait the DIAL constructor held back (#1045).
     *
     * The second phase of the two-phase bring-up: NOTHING has been read off the socket, so
     * a sink installed before this call cannot have missed a frame. The connect completes on
     * the wait from here (#2857).
     *
     * IDEMPOTENT, and a no-op wherever there is nothing to arm — an armed DIAL link
     * (its thread is already running), a LISTEN link (its accept loop started in the
     * constructor), and a link whose dial failed (`ok()` false, no socket to serve) — so an
     * owner may call it unconditionally on every link it wires, which is what
     * `%transport_vertex_t::make_connection` does. A DIAL link that is never armed never
     * comes up, never receives and never reports the link down; it is simply a socket until it
     * is destroyed.
     */
    bool start_receiving() override;

    /** @brief True — this transport honors @ref set_rope_receiver (ADR-0042):
     *         one frame = one refcounted segment from the injected backend,
     *         handed up owning; a span-only sink gets the same bytes borrowed. */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

    /** @brief The constructed predicate (#1059) — DIAL: the dial started (the address
     *         parsed and the connect was not refused at once, #2857); LISTEN: the listen
     *         socket is bound. Answered at construction and never reverting; whether the
     *         connection is up is @ref link_up. */
    [[nodiscard]] bool ok() const noexcept { return listen_ ? listen_fd_ >= 0 : came_up_; }

    /** @brief Liveness (the @ref transport_t::link_up contract): true while the ONE
     *         connection is live — DIAL: from the connect's completion until the teardown;
     *         LISTEN: while an accepted peer is connected (false between peers). See
     *         `stream_endpoint_t::peer_up`. */
    [[nodiscard]] bool link_up() const noexcept override { return peer_up(); }
    /** @brief The peer's room after a SAMPLE was shed for want of a block (#2252). */
    void set_room_notifier(room_fn_t fn) noexcept override {
        room_fn_.store(fn, std::memory_order_release);
    }

    /** @brief LISTEN mode: the actual bound TCP port (resolves an ephemeral 0). */
    [[nodiscard]] std::uint16_t local_port() const noexcept { return bound_port_; }

    /** @brief Stalls a peer cost (#838, #2144): offers past a full STREAM lane whose turn
     *         moved nothing, each one a frame shed. Counted, never a verdict (#2899): a peer
     *         that stopped reading is closed by @ref sweep. */
    [[nodiscard]] std::uint64_t stalled_tx() const noexcept {
        return stalled_tx_.load(std::memory_order_relaxed);
    }

    /** @brief The application's liveness check (#2198, @ref transport_t::sweep):
     *         a frame held on the wire, a frame of the peer's begun and not finished
     *         (#2812), or a connect still in flight (#2857), that moved no byte since
     *         @p deadline shuts the connection down, counted in @ref frozen_closed. An
     *         abandoned connect reports the link down from this call. */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override {
        bool abandoned = false;
        const std::uint64_t next = sweep_one(now, deadline, &abandoned);
        if (abandoned) notify_down();  // the link is down now, whatever its socket does
        return next;
    }

    /** @brief Connections the application's liveness check closed as frozen (#2198). */
    [[nodiscard]] std::size_t frozen_closed() const noexcept {
        return frozen_closed_.load(std::memory_order_relaxed);
    }

    /**
     * @brief This link's shed-frame counters (#932, #2482).
     *
     * `dropped_rx`: frames dropped because the RX backend was exhausted (backpressure,
     * ADR-0039 §4 / ADR-0042 §2), drained off the stream, never an OOM. `malformed_rx`: length
     * prefixes announcing more than the frame cap; each tears the connection down, since the
     * stream has lost framing sync. `dropped_tx`: a record over the cap, a refused gather
     * store, no peer to write to (the dial failed, or the connection was torn down), or a
     * send while the connect is in flight.
     */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        return drops_.snapshot();
    }

   private:
    /** @brief The connection's wait callback: frame ingress with no read-ahead (#2141), so
     *         each body lands in its exact segment with no copy. */
    static void on_conn(void* ctx, wait_source_t& self, std::uint8_t ready);
    /** @brief The LISTEN socket's wait callback: one accept. */
    static void on_listen(void* ctx, wait_source_t& self, std::uint8_t ready);
    /** @brief The one send body: prefix @p parts into one record and put it through the
     *         egress, in @p lane, keeping @p value (whose links end @p parts) if it waits. Shed,
     *         counted, once the connection of @p epoch has departed. */
    void send_record(std::span<const std::span<const std::byte>> parts, const graph::value_t* value,
                     const graph::delivery_lane_t& lane, std::uint32_t epoch);

    bool listen_ = false;
    int listen_fd_ = -1;  // LISTEN mode only
    std::uint16_t bound_port_ = 0;
    /** @brief The dial-started fact `ok()` reports on a DIAL link (#1059): written once, in
     *         the constructor, before any thread this object owns exists — a plain bool
     *         is race-free here. */
    bool came_up_ = false;

    /** @brief The connection's frame ingress: the header being read and the body's segment
     *         while it fills, across readiness turns (ADR-0087 §1). */
    frame_ingress_t<length_prefix_framer_t::kPrefixBytes> ingress_;
    // RX segment source for frame reassembly (ADR-0042 §2) + drop counters.
    mem::mem_backend_t* backend_;
    std::size_t max_frame_ = kMaxFrame;  // per-connection receive cap (:settings; 0 => kMaxFrame)
    std::size_t recv_stack_ = 0; /**< @brief The stack hint, held for @ref start_receiving. */
    /** @brief `memory.stack`, held for @ref start_receiving (#2288). */
    mem::block_source_t* stack_src_ = nullptr;
    /** @brief One-shot latch making @ref start_receiving idempotent — `start()` may be
     *         called at most once per endpoint. DIAL only; a LISTEN link spends its one
     *         `start` on the accept loop and never enters the latched path at all. */
    std::atomic<bool> recv_started_{false};
    // conn_fd_, drops_ and the egress (and their teardown discipline) live in
    // stream_endpoint_t.
};

/**
 * @brief A multi-peer TCP server transport_t — accepts many inbound peers on
 *        one listener and exposes them through the @ref bus_link_t facet
 *        (ADR-0044).
 *
 * The raw-stream sibling of ws_server_transport_t (#362): LITERALLY the same
 * slot/poll machinery, since #871 shared as @ref slot_server_t — ONE
 * poll-based thread accepts clients and serves every open connection
 * concurrently; peers occupy SLOTS recycled on departure, so steady-state
 * memory is bounded by the maximum concurrent peers ever reached (or @p
 * max_peers, the RFC-0006 injected bound).  What this class adds to that base
 * is its FRAMING: the shared u32-LE length prefix, read by frame ingress
 * (`%frame_ingress.hpp`, #2141) with no stream buffer, where WS has RFC 6455 packaging.  There is
 * NO handshake phase: a peer is open (named `p<slot>~<gen>`, ADR-0073 §2 / #426) from the moment
 * its connection is accepted.  The board↔board listener shape: leaner than WS packaging (no HTTP
 * upgrade, no frame masking) with the same per-peer return-route identity when @p peer_named.
 */
class tcp_server_transport_t final : public stream_server_base_t {
   public:
    /**
     * @brief Bind+listen on @p bind_port (0 = ephemeral; see local_port()).
     *
     * Spawns the poll/serve thread immediately.  Use ok() to confirm the
     * listen socket bound; the bound port is observable via local_port().
     *
     * @param bind_port  TCP port to listen on (host byte order; 0 → ephemeral).
     * @param config     The server's knobs (@ref tcp_server_config_t): memory, receive cap,
     *                   peer cap, bus facet, fallback-thread stack, wait module.
     */
    explicit tcp_server_transport_t(std::uint16_t bind_port,
                                    const tcp_server_config_t& config = {});

    /** @brief Stop waiting and close all sockets. */
    ~tcp_server_transport_t();

    tcp_server_transport_t(const tcp_server_transport_t&) = delete;
    tcp_server_transport_t& operator=(const tcp_server_transport_t&) = delete;

    /**
     * @brief Send @p frame as one length-prefixed record to EVERY open peer
     *        (the flat point-to-point surface).
     *
     * The prefix is encoded once; each peer gets one serialized gathered
     * write through its egress.  No-op until a peer is connected.  Thread-safe;
     * a stalled peer never delays the others (#2144).  A directed single-peer send is
     * `peer_link(name)->send(frame)`.
     *
     * @param frame A complete TLV's bytes.
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Zero-copy scatter-gather broadcast: the length prefix rides as
     *        the first iovec entry and the rope's spans follow — ONE gathered
     *        record per open peer, no flatten copy.
     *
     * Every idle peer writes from the same read-only gather; a peer that has to wait
     * gets one shared frame (ADR-0087 §2).  Thread-safe.
     *
     * @param iov The spans to emit, in order, as a single record.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Retained broadcast (RFC-0028 §6.9): @p head then @p value as one record to
     *        every open peer; a peer that has to wait holds one shared frame that keeps
     *        @p value by reference, in @p lane's ring (ADR-0087 §2).
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;

    /** @brief The retained broadcast for the link's epoch @p to carries
     *         (@ref transport_t::link_epoch), 0 for the one the call is made in: once its
     *         last session has departed, nobody takes it, counted. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                 const graph::value_t& value, const graph::delivery_lane_t& lane) override;
    /** @brief A forwarded frame broadcast for the link's epoch @p to, as the retained
     *         @ref send_to. */
    void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) override;
    /// @cond
    // The reply to one session keeps the base's; hidden from the API docs, which would list
    // the retained override twice.
    using stream_server_base_t::send_to;
    /// @endcond

    /** @brief True — every frame reassembles into ONE refcounted segment from
     *         the injected backend, handed up owning (ADR-0042); a span-only
     *         sink gets the same bytes borrowed.  Covers both facets. */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

   private:
    struct session_t;  // one peer slot's connection state (defined in the .cpp)

    /**
     * @brief The directed per-peer sending endpoint @ref slot_server_t::peer_link hands out:
     *        `send()` writes one length-prefixed record to that peer's socket
     *        only.  Ingress stays on the owning server's peer-named slot.
     */
    class peer_endpoint_t final : public transport_t {
       public:
        /** @brief Send @p frame to this facade's peer only (no-op once departed). */
        void send(std::span<const std::byte> frame) override;

        /** @brief Directed scatter-gather twin: prefix + spans as ONE gathered
         *         record to this facade's peer only.  No-op once departed. */
        void send(std::span<const std::span<const std::byte>> iov) override;

        /** @brief Directed retained send: @p head then @p value as one record to this
         *         facade's peer only, waiting in @p lane's ring if it waits. */
        void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
                  const graph::delivery_lane_t& lane) override;

        /** @brief A reply to this facade's peer (#2911): a nonzero @p reply_to is the
         *         session's handle, and a slot another session took since sheds the frame,
         *         counted. Zero sends to whichever session holds the slot when the call is
         *         made, as `send` does. */
        void send_to(std::uint64_t reply_to,
                     std::span<const std::span<const std::byte>> iov) override;

        /** @brief A frame forwarded to the session @p to: as `send_to`. */
        void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) override {
            send_to(to, iov);
        }

        /** @brief A push to this facade's peer (#2923): as the iovec form, for the retained
         *         send, so a slot another session took since sheds the push, counted. */
        void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                     const graph::value_t& value, const graph::delivery_lane_t& lane) override;

        /** @brief The owning server's snapshot (#932): a directed facade counts into the
         *         link's own counters, so it reports them rather than a fabricated zero. */
        [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override;

       private:
        friend class tcp_server_transport_t;
        /** @brief The peer slot this sends to. The owning server is the slot's wait context
         *         (@ref slot_server_t::server_of), so the facade holds no pointer to it. */
        session_t* slot_ = nullptr;
    };

    friend class slot_server_t;  // send_delivery calls send_record

    /** @brief The one send body: prefix @p parts into one record, then to every open peer
     *         (@p to null) or to @p to alone, in @p lane, keeping @p value if it waits. With
     *         @p to, @p tenancy is the session's generation; with none, the link's epoch. */
    void send_record(session_base_t* to, std::span<const std::span<const std::byte>> parts,
                     const graph::value_t* value, const graph::delivery_lane_t& lane,
                     std::uint32_t tenancy);

    /** @brief The slot's directed facade, its own `endpoint` member. */
    transport_t& endpoint_of(session_base_t& s) noexcept override;

    /** @brief Per-accept setup: TCP_NODELAY + reset ingress state.  Returns true — a raw
     *         stream peer has no handshake, so it is open the moment it is accepted. */
    bool on_accept(session_base_t& s, int fd) override;

    /** @brief Framing: frame ingress (ADR-0087 §1, #2141) reads each u32-LE prefix first and
     *         each body straight into a segment drawn at its exact length from this server's
     *         receive source, delivering each frame (tearing the slot down on a close or a
     *         desynced stream). */
    [[nodiscard]] read_end_t on_readable(session_base_t& s, int fd) override;

    /** @brief Teardown: reset the slot's ingress state as it is recycled. */
    void on_slot_reset(session_base_t& s) override;

    /** @brief A record's prefix or body is part-read (#2198). */
    [[nodiscard]] bool mid_frame(const session_base_t& s) const override;

    /** @brief Fire `detail::tcp_peer_publishing_hook_t::hook` with the fd published and the slot
     * not yet open — the mid-publish instant a test holds open (#891). Empty unless the build binds
     * `kFaultInjection` (#1719). */
    void on_slot_publishing() override;

    // The slot vector, the listen socket, the accept/poll/teardown machinery and the
    // peer query trio all live in slot_server_t (#871), and the bus FACET one tier
    // below it in stream_server_base_t (#1438); what stays here is the length-prefix
    // framing and its ingress bound.
    mem::mem_backend_t* backend_;
    std::size_t max_frame_ = tcp_transport_t::kMaxFrame;
};

}  // namespace tr::net
