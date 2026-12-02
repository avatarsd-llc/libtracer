/**
 * @file
 * @brief The WebSocket server transport: many inbound connections multiplexed on one wait
 *        module, with no thread per peer.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * transport_ws server (#54, multi-peer per #362) — the connection layer on top
 * of the RFC 6455 PROTOCOL layer (`%ws.hpp`). A board accepts MANY concurrent
 * inbound WebSocket connections (the headline browser↔board link — an SPA plus
 * a peer node, or several tabs): bind+listen on a TCP port, then ONE poll-based
 * thread multiplexes the listen socket and every peer socket (no per-peer
 * thread — FreeRTOS stacks are the scarce resource on the MCU target). Each
 * peer runs the opening handshake (parse the HTTP Upgrade request, reply 101
 * Switching Protocols with ws::accept_key), then frame ingress (ADR-0087 §1,
 * `%frame_ingress.hpp`) reads each frame's header first (ws::decode_header) and its
 * payload straight into a segment drawn at the exact length from the link's receive
 * source, on the server and the dial-out client alike (#2141).
 * Each BINARY message is one libtracer frame (one
 * TLV) handed to the receiver — tagged with the SENDING peer's name through the
 * bus_link_t facet (ADR-0044), so return routes name the right browser tab; PING
 * is answered with a stack-built PONG. Every connection dies down ONE path
 * (slot_server_t::teardown_slot — one home, shared with tcp_server_transport_t since
 * #871; reached from this server's `on_readable` hook whenever either phase answers
 * false): the
 * peer closing the socket or a read error, at either phase; on an ESTABLISHED
 * stream a CLOSE or an RFC 6455 violation the checked decode reports (an
 * oversized or non-final control frame, §5.5/§7.1.7, or a DATA frame declaring
 * more than the injected receive cap, #872); during the opening
 * HANDSHAKE a request that overruns the deployment's pre-auth budget
 * (`max_handshake`, #934) or carries no `Sec-WebSocket-Key`.
 *
 * INGRESS IS BOUNDED BY AN INJECTED SEAM, not by the peer. Both roles take the same
 * `(mem::mem_backend_t*, max_frame)` pair tcp/quic/webtransport take, and both expose the
 * same `drop_stats().dropped_rx`/`drop_stats().malformed_rx` counters, so one operator vocabulary
 * reads across every framed transport. The cap is checked against the DECLARED length in the WS
 * frame header — before a body byte is buffered — and against the charged cost of a fragmented
 * message: each fragment counts its payload plus the segment it was received into and its
 * chain slot, all drawn from the link's rx source. So neither a 64-bit length nor a million
 * CONTs, however small, can make the receiver hold more than the deployment allowed.
 * send(frame) broadcasts to every open peer (the flat point-to-point surface);
 * a directed per-peer send is peer_link(name)->send().
 *
 * Both roles live here: ws_server_transport_t (accept inbound peers) and
 * ws_client_transport_t (dial out to a ws:// peer — device-to-device / NAT egress),
 * the latter sending MASKED client frames per RFC 6455 §5.1. POSIX sockets;
 * mirrors transport_udp's lifecycle (its sockets on the wait module, woken by shutdown).
 * The framing itself is never reimplemented here — it all goes through tr::net::ws.
 *
 * SCOPE — this is the HOST/POSIX WebSocket, and ESP-IDF is NOT in it (#947 ruling).
 * The single-thread-multiplexes-every-peer design above is stated in FreeRTOS terms
 * because stacks are the scarce resource wherever this runs, but do not read that as
 * an invitation to run it on an MCU: on ESP-IDF the supported plane is the IDF-native
 * pair (tr::net::httpd_ws_link_t on esp_http_server, tr::net::esp_ws_client_link_t on
 * esp_transport_tcp framed by ws_framing_t), and these two types are NOT COMPILED into an ESP-IDF
 * chip build at all. That is not a footprint preference — it is a correctness one: the
 * scatter-gather egress underneath (posix_endpoint_t::write_all_iov) asks sendmsg for
 * MSG_NOSIGNAL, a flag lwIP defines but lwip_sendmsg rejects with EOPNOTSUPP, and the
 * failure is read as peer-gone, so on lwIP every data frame is silently dropped while
 * the opening handshake and PING/PONG keep working (#948). Nothing here needs a
 * platform \#ifdef: the ESP-IDF component simply does not list this TU on a chip
 * target, exactly as socketcan_link.cpp is swapped for its stub.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>

#include "libtracer/length_prefix_framer.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_source.hpp"
#include "libtracer/posix_endpoint.hpp"
#include "libtracer/transport.hpp"

namespace tr::net {

namespace detail {

/**
 * @brief TEST SEAM: run by `ws_server_transport_t::on_readable` at the exact instant a peer's
 *        `101 Switching Protocols` response is on the wire AND its slot is published open.
 *
 * The handshake's two visible transitions — "the peer may believe the connection is up" and
 * "a sender may use this slot" — are ONE step for any observer of the response because the
 * session's egress opens right after the response write and before this hook (#2144). That
 * is not observable from the outside by racing: the window is a few instructions wide. This
 * hook is where a test HOLDS that instant open, sends into it, and checks the frame arrives;
 * with the open moved after the hook the identical test reads an empty socket.
 *
 * Same shape and same rules as `tr::detail::probe_fail_hook`: install it before the peer that
 * should trip it connects, and clear it before the test returns; consulted only when the build
 * binds `%tr::graph::default_config_t::kFaultInjection` (#1719).
 */
inline void (*ws_peer_published_hook)() = nullptr;

}  // namespace detail

/**
 * @brief Suggested module name for a DIAL `ws` connection (ADR-0073 §4).
 *
 * A *suggestion*, never a registration: the library auto-registers no module names — the
 * application passes this (or any name it prefers) to
 * `transport_vertex_t::register_module("ws-client", "ws", conn_role_t::DIAL)`.
 */
inline constexpr std::string_view kWsClientSuggestedModule = "ws-client";

/** @brief Suggested module name for a LISTEN `ws` connection (see
 *         `kWsClientSuggestedModule`; the application registers it, or any name it
 *         prefers). */
inline constexpr std::string_view kWsServerSuggestedModule = "ws-server";

/**
 * @brief `ws_server_transport_t`'s knobs as one aggregate (#1593), after the bind port.
 *
 * Every member defaults to the historical default, so `ws_server_config_t{}` is the
 * unconfigured server and a caller names only what it sets.
 */
struct ws_server_config_t {
    /**
     * @brief The link's memory (@ref link_memory_t). `rx`: every inbound message fragment is
     *        copied into a fresh segment drawn from it (ADR-0042 §2); exhaustion is
     *        backpressure — the message is shed and `drop_stats().dropped_rx` ticks; never an OOM.
     */
    link_memory_t memory{};
    /**
     * @brief Per-connection receive cap (0 → `ws_server_transport_t::kMaxFrame`). TIGHTEN-ONLY
     *        (`length_prefix_framer_t::configured_cap`, #1035), and bounded by the backend's real
     *        capacity. Checked against the DECLARED length in the WS frame header, so an
     *        oversize announcement is refused before one body byte is buffered.
     */
    std::size_t max_frame = 0;
    /**
     * @brief Concurrent-peer admission cap (RFC-0006) — a connection beyond it is accepted and
     *        immediately closed. `0` takes `%kDefaultMaxPeers`; any other value is enforced as
     *        given.
     */
    std::size_t max_peers = 0;
    /** @brief Expose the @ref bus_link_t facet (see @ref transport_t::bus): the browser-tabs
     *         server sets it so each tab gets its own return route. */
    bool peer_named = false;
    /** @brief Fallback-thread stack size in bytes, 0 = platform default. One thread multiplexes
     *         the listener and every peer. */
    std::size_t recv_stack = 0;
    /** @brief The node's wait module (#2147): the link puts its sockets on it and owns no
     *         thread, and the application drives it (`wait_module_t::run`). Null: a thread of
     *         the link's own drives a private one, sized by `recv_stack`. Must outlive the
     *         link. */
    wait_module_t* wait = nullptr;
    /**
     * @brief PRE-AUTH request-size budget for the opening handshake in bytes (0 →
     *        `ws_server_transport_t::kMaxHandshakeBytes`). TIGHTEN-ONLY (`handshake_cap`):
     *        enforced BEFORE the append, so the byte that would exceed it is never copied;
     *        over budget ⇒ `malformed_rx` ticks and the link is closed (#934).
     */
    std::size_t max_handshake = 0;
};

/**
 * @brief `ws_client_transport_t`'s knobs as one aggregate (#1593), after the peer address.
 */
struct ws_client_config_t {
    /**
     * @brief The link's memory (@ref link_memory_t). `rx`: the receive seam, as the server's;
     *        a single-frame message's block carries the RFC-0028 §6.9 ingress-loan reserve.
     *        `io`: the ADR-0079 EGRESS store (#873) the masked-frame buffer, the
     *        enqueue-then-write queue's slots (#1661) AND the base class's gather temporary
     *        draw from — one egress store per link; null means the process net sub-pool
     *        (`mem::net_source()`: the static arena on an MCU build, not the heap). Both bound
     *        once, at construction.
     */
    link_memory_t memory{};
    /** @brief Receive cap (0 → `ws_server_transport_t::kMaxFrame`); tighten-only — see
     *         @ref ws_server_config_t::max_frame. */
    std::size_t max_frame = 0;
    /** @brief Fallback-thread stack size in bytes, 0 = platform default. */
    std::size_t recv_stack = 0;
    /** @brief The node's wait module (#2147): the link puts its sockets on it and owns no
     *         thread, and the application drives it (`wait_module_t::run`). Null: a thread of
     *         the link's own drives a private one, sized by `recv_stack`. Must outlive the
     *         link. */
    wait_module_t* wait = nullptr;
    /**
     * @brief The DIAL half of the pre-auth handshake budget (#934), resolved through
     *        `ws_server_transport_t::handshake_cap` (0 → the default; tighten-only). It bounds
     *        the RESPONSE header block the dialled server may make this node accumulate.
     */
    std::size_t max_handshake = 0;
};

/**
 * @brief A WebSocket (RFC 6455) server transport_t — accepts many inbound peers
 *        and exposes them through the @ref bus_link_t facet (ADR-0044).
 *
 * Binds and listens on a TCP port (localhost is fine for tests); one poll-based
 * thread accepts clients and serves every open connection concurrently. Each
 * inbound BINARY message is delivered tagged with its peer's name
 * (the routable `p<slot>~<gen>` fallback, ADR-0073 §2 / #426) when a peer-named sink is installed
 * (the router's bus wiring), or to the flat @ref transport_t receiver otherwise — so a
 * single-client deployment behaves exactly as the point-to-point server always did. The dial-out
 * counterpart is ws_client_transport_t below.
 *
 * Peer lifecycle: peers occupy SLOTS. A departed peer's slot is recycled for
 * the next accept, so steady-state memory is bounded by the maximum number of
 * CONCURRENT peers ever reached (or by @p max_peers when set — the RFC-0006
 * injected bound), never by the number of connections ever served. That whole
 * slot/poll layer is @ref slot_server_t, shared verbatim with
 * tcp_server_transport_t since #871; what this class adds is the RFC 6455
 * packaging — the opening handshake and the frame codec.
 */
class ws_server_transport_t final : public stream_server_base_t {
   public:
    /** @brief The largest MESSAGE a peer may announce — the shared
     *         length_prefix_framer_t::kDefaultMaxFrame (16 MiB) unless `:settings max_frame`
     *         tightens it, and further bounded by the injected backend's real capacity.
     *
     * One WS message is one libtracer frame, so this is the same per-connection receive cap
     * tcp/quic/webtransport apply to their length prefix — it just reads off a WS frame
     * header instead. A frame claiming more, or a fragmented message whose fragments cost
     * more (each one's payload plus its segment and chain slot), is malformed:
     * `drop_stats().malformed_rx` ticks and the connection is failed, RFC 6455 §7.1.7. */
    static constexpr std::size_t kMaxFrame = length_prefix_framer_t::kDefaultMaxFrame;

    /**
     * @brief The largest OPENING HANDSHAKE a PRE-AUTH peer may make this node buffer
     *        (16 KiB) — the ceiling `max_handshake` tightens against (#934).
     *
     * A different budget from @ref kMaxFrame and deliberately so: a frame arrives on an
     * established connection under whatever the deployment allowed, while an HTTP Upgrade
     * request arrives from a host that has done nothing but complete a TCP connect — no
     * ACL, no subscription, no router, nothing authenticated. Pre-auth work is REFUSED
     * EARLY, not carefully allocated: an accumulation that would pass this budget is
     * refused BEFORE the byte that would exceed it is copied, `drop_stats().malformed_rx` ticks,
     * and the link is closed (the count-then-close disposition, #838's shape).
     */
    static constexpr std::size_t kMaxHandshakeBytes = 16u * 1024u;

    /**
     * @brief Resolve a `max_handshake` request into the honored budget — TIGHTEN-ONLY
     *        against @ref kMaxHandshakeBytes, exactly as
     *        `length_prefix_framer_t::configured_cap` is against `kDefaultMaxFrame`.
     *
     * `0` (unset) keeps the default; a nonzero value yields
     * `min(max_handshake, kMaxHandshakeBytes)`. The value arrives through a config-writable
     * key (`ws`-private `max_handshake`), and a config-writable key must never RAISE a
     * pre-auth bound — only narrow it.
     */
    [[nodiscard]] static constexpr std::size_t handshake_cap(std::size_t max_handshake) noexcept {
        if (max_handshake == 0) return kMaxHandshakeBytes;
        return max_handshake < kMaxHandshakeBytes ? max_handshake : kMaxHandshakeBytes;
    }

    /**
     * @brief Bind+listen on @p bind_port (0 = ephemeral; see local_port()).
     *
     * Spawns the poll/serve thread immediately. Use ok() to confirm the listen
     * socket bound. The bound port is observable via local_port().
     *
     * @param bind_port TCP port to listen on (host byte order; 0 → ephemeral).
     * @param config    The server's knobs (@ref ws_server_config_t): memory, receive cap,
     *                  peer cap, bus facet, fallback-thread stack, wait module, handshake
     *                  budget.
     */
    explicit ws_server_transport_t(std::uint16_t bind_port, const ws_server_config_t& config = {});

    /** @brief Stop waiting and close all sockets. */
    ~ws_server_transport_t();

    ws_server_transport_t(const ws_server_transport_t&) = delete;
    ws_server_transport_t& operator=(const ws_server_transport_t&) = delete;

    /**
     * @brief Send @p frame as one server→client BINARY WebSocket message to
     *        EVERY open peer (the flat point-to-point surface).
     *
     * Encodes once via ws::try_encode_frame(BINARY, frame) (FIN=1, unmasked) and
     * writes the whole frame to each connected client. No-op until a client is
     * connected. Thread-safe (socket writes are guarded). A directed
     * single-peer send is `peer_link(name)->send(frame)`.
     *
     * @param frame A complete TLV's bytes.
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Zero-copy scatter-gather broadcast: emit the gathered @p iov spans as
     *        ONE server→client BINARY message to EVERY open peer, no flatten copy.
     *
     * Overrides the base flatten-then-encode default (`%transport.hpp`): server frames
     * are UNMASKED (RFC 6455 §5.1), so the frame header rides as the first iovec
     * entry and the payload spans follow it straight to the wire via one gathered
     * scatter-gather write per peer — no allocation, no copy. Every idle peer writes
     * from the same read-only gather; one that has to wait gets one shared frame
     * (ADR-0087 §2). No-op until a client is connected. Thread-safe; a stalled peer
     * never delays the others (#2144).
     *
     * @param iov The spans to emit, in order, as a single frame.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Retained broadcast (RFC-0028 §6.9): @p head then @p value as one BINARY message
     *        to every open peer; a peer that has to wait holds one shared frame that keeps
     *        @p value by reference, in @p lane's ring (ADR-0087 §2).
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;

    /** @brief True — WS reassembles fragmented messages into ropes (ADR-0053 §5):
     *         each message crosses the seam as a `rope_t`, one owning link per WS
     *         fragment (a single link for an unfragmented message), chained by
     *         reassembly, never memcpy'd flat. Covers both the transport_t and
     *         bus_link_t facets (one override, same contract). */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

    /** @brief The cap actually honored: `min(max_frame, backend.max_segment_size())` — what
     *         a declared frame length is compared against, resolved from the two injected
     *         resources rather than restated as a number. */
    [[nodiscard]] std::size_t effective_max_frame() const noexcept {
        return length_prefix_framer_t::effective_cap(*backend_, max_frame_);
    }

    /** @brief The pre-auth handshake budget actually honored: `handshake_cap(max_handshake)`
     *         as constructed (#934). Unlike @ref effective_max_frame it names no backend —
     *         a handshake is accumulated in the slot's own request buffer, not in an RX
     *         segment, so there is no second injected resource to take the min against. */
    [[nodiscard]] std::size_t effective_max_handshake() const noexcept { return max_handshake_; }

   private:
    struct session_t;  // one peer slot's connection state (defined in the .cpp)

    /**
     * @brief The directed per-peer sending endpoint @ref slot_server_t::peer_link hands out:
     *        `send()` writes a server BINARY frame to that peer's socket only.
     *        Ingress stays on the owning server's peer-named slot — this
     *        facade's own inherited receiver is never delivered to.
     */
    class peer_endpoint_t final : public transport_t {
       public:
        /** @brief Send @p frame to this facade's peer only (no-op once departed). */
        void send(std::span<const std::byte> frame) override;

        /**
         * @brief Zero-copy scatter-gather directed send: emit the gathered @p iov
         *        spans as ONE server BINARY message to this facade's peer only.
         *
         * The single-fd twin of the broadcast override: server frames are UNMASKED
         * (RFC 6455 §5.1), so the frame header rides as the first iovec entry and
         * the payload spans follow via one gathered scatter-gather write — no copy.
         * No-op once departed.
         *
         * @param iov The spans to emit, in order, as a single frame.
         */
        void send(std::span<const std::span<const std::byte>> iov) override;

        /** @brief Directed retained send: @p head then @p value as one BINARY message to this
         *         facade's peer only, waiting in @p lane's ring if it waits. */
        void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
                  const graph::delivery_lane_t& lane) override;

        /** @brief A reply to this facade's peer (#2911): a nonzero @p reply_to is the
         *         session's handle, and a slot another session took since sheds the frame,
         *         counted. Zero sends to whichever session holds the slot, as `send` does. */
        void send_to(std::uint64_t reply_to,
                     std::span<const std::span<const std::byte>> iov) override;

        /** @brief A push to this facade's peer (#2923): as the iovec form, for the retained
         *         send, so a slot another session took since sheds the push, counted. */
        void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                     const graph::value_t& value, const graph::delivery_lane_t& lane) override;

        /** @brief The owning server's snapshot (#932): a directed facade counts into the
         *         link's own counters, so it reports them rather than a fabricated zero. */
        [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override;

       private:
        friend class ws_server_transport_t;
        /** @brief The peer slot this sends to. The owning server is the slot's wait context
         *         (@ref slot_server_t::server_of), so the facade holds no pointer to it. */
        session_t* slot_ = nullptr;
    };

    /** @brief The one send body: frame @p parts as one BINARY message, then to every open
     *         peer (@p to null) or to @p to alone, in @p lane, keeping @p value if it waits. */
    void send_record(session_base_t* to, std::span<const std::span<const std::byte>> parts,
                     const graph::value_t* value, const graph::delivery_lane_t& lane,
                     std::uint32_t tenancy = 0);

    /** @brief A retained send's message laid out on the stack for `send_record`; a value
     *         too wide for that takes the base's copy path. */
    void send_retained(session_base_t* to, std::span<const std::span<const std::byte>> head,
                       const graph::value_t& value, const graph::delivery_lane_t& lane,
                       std::uint32_t tenancy = 0);

    /** @brief One fresh slot with its handshake buffer, frame-ingress state, reassembler and
     *         facade. */
    mem::poly_ptr_t<session_base_t> make_session() override;

    /** @brief The slot's directed facade, its own `endpoint` member. */
    transport_t& endpoint_of(session_base_t& s) noexcept override;

    /** @brief Per-accept setup: clear the slot's handshake and frame buffers. Returns
     *         false — a WS session only carries frames PAST its `101`, which
     *         `on_readable` publishes (that ordering is deliberate, not drift). */
    bool on_accept(session_base_t& s, int fd) override;

    /** @brief Read and frame: the opening handshake while the slot is not yet open, then
     *         frame ingress (ADR-0087 §1) — each header first, each body straight into a
     *         segment drawn at its exact length from this server's receive source. */
    void on_readable(session_base_t& s, int fd) override;

    /** @brief Teardown: release the slot's buffers and reset its reassembler. */
    void on_slot_reset(session_base_t& s) override;

    /** @brief The opening handshake is not done, or a frame or a fragmented message is
     *         part-read (#2198). */
    [[nodiscard]] bool mid_frame(const session_base_t& s) const override;

    /** @brief Read the opening handshake; answer 101 and feed what was pipelined behind it
     *         to frame ingress once it is whole. False ⇒ teardown. */
    bool read_handshake(session_t& s, int fd);

    struct framing_t;  // this end of the RFC 6455 receive rules (defined in the .cpp)

    // The slot vector, the listen socket, the accept/poll/teardown machinery and the
    // peer query trio all live in slot_server_t (#871), and the bus FACET one tier
    // below it in stream_server_base_t (#1438); what stays here is the RFC 6455
    // packaging and its ingress bound.
    //
    // RX segment source for message reassembly (ADR-0042 §2) + the ingress bound and
    // its counters — the same four members tcp/quic/webtransport carry.
    mem::mem_backend_t* backend_;
    std::size_t max_frame_ = kMaxFrame;  // per-connection receive cap (:settings; 0 => kMaxFrame)
    // The PRE-AUTH handshake budget (#934): a separate bound from max_frame_ because it
    // guards a separate phase — bytes from a host that has authenticated nothing.
    std::size_t max_handshake_ = kMaxHandshakeBytes;
};

/**
 * @brief A WebSocket (RFC 6455) client transport_t — dials out to one peer.
 *
 * The mirror of ws_server_transport_t: a board that DIALS OUT to a ws:// peer
 * (device-to-device, or egress through a NAT). The constructor begins a nonblocking
 * TCP connect to @p host:@p port; once start_receiving() put the socket on the wait, its
 * readiness concludes the connect and runs the opening handshake from the client side
 * (an HTTP GET Upgrade with a fresh Sec-WebSocket-Key, then the 101's
 * Sec-WebSocket-Accept checked against ws::accept_key), with nothing blocking (#2304).
 * Per RFC 6455 §5.1 every client→server frame is MASKED (ws::encode_client_frame);
 * inbound server frames are unmasked and decode the same way the server's do. ok() says
 * the dial began; link_up() and the link-state notifier say the 101 opened it.
 */
class ws_client_transport_t final : public transport_t, private stream_endpoint_t {
   public:
    /**
     * @brief Begin a dial to @p host:@p port , never waiting (#2304).
     *
     * Begins a nonblocking TCP connect; ok() says it began. @ref start_receiving puts the
     * socket on the wait once the owner has installed its receivers (#1025, #2247); the
     * connect, the HTTP Upgrade request and the 101 check then run on readiness, and the link
     * reports up (@ref link_up, the link-state notifier) or down. A send before up is a
     * counted drop.
     *
     * @param host Dotted-quad IPv4 address of the peer (e.g. "127.0.0.1").
     * @param port TCP port of the peer (host byte order).
     * @param config The link's knobs (@ref ws_client_config_t): memory (receive seam and
     *             egress store), receive cap, fallback-thread stack, liveness
     *             window, handshake budget.
     */
    ws_client_transport_t(std::string_view host, std::uint16_t port,
                          const ws_client_config_t& config = {});

    /** @brief Stop waiting and close the socket. */
    ~ws_client_transport_t();

    /** @brief See @ref transport_t::shut_down. */
    void shut_down() override;

    ws_client_transport_t(const ws_client_transport_t&) = delete;
    ws_client_transport_t& operator=(const ws_client_transport_t&) = delete;

    /**
     * @brief Send @p frame as one client→server MASKED BINARY WebSocket message.
     *
     * Masks @p frame once (FIN=1, MASK=1, fresh per-frame key) into one frame drawn from
     * the link's egress source for this send (#2267), and writes it to the peer; the link
     * keeps no buffer between sends. No-op once the connection has been torn down.
     * Thread-safe (the socket write is guarded).
     *
     * @param frame A complete TLV's bytes.
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Gathered send: @p iov's spans as one MASKED BINARY message, gathered and masked
     *        in one pass (#2145) — never flattened into a temporary first.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Retained send: @p head then @p value as one MASKED BINARY message, waiting in
     *        @p lane's ring if it waits (ADR-0087 §2). A client frame is masked, so the payload
     *        is written once, gathered from @p head and the value's links and masked in the
     *        same pass (#2145); it is never flattened first.
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;

    /**
     * @brief Put the connection on the wait the constructor held back (#1025).
     *
     * The second phase of the two-phase bring-up: the socket is connected and handshaken,
     * the bytes the server pipelined behind its `101` are held, and NOTHING has been
     * decoded yet — so a sink installed before this call cannot have missed a frame. The
     * thread's first act is to drain what the handshake carried over.
     *
     * Idempotent (an armed client's thread is already running → no-op) and safe on a failed
     * handshake (`ok()` false → no-op, nothing to serve). A client that is never started never
     * receives, never answers a PING and never reports the link down; it is simply an open socket
     * until it is destroyed.
     */
    bool start_receiving() override;

    /** @brief True — WS reassembles fragmented messages into ropes (ADR-0053 §5):
     *         each message crosses the seam as a `rope_t`, one owning link per WS
     *         fragment (a single link for an unfragmented message), chained by
     *         reassembly, never memcpy'd flat. */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

    /** @brief The came-up predicate (#1059): the dial BEGAN (#2304; the 101 that opens it is
     *         @ref link_up). Answered at construction and never reverting. */
    [[nodiscard]] bool ok() const noexcept { return came_up_; }

    /** @brief Liveness (the @ref transport_t::link_up contract): true from the completed
     *         handshake until the recv loop's teardown — a peer CLOSE, a remote hangup, a
     *         fatal receive error or an RFC 6455 breach all clear it (relaxed atomic; the
     *         push twin is @ref set_link_state_notifier). A client that is never
     *         started never observes the wire and so never reports down (see
     *         @ref start_receiving). */
    [[nodiscard]] bool link_up() const noexcept override {
        return connected_.load(std::memory_order_relaxed);
    }

    /** @brief Stalls a server cost (#838, #2144): offers past a full STREAM lane whose turn
     *         moved nothing, each one a frame shed. Counted, never a verdict (#2899): a server
     *         that stopped reading is closed by @ref sweep. */
    [[nodiscard]] std::uint64_t stalled_tx() const noexcept {
        return stalled_tx_.load(std::memory_order_relaxed);
    }

    /** @brief The application's liveness check (#2198, @ref transport_t::sweep):
     *         a frame held on the wire, or a frame of the peer's begun and not finished
     *         (#2812), that moved no byte since @p deadline shuts the connection down,
     *         counted in @ref frozen_closed. */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override {
        return sweep_one(now, deadline);
    }

    /** @brief Connections the application's liveness check closed as frozen (#2198). */
    [[nodiscard]] std::size_t frozen_closed() const noexcept {
        return frozen_closed_.load(std::memory_order_relaxed);
    }

    /**
     * @brief This link's shed-frame counters (#932, #2482).
     *
     * `dropped_rx`: messages shed mid-reassembly because the RX backend was exhausted
     * (backpressure, ADR-0039 §4 / ADR-0042 §2), never an OOM. `malformed_rx`: RFC 6455
     * violations (an over-cap declared length or reassembled message, a §5.5 control breach,
     * an opening-handshake response past its budget, #934); each fails the connection.
     * `dropped_tx`: a frame the gather store refused, or no live connection to write to.
     */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        return drops_.snapshot();
    }

    /** @brief The cap actually honored: `min(max_frame, backend.max_segment_size())`. */
    [[nodiscard]] std::size_t effective_max_frame() const noexcept {
        return length_prefix_framer_t::effective_cap(*backend_, max_frame_);
    }

    /** @brief The pre-auth handshake budget actually honored — the server-side accessor's
     *         twin, same name, same tighten-only resolution (#934). */
    [[nodiscard]] std::size_t effective_max_handshake() const noexcept { return max_handshake_; }

   private:
    /** @brief The dial's first wait callback (#2304): the connect concluded, so the Upgrade
     *         request goes out and @ref on_answer reads the reply; a failed connect reports
     *         down. */
    static void on_dial(void* ctx, wait_source_t& self, std::uint8_t ready);
    /** @brief The dial's readable turns until the 101 (#2304): it opens the connection
     *         (served by @ref on_conn from the next turn) and reports up, or the link reports
     *         down. */
    static void on_answer(void* ctx, wait_source_t& self, std::uint8_t ready);
    /** @brief Write the RFC 6455 opening request on @p fd, keyed from @ref key_seed_ . */
    bool send_upgrade(int fd);
    /** @brief One read of the server's answer: 1 = a valid 101 (what followed it is left in
     *         @ref pipelined_), 0 = not all in yet, -1 = refused, closed or over budget. */
    int read_answer(int fd);
    /** @brief The dial failed before it opened (driving thread): off the wait, closed,
     *         reported down. */
    void fail_dial();
    /** @brief The connection's wait callback, seeded on its first turn with the bytes
     *         `handshake` found behind the 101 (`pipelined_`, released once fed): frame
     *         ingress (ADR-0087 §1, #2141) reads each frame's header first and its payload
     *         straight into a segment drawn at the exact length from `memory.rx`, with no
     *         stream buffer. */
    static void on_conn(void* ctx, wait_source_t& self, std::uint8_t ready);
    struct framing_t;               // this end of the RFC 6455 receive rules (defined in the .cpp)
    std::uint32_t next_mask_key();  // per-frame masking key (varied, not crypto)
    /** @brief The one send body: @p frame's spans as one masked message through the egress,
     *         gathered and masked in one pass, in @p lane. */
    void send_masked(std::span<const std::span<const std::byte>> frame,
                     const graph::delivery_lane_t& lane);

    // conn_fd_, drops_ and the egress (and their teardown discipline) live in
    // stream_endpoint_t.
    // 64-bit on purpose (#1697): the splitmix64 state behind the per-frame masking key. This
    // portable client is never compiled for a chip target (the ESP-IDF build uses its native
    // WS link), so its rv32 libatomic call is never linked there.
    std::atomic<std::uint64_t> mask_state_{0};
    // The RX seam + ingress bound + counters, identical to the server's (and to tcp's).
    mem::mem_backend_t* backend_;
    std::size_t max_frame_ = ws_server_transport_t::kMaxFrame;
    struct rx_t;  // the receive state across readiness turns (defined in the .cpp)
    /** @brief The receive state across readiness turns (ADR-0087 §1): the frame header in
     *         progress, fragment reassembly and frame ingress. Drawn from `memory.state` by
     *         @ref start_receiving, and defined in the .cpp, which alone includes the RFC 6455
     *         rules. */
    mem::poly_ptr_t<rx_t> rx_state_;
    /** @brief The pre-auth handshake budget (#934) — the server-side member's twin. */
    std::size_t max_handshake_ = ws_server_transport_t::kMaxHandshakeBytes;
    /** @brief The came-up fact `ok()` reports: the dial BEGAN (#2304). Written in the
     *         constructor, and cleared by a refused @ref start_receiving, before any thread
     *         this object owns exists, so a plain bool is race-free here. */
    bool came_up_ = false;
    /** @brief The socket while its connect and opening handshake are in flight, -1 once the
     *         101 opened it, the dial failed, or none began (#2304). Atomic: the driving
     *         thread takes it while the destructor's caller may not yet have joined. */
    std::atomic<int> dial_fd_{-1};
    /** @brief The seed of the `Sec-WebSocket-Key` the request carried, kept for the 101's
     *         check (#2304). The driving thread's alone. */
    std::uint64_t key_seed_ = 0;
    /** @brief The liveness flag `link_up()` reports (#1059): set with `came_up_`, cleared
     *         by the driving thread's teardown path. Written and read across threads —
     *         relaxed atomic (a hint, not a synchronisation point; deliberately no
     *         lock-free assertion — the rv32/no-A target). */
    std::atomic<bool> connected_{false};
    /**
     * @brief The bytes the server pipelined behind its `101`, parked between the handshake
     *        and @ref start_receiving (moved into the driving thread there, empty after).
     *
     * Written by the constructor; the driving thread `start_receiving` spawns takes it over
     * (`serve` feeds it to frame ingress and releases it before reading), and nothing else
     * touches it.
     * Drawn from the link's egress store (#1780).
     */
    mem::bytes_t pipelined_;
    std::size_t recv_stack_ = 0; /**< @brief The stack hint, held for `start_receiving`. */
    /** @brief `memory.stack`, held for `start_receiving` (#2288). */
    mem::block_source_t* stack_src_ = nullptr;
    /** @brief One-shot latch making @ref start_receiving idempotent — `start()` may be
     *         called at most once per endpoint. */
    std::atomic<bool> recv_started_{false};
};

}  // namespace tr::net
