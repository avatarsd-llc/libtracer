/**
 * @file
 * @brief `esp_ws_client_link_t` — a libtracer WebSocket *client* `transport_t` on
 *        ESP-IDF's `tcp_transport`, framed by core's RFC 6455 receive rules (#2484).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The embedded-native counterpart to core's portable `ws_client_transport_t`
 * (core/src/transport_ws.cpp). That portable client opens its OWN ::socket, hand-
 * rolls the RFC 6455 opening handshake (`Sec-WebSocket-Key`/`-Accept`) and the
 * frame codec/masking over lwIP BSD sockets — which does not reliably complete on
 * ESP32 silicon (an lwIP/handshake interaction observed dropping board-to-board
 * dials; #948 found the cause, `sendmsg(MSG_NOSIGNAL)`, which lwIP rejects). This link
 * instead rides `esp_transport_tcp`: ESP-IDF's transport stack owns the socket, the dial
 * and every read go through it, and a frame is one non-blocking `send()` on its socket
 * (#2787). Since #2484 the link does
 * the rest itself on core's code: the opening handshake (the Upgrade request for the
 * configured `ws_path`, and the `101` + Sec-WebSocket-Accept check, `ws::upgrade_accepted`),
 * and the receive side, which reads raw bytes and frames them with core's
 * @ref ws_framing_t and @ref ws_assembler_t — the rules core's own WS links and the httpd
 * sibling use, so a fragment, a TEXT frame or an over-cap message gets one answer
 * everywhere. It used to ride `esp_transport_ws`, whose frame-state reads made this link
 * keep a private reassembly that grew its own receive bugs (#901, #2478). It is the client
 * mirror of @ref httpd_ws_link_t (the esp_http_server-backed *server* link) — the
 * same "platform link picked by which TU compiles, never an in-source #ifdef"
 * split as `twai_link_t` is for CAN. The portable `ws_client_transport_t` stays for
 * the linux virtual board (glibc sockets); the two are selected by the build.
 *
 * Since #947 the selection is EXCLUSIVE and nothing rests on `--gc-sections`: on a
 * chip target `core/src/transport_ws.cpp` is not compiled, so this link is the only
 * `ws` dialer there. Relying on the collector never worked anyway — the built-in
 * transport catalog REGISTERED the portable factory, which kept 46 of its symbols
 * reachable in a measured chip image. Excluding the TU is the fix, because on lwIP
 * the portable pair is not just unreachable but unusable: its scatter-gather egress
 * asks `sendmsg` for `MSG_NOSIGNAL`, `lwip_sendmsg` rejects it with `EOPNOTSUPP`,
 * and every data frame is dropped in silence (#948).
 *
 * It presents the same `transport_t` contract as `ws_client_transport_t`: one
 * inbound BINARY WebSocket message is one libtracer TLV, delivered borrowed
 * in-call to the router; `send()` emits one masked BINARY frame per libtracer
 * frame. Point-to-point (one dialed peer), so it is NOT a bus link
 * (`bus() == nullptr`) and delivers borrowed spans (`delivers_ropes() == false`)
 * unless the application names an owning receive source (#1661).
 * It drops into the node's construction site behind the request-plane admission
 * gate with the same `provide_link("ws-client", name, link)` + DIAL creator-endpoint
 * SPEC wiring `httpd_ws_link_t` uses for the listener.
 *
 * Threading (the review-critical part):
 *   - EVERY DIAL INPUT IS SETTLED BEFORE THE RECV THREAD EXISTS. The recv thread dials as
 *     soon as it exists, and it exists from @ref start_receiving on (see below), so this
 *     type has NO
 *     post-construction dial-configuration
 *     surface: host, port, `ws_path` and the handshake headers are all constructor
 *     arguments and all `const` thereafter — read by the recv thread, written by nobody.
 *     (The rx/tx SIZES are the same rule in a weaker spelling: fixed by the ctor and
 *     never resized. Each inbound frame's block is drawn per frame and each send's frame
 *     per send — see the cost note at the end of this comment — but no one may make their
 *     extent settable either.)
 *     It used to have one such surface — `set_handshake_headers()` assigned an
 *     unsynchronized `std::string` that `connect_once()` was already reading (#959). That
 *     assignment is concurrent with the read, so it is a data race: a reallocating
 *     assignment can hand `esp_transport_ws_set_config` a `cfg.headers` that is already
 *     freed. And nothing in the API decided which side won, so whether the FIRST dial
 *     carried the token was UNDEFINED — a dial without one is refused by a peer that gates
 *     admission, costing a `kReconnectBackoffMs` flap before the next dial, which is what
 *     made first-dial liveness nondeterministic by construction. (Which side actually wins
 *     is a scheduler property, not an API one. It was never measured on chip; on the host
 *     fake, a rebuilt pre-fix ordering had the write win 20 of 20 measured runs — on a
 *     reconstruction whose write-to-read window is NARROWER than the setter it stands in
 *     for, so read that rate as an upper bound; the scope note in
 *     `esp_ws_client_dial_test.cpp`'s file header says what it is and is not evidence for.
 *     So a tokenless first dial is what the old surface PERMITTED rather than an observed
 *     behaviour.) "Set it before the link first dials"
 *     was not a contract the API could express, only one it could ask for; a ctor argument
 *     makes it structural. A knob that must be applied before the thread starts belongs in
 *     the ctor, which is the same rule that made `recv_stack` reach the spawn
 *     (#900) rather than be discarded after the spawn.
 *   - THE PRE-SINK WINDOW IS CLOSED BY NOT DIALLING (ADR-0081, #1102). The receiver sink
 *     is installed by the owner AFTER construction (`provide_link` → the creating write →
 *     `fwd_router_t::add_child`), and our own connect is what provokes the peer's
 *     push-on-connect — so a link that dials from its ctor can deliver a message into an
 *     empty `receiver_slot_t`, a silent loss with no counter moving. So the recv thread is
 *     never spawned by the ctor, only by @ref start_receiving (#1606, #2249): nothing
 *     can arrive before the sink exists because nothing is connected, which is ADR-0081's
 *     "hold in the transport's native window" stated for a link whose window IS its
 *     connection — and an unarmed link holds no thread stack either. The latch is ONE-SHOT,
 *     deliberately: every re-dial happens on a link that was already armed, the router
 *     keeps the receiver installed across a `link_down`, so a latch that re-closed per
 *     connection would hold bytes against a sink that is already standing. The embedder
 *     that stages the link with `provide_link` MUST issue the creating write, or arm the
 *     link itself: a link that is never armed never dials.
 *   - A single recv thread (spawned by @ref start_receiving) owns the read side: it dials
 *     (with reconnect/backoff, see the next item), then loops `esp_transport_poll_read` +
 *     `esp_transport_read` — reading each frame's header into core's frame-ingress slot
 *     and its body DIRECTLY into a segment of its exact length (server→client frames are
 *     unmasked per RFC 6455 §5.1, so the read is the only pass), and delivers each message
 *     to the router SYNCHRONOUSLY on that thread, exactly as the raw client delivered on its
 *     recv thread. A PING is answered with a PONG and a CLOSE with a CLOSE, through the
 *     send path (#2265).
 *   - THE RECONNECT BACKOFF RUNS ON THE APPLICATION'S CLOCK (#2337). The link reads no clock
 *     and waits on no timeout to space its re-dials: after a failed dial, or a connection
 *     that delivered nothing, the recv thread parks until something ends the backoff. With
 *     @ref sweep called (by `transport_vertex_t::sweep` or by the application), the end is
 *     the app's `now` reaching `CONFIG_LIBTRACER_WS_CLIENT_RECONNECT_BACKOFF_MS` past the
 *     first call that found the backoff, so a node that drives this link passes `now` in
 *     milliseconds. A link whose application never calls @ref sweep re-dials on its next
 *     event instead: a `send()` while it is down ends the backoff. With neither, it stays
 *     parked and never spins; a receive-only link therefore wants @ref sweep driven. A
 *     connection that delivered and then died re-dials at once, as before.
 *   - `send()` may be called from ANY task (a subscription push on an io/timer
 *     thread, a reply on the recv thread itself). Writes are serialized by one small
 *     mutex, `write_m_`, held only for the write. The READ takes no lock (#2265): only
 *     the recv thread reads the TCP transport, a writer only writes it, and lwIP sockets
 *     are full-duplex. The write is prompt: one `send()` with `MSG_DONTWAIT` (#2787), so
 *     that mutex is never held across a wait. What a full peer window will not take stays
 *     on the wire for the next turn, and frames behind it wait in the egress rings or are
 *     shed, counted. The graph/router lock-stripes below are unchanged — this link adds no
 *     lock beyond that write serializer.
 *   - A TEARDOWN THAT LANDS MID-DIAL COSTS NO DIAL (#1058). `esp_transport_connect` takes
 *     no cancellation — that is IDF's documented signature, `(handle, host, port,
 *     timeout_ms)`, and there is no second entry point — so the dial cannot be stopped.
 *     What the destructor stops is CHARGING the destroying task for it: it CONDEMNS the
 *     in-flight dial under the dial slot's own mutex and DETACHES the recv thread instead
 *     of joining it, and the orphaned dial releases its own transport pair when the call
 *     finally resolves (success ⇒ close then destroy; failure ⇒ destroy). The worst-case
 *     teardown is therefore `kPollMs` — one recv-loop poll turn, since no write waits
 *     either (#2787) — where it used to be `kDialTimeoutMs` plus a write budget, and the
 *     mid-dial case specifically costs two uncontended mutex acquires instead of up to
 *     2500 ms.
 *     THE COST, stated because it is real: a condemned link's recv thread outlives the
 *     destructor by up to `kDialTimeoutMs`, holding the stack it was already given (no new
 *     thread is created, and the peak thread count per link is unchanged). N links
 *     destroyed inside one dial bound therefore retain N recv-thread stacks for the
 *     remainder of it. Admission is per-link and lives in the link's own slot, so no
 *     global gate exists that a condemned dial could make a fresh link wait behind.
 *   - Teardown is a BARRIER, not an assumption. @ref shut_down disarms the link
 *     (`stop_`) and wakes the recv thread's backoff; the recv thread's last `drop()`
 *     destroys the handles UNDER the same mutex a sender holds across its write; the
 *     destructor joins that thread (or detaches it, per the note above) and finally waits out
 *     every sender that had already ANNOUNCED itself on the in-flight tally — raised at
 *     the top of `send()`, before it queues on that mutex. Before #952 it destroyed the
 *     handles with that mutex held nowhere, on the false premise that the joined recv
 *     thread was the only handle user — so a sender queued behind a stalled write woke
 *     up owning a destroyed handle. The tally, not `send()`'s first instruction, is the
 *     covered boundary, and it is drawn there because no barrier inside an object can
 *     draw it earlier: a caller that has not reached the tally when the destructor reads
 *     it for the last time is NOT waited out — whether it is a `send()` that STARTS
 *     after the destructor returns, or one that entered `send()` and is still short of
 *     the tally (a few instructions). The embedder owns the link's lifetime against its
 *     own callers; this type bounds what happens once a caller is on the tally.
 *   - The handles themselves are published by `connected_`, not by the mutex: the recv
 *     thread rebuilds `tcp_` on every re-dial holding NO lock, and releases them
 *     with the `connected_` store. So a handle is only ever read behind an ACQUIRE that
 *     observed `true` — a check ahead of that gate races the rebuild, whatever lock it
 *     holds.
 *   - The DEPARTURE SEAM is reported (#957). The recv loop's "not connected" arm is
 *     downstream of all three sites that clear `connected_` — `drop()` (peer CLOSE, a
 *     poll error, a read error), `send()`'s failed/short-write arm, and @ref shut_down —
 *     so it fires `notify_down()` once per connection that was up, with no transport lock
 *     held, before it re-dials. A LOCAL teardown reports nothing (core's `stop_` rule,
 *     and the third of those three sites). It used to fire from nowhere, on
 *     the premise that a blip's subscriber edges should survive the reconnect; that
 *     premise only holds for a blip the far side also survives, and the link cannot tell
 *     one from a peer that rebooted and forgot every subscription it issued.
 *     So a reconnect is a NEW session to the routing plane: the router evicts this
 *     child's edges and both sides re-establish, instead of this node
 *     producing into a session that no longer exists.
 *   - The link also has to NOTICE a peer that vanishes without a FIN (#957). Nothing in
 *     the loop does: `esp_transport_poll_read` reports "no data" forever, so `link_up()`
 *     would answer true for a dead peer indefinitely on an idle link. Every dialed socket
 *     therefore gets `SO_KEEPALIVE` plus the idle/interval/count tunables ESP-IDF
 *     documents for `esp_http_server`'s own keepalive — the same three the server sibling
 *     applies to accepted sockets — so a vanished peer surfaces as an ordinary poll/read
 *     error within tens of seconds and takes the drop path above.
 *   - `send()` builds the whole frame in a block drawn from `memory.io` (#2265): the header,
 *     then the payload gathered and masked in ONE pass (RFC 6455 client rule), written as one
 *     non-blocking `send()` on the TCP parent's socket (#2787). A delivered frame may be shared
 * with the concurrent server link, so the caller's (const, possibly shared) bytes are only read. RX
 * is zero-copy; the one TX pass is the irreducible cost of client masking on shared bytes. IDF's
 * `_ws_write`, which masked in place, wrote header and payload separately and unmasked back, is no
 * longer on the path.
 *   - NO CALLBACK INTO THE EMBEDDER EVER RUNS UNDER `write_m_` or `st_m_`. Deliveries
 *     are made with both released; the counter bumps and @ref stats only touch this
 *     object's own fields. That is the invariant a host relies on when it holds its
 *     own lock across a `stats()` call — it keeps the lock order acyclic, so keep
 *     any future work under either mutex strictly local.
 *   - No counter rides the write serializer. `write_m_` is held across a transport
 *     write for up to `kWriteTimeoutMs`, so `stats()` under it would block for seconds
 *     on a stalled peer and recv delivery would queue behind slow sends. The drop
 *     counter and the connect-edge facts are relaxed atomics, touched only on a failure
 *     or a (re)connect. The per-message TRAFFIC counters exist only with
 *     `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` (#1663), and then live under their OWN
 *     mutex (`st_m_`), which is only ever held for a bump or a copy. With the option
 *     off (the default) there is no `st_m_` at all, and the success path takes no
 *     counter lock.
 *
 * NO per-frame heap, and NOTHING CONNECTION-SIZED HELD (#1606, #2484). There is no read
 * buffer: each inbound frame is received into a segment of its exact length, drawn from
 * `memory.rx` when the application named one and from `memory.state` otherwise, and
 * returned when the message has been delivered. A dial draws its handshake block from
 * `memory.state` and returns it once the connection's first bytes are framed; a failed
 * dial returns it and its transport on the failure path. So a link holds its dial slot,
 * this object, its recv thread and its transport, plus what the message in flight
 * occupies. Each send draws its frame from `memory.io` (#1661, #2265) and returns it when
 * the write is done; the global heap is never touched. One recv thread per dialed peer (each
 * blocks on its own connection), mirroring `ws_client_transport_t`.
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>

#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif

#include "esp_transport.h"
#include "libtracer/egress.hpp"
#include "libtracer/static_thread.hpp"
#include "libtracer/sync.hpp"
#include "libtracer/transport.hpp"
#include "libtracer_esp/fixed_array.hpp"
#include "libtracer_esp/link_stats.hpp"

namespace tr::net {

/**
 * @brief `esp_ws_client_link_t`'s knobs as one aggregate (#1593, RFC-0028 §8.2), after the
 *        peer address.
 *
 * Every member defaults to the historical default, so `esp_ws_client_config_t{}` is the
 * unconfigured link. Its @ref link_memory_t (#1661) is the server sibling's shape
 * (`httpd_ws_config_t::memory`): `rx` opts in to OWNING delivery from an application
 * source, and `io` is where the send side draws its storage.
 */
struct esp_ws_client_config_t {
    /** @brief The WS URI requested in the handshake (default "/ws", matching the
     *         `httpd_ws_link_t` server mount). Borrowed for the constructor call only: the
     *         link copies it into its dial slot, drawn from `memory.state` (#1880). */
    std::string_view ws_path = "/ws";
    /**
     * @brief Extra HTTP header lines appended to the opening-handshake request, each
     *        `Name: value\r\n`-terminated (emitted verbatim); empty adds none, so the
     *        request carries only the standard Upgrade lines. The
     *        client counterpart to `httpd_ws_link_t::set_admission_cb`: a board-to-board dial
     *        carries no browser session cookie, so a token header here is how a dialing node
     *        authenticates itself. A CONSTRUCTOR knob, not a setter, because the recv thread
     *        dials as soon as it exists (#959). Applied to the first dial and every re-dial.
     *        Borrowed for the constructor call only, like @ref ws_path (#1880).
     */
    std::string_view handshake_headers{};
    /**
     * @brief The receive cap, bytes: the largest frame payload, and the largest CHARGED cost
     *        of a fragmented message — its bytes plus @ref ws_assembler_t::kFragmentCost per
     *        fragment (#2484). Our control TLVs are small, so the default is modest.
     *
     * A cap, not a buffer: nothing of this size is held. A frame that announces more, or a
     * message whose fragments sum past it, closes the connection and is counted on
     * `drop_stats().malformed_rx` — core's answer to a peer that breaks the
     * agreed bound (RFC 6455 §7.1.7) — and the link re-dials.
     */
    std::size_t rx_bytes = 2048;
    /**
     * @brief Largest outbound payload a send admits (one frame). A larger outbound frame
     *        is DROPPED whole — counted on `stats().c.tx_drops` and LOGGED with both sizes
     *        (#959), since the same counter also moves when the peer is down; its cause reads
     *        `OVERSIZE` in its `dropped_tx_cause` noun (#2788).
     */
    std::size_t tx_bytes = 2048;
    /** @brief Recv-thread stack in bytes, HONORED (#900): the recv thread runs in-call
     *         delivery through the graph's on_write seam, the deep path. 0 = the platform
     *         pthread default.
     *
     *  libtracer uses at most 5,376 B of the calling task's stack on `recv_loop`, borrowed
     *  arm (`memory.rx` unset), and at most 6,720 B on the owning arm (`memory.rx` set):
     *  the worst static path on esp32c6, branch writes included, pinned by
     *  `tools/esp_stack_gate.py` (#2871, #2879, #2872, #3070, #3060). The platform's frames
     *  and an application handler's or subscriber's own frames are not counted in it. */
    std::size_t recv_stack = 0;
    /**
     * @brief The link's memory (@ref link_memory_t, #1661), as `httpd_ws_link_t` takes it.
     *
     * `rx` opts in to OWNING RX delivery: each inbound frame is received into a block drawn
     * from this source — with the RFC-0028 §6.9 ingress-loan reserve where the reserve is
     * free in the source's size class, so a terminus that shares it builds its record in the
     * block — and each message is delivered as a rope the sink may keep (a fragmented one as
     * the chain of its fragments). An exhausted source is backpressure: the message is
     * dropped and counted on `drop_stats().dropped_rx`, never satisfied from the heap. `nullptr`
     * (THIS kind's default) keeps borrowed delivery: each frame is received into a block from
     * `state` and handed up borrowed, and a fragmented message is flattened once into one.
     *
     * `io` is the send side's store: each send's masked frame (drawn per send and returned
     * when the write is done; a refusal drops the frame and counts it on `tx_drops`), the
     * egress rings frames wait in and the base class's gather temporary all draw from
     * it. With `nullptr` all three draw from the process net sub-pool (`mem::net_source()`,
     * the static arena on this target).
     *
     * `state` is the connection-state store (#1880): the dial slot (the copies of the host,
     * URI and handshake headers every dial reads), each dial's handshake block, and — on a
     * borrowed link — each inbound frame's block. The slot is drawn once, by the
     * constructor; a store that refuses it is a sizing bug, and the constructor aborts naming
     * it (`mem::exhausted_at_init`, ADR-0083). The handshake block is a runtime draw: a
     * refusal is backpressure — the fresh connection is closed and the attempt counts as a
     * failed dial. The store must outlive the link's recv thread: a dial condemned by the
     * destructor returns its slot when that dial resolves, up to `kDialTimeoutMs` after the
     * destructor has returned.
     *
     * What stays outside all three, because IDF offers no allocator hook for it: the TCP
     * transport each dial builds (`esp_transport_tcp_init`).
     */
    link_memory_t memory{.rx = nullptr};
};

/**
 * @brief A WebSocket (RFC 6455) *client* `transport_t` on ESP-IDF `esp_transport_tcp`
 *        — dials one peer and exposes it through the point-to-point `transport_t` seam.
 *
 * Public surface mirrors `ws_client_transport_t`: a chip node substitutes this type at
 * its dial construction site with no other change. Span delivery by default: each
 * frame is delivered borrowed and the router services it in-call, so nothing outlives
 * the callback (@ref delivers_ropes is false). Naming `memory.rx` switches it to owning
 * rope delivery from that source (#1661). Point-to-point, so @ref bus is nullptr.
 */
class esp_ws_client_link_t final : public transport_t {
   public:
    /**
     * @brief Whether this image counts and logs failed dials — the application's
     *        compile-time choice, `CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS` (#1662).
     *
     * Off by default. With it off, @ref stats_t has no dial fields, the link carries no
     * dial members, and a failed dial emits no log line: the library states nothing the
     * application did not ask for. With it on, @ref stats_t gains `dial_attempts` and
     * `dial_failures` (#1606 asks 1–2) and a failed dial logs one WARN, limited to one a
     * minute. A per-image switch rather than a per-link template policy: the saving is
     * a few bytes on a cold path, which does not pay for templating this class (#1662).
     * The header reads `sdkconfig.h` itself, so every translation unit that includes it
     * agrees on the layout.
     */
#ifdef CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS
    static constexpr bool kDialStats = true;
#else
    static constexpr bool kDialStats = false;
#endif

    /**
     * @brief Set up the link; @ref start_receiving spawns the recv thread, which dials
     *        `ws://<host>:<port><ws_path>` (#1102, #2249). Neither call blocks on the
     *        connection (the dial runs on the recv thread, with reconnect), so a
     *        slow/unreachable peer never stalls the caller — poll @ref ok for "the first dial
     * landed" and @ref link_up for "a connection is standing right now" (#1059).
     *
     * @param host     The peer's IPv4 dotted-quad or hostname (the graph plane's WS host),
     *                 copied into the dial slot.
     * @param port     The peer's TCP port (its :80 esp_http_server, for the /ws mount).
     * @param config   The link's knobs (@ref esp_ws_client_config_t): memory, URI, handshake
     *                 headers, buffer sizes, recv-thread stack.
     */
    explicit esp_ws_client_link_t(std::string_view host, std::uint16_t port,
                                  const esp_ws_client_config_t& config = {});

    /**
     * @brief Stop the recv thread, then close + destroy the esp_transport handles: the link's
     *        one join, run off every callback thread (asserted).
     *
     * @ref shut_down first, then the memory (#1606). Bounded and ordered (#952): the link is
     * disarmed first, the recv thread's
     * reconnect backoff is woken rather than waited out, the handles are destroyed
     * under the send serializer, and every sender that has ANNOUNCED itself on the
     * in-flight tally is waited out before this object's own members go. The tally is
     * raised at the top of `send()`, before it queues on that serializer — so what is
     * guaranteed is "a caller on the tally finishes first", NOT "a caller that has
     * entered `send()` finishes first": a caller between `send()`'s entry checks and
     * that raise is not waited out, exactly as a `send()` starting after this
     * destructor returns is not. Both are the embedder's lifetime problem; nothing
     * inside the object can close them.
     *
     * WORST CASE, derived: `kPollMs` — one recv-loop poll turn (how fast the recv thread
     * can observe `stop_`); a sender inside the transport is in one non-blocking `send()`
     * (#2787). The DIAL term is gone (#1058): a
     * teardown landing mid-dial condemns the in-flight dial and detaches the recv thread
     * rather than joining it, because `esp_transport_connect` takes no cancellation and
     * the only thing left to fix was who pays for it. What that buys is paid for by the
     * condemned link's recv thread outliving this destructor by up to `kDialTimeoutMs`,
     * holding the stack it already had; see the threading note at the top of this file.
     */
    ~esp_ws_client_link_t();

    esp_ws_client_link_t(const esp_ws_client_link_t&) = delete;
    esp_ws_client_link_t& operator=(const esp_ws_client_link_t&) = delete;

    /**
     * @brief Send @p frame as one masked BINARY WebSocket message to the peer. Drops
     *        (best-effort, like the UDP path) when not currently connected.
     *
     * The shared egress module (ADR-0087 §2): only ONE task writes at a time. A task that
     * finds a write in flight builds its masked frame once and leaves a reference in the
     * peer's ring for its lane (the control lane for this plain send; a vertex's own ring for
     * a delivery) and returns at once — the writing task sends it next. A full ring sheds by
     * the lane's arm and counts it in `tx_drops`. So no task ever waits on another task's
     * write (#1619).
     *
     * The writing task itself never waits (#2787): its write is one `send()` with
     * `MSG_DONTWAIT`. A peer whose TCP window has closed takes some of the frame or none;
     * the rest stays on the wire and leaves on the next turn (the next send, or the recv
     * thread's next poll turn), and frames sent meanwhile wait in their lane's ring or are
     * shed by its arm, counted in `tx_drops`. The connection stays up: only a transport error
     * the recv thread reads tears it down, and a peer that never reads again is the application's
     * frozen-peer check to close, on its own clock.
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Scatter-gather send (#1620 (a)): the same masked frame as @ref send, gathered
     *        straight from @p iov into one egress frame, on the control lane.
     *
     * The base default flattened the spans into an egress temporary and then handed that to
     * @ref send, which copied it again into the frame — two copies and two allocations per
     * gathered frame. A masked frame needs ONE private copy (masking writes the bytes),
     * and this is it.
     *
     * @param iov The frame's spans, concatenated as one message.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Retained send (RFC-0028 §6.9): @p head then @p value as one masked frame, waiting
     *        (when it has to) in @p lane's ring toward the peer (ADR-0087 §2).
     *
     * A client frame cannot be written from a shared block, because masking writes the
     * bytes, so the value is copied once into the frame, as @ref send copies its spans. What
     * this adds over the base lowering is the lane: a vertex's frames wait in that vertex's
     * ring, at the depth and arm it declared, never in the control lane.
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;
    using transport_t::send;
    using transport_t::send_on;

    /**
     * @brief Open this link's delivery gate: set the dial latch and spawn the recv thread,
     *        which makes the first dial (ADR-0081, #1102, #1606, #2249).
     *
     * The second phase of the two-phase bring-up the base contract describes
     * (`transport_t::start_receiving`): construct, install the sinks, then call this. An
     * unarmed link holds no thread stack; a no-op after @ref shut_down. Not
     * concurrent with @ref shut_down: the owner orders the two, as `transport_vertex_t` does.
     * IDEMPOTENT and SAFE ON A LINK THAT NEVER CONNECTED —
     * `transport_vertex_t::make_connection` arms every link unconditionally once the
     * receiver is installed, and on a link armed already this finds the latch set and does
     * nothing. ONE-SHOT: a reconnect never
     * re-closes the gate, because every re-dial happens on a link that was already armed
     * and the router keeps the receiver installed across a `link_down`.
     */
    bool start_receiving() override;

    /**
     * @brief Stop for good, short of being destroyed (the @ref transport_t::shut_down
     *        contract): disarm the link, shut its connection down, and wait for no thread.
     *
     * "Shut down now, free at collect()" (#2813): an owner that removes this link while a
     * forward may still be on its way into it calls this at removal. It stores the stop, shuts
     * the connection's socket down (the peer sees the close now), wakes the recv thread's
     * backoff and condemns a dial in flight, then returns: the link reports down, and a
     * `send()` after this is shed without touching a handle and without counting a drop. The
     * one wait is for `write_m_`, which a sender holds for one non-blocking `send()`. The recv
     * thread releases the connection and ends on its own, within one poll turn (`kPollMs`) or
     * once a delivery in flight returns; its stack stays held until the destructor, at the
     * graph's next `collect()`, joins the thread and frees it. IDEMPOTENT,
     * and safe to follow with the destructor.
     */
    void shut_down() override;

    /** @brief Span delivery by default: the router services each inbound frame in-call,
     *         so no frame outlives its callback. True when `memory.rx` named a source: each
     *         message is then an owning rope drawn from it (#1661). */
    [[nodiscard]] bool delivers_ropes() const override { return rx_backend_ != nullptr; }

    /** @brief Point-to-point link — no bus/peer-enumeration facet. */
    [[nodiscard]] bus_link_t* bus() override { return nullptr; }

    /**
     * @brief The CAME-UP predicate (#1059): true once an opening handshake has completed,
     *        and NEVER reverting — not liveness.
     *
     * The tree-wide contract `transport_t::link_up` states: `ok()` answers "did this link
     * ever come up" (the dial + RFC 6455 handshake landed), which for this link is settled
     * on the recv thread rather than in the constructor — it stays false until the first
     * dial lands (forever, on a link that is never armed), and
     * true from then on for the rest of the object's life. Liveness — "can it carry a frame
     * right now" — is @ref link_up, and after a peer death the two DIVERGE.
     *
     * It used to answer live state, which made this link the inverse of the ruling: two
     * liveness answers and no came-up answer (#1203). An embedder polling this for liveness
     * must move to @ref link_up; one gating on "the dial landed" is already correct.
     */
    [[nodiscard]] bool ok() const noexcept { return came_up_.load(std::memory_order_relaxed); }

    /**
     * @brief Liveness (the @ref transport_t::link_up contract): true while a handshaken
     *        connection is standing, cleared by every path that takes it down, and false
     *        for good once @ref shut_down has returned, even if a dial resolves after it.
     *
     * A POLL, not a notification — and bounded in staleness only by what the stack can
     * detect: a peer that vanishes without a FIN is noticed by the keepalive probes the
     * dial arms (#957), so this answers `true` for a dead peer for at most that window.
     * A layer that needs the transition rather than the state takes the departure seam
     * (`transport_t::set_link_state_notifier`), which this link fires on every death path.
     *
     * Relaxed, per the base contract: it is a hint, never a synchronisation point. The
     * handle-publication edge rides the SAME flag read with acquire (see `send()`), which
     * is a separate concern from this query and is not weakened by it.
     */
    [[nodiscard]] bool link_up() const noexcept override {
        return connected_.load(std::memory_order_relaxed);
    }

    /**
     * @brief The application's clock: ends the reconnect backoff once @p now has passed it
     *        (#2337).
     *
     * While the recv thread is backing off, the first call stamps the backoff's end at
     * @p now plus `CONFIG_LIBTRACER_WS_CLIENT_RECONNECT_BACKOFF_MS` and answers it; a call at
     * or past that stamp starts the next dial. While the link is down for any other reason (a
     * dial in flight, a dead connection not yet re-dialed), it answers one backoff after
     * @p now, so an application that sleeps until the answer comes back to stamp the next
     * backoff. A link that is up, unarmed or shut down answers 0. The backoff is read in
     * @p now's units, milliseconds.
     *
     * The first call also hands the spacing to the application for good: from then on a
     * `send()` no longer ends a backoff. This link has no per-peer progress window, so
     * @p deadline is unused.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override;

    /**
     * @brief One coherent snapshot of this link's passive counters plus the two
     *        dial facts only the link can know.
     *
     * `reconnects` counts COMPLETED handshakes since construction (the first dial
     * included), which is the only externally-observable signal that a transient
     * drop happened at all: @ref drop deliberately does NOT fire `notify_down`, so
     * the routing plane keeps the peer's subscriber edges across a blip and nothing
     * upstream ever sees the transition. That suppression is load-bearing and stays;
     * the counter is the observational replacement for it.
     *
     * `connect_ms` is the duration of the LAST successful `esp_transport_connect`,
     * i.e. the TCP connect plus the RFC 6455 opening handshake. It is an UPPER BOUND
     * on roughly two round-trips, sampled only at (re)dial — it can be days stale and
     * it is NOT an RTT measurement. A host surfacing it should label it "handshake".
     *
     * `c.rx_drops` is NOT a second tally: it is read straight from `drop_stats().dropped_rx`, so
     * this link has exactly one inbound-drop truth and both spellings always agree.
     *
     * `dial_attempts` / `dial_failures` make the failure arm visible (#1606 ask 1). They
     * exist only when @ref kDialStats is on, and then a failed dial also logs a WARN,
     * rate-limited to one per `kDialWarnIntervalUs`, naming the peer and the running
     * failure count. With it off, neither the fields nor the log line exist (#1662).
     */
    struct stats_t {
        link_counters_t c;            /**< @brief Traffic counters (see link_stats.hpp). */
        std::uint32_t reconnects = 0; /**< @brief Completed handshakes since construction. */
#ifdef CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS
        /** @brief Dial attempts since construction, successful or not (#1606). */
        std::uint32_t dial_attempts = 0;
        /** @brief Dial attempts that did NOT complete a handshake (#1606) — together with
         *         @ref dial_attempts, what tells "hammering an unreachable peer" apart from
         *         "never tried". */
        std::uint32_t dial_failures = 0;
#endif
        std::uint32_t connect_ms = 0; /**< @brief Last handshake duration, ms (0 = never). */
        /** @brief The most bytes that waited for the peer at once on this connection (#2464):
         *         the high-water mark of @ref tx_held_bytes, at most @ref tx_bytes, reset with
         *         `c` at each (re)connect. `c.tx_queue_peak` is the same mark in frames. */
        std::uint32_t tx_queue_peak_bytes = 0;
        bool up = false; /**< @brief @ref link_up at the instant of the snapshot — LIVENESS,
                          *          which is what this field always meant (#1203). */
    };

    /**
     * @brief Copy out @ref stats_t: relaxed loads, plus a brief hold of the traffic
     *        mutex when `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` is on.
     *
     * Callable from ANY task. It takes `st_m_` (when it exists) only for the traffic copy —
     * no syscall, no allocation, and it NEVER calls back into the embedder, which is what
     * lets a host hold its own lock across this call without introducing a cycle (a
     * downstream publisher holds its own dial mutex across this call). The fields are
     * read one by one, so a snapshot is not atomic across them; none of them is used to
     * check another.
     */
    [[nodiscard]] stats_t stats() const;

    /** @brief Effective RX cap, bytes — the ctor's `rx_bytes` (#2484). A message past it
     *         closes its connection (`drop_stats().malformed_rx`), so a node reporting those can
     * report the ceiling that produced them instead of quoting a constant (#1160). */
    [[nodiscard]] std::size_t rx_bytes() const noexcept { return rx_bytes_; }

    /** @brief Effective TX capacity, bytes — the ctor's `tx_bytes`, the largest payload a
     *         send admits. An outbound frame past it is dropped whole and charged to
     *         `stats().c.tx_drops` (#1160). */
    [[nodiscard]] std::size_t tx_bytes() const noexcept { return tx_bytes_; }

    /** @brief Bytes of the frames now waiting behind a write in flight (#2277). Never above
     *         @ref tx_bytes: a frame that would take the waiting total past it is dropped and
     *         charged to `stats().c.tx_drops`. The frame being written is not counted. */
    [[nodiscard]] std::size_t tx_held_bytes() const noexcept { return held_.held(); }

    /** @brief The injected owning-RX source (`memory.rx`), or null for borrowed delivery. */
    [[nodiscard]] mem::mem_backend_t* rx_backend() const noexcept { return rx_backend_; }

    /**
     * @brief The interface-level shed-frame snapshot (#932) — the subset of @ref stats_t a
     *        generic `transport_t*` holder can read, in the shape every kind answers.
     *
     * This link shipped the #932 contract's RICH half (@ref stats) without its GENERIC
     * half, so a consumer holding only a `transport_t&` lost every drop this link counts
     * the moment it swapped `httpd_ws_link_t` for this one — the exact asymmetry #932
     * exists to remove, recorded as finding 5 of #1503.
     *
     * A PROJECTION, never a second tally, on the rule this link already states for
     * `c.rx_drops`: every field here is READ from the counter that already owns the truth,
     * so the two spellings can never drift.
     *
     * `dropped_rx`: inbound MESSAGES the receiving source refused (a frame's block, a
     * fragment chain, or the flatten of a fragmented message for a span-only sink), each shed
     * whole while the connection lives and re-syncs at the next BINARY (receiver pays); the
     * same number as `stats().c.rx_drops`. A message over `rx_bytes` is NOT counted here, and
     * neither is a frame lost to a connection drop, nor a stray CONTINUATION, which core's
     * assembler drops as carrying no message.
     *
     * `malformed_rx`: frames that broke RFC 6455 or the receive cap, each of which closed its
     * connection (#2484): an announced length over `rx_bytes`, fragments whose charged cost
     * passed it, a control-frame breach (§5.5) or a reserved opcode (§5.2). The link re-dials
     * after each. Since the link frames its own stream it does classify a frame as
     * protocol-malformed.
     *
     * `dropped_tx`: every frame lost toward the peer since construction, the same number as
     * `stats().c.tx_drops`. It survives a reconnect (#2788), so the drops that preceded a
     * connection loss are still there after the re-dial.
     *
     * `dropped_tx_cause` (published by @ref kind_stats): why the last of them was lost (#2788).
     * `OVERSIZE`: past `tx_bytes`.
     * `LINK_DOWN`: no connection stood, or the frame still waited when it went down. `SHED`:
     * a full lane ring, the `tx_bytes` budget for waiting frames, or a refused `memory.io`
     * block. This link never reports `TRANSPORT_ERROR`: a failed write here means the
     * connection is gone, which reads `LINK_DOWN`. No write here waits (#2787), so there is no
     * write-timeout cause to report.
     */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        return drops_.snapshot();
    }

    /** @brief The `dropped_tx_cause` noun (RFC-0010 Amendment 6), which the router places
     *         right after the three nouns of @ref drop_stats; its codes are `drop_cause_t`'s. */
    void kind_stats(graph::stats_block_t& out) const noexcept override;

    /**
     * @name The `core/STYLE.md` §Introspection spellings of this link's two ceilings
     *
     * `rx_bytes()` and `tx_bytes()` report a CAPACITY while `link_counters_t::rx_bytes`
     * reports TRAFFIC — one word, two meanings, one of the naming collisions #1503's census
     * enumerated. `capacity` is the vocabulary's word for "the effective ceiling that
     * produced the refusal", which is exactly what these are, so these are the spellings
     * new code uses. The originals stay: they are shipped API, and #1160's pairing rule (a
     * readable ceiling beside every drop counter) is satisfied by either name.
     * @{
     */
    /** @brief Effective inbound message ceiling, bytes — the ceiling behind
     *         `drop_stats().malformed_rx`'s over-cap arm. */
    [[nodiscard]] std::size_t rx_capacity() const noexcept { return rx_bytes(); }
    /** @brief Effective outbound frame ceiling, bytes — the ceiling behind
     *         `drop_stats().dropped_tx`'s oversize arm. */
    [[nodiscard]] std::size_t tx_capacity() const noexcept { return tx_bytes(); }
    /** @} */

    /**
     * @brief The client's effective timing policy, milliseconds — every blocking bound
     *        this link rides, readable rather than buried in the .cpp (#1160).
     *
     * Three of the five are `LIBTRACER_WS_CLIENT_*` Kconfig knobs, per-IMAGE because they
     * are recv-loop cadence and re-dial policy with no per-link RAM behind them. The other
     * two are NOT knobs and must not become any: they are DERIVED from
     * `CONFIG_ESP_TASK_WDT_TIMEOUT_S`, which is the system's own statement of how long a
     * task may go unfed, and the derivation is what keeps one stalled peer inside a single
     * watchdog window. A second knob over them would let an embedder set a bound the
     * watchdog cannot survive, so the way to move them is to move the watchdog — which is
     * already a Kconfig option, one level up, where the invariant is stated once.
     */
    struct timing_t {
        int dial_timeout_ms = 0;      /**< @brief DERIVED: half the watchdog window. */
        int write_timeout_ms = 0;     /**< @brief DERIVED: the per-leg share of a quarter
                                       *          window, for the opening handshake's one
                                       *          write (its poll and its `send()`). A frame
                                       *          never waits (#2787). */
        int read_timeout_ms = 0;      /**< @brief Kconfig: read after a positive poll. */
        int poll_ms = 0;              /**< @brief Kconfig: one recv-loop poll turn. */
        int reconnect_backoff_ms = 0; /**< @brief Kconfig: spacing before a re-dial, on
                                       *          the app's `now` (@ref sweep, #2337). */
    };

    /** @brief The compiled-in @ref timing_t — a build property, so `static`. */
    [[nodiscard]] static timing_t timing() noexcept;

   private:
    /**
     * @brief The state ONE dial owns, in a heap slot that outlives the link (#1058).
     *
     * Defined in the .cpp — nothing outside it may name the type. It exists because a
     * teardown landing mid-dial no longer joins the dial: the recv thread is detached and
     * `esp_transport_connect` keeps running with the arguments it was handed, so those
     * arguments and the half-built transport pair cannot live in a member of an object
     * that is about to be destroyed. Allocated ONCE in the constructor and reused by every
     * dial (its string copies are `const` for the link's life), so this adds no per-dial
     * heap and the file's "NO per-frame heap" posture is unchanged.
     */
    struct dial_t;

    /** @brief The link's end of core's RFC 6455 receive rules (@ref ws_framing_t, #2484):
     *         its cap, counters, control replies and delivery. Defined in the .cpp; it lives
     *         on the recv thread's stack. */
    struct framing_end_t;

    /** @brief What one dial attempt ended as (#1058). */
    enum class dial_outcome_t {
        UP,       /**< @brief A handshake completed; the link is connected. */
        FAILED,   /**< @brief Not connected: no handshake, or one that landed after
                   *          @ref shut_down and was never published. The caller decides on a
                   *          backoff. */
        ORPHANED, /**< @brief The link was destroyed during this dial. The dial released
                   *          its own transport pair and the caller must touch NOTHING on
                   *          this object — it is gone. */
    };

    /** @brief The recv thread body: (re)connect, then poll+read+deliver until stopped. */
    void recv_loop();
    /** @brief The recv thread's entry: `recv_loop()` on the link @p self. */
    static void recv_entry(void* self);
    /** @brief One dial attempt: build the TCP transport, connect, do the opening handshake,
     *         apply the per-socket policy (Nagle off, keepalive probes), mark
     *         up — or release all of it on the failure path (#1606).
     *         @return which of the three outcomes it reached (@ref dial_outcome_t). */
    dial_outcome_t connect_once();
    /** @brief Close the connection and mark down; the next recv_loop turn reports the
     *         departure and re-dials. The report is NOT made here — this runs under the
     *         syscall serializer, and the notifier re-enters the routing plane. */
    void drop();
    /**
     * @brief The one send path: frame @p iov, then put it on the wire or in @p lane's ring
     *        through the egress module. Drops oversize frames, counted.
     *
     * @param op The frame's RFC 6455 opcode: BINARY (2) for a send, PONG or CLOSE for the
     *           recv thread's control replies, which ride the control lane (#2787).
     */
    void send_on(std::span<const std::span<const std::byte>> iov,
                 const graph::delivery_lane_t& lane, std::uint8_t op = 2);
    /** @brief The egress's write step, @ref write_locked from an offset. Defined in the .cpp. */
    struct resume_t;
    /**
     * @brief Write ONE record, or the rest of it, to the peer under the syscall serializer —
     *        the writer's step.
     *
     * Called by the egress writer-role holder (#1619): a sender, once for its own frame and
     * once per frame it drains, or the recv thread's turn. One `send()` with `MSG_DONTWAIT`
     * (#2787): it never waits. Leaves without touching a handle once `stop_` is set, fails
     * (a counted drop) toward a peer that is down or for the rest of a frame begun on a dead
     * connection, and holds what the socket did not take, error or not: the read side drops
     * a dead connection.
     *
     * @param f   A whole masked frame.
     * @param off Bytes of @p f already on the wire.
     * @return The bytes moved; held when the socket took less than the rest; failed when the
     *         peer is down.
     */
    tr::net::egress_step_t write_locked(const tr::net::egress_frame_t& f, std::size_t off);

    /**
     * @brief The dial slot (#1058) — drawn from `memory.state` in the ctor, shared with the
     *        recv thread, and the ONE piece of this object a condemned dial may still touch
     *        after the destructor has returned. It holds the link's only copy of the host,
     *        URI and handshake headers (#1880), written once by the ctor BEFORE the recv
     *        thread that reads them on every (re)dial exists (#959).
     *
     * `const` because the slot is never replaced: it is reused dial after dial, and its
     * mutex is a LEAF (never taken with `write_m_`, `st_m_` or `backoff_m_` held, and never
     * held across the connect). Exactly one party returns it: the destructor, or — when
     * @ref shut_down condemned a dial in flight — that dial, as it resolves.
     */
    dial_t* const dial_;

    /**
     * @brief The connection's TCP transport (owned), or null when none stands.
     *
     * Written ONLY by the recv thread (connect_once adopts it out of `dial_` when a handshake
     * lands, holding no lock; the recv loop releases it under `write_m_` when that connection
     * goes down) and PUBLISHED by the connected_ release store below; any other thread must
     * observe that store before it may read it. Null whenever no connection stands, which is
     * what makes a teardown that lands mid-dial find nothing to destroy: the transport being
     * built belongs to `dial_` until it resolves.
     */
    esp_transport_handle_t tcp_ = nullptr;
    /** @brief The owning-RX source (`memory.rx`, #1661), or null for borrowed delivery.
     *         Written once by the constructor, before the recv thread exists. */
    mem::mem_backend_t* const rx_backend_;
    /** @brief The store each send's frame is drawn from: `memory.io`, or the net sub-pool. */
    mem::block_source_t* const tx_src_;
    /** @brief The configured receive cap, `rx_bytes`. */
    const std::size_t rx_bytes_;
    /** @brief The configured write ceiling, `tx_bytes`: the largest payload @ref send admits. */
    const std::size_t tx_bytes_;
    /** @brief The recv thread's stack, kept for a spawn deferred to @ref start_receiving. */
    const std::size_t recv_stack_;
    /**
     * @brief The `tx_bytes` budget for frames that WAIT (#2277): a store over @ref tx_src_
     *        that refuses a draw which would take the waiting total past `tx_bytes`.
     *
     * A frame built to wait in a lane is drawn here, and the block's return gives its bytes
     * back, so the frames a stalled peer can pin never total more than `tx_bytes`. A frame
     * written at once from the sender's own call is drawn from @ref tx_src_ directly: it is
     * the write in flight, not a waiting one. Declared before @ref egress_, which returns
     * every waiting frame here when it closes the peer.
     *
     * It is also where the queue's high-water marks are kept (#2464): every waiting frame is
     * one draw here, so the frame and byte peaks are raised on the draw, by the same
     * compare-and-swap discipline as the budget, with no lock and no clock.
     */
    class held_budget_t final : public mem::block_source_t {
       public:
        held_budget_t(mem::block_source_t& inner, std::size_t budget) noexcept
            : block_source_t("ws-client-held"), inner_(&inner), budget_(budget) {}
        [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
            std::size_t had = held_.load(std::memory_order_relaxed);
            do {
                if (bytes > budget_ - had) return nullptr;  // had <= budget_ always
            } while (!held_.compare_exchange_weak(had, had + bytes, std::memory_order_relaxed));
            void* const p = inner_->try_alloc(bytes, align);
            if (p == nullptr) {
                held_.fetch_sub(bytes, std::memory_order_relaxed);
                return nullptr;
            }
            raise(peak_bytes_, static_cast<std::uint32_t>(had + bytes));
            raise(peak_frames_, frames_.fetch_add(1, std::memory_order_relaxed) + 1);
            return p;
        }
        void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
            inner_->release(p, bytes, align);
            frames_.fetch_sub(1, std::memory_order_relaxed);
            held_.fetch_sub(bytes, std::memory_order_relaxed);
        }
        [[nodiscard]] std::size_t held() const noexcept {
            return held_.load(std::memory_order_relaxed);
        }
        /** @brief The most frames waiting at once since the last @ref restart_peaks. */
        [[nodiscard]] std::uint32_t peak_frames() const noexcept {
            return peak_frames_.load(std::memory_order_relaxed);
        }
        /** @brief The most bytes waiting at once since the last @ref restart_peaks. */
        [[nodiscard]] std::uint32_t peak_bytes() const noexcept {
            return peak_bytes_.load(std::memory_order_relaxed);
        }
        /** @brief Start a connection's peaks from what is waiting now (the connect edge). */
        void restart_peaks() noexcept {
            peak_frames_.store(frames_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            peak_bytes_.store(static_cast<std::uint32_t>(held()), std::memory_order_relaxed);
        }

       private:
        /** @brief Raise @p peak to @p now unless a racing draw already put it higher. */
        static void raise(std::atomic<std::uint32_t>& peak, std::uint32_t now) noexcept {
            std::uint32_t seen = peak.load(std::memory_order_relaxed);
            while (now > seen &&
                   !peak.compare_exchange_weak(seen, now, std::memory_order_relaxed)) {
            }
        }
        mem::block_source_t* const inner_;
        const std::size_t budget_;
        std::atomic<std::size_t> held_{0};
        std::atomic<std::uint32_t> frames_{0};      /**< @brief Frames drawn and not returned. */
        std::atomic<std::uint32_t> peak_frames_{0}; /**< @brief @ref peak_frames. */
        std::atomic<std::uint32_t> peak_bytes_{0};  /**< @brief @ref peak_bytes. */
    };
    held_budget_t held_;
    /** @brief The shared egress module (ADR-0087 §2, #1619): the writer role, and the rings
     *         frames wait in while a write is in flight or cut short, drawn from @ref tx_src_.
     *         No stalled write tears the connection down: liveness is the read side's and the
     *         application's frozen-peer check (#2787). */
    tr::net::egress_t egress_;
    /** @brief The one peer's egress state, opened by the constructor and closed by the
     *         destructor once every sender has left. */
    tr::net::egress_peer_t peer_;

    // Serializes the esp_transport read/write SYSCALLS (the write is bounded). It does
    // NOT cover the re-dial's rebuild of the handles above — assuming it did is the
    // premise the pre-#952 destructor was written on.
    tr::mutex_t write_m_;
    /** @brief Senders that have RAISED this tally and not yet returned from @ref send.
     *         Raised BEFORE the sender queues on `write_m_`, so the destructor's drain
     *         covers exactly the callers that could already be parked on that mutex —
     *         and, by the same token, no earlier than the raise itself (#952). The
     *         destructor sets the top bit and waits on this word; the last sender out under
     *         that bit wakes it, so the drain reads no clock (#2338). */
    std::atomic<std::uint32_t> senders_{0};
    /** @brief Guards the recv thread's parked wait — the reconnect backoff — and the three
     *         fields below, which say when it ends. A leaf: never taken with `write_m_` held,
     *         and nothing is taken under it. */
    tr::mutex_t backoff_m_;
    /** @brief Signalled when the backoff ends: by @ref sweep, by a `send()` on an
     *         unclocked link, and by @ref shut_down. The wait has no timeout (#2337). */
    tr::condvar_t backoff_cv_;
    /** @brief The recv thread is parked in the backoff; cleared by whatever ends it. */
    bool backing_off_ = false;
    /** @brief @ref sweep has run: the app's `now`, not a `send()`, ends the backoff. */
    bool clocked_ = false;
    /** @brief The app's `now` at which the backoff ends; 0 = not stamped yet. */
    std::uint64_t retry_at_ = 0;
#ifdef CONFIG_LIBTRACER_LINK_TRAFFIC_STATS
    /**
     * @brief The per-message TRAFFIC half of @ref link_counters_t (#1663), kept only when
     *        the application asked for it — see link_stats.hpp.
     */
    struct traffic_t {
        std::uint32_t rx_frames = 0; /**< @brief Messages delivered inbound. */
        std::uint32_t rx_bytes = 0;  /**< @brief Payload bytes delivered inbound. */
        std::uint32_t tx_frames = 0; /**< @brief Messages written outbound. */
        std::uint32_t tx_bytes =
            0; /**< @brief Payload bytes written outbound, control replies included. */
        std::int64_t last_rx_us = -1; /**< @brief Last delivered message; -1 = never. */
    };
    /**
     * @brief Guards @ref traffic_ below, and NOTHING else. Exists only with
     *        `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` (#1663).
     *
     * Deliberately not `write_m_`: that one serializes the socket calls, so counters
     * riding it would queue @ref stats behind them — and a host that holds its own mutex
     * across `stats()` would drag that lock into the queue too. This mutex is only ever taken for a
     * bump or the snapshot copy, so it is uncontended and syscall-free from any task. Nesting is
     * always `write_m_ -> st_m_`, never the reverse. `mutable` for the const snapshot.
     */
    mutable tr::mutex_t st_m_;
    /** @brief Per-connection traffic counters — st_m_. Reset at every handshake. */
    traffic_t traffic_;
#endif
    /** @brief `esp_timer_get_time()` when the current connection came up; -1 = never.
     *         Written by the recv thread at the handshake. A 64-bit atomic is not lock-free
     *         on RV32, which is fine here: it is touched once per connect and once per
     *         @ref stats, never per frame. */
    std::atomic<std::int64_t> connected_at_us_{-1};
    /** @brief Completed handshakes since construction; recv thread writes. */
    std::atomic<std::uint32_t> reconnects_{0};
    /** @brief Last successful dial's handshake duration in ms; recv thread writes. */
    std::atomic<std::uint32_t> connect_ms_{0};
#ifdef CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS
    /** @brief Dial attempts since construction; recv thread writes (#1606). */
    std::atomic<std::uint32_t> dial_attempts_{0};
    /** @brief Dial attempts that completed no handshake; recv thread writes (#1606). */
    std::atomic<std::uint32_t> dial_failures_{0};
    /** @brief `esp_timer_get_time()` of the last failed-dial WARN, for its rate limit; recv
     *         thread only. */
    std::int64_t last_dial_warn_us_ = 0;
#endif
    /** @brief Liveness — what @ref link_up reports, and the handles' publication flag.
     *         Set by `connect_once()`, cleared by `drop()`, by `send()`'s failed/short-write
     *         arm and by @ref shut_down. */
    std::atomic<bool> connected_{false};
    /** @brief The came-up fact — what @ref ok reports (#1059). Set with `connected_` on
     *         every completed handshake and NEVER cleared, so it latches the first one.
     *         Atomic (relaxed) rather than a plain `bool` because unlike core's portable
     *         client this link's first dial runs on the recv thread, so the write is
     *         cross-thread; it is a hint, not a synchronisation point. */
    std::atomic<bool> came_up_{false};
    std::atomic<bool> stop_{false};
    /** @brief The ONE-SHOT dial latch (ADR-0081, #1102): set by @ref start_receiving when it
     *         spawns the recv thread, and never cleared —
     *         every re-dial happens on a link that was already armed, so reconnects are not
     *         re-gated. */
    std::atomic<bool> armed_{false};
    /** @brief @ref shut_down condemned a dial in flight, so that dial — not the destructor
     *         — returns the dial slot. Owner thread only. */
    bool dial_orphaned_ = false;
    /** @brief The socket took only part of the last frame written on THIS connection (#2787):
     *         its rest may follow. Cleared when a connection is released, so the rest of a
     *         frame begun on a dead one is refused. Guarded by `write_m_`; it sits in the
     *         padding after the flag above. */
    bool cut_ = false;
    /** @brief The link's shed-frame counters (#2482), read through @ref drop_stats:
     *         `dropped_rx` (a refused segment) and `malformed_rx` (a frame that closed its
     *         connection), written by the recv thread; `dropped_tx` and its last cause, written
     *         on a drop by any sending task (#2788). Relaxed, and never reset: they outlive
     *         every connection. */
    drop_tally_t<drop_classes_t{.dropped_tx_cause = true}> drops_;
    /** @brief The recv thread: a static task drawn from `tr::mem::default_root()` (#2288),
     *         never the link's own source, because @ref shut_down may DETACH it mid-dial and
     *         a detached thread's block is released only after this link is gone. */
    static_thread_t recv_thread_;
};

}  // namespace tr::net
