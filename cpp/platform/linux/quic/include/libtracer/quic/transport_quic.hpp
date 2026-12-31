/**
 * @file
 * @brief The msquic-based QUIC transport (ADR-0043 Phase A), in the separate `libtracer_quic`
 *        module.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * transport_quic — the msquic-based QUIC transport_t (ADR-0043 Phase A), a
 * SEPARATE MODULE (the `libtracer_quic` library target): a host that talks QUIC
 * links it and registers quic_transport_factory on its transport_vertex_t; a
 * host that doesn't never compiles these sources — the core library itself has
 * no msquic reference, no feature macro, no `quic` builtin (open/closed: the
 * catalog is extended through register_transport_type, never modified). One
 * QUIC connection carries ONE bidirectional stream, and that stream carries the
 * SAME 4-byte u32-LE length-prefix framing as tcp_transport_t — the M6 framing
 * seam reused verbatim over a link that adds TLS 1.3, connection migration, and
 * no TCP head-of-line blocking. Per-flow streams and RFC 9221 datagram mode are
 * staged follow-ons (ADR-0043 §3). This header keeps msquic out of the public
 * include surface (pimpl) so including it never requires msquic headers.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "libtracer/common/length_prefix_framer.hpp"
#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/quic/tls_profile.hpp"

namespace tr::net {

/**
 * @brief DIAL-side TLS trust options for @ref quic_transport_t (ADR-0043 Phase A).
 *
 * QUIC is TLS 1.3 by construction, so the dialer must decide how to trust the
 * server certificate. Exactly one of the two knobs is used: a CA bundle to
 * verify against, or the DEV-ONLY escape hatch that skips verification (the
 * only way to reach a self-signed dev cert, which cannot chain to any CA).
 */
struct quic_dial_tls_t {
    std::string_view ca_file;        /**< @brief PEM CA bundle path to verify the server
                                                 certificate against (empty = the system
                                                 trust store). Borrowed for the
                                                 constructor call only (#1780). */
    bool insecure_no_verify = false; /**< @brief DEV ONLY: skip server certificate
                                                 validation entirely (self-signed
                                                 dev certs — tools/gen-dev-cert.sh).
                                                 Never enable in deployment. */
};

/**
 * @brief `quic_transport_t`'s knobs as one aggregate (#1593), after the address (and, on a
 *        dial, the TLS trust).
 */
struct quic_config_t {
    /**
     * @brief The link's memory (@ref link_memory_t). `rx`: each inbound frame is reassembled
     *        into a fresh exactly-`len`-byte segment from it (ADR-0042 §2); exhaustion is
     *        backpressure — the frame is drained, dropped, and `drop_stats().dropped_rx` ticks.
     */
    link_memory_t memory{};
    /** @brief Receive cap (`:settings max_frame`); 0 → `quic_transport_t::kMaxFrame`.
     *         Tighten-only (#1035). */
    std::size_t max_frame = 0;
};

/**
 * @brief The msquic QUIC transport_t (ADR-0043 Phase A) — length-prefix framing
 *        over ONE bidirectional stream on one connection.
 *
 * Every frame is sent as `u32-LE length ++ frame bytes` (identical to
 * tcp_transport_t, so the two wire framings are interchangeable above the
 * seam). msquic delivers received stream data in callback chunks; the transport
 * reassembles the prefix and exactly-`len` body bytes into ONE refcounted
 * segment drawn from the injected `mem_backend_t` (ADR-0042 §2), handed up
 * OWNING when a view receiver is installed. TX copies each frame ONCE into a
 * buffer from `config.memory.io` that msquic owns until its SEND_COMPLETE event (the msquic
 * buffer-lifetime contract) — the only library-held buffer, and only for the
 * duration of the in-flight send.
 */
class quic_transport_t final : public transport_t {
   public:
    /** @brief The largest frame the length prefix may announce — the shared
     *         length_prefix_framer_t::kDefaultMaxFrame (16 MiB) unless `:settings
     *         max_frame` tightens it. A larger prefix is malformed: counted via
     *         `drop_stats().malformed_rx` and the connection is shut down (a desynced
     *         stream cannot be trusted again). */
    static constexpr std::size_t kMaxFrame = length_prefix_framer_t::kDefaultMaxFrame;

    /**
     * @brief DIAL mode: start a connection to @p peer_host:@p peer_port. Returns at once;
     *        it never waits for the QUIC handshake (#2306).
     *
     * ok() says the handshake was started; on false no connection exists and the object is
     * inert. The link comes up on msquic's CONNECTED callback (@ref link_up), which also
     * opens the bidirectional frame stream; a send before that is dropped and counted in
     * `dropped_tx`, never queued (the down-link rule). A handshake that fails ends in the
     * link-state notifier's down, once; CONNECTED is its up. Receivers must still be installed
     * before the peer sends (the set_receiver contract).
     *
     * @param peer_host Peer hostname or dotted-quad IPv4 (e.g. "127.0.0.1").
     * @param peer_port Peer UDP port (host byte order).
     * @param tls       Server-certificate trust: a CA bundle, or the DEV-ONLY
     *                  no-verify flag (see @ref quic_dial_tls_t).
     * @param config    The link's knobs (@ref quic_config_t): memory, receive cap.
     */
    quic_transport_t(std::string_view peer_host, std::uint16_t peer_port, quic_dial_tls_t tls = {},
                     const quic_config_t& config = {});

    /**
     * @brief LISTEN mode: serve QUIC on @p bind_port with the PEM certificate
     *        at @p cert_file / private key at @p key_file, accepting ONE
     *        inbound peer at a time (the tcp_transport_t / ws_server_transport_t
     *        one-peer model; re-accepts after a peer departs).
     *
     * Use ok() to confirm the listener started (bad cert paths fail here); the
     * bound port (an ephemeral 0 request resolved) is observable via
     * local_port(). The peer opens the frame stream.
     *
     * @par Re-dialling a listener whose peer left (#3031)
     * The listener takes the next peer once the previous connection has closed. After a peer's
     * close msquic drains that connection for 15 ms or two round trips, whichever is longer. A
     * dial that arrives before then is refused: it ends like any failed handshake
     * (@ref dial_ended, one link-down), and the app dials again. The listener's own link-down
     * can fire before that wait ends, so it is not a sign that a dial will be taken.
     * A peer that vanishes without a close (killed, or cut off) keeps the slot: the idle timeout
     * is off, so the listener learns of it only when a frame it sent stays unacknowledged for
     * msquic's disconnect timeout (16 s by default). As it behaves today, a listener that only
     * receives never notices, and the slot stays taken until the app sends on the link.
     *
     * @param bind_port UDP port to listen on (host byte order; 0 → ephemeral).
     * @param cert_file PEM server-certificate path (tools/gen-dev-cert.sh
     *                  emits a self-signed dev pair).
     * @param key_file  PEM private-key path matching @p cert_file.
     * @param config    The link's knobs (@ref quic_config_t) — see the DIAL constructor.
     */
    quic_transport_t(std::uint16_t bind_port, std::string_view cert_file, std::string_view key_file,
                     const quic_config_t& config = {});

    /** @brief Shut the connection down, drain msquic callbacks, and release the
     *         msquic API (listener → stream → connection → registration order). */
    ~quic_transport_t();

    /** @brief See @ref transport_t::shut_down. */
    void shut_down() override;

    quic_transport_t(const quic_transport_t&) = delete;
    quic_transport_t& operator=(const quic_transport_t&) = delete;

    /**
     * @brief Send @p frame as one length-prefixed record on the frame stream.
     *
     * The prefix and frame bytes are copied ONCE into a single heap buffer
     * handed to msquic, which owns it until SEND_COMPLETE (the msquic
     * buffer-lifetime contract; the seam's spans are only borrowed for this
     * call, so the copy is unavoidable and minimal). No-op until a peer's
     * stream is up (and after teardown). Thread-safe.
     *
     * @param frame A complete TLV's bytes.
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Scatter-gather send: the prefix + every span as ONE record.
     *
     * ONE gather copy: msquic's StreamSend does take multiple QUIC_BUFFERs,
     * but it requires every buffer to stay alive until SEND_COMPLETE while the
     * seam's spans are only borrowed for this call — so the spans are gathered
     * once into the single owned send buffer (prefix first), exactly the copy
     * the single-span overload makes.
     *
     * @param iov The frame's spans (a rope's `to_iovec()`), concatenated on
     *            the wire as one length-prefixed frame.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /** @brief True — this transport honors @ref set_rope_receiver (ADR-0042). */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

    /** @brief The came-up predicate (#1059) — DIAL: the handshake was started (it
     *         completes, or fails, on msquic's callbacks); LISTEN: the listener is up on its
     *         port. Answered at construction and never reverting; liveness is @ref link_up. */
    [[nodiscard]] bool ok() const noexcept;

    /** @brief LISTEN mode: the actual bound UDP port (resolves an ephemeral 0). */
    [[nodiscard]] std::uint16_t local_port() const noexcept;

    /** @brief Liveness (the @ref transport_t::link_up contract), from the QUIC
     *         connection events: true from CONNECTED until the connection shuts
     *         down (peer/transport/idle). Relaxed atomic. */
    [[nodiscard]] bool link_up() const noexcept override;

    /** @brief DIAL: true once this dial's one connection has ended — its handshake failed
     *         or it came up and went down — so an owner tells a failed dial from a pending
     *         one (#2306). Set just before the link-down fire. LISTEN: always false. */
    [[nodiscard]] bool dial_ended() const noexcept;

    /**
     * @brief This link's shed-frame counters (#932, #2482).
     *
     * `dropped_rx`: frames dropped because the RX backend was exhausted (backpressure,
     * ADR-0039 §4 / ADR-0042 §2), drained off the stream, never an OOM. `malformed_rx`: length
     * prefixes announcing more than the frame cap; each shuts the connection down.
     * `dropped_tx`: a record over THIS CONNECTION's cap (`:settings max_frame`, resolved
     * tighten-only against @ref kMaxFrame, the number the peer measures the arriving prefix
     * by, #1409), no live peer stream to write to (dialing / torn down), or a `StreamSend`
     * msquic refused. H3 handshake material is not counted: it is not a frame.
     */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override;

   private:
    struct impl_t;  // all msquic types live in the .cpp (no msquic in public headers)
    /** @brief The endpoint, drawn from `config.memory.io` (default the net sub-pool); empty
     *         when that store refused it, which leaves the link inert (#1780). */
    mem::poly_ptr_t<impl_t> impl_;
};

/**
 * @brief The ready-to-register `quic` transport factory — how this module plugs
 *        into the transport catalog (the register_transport_type extension seam;
 *        the core has no `quic` builtin).
 *
 * Register at setup: `net.register_transport_type("quic", quic_transport_factory(profiles))`.
 * A subsequent `:children[]` SPEC whose config carries `kind = quic` then constructs
 * a @ref quic_transport_t from the parsed settings — DIAL: `addr` + `port`; LISTEN:
 * `port`. Both read two quic-PRIVATE config keys, parsed by the factory itself from the
 * raw config SETTINGS TLV so the shared `conn_settings_t` stays lean with only the
 * universal keys (the ADR-0043 §5 leanness ruling). Missing fields fail creation with
 * `TYPE_MISMATCH`; a socket that failed to come up fails with `TRANSPORT_DOWN` — the
 * TRANSIENT status, because the address resolved and it was the link that did not come
 * up (#929).
 *
 * **TLS material is app-owned.** A SPEC can arrive from any writer, so it never carries
 * a file path: the certificate, key and CA bundle come from @p profiles, the app's table
 * of @ref tls_profile_t. The SPEC can at most select one by name:
 *
 * - `tls` (NAME) — the profile this link uses. Absent selects the profile named `""`
 *   (the app's default), if the table has one. A name the table does not hold is
 *   refused with `TYPE_MISMATCH` before any file is opened.
 * - `insecure` (VALUE, u8; default 0) — `1` skips server-certificate validation
 *   entirely. DEV ONLY, and it requires the build capability
 *   @ref tr::graph::default_config_t::kAllowInsecureTls (default `false`): without it a
 *   SPEC carrying `insecure` = nonzero is REFUSED at creation with `PERMISSION_DENIED`
 *   and counted in `%quic_insecure_refusals()` (below), on either role. `insecure = 0` is
 *   accepted on every build.
 *
 * A LISTEN serves its profile's `cert_file`/`key_file`; with no profile, or one that
 * leaves either empty, creation answers `TYPE_MISMATCH`. **A SPEC-created dialer
 * verifies the server certificate (#918)**: against its profile's `ca_file`, or, when
 * there is no profile or it names no anchor, against the system trust store, and a
 * certificate that does not chain is REFUSED (creation answers `TRANSPORT_DOWN`).
 *
 * @param profiles   The app's TLS profiles (default: none — dials verify against the
 *                   system trust store, listens are refused). The factory keeps the
 *                   span, not a copy: the table and the strings it views must outlive
 *                   the factory and every transport it constructs.
 * @param rx_backend The ADR-0042 §2 receive-segment seam every constructed socket
 *                   draws its inbound frame segments from (default: the process
 *                   heap). Must outlive the constructed transports.
 * @return The factory functor for @ref transport_vertex_t::register_transport_type.
 */
[[nodiscard]] transport_factory_t quic_transport_factory(
    std::span<const tls_profile_t> profiles = {},
    mem::mem_backend_t* rx_backend = &mem::net_backend());

/**
 * @brief How many `quic` SPECs this process refused for carrying `insecure` = nonzero on a
 *        build without @ref tr::graph::default_config_t::kAllowInsecureTls.
 *
 * Process-wide and monotonic (a relaxed atomic, touched only on the refusal). Always `0` on
 * a build that binds the capability, where the key is honoured instead.
 */
[[nodiscard]] std::uint64_t quic_insecure_refusals() noexcept;

}  // namespace tr::net
