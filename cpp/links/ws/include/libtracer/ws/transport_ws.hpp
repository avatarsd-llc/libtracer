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
 * oversized or non-final control frame, §5.5/§7.1.7, closed with 1002) or a frame
 * declaring more than the injected receive cap (#872, closed with 1009, #3534); during the opening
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
 * SCOPE — both roles run on every target, ESP-IDF's lwIP sockets included (#2152, #2816):
 * given the node's wait module a link owns no task, and on lwIP the wait is a select() woken
 * by lwIP's own socket events, so every connection is read, answered and written on the
 * application's task. Their egress never passes lwIP's `sendmsg` a flag it refuses (#948).
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "libtracer/common/length_prefix_framer.hpp"
#include "libtracer/common/ws_seal.hpp"
#include "libtracer/core/link_id.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/http/ws_http.hpp"
#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::net {

namespace ws {
enum class opcode_t : std::uint8_t;  // libtracer/ws/ws.hpp, which only transport_ws.cpp includes
}  // namespace ws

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
 * Same shape and same rules as `tr::detail::probe_fail_hook_t::hook`: install it before the peer
 * that should trip it connects, and clear it before the test returns; consulted only when the build
 * binds `%tr::graph::default_config_t::kFaultInjection` (#1719).
 */
struct ws_peer_published_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() = nullptr;
};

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
 * @brief What a WebSocket server's admission hook (`ws_admission_seam_t`) does with an
 *        opening handshake (#2152).
 */
enum class ws_admission_t : std::uint8_t {
    /** @brief Refuse it: no 101, the connection closes. Counted in `peers_refused`. */
    REFUSE,
    /** @brief Admit it. With an auth hook (@ref ws_auth_seam_t) the session starts pending
     *         and must present its credential in-band; without one it is served at once. */
    ADMIT,
    /** @brief Admit it, and take the handshake as its authentication: no credential frame
     *         is asked for and the session is served at once. A dialer that presents a header
     *         cannot send an auth frame. Identical to @ref ADMIT with no auth hook. */
    ADMIT_AUTHENTICATED,
    /** @brief Refuse it after the upgrade: the 101 goes out, then a close frame with
     *         @ref ws_admission_seam_t::refusal_close_code, so a browser, whose `WebSocket`
     *         hides the HTTP status of a failed upgrade, reads why. Counted in
     *         `peers_refused`; the session is never served. */
    REFUSE_AFTER_UPGRADE,
};

/** @brief One admission hook answer (#3501): the verdict, and the identity the session is
 *         admitted under. */
struct ws_admission_result_t {
    /** @brief What to do; value-initialises to REFUSE, so a hook that forgets fails closed. */
    ws_admission_t verdict = ws_admission_t::REFUSE;
    /** @brief On a verdict that admits, the identity the session's frames reach the graph
     *         under (the `:acl` gates and a handler's `write_ctx_t::subject`), bound before
     *         the 101: the identity a header credential proved. It passes the check an
     *         ACCEPT's @ref ws_auth_result_t::subject passes, else the handshake is refused as
     *         by REFUSE, before any 101, and counted in `peers_refused`. That holds for
     *         @ref ws_admission_t::REFUSE_AFTER_UPGRADE too, which binds its subject like any
     *         admitting verdict: with one that fails the check no 101 and no
     *         @ref ws_admission_seam_t::refusal_close_code go out. A pending session's ACCEPT
     *         binds its own subject in its place. Empty: the session keeps its name as
     *         subject. The server copies it before the hook's next call and before it writes
     *         the 101, so it may be a slice of the request the hook was lent (a header's
     *         value), or must stay valid until the hook's next call
     *         (in its `ctx` or static storage, never on the hook's stack). */
    std::string_view subject;
    /** @brief The session's lasting name, as @ref ws_auth_result_t::name, when a verdict serves
     *         the session at its 101; a pending session takes one from its ACCEPT instead, and a
     *         sealed one (@ref ws_server_config_t::seal) never takes one. A name
     *         it may not have refuses the handshake as REFUSE does, before any 101. Read before
     *         the hook's next call, as @ref subject is. */
    [[no_unique_address]] graph::lasting_name_t name{};
};

/**
 * @brief A WebSocket server's admission hook (#2152): asked once per opening handshake,
 *        before the 101 is written, with the request's bytes.
 *
 * The bytes are the request line and headers through the blank line, lent for the call; the
 * hook parses what it needs (a cookie, a token header, the path). The socket descriptor is
 * the same key the auth hook later receives, so an embedder that admitted a socket
 * provisionally can recognise its session. Runs on the server's driving thread and must not
 * block. With no @ref fn every handshake is admitted (@ref ws_admission_t::ADMIT) under no
 * subject.
 */
struct ws_admission_seam_t {
    /** @brief The hook: @p fd is the session's socket, @p request the handshake's bytes. */
    using fn_t = ws_admission_result_t (*)(void* ctx, int fd, std::span<const std::byte> request);
    fn_t fn = nullptr;   /**< @brief The hook, or null to admit every handshake. */
    void* ctx = nullptr; /**< @brief Passed back to @ref fn. */
    /** @brief The close code @ref ws_admission_t::REFUSE_AFTER_UPGRADE sends (RFC 6455
     *         1013, "try again later", unless set). */
    std::uint16_t refusal_close_code = 1013;
    /** @brief The reason that close carries after its code, which a browser reads as
     *         `CloseEvent.reason` (a retry hint, for example). At most
     *         `ws_server_transport_t::kMaxCloseReason` (123) bytes of UTF-8: a longer one is
     *         cut there, at the last whole character. Empty: the code alone. Viewed, not
     *         copied: the bytes must outlive the server. */
    std::string_view refusal_close_reason{};
};

/** @brief What a WebSocket server's auth hook (`ws_auth_seam_t`) does with the pending
 *         session it was asked about. */
enum class ws_auth_verdict_t : std::uint8_t {
    ACCEPT,   /**< @brief Credential good: the session is served from its next frame on. */
    CONTINUE, /**< @brief Not done yet (a multi-message handshake): it stays pending, its
                           deadline unchanged. */
    REJECT    /**< @brief Credential bad: closed with `kCloseAuthFailed`. */
};

/** @brief One auth hook answer. The server reads and copies its spans only after the hook
 *         has returned, before it reads the session's next frame: they must stay valid until
 *         the hook's next call (in its `ctx` or static storage, never on the hook's stack). */
struct ws_auth_result_t {
    /** @brief What to do; value-initialises to REJECT, so a hook that forgets fails closed. */
    ws_auth_verdict_t verdict = ws_auth_verdict_t::REJECT;
    /** @brief Bytes sent back as one BINARY frame before the verdict takes effect, or
     *         empty: the next message of a handshake, or why a credential was refused. */
    std::span<const std::byte> reply;
    /** @brief On ACCEPT, the identity the session's frames reach the graph under (the
     *         `:acl` gates and a handler's `write_ctx_t::subject`). At most
     *         `ws_server_transport_t::kMaxSubjectChars` bytes and no control character (below
     *         0x20, or 0x7F), else the ACCEPT is answered as a REJECT. Empty: the session keeps its
     * name as subject. */
    std::string_view subject;
    /** @brief On ACCEPT, the lasting name of the session (RFC-0031 Amendment 1): the segment
     *         below the listener that its next connection gets again, so a `permanent`
     *         subscription toward it resumes. Empty: the session keeps `p<slot>~<gen>`.
     *
     * Whoever gets the name next gets the data that waits for it, so take it from what the
     * credential proved, never from what the client merely says. One that is not a legal
     * lasting name, or that a live session already has, closes this session as a REJECT does;
     * the older one is not touched. Ignored by a server without `ws_server_config_t::peer_named`,
     * and in a build whose `config_t::kLastingNames` is 0. */
    [[no_unique_address]] graph::lasting_name_t name{};
};

/**
 * @brief A WebSocket server's in-band authentication hook (#2152): every whole message of a
 *        pending session goes here, and nowhere else, until it answers ACCEPT.
 *
 * The browser `WebSocket` API cannot set request headers, so a browser sends its credential
 * as the first message after the 101. The payload is opaque to the server. A pending
 * session gets nothing else: its messages never reach the graph, it is absent from
 * `enumerate_peers`, `enumerate_peer_stats` and `peer_link`, a broadcast skips it, and no
 * arrival is announced for it. It is bounded three ways: its messages are held to
 * `config_t::kWsPendingMaxMessage` bytes, judged off the frame header before any buffer is
 * drawn; it holds one of `max_peers` slots; and the application's liveness check
 * (`sweep`) closes it with `kCloseAuthTimeout` once the first check that saw it falls below
 * the check's deadline, however much it sends.
 *
 * Runs on the server's driving thread, in-call, and must not block or destroy the server. With
 * no @ref fn an admitted session is served at its 101.
 */
struct ws_auth_seam_t {
    /** @brief The hook: @p fd is the session's socket (the admission hook's key),
     *         @p payload one whole message. */
    using fn_t = ws_auth_result_t (*)(void* ctx, int fd, std::span<const std::byte> payload);
    fn_t fn = nullptr;   /**< @brief The hook, or null to serve every admitted session. */
    void* ctx = nullptr; /**< @brief Passed back to @ref fn. */
};

namespace detail {

/** @brief An end's seal and its subprotocol, when the build carries the seam. */
template <bool On>
struct ws_seal_ref_t {
    ws_seal_t* seal = nullptr;   /**< @brief The seal; null on a plain end. */
    std::string_view protocol{}; /**< @brief The subprotocol it requires. */
    /** @brief The seal, or null. */
    [[nodiscard]] ws_seal_t* get() const noexcept { return seal; }
    /** @brief Take the seal a config names, and its subprotocol with it. */
    void set(ws_seal_t* s, std::string_view p) noexcept {
        seal = s;
        if (s != nullptr) protocol = p;
    }
};
/** @brief A build without the seam: no byte, and every branch on it folds. */
template <>
struct ws_seal_ref_t<false> {
    static constexpr std::string_view protocol{}; /**< @brief None. */
    /** @brief None. */
    [[nodiscard]] static ws_seal_t* get() noexcept { return nullptr; }
    /** @brief Nothing to take. */
    static constexpr void set(ws_seal_t*, std::string_view) noexcept {}
};
/** @brief A connection's @ref ws_seal_slot_t, when the build carries the seam. */
template <bool On>
struct ws_seal_state_t {
    ws_seal_slot_t kept{}; /**< @brief The slot. */
    /** @brief The slot. */
    [[nodiscard]] ws_seal_slot_t& slot() noexcept { return kept; }
    /** @brief The slot, read-only. */
    [[nodiscard]] const ws_seal_slot_t& slot() const noexcept { return kept; }
};
/** @brief A build without the seam: no byte per connection. */
template <>
struct ws_seal_state_t<false> {
    /** @brief None: named only where a seal is, so never reached. */
    [[nodiscard]] static ws_seal_slot_t& slot() noexcept { std::unreachable(); }
};

}  // namespace detail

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
    /**
     * @brief How many connections the server holds before it answers busy (#3199): served
     *        sessions, sessions owing their credential, and connections still sending their
     *        opening request alike. 0: no such limit.
     *
     * A connection whose request completes while it is not among the oldest `max_sockets`
     * connections the server holds is sent @ref busy_response and closed, counted in
     * `busy_refused`; no other connection is touched, and no admitted session ever is. Age
     * is the order of accept. Only the slots `max_peers` allows can hold such a connection
     * while its request arrives, so set it below `max_peers`: a connection past `max_peers`
     * is closed at accept, with no response, and at or above `max_peers` this limit never
     * acts.
     */
    std::uint16_t max_sockets = 0;
    /**
     * @brief What a connection refused at @ref max_sockets is sent before it is closed: the
     *        application's whole response, for example a `503` with its own headers and body.
     *        Empty: closed with no response. Must outlive the server.
     *
     * It is copied once per refused connection into one frame drawn from the link's `io`
     * source (@ref link_memory_t), so its practical limit is the smaller of 65,535 bytes and
     * that source's largest block. A longer one than 65,535 bytes leaves the server unbound
     * (`ok()` false); one the source cannot hold closes the connection with no response,
     * counted in `drop_stats().dropped_tx` as well. The request is read through its headers,
     * and what else the client has sent by then is read off and dropped before the close, so
     * the close is an orderly one if the client sends nothing more: a stack such as lwIP
     * answers a close with unread bytes with a reset, which can cost the client the response.
     * Bytes that arrive later are not waited for.
     *
     * A browser's `WebSocket` hides an HTTP answer and reports 1006. A build that binds
     * `config_t::kWsBusyUpgrade` (#3414) answers a refused request that is an upgrade with the
     * 101 and a CLOSE of 1013 instead, and this response goes to every other request alone.
     */
    std::span<const std::byte> busy_response{};
    /** @brief Expose the @ref bus_link_t facet (see @ref transport_t::bus): the browser-tabs
     *         server sets it so each tab gets its own return route. */
    bool peer_named = false;
    /** @brief Fallback-thread stack size in bytes, 0 = platform default. One thread multiplexes
     *         the listener and every peer. */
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
    /**
     * @brief PRE-AUTH request-size budget for the opening handshake in bytes (0 →
     *        `ws_server_transport_t::kMaxHandshakeBytes`). TIGHTEN-ONLY (`handshake_cap`):
     *        enforced BEFORE the append, so the byte that would exceed it is never copied;
     *        over budget ⇒ `malformed_rx` ticks and the link is closed (#934).
     */
    std::size_t max_handshake = 0;
    /** @brief Where a request that is not an upgrade goes (@ref ws_http_seam_t). */
    ws_http_seam_t http{};
    /** @brief Who may upgrade (@ref ws_admission_seam_t); unset admits every handshake. */
    ws_admission_seam_t admission{};
    /** @brief The in-band credential check (@ref ws_auth_seam_t); unset serves every
     *         admitted session at its 101. */
    ws_auth_seam_t auth{};
    /** @brief The binding that seals this server's messages (@ref ws_seal_t), read only in a
     *         build with `config_t::kWsSeal`; null: a plain server. A server given one serves
     *         nothing until its owner starts it, and never consults @ref auth. */
    ws_seal_t* seal = nullptr;
    /** @brief The subprotocol @ref seal requires, in lower case: a request that does not
     *         offer it is refused, and the 101 selects it. */
    std::string_view subprotocol{};
};

/**
 * @brief `ws_client_transport_t`'s knobs as one aggregate (#1593), after the peer address.
 */
struct ws_client_config_t {
    /**
     * @brief The link's memory (@ref link_memory_t). `rx`: the receive seam, as the server's;
     *        a single-frame message's block carries the RFC-0028 §6.9 ingress-loan reserve.
     *        `io`: the ADR-0079 EGRESS store (#873) the masked frames, the waiting frames'
     *        rings AND the base class's gather temporary draw from — one egress store per
     *        link; null means `mem::io_source()`. Both bound once, at construction.
     */
    link_memory_t memory{};
    /** @brief Receive cap (0 → `ws_server_transport_t::kMaxFrame`); tighten-only — see
     *         @ref ws_server_config_t::max_frame. */
    std::size_t max_frame = 0;
    /** @brief Fallback-thread stack size in bytes, 0 = platform default. */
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
    /**
     * @brief The DIAL half of the pre-auth handshake budget (#934), resolved through
     *        `ws_server_transport_t::handshake_cap` (0 → the default; tighten-only). It bounds
     *        the RESPONSE header block the dialled server may make this node accumulate.
     */
    std::size_t max_handshake = 0;
    /**
     * @brief The server's name, sent in the request's `Host` header with the port behind it
     *        (#2296). Empty: the address dialled. The link resolves no name; the address it
     *        dials is always the constructor's. It holds no port of its own, and an IPv6
     *        literal stands in its brackets. Read during construction only.
     */
    std::string_view server_name{};
    /** @brief The path the opening handshake requests, with its query if it has one (#2296).
     *         Empty: `/`. Read during construction only. */
    std::string_view path{};
    /** @brief The binding that seals this client's messages (@ref ws_seal_t), read only in a
     *         build with `config_t::kWsSeal`; null: a plain client. */
    ws_seal_t* seal = nullptr;
    /** @brief The subprotocol @ref seal requires: the request offers it, and a 101 that does
     *         not select it, or that carries any extension, fails the dial. */
    std::string_view subprotocol{};

    /** @brief The longest @ref server_name, and the longest @ref path. */
    static constexpr std::size_t kMaxRequestChars = 4096;

    /** @brief Whether @ref server_name and @ref path can go into a request line and header:
     *         at most @ref kMaxRequestChars of printable ASCII with no space, the name holding
     *         none of `/`, `?`, `#` and `@`, the path starting with `/` and holding no `#`. A
     *         client built with a config that fails this has not dialled (`ok()`
     *         false). */
    [[nodiscard]] bool request_ok() const noexcept;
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
 *
 * Not `final` only so that a sealed server (@ref ws_seal_t) can be one of these. Destroyed as the
 * class it is, never through this base.
 */
class ws_server_transport_t : public stream_server_base_t {
   public:
    /** @brief The configuration this link is built from. */
    using config_t = ws_server_config_t;
    /** @brief It accepts its connections. */
    static constexpr bool kDials = false;

    /** @brief The largest MESSAGE a peer may announce — the shared
     *         length_prefix_framer_t::kDefaultMaxFrame (16 MiB) unless `:settings max_frame`
     *         tightens it, and further bounded by the injected backend's real capacity.
     *
     * One WS message is one libtracer frame, so this is the same per-connection receive cap
     * tcp/quic/webtransport apply to their length prefix — it just reads off a WS frame
     * header instead. A frame claiming more, or a fragmented message whose fragments cost
     * more (each one's payload plus its segment and chain slot), is refused with a CLOSE of
     * 1009 and the connection is failed, RFC 6455 §7.1.7. Past `max_frame` it is malformed
     * (`drop_stats().malformed_rx`); within it but past what the backend can hold it is
     * backpressure (`drop_stats().dropped_rx`), as on every framed transport (#932). */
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
    void send(std::span<const std::byte> frame) final;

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
    void send(std::span<const std::span<const std::byte>> iov) final;

    /**
     * @brief Retained broadcast (RFC-0028 §6.9): @p head then @p value as one BINARY message
     *        to every open peer; a peer that has to wait holds one shared frame that keeps
     *        @p value by reference, in @p lane's ring (ADR-0087 §2).
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) final;

    /** @brief The retained broadcast for the link's epoch @p to carries
     *         (@ref transport_t::link_epoch), 0 for the one the call is made in: once its
     *         last session has departed, nobody takes it, counted. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                 const graph::value_t& value, const graph::delivery_lane_t& lane) final;
    /** @brief A forwarded frame broadcast for the link's epoch @p to, as the retained
     *         @ref send_to. */
    void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) final;
    /// @cond
    // The reply to one session keeps the base's; hidden from the API docs, which would list
    // the retained override twice.
    using stream_server_base_t::send_to;
    /// @endcond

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

    /** @brief Close code for a session whose credential the auth hook rejected (RFC 6455
     *         application range, after HTTP 401). Distinct from @ref kCloseAuthTimeout;
     *         "re-prompt" and "retry" call for different client behaviour. */
    static constexpr std::uint16_t kCloseAuthFailed = 4401;
    /** @brief Close code for a session still pending at its deadline (after HTTP 408). */
    static constexpr std::uint16_t kCloseAuthTimeout = 4408;
    /** @brief Close code for a session the application revoked with `close_peer` (after
     *         HTTP 403): the credential was fine, the access was withdrawn. */
    static constexpr std::uint16_t kCloseRevoked = 4403;
    /** @brief The longest subject a hook may bind (@ref ws_admission_result_t::subject,
     *         @ref ws_auth_result_t::subject). */
    static constexpr std::size_t kMaxSubjectChars = 127;
    /** @brief The longest close reason a close frame carries after its 2-byte code: a
     *         control frame's payload is at most 125 bytes (RFC 6455 §5.5). */
    static constexpr std::size_t kMaxCloseReason = 123;

    /** @brief The server's admission, authentication and close counters, summed over every
     *         session it has carried. */
    struct stats_t {
        /** @brief Connections refused (@ref slot_server_t::peers_refused): closed at accept
         *         because no slot was free (`max_peers`), or handshakes the admission hook
         *         refused, before or after the upgrade, or whose subject failed the check.
         *         A connection past `ws_server_config_t::max_sockets` is counted in
         *         @ref busy_refused instead. */
        std::uint32_t peers_refused = 0;
        /** @brief Connections refused past `ws_server_config_t::max_sockets` (#3199): sent
         *         the busy response, or closed with none when it is empty or the `io` source
         *         could not hold its frame, or, with `config_t::kWsBusyUpgrade`, upgraded and
         *         closed with 1013. */
        std::uint32_t busy_refused = 0;
        /** @brief Sessions the auth hook rejected, or whose ACCEPT bound an illegal subject. */
        std::uint32_t auth_rejected = 0;
        /** @brief Sessions the liveness check closed at the auth window, upgraded with no
         *         credential accepted (`kCloseAuthTimeout`). */
        std::uint32_t auth_expired = 0;
        /** @brief Connections the liveness check closed at the request window
         *         (`config_t::kWsRequestWindow`, #3199) before their opening request was
         *         whole, with no response. */
        std::uint32_t request_expired = 0;
        /** @brief Sessions closed, with 1009, for a frame or a fragmented message over the
         *         receive cap (#3534): a served session's `effective_max_frame()`, a pending
         *         one's `config_t::kWsPendingMaxMessage` as well. A frame that breaks the
         *         framing rules is not counted here (`drop_stats().malformed_rx` alone). */
        std::uint32_t rx_dropped_oversize = 0;
        /** @brief Frames sessions still held as they closed (#3154): a session's frames are
         *         never shed while it lives, its reads pause while its egress is busy, so
         *         only its close loses them. Each departed session's own count rides its
         *         departure notification. */
        std::uint32_t lost = 0;
        /** @brief Sessions closed because a failed write cut a frame mid-way. */
        std::uint32_t cut_frame = 0;
        /** @brief Sessions closed by a socket error on their read, with no frame cut. */
        std::uint32_t socket_error = 0;
    };
    /** @brief The @ref stats_t of this server; any thread. */
    [[nodiscard]] stats_t stats() const noexcept;

    /** @brief The identity @p peer's credential bound (@ref ws_admission_result_t::subject or
     *         @ref ws_auth_result_t::subject), or its name `p<slot>~<gen>` when none was
     *         bound. */
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char> scratch) const override;

   protected:
    /** @name What a sealed server (@ref ws_seal_t) does to its connections. */
    /** @{ */
    /** @brief Start serving: a server given a seal waits for its owner's constructor to end.
     *  @return False, with the listener closed, when the wait was refused. */
    bool serve_sealed(const ws_server_config_t& config);
    /** @brief Build one message of @p bytes that @p fill writes in place, a handshake's: any
     *         thread, and a lock of the seal may be held.
     *  @return The frame for @ref send_message , or null. */
    [[nodiscard]] egress_frame_t* make_message(std::size_t bytes, ws_fill_t fill);
    /** @brief Send the connection @p at the message @p f and release it; null is nothing to
     *         send. No lock of the seal is held. */
    void send_message(std::uint32_t at, egress_frame_t* f);
    /** @brief Send the connection @p at an empty frame, sealed as every other one when it is
     *         written. No lock of the seal is held. */
    void send_empty(std::uint32_t at);
    /** @brief The connection @p at proved itself: it may now deliver messages of @p bound
     *         bytes, and its pending window (`config_t::kWsAuthWindow`) counts anew (driving
     *         thread). */
    void prove(std::uint32_t at, std::uint32_t bound);
    /** @brief Serve the connection @p at under @p subject, announcing its arrival (driving
     *         thread). False when the subject could not be kept. */
    bool serve_as(std::uint32_t at, std::string_view subject);
    /** @brief Close the connection @p at, with the one close code a sealed end uses for every
     *         reason (any thread; no lock of the end or the seal held). */
    void close_sealed(std::uint32_t at);
    /** @brief Run @p fn on every connection's slot, under the server's peer lock, and close,
     *         as @ref close_sealed does, each one it answers true for (any thread). */
    void each_sealed(function_ref_t<bool(ws_seal_slot_t&)> fn);
    /** @} */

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
        friend class ws_server_transport_t;
        /** @brief The peer slot this sends to. The owning server is the slot's wait context
         *         (@ref slot_server_t::server_of), so the facade holds no pointer to it. */
        session_t* slot_ = nullptr;
    };

    friend class slot_server_t;  // send_delivery calls send_record

    /** @brief The one send body: frame @p parts as one BINARY message, then to every open
     *         peer (@p to null) or to @p to alone, in @p lane, keeping @p value if it waits. */
    void send_record(session_base_t* to, std::span<const std::span<const std::byte>> parts,
                     const graph::value_t* value, const graph::delivery_lane_t& lane,
                     std::uint32_t tenancy);

    /** @brief `send_record` for a server with a seal: one frame per receiver, sealed when it is
     *         written. */
    void send_sealed(ws_seal_t& seal, session_base_t* to,
                     std::span<const std::span<const std::byte>> parts,
                     const graph::delivery_lane_t& lane, std::uint32_t tenancy);
    /** @brief Send @p s the frame of @p parts , @p total bytes, sealed when it is written, for as
     *         long as @p word holds @p want. */
    void seal_to(session_t& s, std::span<const std::span<const std::byte>> parts, std::size_t total,
                 const graph::delivery_lane_t& lane, const std::atomic<std::uint32_t>& word,
                 std::uint32_t want);

    /** @brief The slot's directed facade, its own `endpoint` member. */
    transport_t& endpoint_of(session_base_t& s) noexcept override;

    /** @brief Per-accept setup: clear the slot's handshake and frame buffers. Returns
     *         false — a WS session only carries frames PAST its `101`, which
     *         `on_readable` publishes (that ordering is deliberate, not drift). */
    bool on_accept(session_base_t& s, int fd) override;

    /** @brief Read and frame: the opening handshake while the slot is not yet open, then
     *         frame ingress (ADR-0087 §1) — each header first, each body straight into a
     *         segment drawn at its exact length from this server's receive source — for as
     *         many frames as the pass's credit allows (#3154). */
    [[nodiscard]] read_end_t on_readable(session_base_t& s, int fd) override;

    /** @brief Teardown: release the slot's buffers and reset its reassembler. */
    void on_slot_reset(session_base_t& s) override;

    /** @brief The opening handshake is not done, or a frame or a fragmented message is
     *         part-read (#2198). */
    [[nodiscard]] bool mid_frame(const session_base_t& s) const override;

    /** @brief Read the opening handshake; answer 101 and feed what was pipelined behind it
     *         to frame ingress once it is whole. A CLOSED or FAILED end tears it down. */
    read_end_t read_handshake(session_t& s, int fd);
    /** @brief Past `max_sockets`, answer @p s , whose request is whole, with the busy response
     *         (or, with `config_t::kWsBusyUpgrade`, an upgrade with its 101 and a CLOSE of
     *         1013) and close it, counted in `busy_refused`.
     *  @return False, and nothing done, when @p s is among the oldest `max_sockets`. */
    bool answered_busy(session_t& s, int fd);
    void on_closing(session_base_t& s, bool expired) override;
    [[nodiscard]] session_counters_t* counters_of(session_base_t& s) const noexcept override;
    void on_closed(const egress_closed_t& lost, bool error) noexcept override;
    /** @brief Send @p s one control frame through its egress (any thread). */
    void control(session_t& s, ws::opcode_t op, std::span<const std::byte> payload);
    /** @brief Send @p s a CLOSE with @p code, then, when @p shut, shut its socket down once
     *         the CLOSE is out (`close_after_flush`): the driving thread's next pass tears
     *         it down. */
    void close_with(session_t& s, std::uint16_t code, bool shut = true,
                    std::string_view reason = {});
    /** @brief Give a session @p result's subject, and its lasting name when it is about to be
     *         served (@p serve); false, with neither, when it is not @p admitted or may not have
     *         that name. */
    template <class Result>
    [[nodiscard]] bool bind_identity(session_t& s, const Result& result, bool admitted, bool serve);
    /** @brief `open_session`, for one that may have its name: a session that a shut-down keeps
     *         closed gives the name back. */
    bool open_named(session_t& s, std::span<const std::byte> first, bool serve);
    /** @brief One whole message of a pending session, for the auth hook. */
    void authenticate(session_t& s, tr::view::rope_t message);

    struct framing_t;  // this end of the RFC 6455 receive rules (defined in the .cpp)

    // The slot vector, the listen socket, the accept/poll/teardown machinery and the
    // peer query trio all live in slot_server_t (#871), and the bus FACET one tier
    // below it in stream_server_base_t (#1438); what stays here is the RFC 6455
    // packaging and its ingress bound.
    //
    // RX segment source for message reassembly (ADR-0042 §2) + the ingress bound and
    // its counters — the same four members tcp/quic/webtransport carry.
    mem::mem_backend_t* backend_;
    // Both bounds are tighten-only, so 32 bits hold them (16 MiB and 16 KiB at most), and the
    // pair takes one word.
    std::uint32_t max_frame_ = kMaxFrame;  // per-connection receive cap (:settings; 0 => kMaxFrame)
    // The PRE-AUTH handshake budget (#934): a separate bound from max_frame_ because it
    // guards a separate phase — bytes from a host that has authenticated nothing.
    std::uint32_t max_handshake_ = kMaxHandshakeBytes;
    ws_http_seam_t http_{};           /**< @brief Where a request that is not an upgrade goes. */
    ws_admission_seam_t admission_{}; /**< @brief Who may upgrade. */
    ws_auth_seam_t auth_{};           /**< @brief The in-band credential check. */
    const std::byte* busy_ = nullptr; /**< @brief The busy response's bytes, or null. */
    std::atomic<std::uint32_t> rejected_{0}; /**< @brief @ref stats_t::auth_rejected. */
    std::atomic<std::uint32_t> expired_{0};  /**< @brief @ref stats_t::auth_expired. */
    std::atomic<std::uint32_t> unasked_{0};  /**< @brief @ref stats_t::request_expired. */
    std::atomic<std::uint32_t> busy_n_{0};   /**< @brief @ref stats_t::busy_refused. */
    std::atomic<std::uint32_t> oversize_{0}; /**< @brief @ref stats_t::rx_dropped_oversize. */
    std::atomic<std::uint32_t> lost_{0};     /**< @brief @ref stats_t::lost. */
    std::atomic<std::uint32_t> cut_{0};      /**< @brief @ref stats_t::cut_frame. */
    std::atomic<std::uint32_t> error_{0};    /**< @brief @ref stats_t::socket_error. */
    std::uint16_t max_sockets_ = 0; /**< @brief Connections held before busy; 0: no limit. */
    std::uint16_t busy_len_ = 0;    /**< @brief The busy response's length; 0: none. */
    /** @brief The seal, when the build carries the seam and the config named one. */
    [[no_unique_address]] detail::ws_seal_ref_t<kWsSeal> seal_{};
};

/**
 * @brief A WebSocket (RFC 6455) client transport_t — dials out to one peer.
 *
 * The mirror of ws_server_transport_t: a board that DIALS OUT to a ws:// peer
 * (device-to-device, or egress through a NAT). The constructor starts a nonblocking connect
 * to @p host:@p port and returns (#2857); once start_receiving() puts the socket on the
 * wait, the connect completes there, the HTTP GET Upgrade with a fresh Sec-WebSocket-Key
 * goes out as the connection's first frame, and the 101's Sec-WebSocket-Accept is verified
 * against ws::accept_key. Per RFC 6455 §5.1 every client→server frame is MASKED
 * (ws::encode_client_frame); inbound server frames are unmasked and decode the
 * same way the server's do. ok() says the dial started; link_up() rises with the 101.
 *
 * Not `final` only so that a sealed client (@ref ws_seal_t) can be one of these. Destroyed as the
 * class it is, never through this base.
 */
class ws_client_transport_t : public transport_t, protected stream_endpoint_t {
   public:
    /** @brief The configuration this link is built from. */
    using config_t = ws_client_config_t;
    /** @brief It dials its connection. */
    static constexpr bool kDials = true;

    /**
     * @brief Start dialing @p host:@p port; never waits (#2857).
     *
     * The constructor begins a nonblocking connect and returns; ok() says the dial started.
     * Once @ref start_receiving puts the socket on the wait, the connect completes there,
     * the Upgrade request goes out, and the server's 101 is read and verified: @ref link_up
     * rises with it, reported through the link-state notifier as an up. A connect that fails,
     * a reply that is not a valid 101 (or passes the handshake budget, counted in
     * `malformed_rx`), a server that closes first, and a dial the application's @ref sweep
     * abandons are each a link-down. A send before the 101 is a counted drop (`dropped_tx`).
     * The owner installs its receivers, then calls @ref start_receiving (#1025, #2247).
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
     * Masks @p frame once (FIN=1, MASK=1, fresh per-frame key) into one block drawn from the
     * link's egress source for this send (#2267), and writes it to the peer; the link keeps no
     * buffer between sends. A refused draw drops the whole frame, counted, before a byte of it
     * is written. No-op once the connection has been torn down.
     * Thread-safe (the socket write is guarded).
     *
     * @param frame A complete TLV's bytes.
     */
    void send(std::span<const std::byte> frame) final;

    /**
     * @brief Gathered send: @p iov's spans as one MASKED BINARY message, gathered and masked
     *        in one pass (#2145) — never flattened into a temporary first.
     */
    void send(std::span<const std::span<const std::byte>> iov) final;

    /**
     * @brief Retained send: @p head then @p value as one MASKED BINARY message, waiting in
     *        @p lane's ring if it waits (ADR-0087 §2). A client frame is masked, so the payload
     *        is written once, gathered from @p head and the value's links and masked in the
     *        same pass (#2145); it is never flattened first.
     *
     * On a build with a link I/O pool (`config_t::kLinkIoBytes`), a message wider than
     * `mem::kLinkIoBlockBytes` keeps @p value by reference and masks it through one such block
     * as the socket takes it (#3505): each byte is still masked once, whatever the number of
     * write turns, and the value's own bytes are only read.
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) final;

    /**
     * @brief Put the dialing socket on the wait the constructor held back (#1025).
     *
     * The second phase of the two-phase bring-up: the connect, the opening handshake and
     * every frame after it run on the wait from here, so a sink installed before this call
     * cannot have missed a frame.
     *
     * Idempotent (an armed client is already waiting → no-op) and safe on a dial that did
     * not start (`ok()` false → no-op, nothing to serve). A client that is never started never
     * connects, never receives and never reports the link down.
     */
    bool start_receiving() override;

    /** @brief True — WS reassembles fragmented messages into ropes (ADR-0053 §5):
     *         each message crosses the seam as a `rope_t`, one owning link per WS
     *         fragment (a single link for an unfragmented message), chained by
     *         reassembly, never memcpy'd flat. */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

    /** @brief The constructed predicate (#1059): the dial started (the address parsed, the
     *         connection state and the request were drawn, and the connect began). Answered at
     *         construction and never reverting; whether the connection is up is
     *         @ref link_up. */
    [[nodiscard]] bool ok() const noexcept {
        return phase_.load(std::memory_order_relaxed) != kNoDial;
    }

    /** @brief Liveness (the @ref transport_t::link_up contract): true from the verified
     *         101 until the teardown — a peer CLOSE, a remote hangup, a fatal receive error
     *         or an RFC 6455 breach all end it (the push twin is
     *         @ref set_link_state_notifier). See `stream_endpoint_t::peer_up`. */
    [[nodiscard]] bool link_up() const noexcept override { return peer_up(); }
    /** @brief The peer's room after a SAMPLE was shed for want of a block (#2252). */
    void set_room_notifier(room_fn_t fn) noexcept override {
        room_fn_.store(fn, std::memory_order_release);
    }

    /** @brief Stalls a server cost (#838, #2144): offers past a full STREAM lane whose turn
     *         moved nothing, each one a frame shed. Counted, never a verdict (#2899): a server
     *         that stopped reading is closed by @ref sweep. */
    [[nodiscard]] std::uint64_t stalled_tx() const noexcept {
        return stalled_tx_.load(std::memory_order_relaxed);
    }

    /** @brief The application's liveness check (#2198, @ref transport_t::sweep):
     *         a frame held on the wire, a frame of the peer's begun and not finished
     *         (#2812), or a dial not yet up — the connect or the 101 (#2857) — that moved no
     *         byte since @p deadline shuts the connection down, counted in
     *         @ref frozen_closed. An abandoned dial reports the link down from this call. */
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
     * `dropped_rx`: messages shed mid-reassembly because the RX backend was exhausted
     * (backpressure, ADR-0039 §4 / ADR-0042 §2), never an OOM. `malformed_rx`: RFC 6455
     * violations (an over-cap declared length or reassembled message, a §5.5 control breach,
     * an opening-handshake response past its budget, #934); each fails the connection.
     * `dropped_tx`: a frame the gather store refused, no live connection to write to, or a
     * send before the 101.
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

   protected:
    /** @name What a sealed client (@ref ws_seal_t) does to its connection. */
    /** @{ */
    /** @brief Build one message of @p bytes that @p fill writes in place, a handshake's: any
     *         thread, and a lock of the seal may be held.
     *  @return The frame for @ref send_message , or null. */
    [[nodiscard]] egress_frame_t* make_message(std::size_t bytes, ws_fill_t fill);
    /** @brief Send the message @p f and release it; null is nothing to
     *         send. No lock of the seal is held. */
    void send_message(std::uint32_t /*at*/, egress_frame_t* f);
    /** @brief Send an empty frame, sealed as every other one when it is
     *         written. No lock of the seal is held. */
    void send_empty(std::uint32_t /*at*/);
    /** @brief Close the connection, with the one close code a sealed end uses for every
     *         reason (any thread; no lock of the end or the seal held). False when a write in
     *         flight held its socket: ask again. */
    bool close_sealed();
    /** @brief The connection's slot, for a seal's calls that name none. */
    [[nodiscard]] ws_seal_slot_t& sealed_slot() noexcept { return seal_state_.slot(); }
    /** @brief The endpoint @p host : @p port in one word, packed as the UDP link's
     *         `peer_address` packs it: a seal's name for the peer it dials. */
    [[nodiscard]] static std::uint64_t packed_address(std::string_view host,
                                                      std::uint16_t port) noexcept;
    /** @brief @ref sealed_slot of a const link. */
    [[nodiscard]] const ws_seal_slot_t& sealed_slot() const noexcept { return seal_state_.slot(); }
    /** @} */

   private:
    /** @brief One readable turn of the opening handshake: collect the server's reply; once
     *         its header block is whole, verify the 101, end the dial up, and feed what came
     *         behind it to frame ingress. False ⇒ the dial failed. */
    bool read_upgrade(int fd);
    /** @brief The connection's wait callback: the dial's turns until the 101, then frame
     *         ingress (ADR-0087 §1, #2141), which reads each frame's header first and its
     *         payload straight into a segment drawn at the exact length from `memory.rx`, with
     *         no stream buffer. */
    static void on_conn(void* ctx, wait_source_t& self, std::uint8_t ready);
    struct framing_t;               // this end of the RFC 6455 receive rules (defined in the .cpp)
    std::uint32_t next_mask_key();  // per-frame masking key (varied, not crypto)
    /** @brief The one send body: @p frame's spans as one masked message through the egress,
     *         gathered and masked in one pass, in @p lane. @p value , when not null, is the
     *         published value whose links end @p frame : one too long for the link I/O pool's
     *         widest block is kept and masked as it is written (#3505). */
    void send_masked(std::span<const std::span<const std::byte>> frame,
                     const graph::delivery_lane_t& lane, const graph::value_t* value = nullptr);
    /** @brief Send the frame of @p parts , @p total bytes, sealed when it is written, for the
     *         connection of @p epoch . */
    void seal_to(std::span<const std::span<const std::byte>> parts, std::size_t total,
                 const graph::delivery_lane_t& lane, std::uint32_t epoch);

    // conn_fd_, drops_ and the egress (and their teardown discipline) live in
    // stream_endpoint_t.
    // The state behind the per-frame masking key: 32 bits, the width a chip target's atomics
    // take without a library call (#2816).
    std::atomic<std::uint32_t> mask_state_{0};
    // The RX seam + ingress bound + counters, identical to the server's (and to tcp's).
    mem::mem_backend_t* backend_;
    std::size_t max_frame_ = ws_server_transport_t::kMaxFrame;
    struct rx_t;  // the receive state across readiness turns (defined in the .cpp)
    /** @brief The connection state across readiness turns: the opening handshake's nonce and
     *         reply until the 101, then, in the same bytes, the frame header in progress and
     *         fragment reassembly; frame ingress throughout (ADR-0087 §1). Drawn from
     *         `memory.state` by the constructor, and defined in the .cpp, which alone includes
     *         the RFC 6455 rules. `phase_` names which half is live. */
    mem::poly_ptr_t<rx_t> rx_state_;
    /** @brief The pre-auth handshake budget (#934) — the server-side member's twin. */
    std::size_t max_handshake_ = ws_server_transport_t::kMaxHandshakeBytes;
    /** @brief `phase_`: no dial started (`ok()` false); the connection state, if drawn,
     *         holds the handshake half. */
    static constexpr std::uint8_t kNoDial = 0;
    /** @brief `phase_`: the dial started and the 101 is owed: the handshake half is live. */
    static constexpr std::uint8_t kHandshake = 1;
    /** @brief `phase_`: the 101 was verified: the frame half is live. */
    static constexpr std::uint8_t kOpen = 2;
    /** @brief Which half of `rx_state_` is live, and the dial-started fact `ok()` reports
     *         (#1059). Set by the constructor and a refused @ref start_receiving on the owner's
     *         thread, moved to `kOpen` by the driving thread at the 101 or by the destructor
     *         once that thread is gone. */
    std::atomic<std::uint8_t> phase_{kNoDial};
    std::size_t recv_stack_ = 0; /**< @brief The stack hint, held for `start_receiving`. */
    /** @brief `memory.stack`, held for `start_receiving` (#2288). */
    mem::block_source_t* stack_src_ = nullptr;
    /** @brief One-shot latch making @ref start_receiving idempotent — `start()` may be
     *         called at most once per endpoint. */
    std::atomic<bool> recv_started_{false};
    /** @brief The seal, when the build carries the seam and the config named one. */
    [[no_unique_address]] detail::ws_seal_ref_t<kWsSeal> seal_{};
    /** @brief Its state of the connection. */
    [[no_unique_address]] detail::ws_seal_state_t<kWsSeal> seal_state_{};
};

}  // namespace tr::net
