/**
 * @file
 * @brief `httpd_ws_link_t` — a libtracer WebSocket server `transport_t` backed by
 *        ESP-IDF's native `esp_http_server` WebSocket support.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The embedded-native counterpart to core's raw-socket `ws_server_transport_t`
 * (core/src/transport_ws.cpp). That portable server opens its OWN
 * ::socket/::listen/::accept, hand-rolls the RFC 6455 handshake + frame codec +
 * fragment reassembly, and runs a dedicated poll thread — ~16 KB of flash and an
 * extra task on a chip that ALREADY links `esp_http_server` (the SPA is served
 * from it on :80). This link instead rides `esp_http_server`: it EITHER stands up
 * its own instance on the node's WS port (the port-binding ctor) OR adopts the
 * firmware's already-running :80 SPA server and registers its WS URI on it (the
 * external-handle ctor — no second server), letting the tested platform stack own
 * the listen socket, the handshake, the masking/framing and the recv task — the
 * same "platform link" split as `twai_link_t` is for CAN. The portable
 * `ws_server_transport_t` stays for the linux virtual board, which has no
 * `esp_http_server` (it uses glibc sockets); the two are picked by which TU the
 * build compiles, never an in-source `#ifdef`.
 *
 * Since #947 that split is EXCLUSIVE, not a coexistence: on a chip target
 * `core/src/transport_ws.cpp` is not compiled at all, so this link (with
 * @ref esp_ws_client_link_t) is the whole ESP-IDF WebSocket plane. ESP-IDF
 * WebSocket must never use POSIX sockets — the portable server's scatter-gather
 * egress asks `sendmsg` for `MSG_NOSIGNAL`, which `lwip_sendmsg` rejects with
 * `EOPNOTSUPP`, so on lwIP it silently discards every data frame while its
 * handshake and PING/PONG still answer (#948). An application that wants THIS
 * server therefore needs `CONFIG_HTTPD_WS_SUPPORT=y`: there is no portable
 * fallback behind it.
 *
 * It presents the SAME `transport_t` + `bus_link_t` contract `ws_server_transport_t`
 * does — one inbound BINARY WebSocket frame is one libtracer TLV; a peer-named
 * server tags each frame with the sending peer's `<ip>:<port>` so a directed FWD
 * reply reaches only the tab that asked (ADR-0044); `send()` broadcasts. So it
 * drops into the node's construction site (provide_link + a creator-endpoint SPEC)
 * behind the request-plane admission gate with no wiring change.
 *
 * Threading (the review-critical part):
 *   - RX runs on the `esp_http_server` task. The server answers the opening
 *     WebSocket GET ITSELF and, having answered it, does not call the URI handler
 *     for that request at all (`httpd_uri.c` returns from the handshake branch
 *     before `uri->handler`), so the handler is invoked ONLY for data frames; the
 *     opening GET is seen through the server's `ws_pre_handshake_cb` instead
 *     (@ref set_admission_cb), which runs before the 101 is written.
 *     A data frame is read with httpd_ws_recv_frame() and delivered to the graph
 *     SYNCHRONOUSLY on that task — the router services the request (decode /
 *     resolve / reply) in-call, exactly as the raw server delivered on its recv
 *     thread. That servicing needs @ref httpd_ws_link_t::kRequiredHttpdStack bytes of
 *     task stack (the batch apply overflows the 4 KB httpd default). The PORT-BINDING
 *     ctor configures that stack itself; the ADOPTING ctor cannot — the task belongs
 *     to the server it adopts — so the embedder must size it, which is why the figure
 *     is a public constant rather than a number in the .cpp.
 *   - TX writes every outbound frame on the httpd task, so every socket write happens on
 *     the one httpd task: NO cross-thread write to a socket the task may be closing, and no
 *     write interleave. A send from another task is staged and marshalled there by a posted
 *     flush (httpd_queue_work(), the documented async-send pattern); a send made on the
 *     httpd task is staged the same way and flushed in the call (#3091), and an in-call
 *     reply is written directly (#1494). Since #2095 each PEER owns its TX slot: one frame on
 *     the wire and up to `kTxWaitDepth` waiting behind it, by lane (#2195). A newer SAMPLE of a
 *     path REPLACES that path's waiting frame (latest wins, counted per peer as
 *     `link_counters_t::tx_conflated`); frames of other paths, STREAM frames and frames
 *     from no vertex wait in order. The httpd task writes each peer's frame
 *     WITHOUT WAITING (`MSG_DONTWAIT`): a socket with no room keeps its frame held, a
 *     socket with room for part of it takes that part and the rest goes on the
 *     session's next flush. So the slowest peer sets its own rate and nobody else's —
 *     the head-of-line blocking a link-wide pool and a blocking write had. The link
 *     posts ONE flush item for all its peers; the next post, or a drain parked for
 *     idle, is the send-complete signal that moves a held frame on. No timer, no clock
 *     read. send() may be called from any task (subscription pushes on the io/event
 *     threads, a reply on the httpd task itself). Every enqueue failure is OBSERVABLE, which is a
 *     property of the ESP-IDF versions this component requires (idf_component.yml) and
 *     not of this file: below 5.5.5 a full control mbox
 *     discarded the datagram inside lwIP with ESP_OK returned, and the link carried
 *     compensation for that until #949 deleted it with the floor raised. Each
 *     failure kind is aimed at what it is actually evidence about (#835): a failed
 *     SEND is charged to its DESTINATION — the peer that did not drain: a hard socket
 *     error closes that session at once, and a write that took nothing within its
 *     bound is a counted drop that stops the session's writes from waiting until a
 *     whole frame goes out again, never a close (#2921; a stopped peer closes through
 *     the application's @ref sweep); a refused ENQUEUE is evidence about the shared control queue,
 * not about any one peer, so it is a dropped frame on a link-level counter
 *     (@ref enqueue_drops) and strikes no session at all. A full socket on a flush
 *     is neither: the frame is held, not failed.
 *   - Every upgraded socket gets a SHORT, derived SO_SNDTIMEO of its own (@ref
 *     send_timeout_ms) plus a send override that rejects a SHORT write. Since #2095
 *     the bound applies only to the writes that still wait — an in-call reply, a close,
 *     an auth frame, each to the peer being served. Without the bound one full-window
 *     peer parks the httpd task — the task that owns
 *     accept/recv for every other socket — in one send for the server's whole
 *     send_wait_timeout, and under fan-out those stalls serialize until the task
 *     watchdog fires (#835). REST sockets are untouched: the server's own
 *     send_wait_timeout still governs HTTP responses.
 *
 * Steady-state allocation — the RX scratch and the TX reply scratch are drawn ONCE at
 * construction, and each peer's two TX frames once with its session slot, so typical
 * graph traffic (control TLVs, value pushes,
 * directed replies) draws nothing in EITHER direction. Every draw goes through the one
 * allocation seam (ADR-0083, #1880): connection state — the slot table, each session and
 * its fragment chain and borrowed-link fragments, the resolution handles, the RX scratch, the gate
 * and the queued work items — from `memory.state`, and egress — the per-peer TX frames, the reply
 * scratch and the large class — from `memory.io` (@ref httpd_ws_config_t::memory):
 *   - RX: a frame that fits the once-drawn scratch is read into it and
 *     delivered borrowed — no per-frame allocation. Larger frames (up to the
 *     kMaxFrameBytes abuse cap) fall back to an exact-size buffer from `memory.state`.
 *   - TX: a send gathers straight into its peer's waiting frame's inline buffer. A frame
 *     past the inline capacity takes a buffer from the declared large class, or an
 *     exact-size payload from `memory.io` (drop-on-refusal backpressure — never an
 *     abort). Nothing waits: the #1187 bounded wait for a pool slot, and the clock reads
 *     it took, went with the pool (#2095). An in-call reply is written straight from the
 *     caller's memory (#1494), a rope reply through one reply scratch only the httpd task
 *     uses, so a delivery burst cannot starve a request's reply.
 *   - FAN-OUT: a broadcast (`send()` — the path a subscription push takes) snapshots
 *     its destinations into a FIXED on-stack chunk and resumes the scan for the next
 *     one, so the peer set is walked with no container of its own. Until #961 that
 *     snapshot was a `std::vector`, whose THROWING allocator put an abort ahead of
 *     every nothrow fallback on this exact path.
 * Peer slots are drawn from `memory.state`, grown on demand and RECYCLED in place (never
 * shrunk), so
 * the handle `peer_link` hands out stays pointer-valid for the link's life. Their
 * allocation is per SESSION (a new peer past the high-water mark), never per frame — and
 * so is the resolution handle's (#1013): the pool grows to the peer population once and
 * is recycled from there, so a forward hop's resolve costs no allocation at all.
 *
 * WHAT IS CONFIGURABLE, and what is not (#1160). The two numbers that ARE this link's
 * RAM — the RX scratch and a TX frame's inline capacity (the reply scratch is one frame,
 * each peer holds two) — are constructor arguments (@ref kDefaultRxScratchBytes,
 * @ref kDefaultTxInlineBytes), matching how
 * `esp_ws_client_link_t` has always taken `rx_bytes`/`tx_bytes`. Per-LINK and not Kconfig
 * because a Kconfig value is per-image and two links in one image legitimately serve
 * different peers. Their effective values are readable — @ref rx_scratch_bytes,
 * @ref tx_inline_bytes, @ref buffer_bytes, @ref peer_tx_bytes — so a node can REPORT
 * the ceiling that produced a drop instead of quoting a constant out of these sources.
 *
 * A FIFTH thing is configurable and is not a number at all (#1565): the RX DELIVERY MODE.
 * Left unset, an inbound frame is delivered BORROWED out of the reusable RX scratch — zero
 * per-frame allocation, and exactly right for the decode-and-forget consumer the router is.
 * Given a `rx_backend` — a bounded, integrator-owned `tr::mem::mem_backend_t`, the
 * ADR-0067 recycling-source shape every other transport in the tree already takes — the
 * link instead RECVs each frame straight into a refcounted segment from that source and
 * hands the sink an OWNING rope. A consumer that must keep the payload past the callback
 * (to store it as a value, or to queue it to another task) then pays the ingress recv and
 * nothing else, instead of recv plus a second full copy out of the borrowed scratch.
 * Borrowed stays the default; the pool is the integrator's and the library owns no buffer.
 *
 * A FOURTH number is configurable and has NO default at all (#1566): the LARGE TX size
 * class (`tx_large_bytes` × `tx_large_slots`, @ref tx_large_bytes / @ref
 * tx_large_slot_capacity). Left unset it does not exist and this link behaves exactly as
 * it always has. Set, it takes the frames between @ref tx_inline_bytes and its own slot
 * size off the per-frame heap arm and onto a bounded pool, which is what a node fanning a
 * steady stream of multi-KB snapshots to several subscribers needs in order to have a
 * memory model at all. It has no default BECAUSE the band is a property of the
 * deployment's payloads and its cost is RAM this component may not spend on a node's
 * behalf: nobody but the integrator knows whether 4 × 8 KiB is affordable here.
 *
 * Everything else stays fixed ON PURPOSE, and each one says why where it is defined in
 * `httpd_ws_link.cpp`. In short: the send bound is DERIVED (from
 * `CONFIG_ESP_TASK_WDT_TIMEOUT_S`, the peer cap and the send bounds one stalled peer may
 * spend) and a knob over a derivation is a way to configure a node into a watchdog panic;
 * a stalled peer's writes stop waiting after one bound, which is what keeps it from parking
 * the httpd task, and no count of timeouts closes it (#2921); the
 * frame ceiling bounds an ABUSE case and costs no RAM; the socket slack and the assumed
 * peer cap are already reachable through `max_peers`. The teardown has no drain bound
 * at all: it hands the session detach to the server task and does not wait (#2339).
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>

#include "esp_http_server.h"
#include "libtracer/function_ref.hpp"
#include "libtracer/mem_source.hpp"
#include "libtracer/mem_source_backend.hpp"
#include "libtracer/mem_string.hpp"
#include "libtracer/sync.hpp"
#include "libtracer/transport.hpp"
#include "libtracer_esp/fixed_array.hpp"
#include "libtracer_esp/link_stats.hpp"

struct iovec;  // the socket layer's gather element (lwIP's, or POSIX `<sys/uio.h>`)

namespace tr::net {

/**
 * @brief `httpd_ws_link_t`'s knobs as one aggregate (#1593, RFC-0028 §8.2), after the port
 *        (or the adopted server and URI).
 *
 * Every member defaults to the historical default, so `httpd_ws_config_t{}` is the
 * unconfigured link and a caller names only what it sets:
 * `{.max_peers = 4, .tx_large = {.bytes = 4096, .slots = 1}}`.
 */
struct httpd_ws_config_t {
    /**
     * @brief The optional LARGE TX size class: `slots` pre-allocated buffers of `bytes` each,
     *        for frames past the inline capacity. Both zero (the default) = the class does not
     *        exist and the heap arm keeps every oversize frame. There is NO library default —
     *        see `httpd_ws_link_t::tx_large_bytes`. Both must be non-zero and `bytes` must
     *        exceed the effective inline capacity, or the declaration is inert and reported.
     */
    struct tx_large_class_t {
        std::size_t bytes = 0; /**< @brief Payload capacity of one large buffer, bytes. */
        std::size_t slots = 0; /**< @brief Large buffers to allocate. */
    };

    /**
     * @brief Concurrent-peer admission cap; 0 = unbounded. Beyond it the peer is refused at
     *        the edge that claims its slot — the HANDSHAKE for a session the three-valued
     *        predicate answered `ADMIT_AUTHENTICATED` for, its FIRST frame for every other
     *        (#1334). Clean either way, mirroring `ws_server_transport_t`. In adopted mode the
     *        host's own socket policy still decides which peers are accepted at all.
     */
    std::size_t max_peers = 0;
    /** @brief Expose the @ref bus_link_t facet: each inbound peer gets its own `<ip>:<port>`
     *         return-route identity (the browser-tabs deployment). Off keeps point-to-point
     *         hop naming. */
    bool peer_named = false;
    /** @brief Per-socket send bound for UPGRADED sockets, ms; 0 derives it (see
     *         `httpd_ws_link_t::send_timeout_ms`). Clamped to the server's own
     *         `send_wait_timeout`. */
    std::uint32_t send_timeout_ms = 0;
    /** @brief Reusable RX scratch capacity, bytes; 0 = `kDefaultRxScratchBytes`. A frame past
     *         it still arrives, on a per-frame buffer drawn from `memory.state`. */
    std::size_t rx_scratch_bytes = 0;
    /** @brief Inline payload capacity of one TX frame, bytes; 0 = `kDefaultTxInlineBytes`.
     *         Each peer holds two such frames and the link one reply scratch (#2095). A frame
     *         past it takes a payload drawn from `memory.io` — unless @ref tx_large covers
     *         it. */
    std::size_t tx_inline_bytes = 0;
    /** @brief The optional large TX size class (see @ref tx_large_class_t). */
    tx_large_class_t tx_large{};
    /**
     * @brief The link's memory (@ref link_memory_t). `rx` opts in to OWNING RX delivery by
     *        naming a bounded, caller-owned byte source; `nullptr` (THIS kind's default) keeps
     *        borrowed delivery and every property it has — see `httpd_ws_link_t::rx_backend`
     *        for what it changes, what it costs, and the two lifetime rules on it.
     *
     * `state` and `io` are the allocation seam (ADR-0083, #1880; null means the process net
     * sub-pool, which is the process heap on a chip build). `state` holds the connection
     * state: the handler gate, the registered URI, the session table and each session with
     * its fragment chain (and a borrowed link's fragments), the resolution handles, the RX scratch,
     * an RX frame too large for it, and the control-queue work items (a refusal's close, an
     * administrative close, the teardown detach). `io` holds egress: each session's TX slot and its
     * inline payload block (drawn when the session is admitted), the in-call scratch frame, the
     * large class, and a payload past both. What the constructor draws (the gate, the URI, the
     * scratches and the large class) is sized by the knobs above, so a store that cannot hold it is
     * a sizing bug and the constructor aborts naming it
     * (`mem::exhausted_at_init`). A refusal after that sheds one peer or one frame and
     * counts it — a new session is refused like a peer past `max_peers`, an RX frame is
     * dropped as `rx_dropped_alloc`, and a TX payload as an enqueue drop.
     *
     * LIFETIME: both stores must outlive the server's last callback into this link — in
     * owning mode the destructor, in adopted mode the adopting server, because a queued
     * work item or a send that drains after the link is gone returns its block then.
     */
    link_memory_t memory{.rx = nullptr};
    /**
     * @brief Close code an `admission_verdict_t::REFUSE_AFTER_UPGRADE` refusal sends after its
     *        101; 0 = `httpd_ws_link_t::kCloseTryAgainLater` (1013, RFC 6455 §7.4.1).
     *
     * Sent as given, so it must be one RFC 6455 §7.4 lets an endpoint send: 1000–1003,
     * 1007–1014, or 3000–4999.
     */
    std::uint16_t refusal_close_code = 0;
    /**
     * @brief Optional reason text sent with that close code; empty (the default) sends the
     *        code alone. Copied at construction, so it need not outlive the call.
     *
     * A close frame's payload is at most 125 bytes, two of them the code, so a longer
     * reason is cut to `httpd_ws_link_t::kMaxCloseReasonBytes`, backed off to a UTF-8
     * character boundary.
     */
    std::string_view refusal_close_reason{};
};

/**
 * @brief A WebSocket (RFC 6455) server `transport_t` on `esp_http_server` — accepts
 *        many inbound peers and exposes them through the @ref bus_link_t facet.
 *
 * Public surface mirrors `ws_server_transport_t` (the node's introspection —
 * enumerate_peers / local_port / ok — and its S7 census depend on it), so a chip
 * node substitutes this type at its construction site with no other change. Span
 * delivery (not ropes): each frame is delivered borrowed and the router services
 * it in-call, so nothing outlives the callback (@ref delivers_ropes is false).
 */
class httpd_ws_link_t final : public transport_t, public bus_link_t {
   public:
    /**
     * @brief Task stack the `esp_http_server` task must have for this link's in-call
     *        servicing, bytes — what the port-binding ctor configures, and what an
     *        ADOPTED server's owner has to configure itself.
     *
     * The inbound graph request is serviced IN-CALL on the httpd task — decode, resolve,
     * reply, and (the deep path) the whole /unit batch-apply transaction. The device node
     * measured that transaction overflowing an 8 KB stack and needing ~12 KB on the raw ws
     * recv thread (F2b, 2026-07-09); the 4 KB `esp_http_server` default is far too small.
     *
     * PUBLIC because the adopting ctor cannot apply it: it takes an already-started
     * server, so there is no `httpd_config_t` left to write, and `esp_http_server` exposes
     * no reader for a running server's config either — the link can neither set the stack
     * nor check it. An embedder writes `config.stack_size =
     * httpd_ws_link_t::kRequiredHttpdStack;` before `httpd_start` instead of guessing; a
     * downstream integration guessing 8192 is what put this figure here.
     *
     * The number is the MEASUREMENT, not a ceiling: httpd's own per-request framing adds a
     * little on top, so HIL should confirm the task's high-water mark under a batch apply
     * and bump this if a stack-protection reboot appears. The link samples that high-water
     * mark itself at each session claim and names the cause once if it is thin (see the
     * adopting ctor's preconditions) — a diagnostic, never a guarantee.
     */
    static constexpr std::size_t kRequiredHttpdStack = 12288;

    /**
     * @brief Default reusable RX scratch capacity, bytes — the ctor's `rx_scratch_bytes`
     *        when left 0.
     *
     * The httpd task is the only RX thread and delivery is synchronous (borrowed, serviced
     * in-call), so ONE scratch per link suffices and needs no lock. Graph control TLVs —
     * writes, subscribes, value pushes — sit well under this; a larger frame (up to the
     * abuse cap) falls back to the exact-size nothrow heap path, trading one allocation
     * for not pinning 32 KB of RAM permanently.
     *
     * It is a DEFAULT and not a constant since #1160: this and the one below are the
     * link's whole per-link static cost (`rx_scratch_bytes + tx_inline_bytes`, 3.6 KiB at
     * these figures, plus `2 * tx_inline_bytes` per peer since #2095), and a node that knows
     * its own frame
     * sizes must be able to trade them without editing this component. Per-LINK and not
     * Kconfig for the reason `esp_ws_client_link_t` already takes `rx_bytes`/`tx_bytes`
     * that way: two links in one image can serve different peers.
     */
    static constexpr std::size_t kDefaultRxScratchBytes = 2048;

    /**
     * @brief Default inline payload capacity of one TX frame, bytes — the ctor's
     *        `tx_inline_bytes` when left 0.
     *
     * Two uses since #2095: the size of the link's one in-call reply scratch, which gathers
     * a rope reply with no allocation, and the lower edge of the LARGE size class's band. A
     * queued frame is gathered once per send into a block from `memory.io` that every
     * destination shares, whatever its size, so this no longer multiplies by the peer count
     * (@ref buffer_bytes, @ref peer_tx_bytes). Roughly one Ethernet MTU.
     */
    static constexpr std::size_t kDefaultTxInlineBytes = 1600;

    /**
     * @brief Blocks of the large size class one session may hold at once, across its wire
     *        frame and its waiting ones (#2908). Compile-time.
     *
     * A large frame offered to a session that already holds this many is refused at that
     * session's queue and counted in @ref stats_t::enqueue_drops, as a full queue is: the
     * receiver pays. Every other peer still takes the block, so a peer whose socket takes
     * nothing pins at most this many blocks, and a class of (stalled peers to tolerate) + 1
     * slots keeps large frames flowing to the rest. Nothing is closed for it: a peer that
     * stopped reading is closed by the application's liveness check (@ref sweep).
     */
    static constexpr std::size_t kTxLargePerPeer = 1;
    /**
     * @brief Frames that may wait behind one session's wire frame (#2195), in order, across
     *        every lane.
     *
     * Only a newer SAMPLE of the same path replaces a waiting frame (counted as
     * @ref stats_t::tx_conflated): a frame from one vertex never stands in for a frame from
     * another, and an event, an ANNOUNCE or a reply is never overwritten. Each lane is also
     * bounded by its own depth (`kEgressControlDepth` for frames from no vertex). The first
     * waiting frame takes a node inside the session slot; each further one draws a node from
     * `memory.io` while it waits (receiver pays). A frame offered to a full reliable or
     * control lane, to a full queue with nothing of its lane waiting, or whose node draw is
     * refused, is the counted refusal (@ref stats_t::enqueue_drops); a best-effort STREAM at
     * its depth or at this cap sheds its own oldest instead.
     * Compile-time.
     */
    static constexpr std::size_t kTxWaitDepth = 8;

    /**
     * @brief Start an `esp_http_server` instance on @p bind_port with a WebSocket
     *        URI handler at "/"; confirm with @ref ok.
     *
     * @param bind_port  TCP port to serve the graph WS on (the node's WS port).
     * @param config     The link's knobs (@ref httpd_ws_config_t): peer cap, bus facet, send
     *                   and auth bounds, RX scratch, TX frame shape, and the RX memory seam.
     */
    explicit httpd_ws_link_t(std::uint16_t bind_port, const httpd_ws_config_t& config = {});

    /**
     * @brief Adopt an already-running `esp_http_server` and register the WebSocket URI
     *        handler on it at @p uri (no second server is started); confirm with @ref ok.
     *
     * The non-owning counterpart to the port-binding ctor: instead of standing up a
     * second `esp_http_server`, this registers the WS handler as one more `httpd_uri_t`
     * on the firmware's existing `:80` SPA server, so a same-origin browser reaches the
     * graph over the one port. The dtor unregisters that URI and leaves the server
     * running — this link never stops a server it did not start.
     *
     * PRECONDITIONS ON @p external's `httpd_config_t`. The port-binding ctor sets these
     * three itself; here they belong to the server's owner, and `esp_http_server` exposes
     * no reader for a running server's config, so this link can neither apply them nor
     * verify them. They are stated here because this is where the person who can apply
     * them reads (#955):
     *   1. `stack_size >= kRequiredHttpdStack`. The WS handler services the graph request
     *      in-call on the server's task, so the deep batch-apply path runs on whatever
     *      stack that server was started with. Too small is a stack-protection panic on
     *      that path, not an error return. Unverifiable, so the link samples
     *      `uxTaskGetStackHighWaterMark` at each session claim and logs ONE error if the
     *      free headroom is thin — it names the cause of a reboot, it cannot prevent one.
     *   2. `lru_purge_enable = false`. With purge on, `httpd_accept_conn` closes the
     *      least-recently-used session before each accept once the socket table is full,
     *      and — apart from the explicit `httpd_sess_update_lru_counter` API — IDF advances
     *      a session's LRU counter only from `httpd_sess_process` (inbound request
     *      processing); a server-initiated push does not touch it. A
     *      graph peer that subscribes and thereafter only RECEIVES therefore ages toward
     *      the lowest counter, i.e. toward being the victim. The link mitigates this from
     *      its side in adopted mode — it calls `httpd_sess_update_lru_counter` after each
     *      successful send, so a peer it is actively pushing to is no longer preferentially
     *      chosen — but that is not immunity: at the host's socket ceiling SOME session is
     *      still evicted, and this link reports such an eviction as an ordinary departure.
     *   3. A socket budget consistent with `config.max_peers`. The port-binding ctor sizes
     *      `max_open_sockets` to the cap plus slack; a shared server's budget is its
     *      owner's, spent on SPA assets and browser keep-alives too. This link's OWN cap
     *      is still enforced in adopted mode (a peer past `config.max_peers` is refused at its
     *      claim, exactly as below), but which peers get accepted at all is the host's
     *      socket policy, decided before this handler runs.
     *
     * @param external   A started `esp_http_server` handle to host the WS URI on; the
     *                   caller retains ownership and must outlive this link.
     * @param uri        WS URI pattern to register the handler at (e.g. "/ws"). Register
     *                   it BEFORE any wildcard route so registration-order precedence
     *                   routes it to the WS handler; keep it an exact literal.
     * @param config     The link's knobs (@ref httpd_ws_config_t) — as the port-binding ctor.
     */
    httpd_ws_link_t(httpd_handle_t external, const char* uri, const httpd_ws_config_t& config = {});

    /**
     * @brief Stop the owned httpd instance (or unregister the adopted WS URI) and release
     *        all peer slots.
     *
     * Adopted mode does much more, because the server outlives this link and keeps a
     * pointer to the WebSocket route inside every session it upgraded. In order: the
     * handler gate is shut and the in-flight handler frame joined (@ref close_gate), so
     * nothing can dispatch into the link again; the URI is unregistered so no further
     * session can latch it; every session's close callback is retired (@ref
     * detach_sessions). The detach is queued to the server task and not waited for: the
     * work item owns the armed session slots and frees them when it runs, so a wedged
     * server task costs memory, never a use-after-free (#2339). The one wait is the handler
     * join, unbounded because there is no safe way to free the link out from under a
     * handler that is reading it.
     */
    ~httpd_ws_link_t();

    httpd_ws_link_t(const httpd_ws_link_t&) = delete;
    httpd_ws_link_t& operator=(const httpd_ws_link_t&) = delete;

    /** @brief Broadcast @p frame as one BINARY WebSocket message to every open peer. */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Broadcast a scattered frame: gather @p iov once, straight into a
     *        pre-allocated tx work slot (nothrow heap payload only past its inline
     *        capacity), one BINARY message per open peer.
     *
     * Overrides the base gather-into-a-temporary default: the reply rope's iovec is
     * copied exactly ONCE (into the queued work slot), so a large reply is never
     * double-buffered (gather temp + tx copy) on the heap — the transient that
     * exhausted the chip heap under concurrent SPA asset GETs. With no slot free, or
     * on allocation failure, the frame is dropped and counted (backpressure), never
     * an abort.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Broadcast a RETAINED frame (RFC-0028 §6.9): @p head then @p value as one BINARY
     *        message per open peer, each queued as the head bytes plus one reference to
     *        @p value — the payload is never gathered into a tx slot.
     *
     * The egress half of #1620 on this link. A fan-out of a V-byte value to K sessions used
     * to copy V into K tx slots; it now copies each session's head (the WebSocket header,
     * the FWD header and the return route — header-sized) and takes K refcounts on the one
     * published block, and the httpd task writes the payload from that block. A head that
     * does not fit a slot's inline buffer takes the gathered path (@ref queue_send), as does
     * a value that cannot be kept. The frame leaves in several socket writes on the httpd
     * task, bracketed as one frame, so a write that fails after the first byte condemns the
     * session exactly as a truncated gathered frame does (#951) — never another frame's
     * bytes after a partial one.
     */
    void send(std::span<const std::span<const std::byte>> head, const graph::value_t& value,
              const graph::delivery_lane_t& lane) override;

    /**
     * @brief True iff this link hands its sink OWNING frames — i.e. iff an integrator named
     *        an @ref rx_backend (#1565). One override covers both bases (`transport_t` and
     *        `bus_link_t`), as it always has.
     *
     * Borrowed by default, and that is not a limitation to be apologised for: the router
     * services each inbound frame IN-CALL, so nothing needs to outlive the callback and a
     * borrowed span costs no allocation at all. The owning mode exists for the OTHER
     * consumer — one that must keep the payload (store it as a value, hand it to another
     * task) and would otherwise copy it out of the borrowed scratch itself.
     *
     * A CONSTRUCTOR fact, deliberately, and never a runtime switch: `fwd_router_t::add_child`
     * reads this once, at wiring time, to decide which sink to install. A link that could
     * change its answer afterwards would have the wrong sink installed for the rest of its
     * life — and a mid-flight flip would be a data race on the RX path for no gain.
     */
    [[nodiscard]] bool delivers_ropes() const override { return rx_backend_ != nullptr; }

    /** @brief The @ref bus_link_t facet when constructed `peer_named`, else nullptr. */
    [[nodiscard]] bus_link_t* bus() override { return peer_named_ ? this : nullptr; }

    /**
     * @brief The mode authority (#889): the `peer_named` this link was constructed with.
     *
     * The same flag @ref bus keys off, published so `bus_link_t` can REFUSE its
     * peer-named wiring calls on a flat link — that base is public, so those setters are
     * reachable by an upcast past the null `bus()`. Delivery (@ref deliver) and the
     * departure fork already read the flag directly.
     */
    [[nodiscard]] bool peer_named() const noexcept override { return peer_named_; }

    /**
     * @brief A FLAT link's session-departure notifier (#2910): fired once per departed
     *        session that completed its handshake, as @ref notify_departed runs. Stored in the
     *        bus facet's departure slot, which a flat link never fills otherwise; ignored on a
     *        peer-named link, whose departures go through `set_peer_down_notifier`.
     */
    void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept override {
        if (!peer_named_) store_peer_down(fn, ctx);
    }

    /** @brief Visit the currently-open peers' names, `<ip>:<port>`. */
    void enumerate_peers(const peer_visitor_t& visit) const override;

    /**
     * @brief One open session's identity plus its passive counters, as handed to
     *        @ref enumerate_peer_stats.
     *
     * `slot` is this link's slot index: STABLE for as long as the session is open, and
     * reused by a later session once it departs — which is exactly why `gen` is here.
     * It is the SAME generation the link uses internally to tell one session's claim of
     * a slot from the next (it is half of the identity a queued frame carries), and it
     * is a new value at every CLAIM, so a consumer computing rates from successive snapshots
     * can tell "same connection, N more frames" from "a different peer landed on that
     * slot and its counters started over".
     *
     * `name` borrows the slot's string and is valid only for the duration of the visit
     * (it is handed out under `peers_m_`, like @ref enumerate_peers' name).
     */
    struct peer_stats_t {
        std::string_view name; /**< @brief The routable `p<slot>`, valid during the visit only. */
        std::size_t slot = 0;  /**< @brief Slot index, stable while the session is open. */
        std::uint32_t gen = 0; /**< @brief A new one at every claim of this slot. */
        link_counters_t c;     /**< @brief Traffic counters (see link_stats.hpp). */
        /**
         * @brief The peer's `<ip>:<port>`, valid during the visit only — DIAGNOSTICS.
         *
         * The physical address that @ref name stopped carrying in #994, kept because
         * `p3` on its own tells an operator nothing about which client is misbehaving.
         * Never a path segment: it holds `.` and `:`, which `graph::valid_segment`
         * rejects, and feeding it back as an address is the defect #994 removed.
         */
        std::string_view endpoint_str;
        /**
         * @brief The identity the auth hook bound to this session, valid during the visit
         *        only; EMPTY when no hook is installed or it bound none.
         *
         * Never empty-because-unauthenticated: an unauthenticated session is not visited at
         * all (see @ref set_auth_cb), so everything enumerated here has already been
         * ACCEPTed. What the subject MEANS to a handler is #375's question, not this
         * accessor's — here it is the operator-facing answer to "who is on p3?".
         */
        std::string_view subject;
        /**
         * @brief READs this session was refused over the node's READ budget since it was
         *        claimed (#2890); always 0 when `config_t::kReadBudget` is 0.
         *
         * Each refusal is counted here, in the session that sent the READ, and not in the
         * link's `:stats.link.<child>` `read_budget_refused`, which counts only refusals the
         * link could not attribute to a session (RFC-0010 Amendment 7).
         */
        std::uint32_t read_budget_refused = 0;
    };
    /** @brief Visitor for @ref enumerate_peer_stats — a non-owning reference to the caller's
     *         callable, which is only called during the visit. */
    using peer_stats_visitor_t = function_ref_t<void(const peer_stats_t&)>;

    /**
     * @brief Visit every OPEN session's counters, copied out under @ref peers_m_.
     *
     * The metrics counterpart of @ref enumerate_peers, same house style and same
     * contract: brief, no allocation, callable from any task. The visitor runs WITH
     * `peers_m_` held, so it must not re-enter this link and must not block — the
     * expected visitor only stores bytes into its own buffer from here.
     *
     * NO CALLBACK INTO THE EMBEDDER RUNS UNDER `peers_m_` other than this visitor, and
     * this one is a pure copy-out by construction. That is what keeps a host's lock
     * order acyclic when it holds its own mutex across the call.
     *
     * "No allocation" includes the VISITOR ITSELF: it is a `function_ref_t` to the
     * caller's own closure (#1880), so a `[&]` lambda over any number of locals costs no
     * allocation, where the `std::function` this replaced spilled one to the heap.
     */
    void enumerate_peer_stats(const peer_stats_visitor_t& visit) const;

    /** @brief Resolve an open peer's name to its directed sending endpoint (owned by
     *         the peer's slot, pointer-valid for this link's lifetime). */
    [[nodiscard]] transport_t* peer_link(std::string_view peer) override;

    /**
     * @brief A reply to the session whose handle @p reply_to carries, and to no other (#2911).
     *
     * The token is @ref inbound_peer's handle, read while the request was delivered. The
     * session is checked by handle under `peers_m_`, so a session that has gone, or one a
     * later connection took the slot of, drops the frame and counts it as @ref peer_link's
     * endpoint does. On the httpd task the reply is written in the call; elsewhere it is
     * queued.
     */
    void send_to(std::uint64_t reply_to, std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief The retained broadcast in the epoch @p to, a @ref link_epoch handle (0: the one
     *        now): once the last open session of that epoch has departed, what is left of the
     *        fan-out is dropped, counted as `tx_to_dead_peer`.
     */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> head,
                 const graph::value_t& value, const graph::delivery_lane_t& lane) override;

    /** @brief The gathered broadcast in the epoch @p to, as the retained @ref send_to. */
    void send_on(std::uint64_t to, std::span<const std::span<const std::byte>> iov) override;

    /** @brief The epoch of the link as a whole: it moves when the last open session departs,
     *         not with each one. A reply still goes to the one session that asked. */
    [[nodiscard]] peer_handle_t link_epoch() const noexcept override { return epoch_.handle(); }

    /**
     * @brief Resolve an inbound handle back to its `p<slot>~<gen>` peer name (#1294).
     *
     * A pure function of the handle — the same formatting the claim edge stamps
     * @ref session_t::name with (ADR-0073 §2) — so it takes no `peers_m_` and can be called
     * from the delivery callback, on the httpd task, where the name used to arrive for free.
     */
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer,
                                             std::span<char> scratch) const override;

    /**
     * @brief The SUBJECT the frame in flight writes under: the identity an in-band ACCEPT
     *        bound to @p peer's session (#1846), or empty when that session bound none.
     *
     * This is the JOIN: the terminus asks it once per locally-terminating operation, and a
     * non-empty answer replaces the inbound link's name as the ACL caller context, the
     * subject the READ and WRITE gates evaluate and the `write_ctx_t::subject` a
     * handler sees. An empty answer is the base contract's fallback, so a session that never
     * signed in, one admitted by @ref admission_verdict_t::ADMIT_AUTHENTICATED, and every
     * session of a link with no auth hook keep the link-name caller they had before.
     *
     * TAGGED WITH THE GENERATION. The answer is the subject only when @p peer's generation is
     * the slot's current one, so a handle minted for a departed session never reads the
     * subject of whoever claimed the slot next. The subject is also cleared at the claim and
     * at the close, so it can only be one the current session's own ACCEPT wrote.
     *
     * One indexed load and a generation compare: no lock, no scan. Every write of the fields
     * it reads (the claim, the ACCEPT, the reclaim) runs on the httpd task, and so does every
     * delivery this is asked about, so the read is ordered by the task itself. Like the base,
     * it is meaningful only inside a receive callback.
     * @return A view of the session's own storage, valid until that session closes; @p
     *         scratch is unused.
     */
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char> scratch) const override;

    /**
     * @brief The handle of the frame this FLAT link is delivering right now (#1846), so a
     *        bound subject reaches the terminus at `peer_named = false` too (ADR-0082).
     *
     * A peer-named link tags every frame through the bus seam and never needs this; a flat one
     * records the in-flight handle beside the delivery, one store per frame on the httpd task.
     * @return The in-flight frame's handle. Outside a delivery it is the last one delivered
     *         (or the default handle), as the base contract allows; a stale handle fails
     *         @ref peer_subject's generation test once its session has closed.
     */
    [[nodiscard]] peer_handle_t inbound_peer() const noexcept override { return rx_peer_; }

    /**
     * @brief The delivering session's READ tally (#2774): the slot @ref inbound_peer's handle
     *        names, on either `peer_named` setting; null when no open slot holds that handle.
     */
    [[nodiscard]] read_tally_t* inbound_tally() noexcept override;

    /**
     * @brief Close one peer's session by NAME — the "revoke this controller" action
     *        (#1146), callable from any task.
     *
     * The base contract holds honestly here, and only because of the ESP-IDF versions the
     * component requires: `true` means the teardown really was initiated. Called on the
     * httpd task, the close runs in the call (#3091). From any other task it cannot —
     * `esp_http_server` owns the descriptor's lifetime on its own task, and an off-task
     * `shutdown` of a stale fd lands on whoever inherited the number (#954), the exact
     * hazard @ref condemn's precondition exists for — so this marshals a work item onto
     * the httpd task, exactly as a send from another task does. On the required versions
     * (idf_component.yml) `httpd_queue_work`'s verdict is trustworthy: ESP_OK means the item
     * WILL run and ESP_FAIL is a refusal the caller sees (#949).
     *
     * The work item carries the session's `(slot, generation)` identity minted at THIS
     * call, never a descriptor: if the named session departs — or its slot is reclaimed
     * and even re-earns the same positional name — before the item drains, the identity
     * test fails and the item does nothing, so a `true` can close only the session that
     * was named when it was returned (#954's rule applied to the close path). On the
     * httpd task the close is @ref close_session: a CLOSE frame with @ref kCloseRevoked
     * first, so the peer can tell revocation from a network fault, then the `shutdown`
     * that gets the session reaped and its departure notified through the ordinary
     * free_ctx seam.
     *
     * @retval true  @p peer named an open, served session and its close has run (on the
     *               httpd task) or its work item was accepted by the control queue (from any
     *               other task) — the teardown will run. Called from inside the named
     *               session's own handler frame, the close goes out ahead of the reply to that
     *               frame, which is then counted in `tx_to_dead_peer`.
     * @retval false @p peer names no served session (unknown, departed, condemned, or
     *               still unauthenticated — an unauthenticated session is not a peer,
     *               same visibility rule as @ref enumerate_peers), this link is FLAT
     *               (per-peer naming does not exist), the control queue refused the
     *               enqueue, the work item could not be allocated, or the call was made on
     *               the httpd task from inside one of this link's flushes. Nothing happened;
     *               the caller may retry.
     */
    [[nodiscard]] bool close_peer(std::string_view peer) override;

    /**
     * @brief The CAME-UP predicate (#1059): true if the httpd instance started and the WS
     *        handler registered — a construction fact, asked once, never reverting.
     *
     * Already the ruled meaning: `handle_` is published by the constructor and cleared only
     * by the destructor, so this never answers live state (the defect #1203 fixed on the
     * client link). Which peers are currently attached is a different question entirely —
     * @ref enumerate_peers / @ref peer_stats_t — because this is a MULTI-PEER server.
     *
     * The link is peer-named by construction, so it exists only on a build that carries the
     * ADR-0044 bus tier: `httpd_ws_link.cpp` static_asserts `kBusLinks`, and the ESP-IDF
     * option that compiles it (`CONFIG_LIBTRACER_WS_SERVER`) selects
     * `CONFIG_LIBTRACER_BUS_LINKS` (#1670). A misconfiguration therefore fails the build; it
     * never reaches this predicate.
     */
    [[nodiscard]] bool ok() const noexcept { return handle_ != nullptr; }

    /**
     * @brief Liveness (the @ref transport_t::link_up contract): a peer-named server is up
     *        while it stands; a FLAT one while it stands with at least one session open
     *        (#2835).
     *
     * A peer-named server OUTLIVES any one peer, so the only thing that makes it false is a
     * server that never started at all (#1203); a departed peer is reported through the bus
     * facet's per-session eviction seam. A flat server has one routing identity for every
     * session it carries, so its link is down between the last session's departure and the
     * next session's claim: the interval its link-state notifier brackets.
     *
     * Takes `peers_m_` in flat mode; must not be called holding it, so a visitor passed to
     * `enumerate_peers` or `enumerate_peer_stats` must not call it on the same link.
     */
    [[nodiscard]] bool link_up() const noexcept override;

    /** @brief The bound WS port (the value passed to the port-binding ctor; 0 when this link
     *         adopts an external server). */
    [[nodiscard]] std::uint16_t local_port() const noexcept { return port_; }

    /**
     * @brief The per-socket send bound applied to every UPGRADED socket, milliseconds.
     *
     * DERIVED, never configured: the task-watchdog period divided by the peer cap. Both
     * factors are facts already in hand — the watchdog period is the system's own
     * definition of "too long to starve a task" (it is the tripwire #835 observed
     * firing), and the peer cap is the serialization multiplier — so one full fan-out
     * round, every peer stalled, still fits inside one watchdog window. Clamped to the
     * server's `send_wait_timeout`, which remains what REST sockets use.
     */
    [[nodiscard]] std::uint32_t send_timeout_ms() const noexcept { return send_timeout_ms_; }

    /**
     * @brief Frames this link never handed to a socket, for its life: the shared control
     *        queue refused the flush, the large class was spent, or an oversize payload
     *        could not be allocated.
     *
     * A LINK-level count on purpose, and all three causes are link-level facts. A refused
     * enqueue says the httpd control queue is saturated — which under #835's failure shape
     * is caused by whichever peer is stalling the task, not by the peer whose frame is
     * being enqueued at that instant. Charging it to that peer closed HEALTHY sessions
     * while the culprit never accrued a strike; the per-session verdicts now come from
     * SENDS, which do name their peer. A spent large class or a refused payload says the
     * same thing about this link's memory. A frame a newer one replaced or shed is not here:
     * that is the peer's own loss, counted as @ref stats_t::tx_conflated (#2095, #2195).
     *
     * This is the whole TX-loss surface above the component's ESP-IDF floor. Below that
     * floor it was not: a full control mbox discarded the datagram inside lwIP while
     * reporting success, so the loss was unobservable by construction — see
     * `idf_component.yml` and #949.
     */
    [[nodiscard]] std::uint32_t enqueue_drops() const noexcept {
        return enqueue_drops_.load(std::memory_order_relaxed);
    }

    /**
     * @brief The LINK-level failure tally — the events that name this link or the shared
     *        server, not any one peer (#953).
     *
     * Read the per-PEER traffic counters through @ref enumerate_peer_stats instead: frames,
     * bytes and per-session drops are facts about a session and live on it. What is here is
     * everything with no session to charge — a peer refused before it ever had a slot, a
     * frame aimed at a session that had already gone, the link's memory and control queue —
     * plus the
     * two session-lifecycle events an embedder cannot otherwise reconstruct.
     *
     * Every field is a monotone count since construction, sampled with relaxed loads: a
     * snapshot is cheap and lock-free, but the fields are NOT mutually consistent to a
     * single instant. Differences across two snapshots are the intended use.
     */
    struct stats_t {
        /** @brief Frames never handed to a socket; the sum of the three causes below.
         *         Same number @ref enqueue_drops returns. Includes a frame offered to a
         *         session whose queue already holds @ref kTxWaitDepth, or whose reliable or
         *         control lane is full (#2195). */
        std::uint32_t enqueue_drops = 0;
        /**
         * @brief Frames of one peer's path that a newer one REPLACED (a SAMPLE) or SHED (a
         *        full best-effort STREAM) before the peer's socket took them (#2095, #2195):
         *        the link's total of every session's `link_counters_t::tx_conflated`.
         *
         * Per path only: a frame from one vertex never replaces another's, and a frame from
         * no vertex is never replaced, so a peer that drains slower than its paths are fed
         * shows here, and one fed more paths than its queue holds shows in
         * @ref enqueue_drops.
         */
        std::uint32_t tx_conflated = 0;
        /**
         * @brief Of @ref enqueue_drops, the ones that found the LARGE size class exhausted
         *        (#1566) — the `dropped` noun of `core/STYLE.md` §Introspection for that
         *        class.
         *
         * What it sizes against is `tx_large_slots`. It is a hard drop and not a degrade on
         * purpose — falling back to the heap here would give back exactly the unbounded
         * transient footprint the class exists to remove — so the class has no `refused`
         * counterpart: nothing is ever answered by value.
         *
         * Zero forever on a link that declared no large class; such a link's frames past
         * @ref tx_inline_bytes take the heap arm they always took.
         */
        std::uint32_t tx_large_dropped = 0;
        /**
         * @brief High-water mark of @ref tx_large_in_use since construction — the `peak`
         *        noun, and the number a large class is SIZED with (#1566).
         *
         * A peak that never approaches @ref tx_large_slot_capacity means the class is
         * over-declared; a peak pinned at the capacity with @ref tx_large_dropped climbing
         * means it is under-declared. Unlike every other field here it is not a count of
         * events, and it is the one number in this struct maintained on a SUCCESS arm —
         * legitimately, because that arm is the large-frame claim and never the inline
         * send the counting doctrine protects (`core/STYLE.md` §counting doctrine ¶1).
         */
        std::uint32_t tx_large_peak = 0;
        /**
         * @brief Frames dropped at the head of the send path because the destination had
         *        already departed, been condemned, or had its slot reclaimed by a new
         *        session.
         *
         * Not a fault: it is the normal race between a fan-out that already snapshotted
         * its destinations and a peer leaving underneath it. It is counted because a
         * silent drop here is indistinguishable from a delivery, and because a LARGE
         * count means the producer is pushing to sessions long dead. A broadcast whose
         * @ref link_epoch has passed is one such frame.
         */
        std::uint32_t tx_to_dead_peer = 0;
        /**
         * @brief Frames the socket write itself refused: `httpd_ws_send_frame_async` returned
         *        an error on a session the link had just vouched for, queued or in-call.
         *
         * The send bound (`send_timeout_ms`) is what usually spends it: the peer's TCP window
         * stayed shut for the whole bound, so the frame was dropped and the session kept (the
         * #481 shape) and marked stalled: its replies are written without waiting until one
         * goes out whole, and a stopped peer closes through @ref sweep (#2921). A hard socket
         * error is counted here too and condemns the session at once (`sessions_condemned`).
         * Each one is also
         * charged to the session's own `tx_drops`. Before this field the only trace was the
         * `ws send failed` / `ws reply failed` WARN line, so a listener reading counters
         * could see a reply go missing and count no drop. A frame cut off mid-write (#951)
         * is counted here as well — the peer did not get it either — and its session is
         * condemned on top (`sessions_condemned`); the two counters answer different
         * questions and one event may feed both.
         */
        std::uint32_t tx_send_failed = 0;
        /** @brief Opening handshakes turned away — by the admission predicate (either
         *         refusal verdict, before or after the upgrade), by `max_peers`, or (#1247)
         *         by a FULL pending-handshake ledger, which is what a link with an auth hook
         *         answers instead of aborting; see @ref kMaxPendingHandshakes. These never
         *         reach a slot, so no session can carry them. */
        std::uint32_t peers_refused = 0;
        /** @brief Sessions this link KILLED — a hard send error, a rejected short
         *         write, an auth verdict (@ref auth_rejected / @ref auth_expired name the
         *         cause), or an administrative @ref close_peer — the count that separates
         *         a peer that left from one torn down. */
        std::uint32_t sessions_condemned = 0;
        /** @brief Inbound frames refused at the per-frame cap, and fragmented messages whose
         *         charged cost passed it (#2483). A session that has not been admitted yet is
         *         held to the narrower `kWsPendingMaxMessage` (`config.hpp`) instead, for an
         *         unfragmented frame and a fragmented message alike, and is counted here past
         *         it. The peer is dropped with them. No session is charged: it is closed. */
        std::uint32_t rx_dropped_oversize = 0;
        /** @brief Inbound frames and messages dropped because a receive buffer could not be
         *         allocated from `memory.state`: an oversize frame's payload buffer (the
         *         session is closed with it), a fragment's segment on a borrowed link, or the
         *         buffer a fragmented message is joined into (the message is shed and the
         *         session lives) — and an injected @ref rx_backend's refusal when that
         *         source is not bounded: it states neither a capacity
         *         (`tr::mem::source_stats_t::capacity == 0`) nor a segment ceiling
         *         (`max_segment_size()` at the unbounded default), so an unbounded or
         *         heap-backed source could not serve the draw. A bounded source that states
         *         neither limit is counted here too. */
        std::uint32_t rx_dropped_alloc = 0;
        /**
         * @brief Inbound frames dropped because the injected @ref rx_backend, a bounded
         *        source, refused a segment — the `dropped` noun for the OWNING RX mode (#1565).
         *
         * Bounded means the source states a limit: a capacity in its census
         * (`tr::mem::source_stats_t::capacity` non-zero) or a segment ceiling
         * (`max_segment_size()` below the unbounded default, as `tr::mem::pool_t` answers its
         * slot payload). The pool refused by its size, so grow it. A refusal by a source that
         * states neither (unbounded, heap-backed, or not reporting) is an allocation that
         * failed and counts @ref rx_dropped_alloc instead (#3067).
         *
         * Its own counter, apart from @ref rx_dropped_alloc, because it is the one an
         * operator SIZES something against (`core/STYLE.md` §counting doctrine ¶4): a rising
         * count means the injected pool is too small (or too slow to be returned) for the
         * inbound rate, which is a decision the integrator makes and can act on. A rising
         * `rx_dropped_alloc` means the heap failed, which is not.
         *
         * The capacity side of the pair is NOT reported here, on purpose: the pool belongs to
         * the integrator, and its `capacity`/`in_use`/`peak` are its own
         * `tr::mem::source_stats_t` census to answer. What this link owns is the loss.
         *
         * Zero forever on a link that named no backend. Fail-CLOSED: a refusal is never
         * served from the heap instead, which would return the unbounded footprint the
         * injected pool exists to bound.
         *
         * A rare second cause shares it (#2504): an owning frame that reached the delivery
         * slot with no sink installed — a sink cleared by teardown, or never installed, while
         * the frame was on its way up. That count says nothing about the pool's size and
         * follows no bounded/unbounded rule (no draw failed); it is here so the frame is not
         * lost silently, and outside teardown it stays at zero.
         */
        std::uint32_t rx_dropped_pool = 0;
        /**
         * @brief Sessions closed because the auth hook answered REJECT — a credential this
         *        node was OFFERED and refused — or answered ACCEPT with a subject the session
         *        cannot store whole (@ref auth_result_t::subject).
         *
         * Kept apart from @ref peers_refused, which counts handshakes turned away one stage
         * earlier (the admission predicate, or `max_peers`), and from @ref auth_expired,
         * which counts peers that offered nothing at all. The three are different events
         * about different actors and summing them hides which one is happening: a climbing
         * count here is credentials being TRIED, i.e. the shape of a brute-force attempt or
         * of a fleet holding a stale token.
         */
        std::uint32_t auth_rejected = 0;
        /**
         * @brief Sessions — and, since #1247, un-spoken upgraded SOCKETS — closed because they
         *        were still unauthenticated past the deadline of the application's
         *        liveness check (@ref sweep, #2257).
         *
         * The squatter count, and it now counts BOTH shapes of squatter: the peer that spoke
         * and then stalled (it holds a `session_t`) and the peer that completed the 101 and
         * said nothing at all (it holds only a socket, which is the scarcer of the two on an
         * embedded node). A steady trickle is normal — a browser tab closed mid-login, a peer
         * that lost its network between the 101 and its first frame — while a rate that tracks
         * connection attempts means something is opening sockets and never speaking, which is
         * the exposure the deadline exists for.
         */
        std::uint32_t auth_expired = 0;
        /**
         * @brief Times the receive path stopped reading because its drain budget was spent
         *        and waited for its core's idle task to run, or for the application's
         *        release (ADR-0085).
         *
         * Counts only waits that blocked: a drain whose idle pass or release came before it
         * blocked is not counted (#2958).
         *
         * Not a drop: the unread bytes stayed in the socket and were read after the wait.
         * Zero on a link that never saturates its core. A count that tracks inbound traffic
         * means a peer is sending faster than this node can serve and the TCP window is
         * doing the pacing — the budget (`tr::net::kRxDrainFrames` /
         * `tr::net::kRxDrainBytes`) is working, not failing.
         *
         * Zero is ambiguous: it also reads zero when the link is not pacing at all — both
         * budgets bound to 0, or the idle hook could not be installed (IDF's per-core hook
         * table was full; logged once at construction as "ingress unpaced").
         */
        std::uint32_t rx_drain_waits = 0;
        /** @brief Sessions the application's liveness check condemned as frozen (#2198,
         *         @ref sweep): they owed TX and moved no byte past the
         *         application's deadline. A subset of @ref sessions_condemned. */
        std::uint32_t peers_frozen = 0;
        /**
         * @brief Work submits ESP-IDF refused: `httpd_queue_work` failed, typically because
         *        the server's control queue was full. Counts the link's flush (#2943) and the
         *        auth sweep `sweep` posts for expired sessions (#2954).
         *
         * Not a drop: no frame is lost by it. A refused flush leaves the frames held, and the
         * next post (a new frame, an inbound frame, `flush_held()` or `sweep`) submits the
         * flush again; a refused auth sweep leaves the expired sessions open until the next
         * `sweep` finds them again and posts it. A steadily rising count means the control
         * queue is too short for the load the server carries. A refused submit for a frame
         * staged by a send also takes that frame back, counted in @ref enqueue_drops.
         */
        std::uint32_t work_post_refused = 0;
    };

    /**
     * @brief Snapshot @ref stats_t. Lock-free, callable from any task, never re-enters the
     *        embedder — so a host may hold its own lock across it.
     */
    [[nodiscard]] stats_t stats() const noexcept;

    /**
     * @brief The interface-level shed-frame snapshot (#932) — the subset of @ref stats_t
     *        a generic `transport_t*` holder can read, in the shape every kind answers.
     *
     * Projected from this link's own richer counters: an ingress frame refused at the
     * abuse cap is the `malformed_rx` class (the peer broke the agreed bound and is
     * dropped with it), an ingress allocation failure — the global heap's, or the injected
     * @ref rx_backend's — is `dropped_rx` (backpressure), and the four egress classes — an
     * enqueue that found no queue/large buffer/heap, a frame a newer one replaced before its
     * peer took it (#2095), a send to a peer that had already departed, and a frame the
     * socket write refused — sum into `dropped_tx`.
     */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        const stats_t s = stats();
        return {static_cast<std::uint64_t>(s.rx_dropped_alloc) + s.rx_dropped_pool,
                s.rx_dropped_oversize,
                static_cast<std::uint64_t>(s.enqueue_drops) + s.tx_conflated + s.tx_to_dead_peer +
                    s.tx_send_failed};
    }

    /** @brief Effective reusable RX scratch capacity, bytes — the ctor's
     *         `rx_scratch_bytes` as this link drew it (0 only on a link that never came up,
     *         in which case every frame takes the per-frame path). */
    [[nodiscard]] std::size_t rx_scratch_bytes() const noexcept;

    /** @brief Effective inline payload capacity of one TX work slot, bytes — the ctor's
     *         `tx_inline_bytes`. A frame past it keeps its pooled shell and takes a
     *         payload from `memory.io`, so this is the size above which a send allocates. */
    [[nodiscard]] std::size_t tx_inline_bytes() const noexcept;

    /**
     * @brief The bounded byte source OWNING RX delivery draws from, or null when this link
     *        delivers borrowed (the default) — #1565.
     *
     * WHAT IT CHANGES. With a backend named, an unfragmented inbound frame is `recv`'d
     * STRAIGHT INTO a refcounted segment carved from it and handed up as an owning rope, so
     * a consumer that must keep the payload — publish it as a stored value through
     * `view::borrow` then `rope_t` then `graph_t::write`, or queue it to another task — pays
     * the ingress recv and nothing else. Without one, the same frame is delivered borrowed
     * out of the reusable RX scratch and such a consumer copies it out itself: the recv,
     * plus a second full copy at the seam, on every frame.
     *
     * A FRAGMENTED message (#2483) is received the same way: each fragment straight into its
     * own segment from this backend, chained by `ws_assembler_t` (the chain and the
     * delivered rope's link array are drawn from it too), and handed up as one multi-link
     * rope with no copy. A span-only sink gets it flattened once into this backend.
     *
     * WHAT IT COSTS, and who pays. The bytes are the INTEGRATOR's — an ADR-0067
     * `tr::mem::pool_source_t` behind a `tr::mem::source_backend_t` is the shape, and it is
     * the same seam `tcp_transport_t` and its siblings have always taken. The library
     * allocates no buffer of its own for this and chooses no size: a bounded pool that
     * refuses is the point, and a library-picked default would be an unbounded heap wearing
     * a pool's name. A refusal is a NAMED DROP (@ref stats_t::rx_dropped_pool), never a
     * fallback onto the global heap.
     *
     * TWO LIFETIME RULES, both on the caller:
     *   1. the backend must outlive this link — it is read on every inbound frame; and
     *   2. it must outlive every SEGMENT handed up from it, which can be longer, because the
     *      whole point of the mode is that the sink may keep one. A rope pinned by a stored
     *      value releases when that value is retired, which may be well after this link is
     *      gone (the #814 shape: the app can destroy the link from inside the delivery).
     *
     * A CONSTRUCTOR fact, for the reason @ref delivers_ropes records.
     */
    [[nodiscard]] mem::mem_backend_t* rx_backend() const noexcept { return rx_backend_; }

    /**
     * @brief Effective payload capacity of one LARGE TX buffer, bytes — the ceiling of the
     *        second, bounded TX size class (#1566), or 0 when this link declared none.
     *
     * The `capacity` noun of `core/STYLE.md` §Introspection, in its EFFECTIVE sense: it
     * reports what this link actually allocated, so a declaration that was rejected (a slot
     * size no bigger than @ref tx_inline_bytes, a zero count) or whose allocation failed
     * reads 0 here and the operator sees the class it is really running with rather than
     * the one it asked for (#1160).
     *
     * The band this covers is `(tx_inline_bytes(), tx_large_bytes()]`. Below it nothing
     * changed — a fitting frame still gathers straight into its work slot's inline buffer,
     * byte for byte the path it took before this class existed. Above it the per-frame
     * nothrow heap arm survives, demoted to the exceptional tail it was always suited to:
     * one composed-root snapshot is a heap block worth taking, a steady stream of them is
     * not.
     *
     * There is deliberately NO `kDefaultTxLargeBytes` to name. The other three sizing
     * numbers have defaults because every deployment needs SOME value of them; this one is
     * pure additional RAM bought for a payload band only the integrator can describe, and a
     * library-chosen figure would spend a node's heap on a guess about its traffic.
     */
    [[nodiscard]] std::size_t tx_large_bytes() const noexcept;

    /** @brief Large TX buffers this link allocated — the `capacity` noun in SLOTS for the
     *         class @ref tx_large_bytes sizes, and this link's bound on frames of that band
     *         in flight at one instant. 0 when no class was declared (or its allocation
     *         failed); a claim that finds all of them busy is @ref stats_t::tx_large_dropped
     *         and never a heap fallback. */
    [[nodiscard]] std::size_t tx_large_slot_capacity() const noexcept;

    /** @brief Large TX buffers held RIGHT NOW — the `in_use` noun, used-polarity
     *         (`tx_large_slot_capacity() - tx_large_in_use()` is the free count, which this
     *         surface deliberately does not report), spelled for `core/STYLE.md`
     *         §Introspection. */
    [[nodiscard]] std::size_t tx_large_in_use() const noexcept;

    /** @brief This link's per-LINK buffer cost, bytes: `rx_scratch_bytes() +
     *         tx_inline_bytes() + tx_large_slot_capacity() * tx_large_bytes()` — the RX
     *         scratch, the in-call reply scratch and a declared large class. What a RAM audit
     *         asks for, and what #1160 exists to make reportable rather than
     *         derivable-from-sources; add @ref peer_tx_bytes per session slot, and the frames
     *         in flight (one block per send still held by some peer, shared by all). */
    [[nodiscard]] std::size_t buffer_bytes() const noexcept;

    /**
     * @brief The TX cost of ONE session slot, bytes: two frame references, their lanes and
     *        their bookkeeping (#2095, #2195). A per-ABI `sizeof`, so the figure differs by
     *        target.
     *
     * Part of the slot itself: a peer holds a reference to the frame on the wire and to the
     * first one waiting, never a copy; the bytes are in a block shared by every peer the
     * send went to, freed by the last of them to let go. Each further frame waiting, up to
     * @ref kTxWaitDepth in all (#2195), draws one small node from `memory.io` while it waits;
     * this figure does not include them. A departing peer lets go of all of them.
     */
    [[nodiscard]] std::size_t peer_tx_bytes() const noexcept;

    /**
     * @brief Offer every frame held on a full socket its socket again (#2095); any task.
     *
     * ESP-IDF's server selects for read only, so the link has no writable event to wait on.
     * A held frame moves on with this link's own events: a broadcast, a push from another
     * task, the next frame any peer sends and a parked drain each flush every session; a
     * directed push made on the httpd task flushes its own session only. A link that goes quiet
     * with a frame still held needs one more event: this call, or @ref sweep, which makes the
     * same offer (#2979). The application makes either on its own tick, and the link reads no
     * clock. On the httpd task the flush runs in the call; from any other task it is posted.
     * A no-op when nothing is held.
     *
     * A frame a write left partly written completes the same way (#3091): the flush keeps
     * writing while the socket takes whole frames, up to its round bound, and stops at the
     * first write the socket refuses or takes only part of; nothing inside the link waits for
     * the rest. Call @ref sweep or flush_held from the application's loop: a frame larger than
     * the socket's free send buffer completes only on the link's next event or those calls.
     */
    void flush_held();

    /**
     * @brief The application's liveness check (#2198, #2481, @ref transport_t::sweep): a
     *        session owes TX while a frame waits for its socket, and one that owed it and
     *        moved no byte since its record fell below @p deadline is condemned.
     *
     * The verdict is reached here, on the caller's task, under each session's own `tx_m`;
     * the close itself runs on the httpd task, the one that owns the descriptors, through
     * the same flush @ref flush_held makes: in the call when the caller is the httpd task,
     * posted to it otherwise. That flush also offers
     * every frame held on a full socket its socket again (#2979), so the sweep cadence bounds
     * how long a refused frame waits on an otherwise quiet link, and an application that
     * sweeps needs no @ref flush_held call of its own. Counted in
     * @ref stats_t::peers_frozen (and so in @ref stats_t::sessions_condemned); a session that
     * departs before the flush reaches it is not counted.
     *
     * The one RX a session owes is its auth handshake (#2257, @ref set_auth_cb): the server
     * reads each frame whole itself. An unauthenticated session, or an upgraded socket that
     * has not spoken, is stamped with the first @p now that sees it, and once that stamp
     * falls below @p deadline it is closed with @ref kCloseAuthTimeout, by a sweep run on the
     * httpd task the same way, and counted in @ref stats_t::auth_expired.
     *
     * @return The earliest time a session that owes TX, or a stamp still inside the auth
     *         window, is next due (one window, `now - deadline`, after its record); 0 when
     *         none is.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override;

    /**
     * @brief Admission predicate: given the parsed opening GET, return true to admit the
     *        peer or false to refuse it. A refusal is `ESP_FAIL` back to
     *        `esp_http_server`, which abandons the upgrade and closes the socket. @p ctx
     *        is the opaque pointer registered alongside it in @ref set_admission_cb.
     *
     * @p req is a REQUEST-scoped `httpd_req_t*`: `httpd_req_get_hdr_value_str`,
     * `httpd_req_get_url_query_str` and `req->uri` all answer for this handshake. It is
     * valid for the duration of the call and no longer.
     */
    using admission_fn_t = bool (*)(void* ctx, httpd_req_t* req);

    /**
     * @brief What an @ref admission_verdict_fn_t answer does with the handshake it was asked
     *        about — three outcomes, because a handshake can carry a credential of its own.
     *
     * The two-valued predicate cannot express the case that makes @ref set_admission_cb and
     * @ref set_auth_cb composable: a peer whose HANDSHAKE already authenticated it. Without
     * that, installing an auth hook puts every session into the unauthenticated state,
     * including one the predicate just validated — and a peer that presents a header (a
     * native dialer, @ref esp_ws_client_link_t) has no way to send an authentication frame,
     * so it is closed at the deadline however good its credential was (#1245).
     */
    enum class admission_verdict_t : std::uint8_t {
        /** @brief Refuse the handshake: no 101, no session. Identical to answering `false`. */
        REFUSE,
        /** @brief Admit it. With an auth hook installed the session starts UNAUTHENTICATED
         *         and must present a credential frame; without one it is served at once.
         *         Identical to answering `true`. */
        ADMIT,
        /** @brief Admit it AND treat the handshake as its authentication: no credential
         *         frame is asked for, no deadline is armed, and the session is served from
         *         its first data frame even though an auth hook is installed. Identical to
         *         @ref ADMIT on a link with no auth hook. */
        ADMIT_AUTHENTICATED,
        /**
         * @brief Refuse the peer AFTER completing the upgrade: the 101 goes out, then a close
         *        frame with `httpd_ws_config_t::refusal_close_code` (default @ref
         *        kCloseTryAgainLater) and `refusal_close_reason` (#1857).
         *
         * A browser's `WebSocket` API hides the HTTP status of a failed upgrade, so a peer
         * turned away by @ref REFUSE sees a bare close 1006, the same as a network loss. This
         * verdict gives it a code it can read, such as "busy, retry later". It is a refusal
         * in every other respect: no peer slot is claimed, no pending-handshake row is
         * written, no deadline is armed, no frame from the socket is handled, and it is
         * counted in @ref stats_t::peers_refused. The close is written on the httpd task
         * right after the 101, from the server's `ws_post_handshake_cb`, and the server then
         * closes the socket.
         */
        REFUSE_AFTER_UPGRADE,
    };

    /**
     * @brief Admission predicate that can also PRE-AUTHENTICATE the session — the three-valued
     *        form of @ref admission_fn_t, and the one a link serving both browsers (which must
     *        use the in-band frame) and native dialers (which cannot) needs.
     *
     * @p req is a REQUEST-scoped `httpd_req_t*` under the same rules @ref admission_fn_t
     * documents: valid for the duration of the call and no longer.
     */
    using admission_verdict_fn_t = admission_verdict_t (*)(void* ctx, httpd_req_t* req);

    /**
     * @brief Install (or clear, with `nullptr`) an admission predicate consulted on every
     *        opening handshake, in the server's WebSocket PRE-handshake callback — before
     *        the 101 is written, before the session is upgraded, and therefore before any
     *        slot of this link's exists. Unset (the default) admits every peer.
     *
     * The seam a host uses to authenticate the graph WS the same way it gates the rest of
     * its HTTP surface: inspect the handshake request's headers (a session cookie, a
     * shared token) and refuse an unauthenticated peer before it can read or write a
     * single vertex. NOT synchronized — set it once at wiring time, before the link
     * serves; the hook is read on the httpd task with no lock.
     *
     * WHERE it runs is not a detail. `esp_http_server` answers the WebSocket handshake
     * internally and then returns WITHOUT calling the URI handler for that request
     * (`httpd_uri.c`), so a predicate placed in the handler sees only data frames on an
     * ALREADY upgraded socket — never the opening GET, and never in time to stop the
     * upgrade. The server's `ws_pre_handshake_cb` is the one call that gets the parsed
     * GET, so that is where this link installs its thunk, at both registration sites
     * (own-server and adopted-server). The component's `Kconfig` `select`s
     * `HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT` for that reason; the member is present at the
     * component's ESP-IDF floor, so there is no fallback tier.
     *
     * In ADOPTED mode the predicate is scoped to THIS link's WS URI. Registration is
     * per-URI, so the rest of the caller's HTTP surface on that server is not affected.
     */
    void set_admission_cb(admission_fn_t fn, void* ctx) noexcept {
        admission_fn_ = fn;
        admission_verdict_fn_ = nullptr;
        admission_ctx_ = ctx;
    }

    /**
     * @brief Install (or clear, with `nullptr`) the three-valued admission predicate. Same
     *        call site, same timing and same rules as @ref set_admission_cb — the only
     *        difference is that this one may answer @ref
     *        admission_verdict_t::ADMIT_AUTHENTICATED.
     *
     * A SEPARATE name rather than an overload: `set_admission_cb(nullptr, nullptr)` is an
     * existing call, and a second overload would make it ambiguous — a source break on a
     * published surface, to save one identifier.
     *
     * The two forms are ALTERNATIVES, not a pair: installing either clears the other, so a
     * link always has exactly one admission predicate and there is no order in which two
     * could disagree.
     *
     * HOW THE VERDICT REACHES THE SESSION. It does not have to travel at all: since #1334 an
     * @ref admission_verdict_t::ADMIT_AUTHENTICATED verdict CLAIMS THE SESSION HERE, during the
     * pre-handshake, so the slot exists before the 101 is written and carries the verdict as
     * ordinary state (`auth_pending` false, no deadline). It used to be recorded against the
     * socket descriptor instead and consumed at the lazy first-frame claim — which meant the
     * deadline sweep, whose only handle on such a socket was that same row, closed a validly
     * authenticated peer that had simply not spoken yet (#1334).
     *
     * WHAT IT COSTS. A peer slot is charged at the 101 rather than at the first frame. That is
     * the correct charge — the peer is authenticated and entitled — and a link at `max_peers`
     * refuses the upgrade outright, which is a cleaner answer than admitting a peer and killing
     * it at the auth deadline later. The @ref pending_ ledger keeps only the sessions whose
     * entitlement is NOT yet known, which is what its fixed size was always sized for.
     */
    void set_admission_verdict_cb(admission_verdict_fn_t fn, void* ctx) noexcept {
        admission_verdict_fn_ = fn;
        admission_fn_ = nullptr;
        admission_ctx_ = ctx;
    }

    /**
     * @brief What an @ref auth_fn_t answer does with the session it was asked about.
     *
     * Three outcomes and not two, because the frame is specified as a CARRIER rather than as
     * a bearer-token check: a credential that needs one round trip answers ACCEPT on the
     * first frame, and a handshake that needs several (the ed25519/Noise direction this was
     * designed for) answers CONTINUE until it is done. The link's own behaviour is identical
     * either way — it is the hook that knows how many frames its scheme costs.
     */
    enum class auth_verdict_t : std::uint8_t {
        ACCEPT,   /**< @brief Credential good: serve this session from the next frame on. */
        CONTINUE, /**< @brief Not done yet: keep the session unauthenticated, same deadline. */
        REJECT    /**< @brief Credential bad: close with @ref kCloseAuthFailed. */
    };

    /**
     * @brief One @ref auth_fn_t answer: the verdict, an optional frame to send back, and —
     *        on ACCEPT — the identity to bind to the session.
     *
     * Both spans/views are BORROWED for the duration of the call: the link copies whatever
     * it keeps before returning, so a hook may answer out of a stack buffer or its own ctx.
     */
    struct auth_result_t {
        /** @brief What to do with the session. Value-initialises to REJECT so a hook that
         *         forgets to set it fails CLOSED. */
        auth_verdict_t verdict = auth_verdict_t::REJECT;
        /**
         * @brief Bytes to send back to the peer as one BINARY frame, or empty for none.
         *
         * The half of the carrier a bearer token never needs and a handshake cannot work
         * without — a Noise responder's message rides here. Sent BEFORE the session is
         * served (ACCEPT) or closed (REJECT), so a rejected peer can still be told why in
         * its own scheme's language on top of the close code.
         */
        std::span<const std::byte> reply;
        /**
         * @brief The session subject to bind on ACCEPT — ignored on the other two verdicts.
         *
         * TEXT, and printable: an identity that is natively bytes (an ed25519 public key)
         * is spelled by the hook in hex or base64, which is what keeps it reportable through
         * @ref peer_stats_t::subject beside `endpoint_str`. At most @ref kMaxSubjectChars
         * bytes and no NUL byte: an ACCEPT whose subject breaks either rule binds nothing and
         * is answered as a REJECT (closed with @ref kCloseAuthFailed, counted in
         * @ref stats_t::auth_rejected), so a subject is never shortened into another one.
         *
         * This link BINDS it, publishes it, and makes it the session's CALLER CONTEXT
         * (#1846): every later frame of the session reaches the graph under this subject
         * (@ref peer_subject), so the `:acl` gates and a handler's `write_ctx_t::subject` see
         * it in place of the link name. It belongs to the session: it is dropped at close and
         * never read under a later session in the same slot. An empty subject binds nothing,
         * and the session keeps the link-name caller.
         */
        std::string_view subject;
    };

    /**
     * @brief The post-handshake authentication hook: given one whole inbound message from a
     *        not-yet-authenticated session, decide what to do with that session. @p ctx is
     *        the opaque pointer registered alongside it in @ref set_auth_cb.
     *
     * @p payload is the message's bytes, reassembled, and is OPAQUE to this link: it is not
     * decoded, not validated, and never mistaken for a TLV. That opacity is the design (the
     * frame is the permanent carrier, the credential kind is the hook's business), not an
     * omission.
     *
     * @p sockfd is the session's socket descriptor: the SAME key an admission predicate
     * reads from its request with `httpd_req_to_sockfd` at the handshake (#1846). An
     * embedder that admitted a socket provisionally there can therefore act on that session
     * when its credential is accepted, keyed on its own bookkeeping; this link stores
     * nothing for it. The descriptor is stable for the session's life, and is reused by a
     * later session only after this one has closed.
     */
    using auth_fn_t = auth_result_t (*)(void* ctx, int sockfd, std::span<const std::byte> payload);

    /**
     * @brief Install (or clear, with `nullptr`) the post-handshake authentication hook.
     *        Unset (the default) serves every admitted session immediately — the historical
     *        behaviour, and still the right one for a link gated at the handshake.
     *
     * WHY THIS EXISTS ALONGSIDE @ref set_admission_cb. The browser `WebSocket` API cannot
     * set request headers, so a browser peer has no way to present the token an admission
     * predicate reads — leaving embedders a cookie (and the HTTP login endpoint that mints
     * it) or the credential in the URL query string, which leaks it into server logs,
     * browser history and referrers. This hook moves the credential IN-BAND, after the 101,
     * where a browser can send it. Header-based admission is unaffected and both may be
     * installed at once: the predicate still decides the handshake, and this hook then
     * decides the session.
     *
     * WHAT AN UNAUTHENTICATED SESSION GETS: nothing. Between its first frame and its ACCEPT
     * the session exists but is not served — its messages reach this hook and never the
     * graph, it is absent from @ref enumerate_peers, @ref enumerate_peer_stats and
     * @ref peer_link, and a broadcast @ref send skips it. It cannot read a vertex, write
     * one, subscribe, or be discovered by a peer that can.
     *
     * WHAT BOUNDS IT: the application's liveness check, @ref sweep (#2257). The
     * link reads no clock and runs no timer for it: the first check that sees an
     * unauthenticated session stamps it with the check's `now`, and a later check whose
     * `deadline` is past that stamp closes it with @ref kCloseAuthTimeout. The stamp is never
     * extended by the peer's own traffic. A link whose application never makes the check
     * leaves such a session until it departs, as it leaves a frozen peer — and since #1247 so is a
     * SOCKET that completed the 101 and never sent a first frame at all, which has no session
     * to bound and used to live until the HTTP server's own keepalive policy noticed it. That
     * is the "open sockets, say nothing" case the deadline was documented to stop; it is now
     * carried by the pending-handshake ledger (@ref pending_). Without that bound an
     * unauthenticated peer would hold one unit of `max_peers` for as long as it cared to,
     * which on an embedded slot pool is a cheap denial of service — and a NEW exposure, since
     * before this hook existed no unadmitted peer ever reached a slot at all.
     *
     * NOT SYNCHRONIZED — set it once at wiring time, before the link serves; the hook is
     * read on the httpd task with no lock. It runs ON that task, in-call, with no lock of
     * this link held, and must be brief: the task it occupies owns accept, recv and every
     * other session's I/O.
     *
     * IT MUST NOT DESTROY THIS LINK. That is a narrower contract than the graph delivery
     * path carries — an inbound TLV may drive an app teardown in-call (#814) and this link
     * survives it by touching nothing afterwards — and the difference is that the verdict has
     * work to do ON RETURN: the reply to write, the subject to bind, the close code to send.
     * A credential check has no business tearing down the node it is authenticating, so the
     * contract is stated rather than engineered around.
     */
    void set_auth_cb(auth_fn_t fn, void* ctx) noexcept;

    /**
     * @brief WebSocket close code for a session the auth hook REJECTED — RFC 6455
     *        application range (4000–4999), mnemonic for HTTP 401.
     *
     * Distinct from @ref kCloseAuthTimeout on purpose: "your credential was refused" and
     * "you were too slow" call for different client behaviour (re-prompt versus retry), and
     * a client that has to guess which one it hit will guess wrong. Picked once, here.
     */
    static constexpr std::uint16_t kCloseAuthFailed = 4401;
    /** @brief WebSocket close code for a session that ran out the auth deadline —
     *         mnemonic for HTTP 408. See @ref kCloseAuthFailed for why the two differ. */
    static constexpr std::uint16_t kCloseAuthTimeout = 4408;
    /**
     * @brief WebSocket close code for a session torn down by @ref close_peer — mnemonic
     *        for HTTP 403.
     *
     * Distinct from the two auth codes for the same reason they are distinct from each
     * other: "your access was revoked" calls for different client behaviour (stop
     * reconnecting) than "your credential was refused" (re-prompt) or "you were too
     * slow" (retry), and a revoked controller that reads its close as a network fault
     * will reconnect forever.
     */
    static constexpr std::uint16_t kCloseRevoked = 4403;
    /** @brief RFC 6455 §7.4.1 "Try Again Later": the default close code of an
     *         @ref admission_verdict_t::REFUSE_AFTER_UPGRADE refusal (#1857). */
    static constexpr std::uint16_t kCloseTryAgainLater = 1013;
    /** @brief Longest `httpd_ws_config_t::refusal_close_reason` sent, bytes: a close frame's
     *         125-byte payload less its 2-byte code (RFC 6455 §5.5). */
    static constexpr std::size_t kMaxCloseReasonBytes = 123;
    /** @brief Longest @ref auth_result_t::subject a session stores; an ACCEPT with a longer
     *         one is answered as a REJECT. Sized to hold a hex-spelled 32-byte public key (64
     * chars) with room for a scheme prefix. */
    static constexpr std::size_t kMaxSubjectChars = 127;
    /**
     * @brief How many upgraded sockets may be awaiting their first data frame at once on a
     *        link with an authentication hook installed — the size of the pending-handshake
     *        ledger, and therefore a HARD bound on concurrent un-spoken upgrades.
     *
     * WHAT AN ENTRY IS. One row per socket that passed admission, whose entitlement is NOT YET
     * KNOWN, and which has not yet claimed a session — carrying the `now` of the first liveness
     * check that saw it (#1247, #2257). It is a handoff between two points of the SAME
     * connection's setup, not a table: the row is consumed at the lazy first-frame claim, or
     * reaped by the deadline sweep a liveness check posts, whichever comes first. A link with no
     * auth hook records nothing and is bounded by nothing here — and neither does a handshake that
     * already authenticated its peer (#1334), which claims its session outright instead of waiting
     * in a ledger for an answer it has already given.
     *
     * WHAT THE BOUND COSTS, and it is not "nothing". The `max_open_sockets`+1-th silent
     * upgrade cannot be admitted, so the handshake is REFUSED: `ws_pre_handshake` answers
     * `ESP_FAIL`, `esp_http_server` abandons the upgrade and closes the socket, and the
     * refusal is counted in @ref stats_t::peers_refused. That is deliberate and was ruled on
     * (#1247): the alternative — sizing this so overflow is "unreachable by construction" and
     * asserting the invariant — is an invariant checked by reasoning rather than by the build,
     * and on an MCU an `assert` is an `abort()` in the field. Exhaustion in this project is
     * answered BY VALUE (ADR-0065's nothrow `try_alloc`, the egress store that drops and
     * counts a frame rather than truncating it), and this ledger is not the one component that
     * dies instead. Refusing is also the only arm that can be exercised AND ablated by a test,
     * so it does not ship unverified.
     *
     * WHY IT IS NOT REACHED IN PRACTICE. A row lives only for the gap between the 101 and that
     * peer's first frame, bounded above by the application's auth deadline, so the ledger holds
     * at most the upgrades in flight in one deadline window. 24 is above any `max_open_sockets` an
     * ESP node runs — but "above" is a sizing argument, not a proof, which is exactly why the
     * overflow arm exists and behaves.
     */
    static constexpr std::size_t kMaxPendingHandshakes = 24;
    /** @brief Former name of @ref kMaxPendingHandshakes, kept so an embedder that read the
     *         0.12.0 constant still compiles. The ledger it sizes holds a row per pending
     *         handshake rather than per pre-authenticated one (#1247) — and since #1334 a
     *         pre-authenticated handshake takes no row at all, so the old name now describes
     *         the one population the ledger does NOT hold. Kept anyway: it is a compatibility
     *         name, not a description. */
    static constexpr std::size_t kMaxPreauthenticated = kMaxPendingHandshakes;

   private:
    struct gate_t;            // the handler-admission gate + teardown barrier (in the .cpp)
    struct session_t;         // one peer slot's connection state (defined in the .cpp)
    struct session_ref_t;     // a session identity that survives fd reuse (defined in the .cpp)
    struct tx_block_t;        // one outbound frame's bytes, shared by its peers (the .cpp)
    struct tx_frame_t;        // one peer's reference to a frame (defined in the .cpp)
    struct tx_wait_t;         // one frame waiting behind a peer's wire frame (the .cpp)
    struct detach_req_t;      // the teardown session-detach work item (defined in the .cpp)
    struct close_req_t;       // the close_peer work item (defined in the .cpp)
    class peer_resolution_t;  // one RESOLUTION's directed endpoint (defined in the .cpp)

    /** @brief Bytes a peer's routable name needs, NUL included: `p`, up to the 10 digits of
     *         a 32-bit slot index, `~`, up to the 10 digits of its generation, and the
     *         terminator. */
    static constexpr std::size_t kSlotNameChars = 24;
    /**
     * @brief A peer's routable name, `p<slot>~<gen>` (ADR-0073 §2), held in place.
     *
     * A pure function of the slot's handle with a fixed upper length, so it is an array rather
     * than an owned string: a claim, a departure and every log line that names a peer cost
     * no allocation (#1880).
     */
    struct slot_name_t {
        std::array<char, kSlotNameChars> text{}; /**< @brief The name, NUL-terminated. */
        std::uint8_t len = 0;                    /**< @brief Characters before the NUL. */
        /** @brief The name as a view (no NUL). */
        [[nodiscard]] std::string_view view() const noexcept { return {text.data(), len}; }
        /** @brief The name, NUL-terminated, for a log line. */
        [[nodiscard]] const char* c_str() const noexcept { return text.data(); }
        /** @brief True when no name is held (a free slot, or nothing owed). */
        [[nodiscard]] bool empty() const noexcept { return len == 0; }
    };

    /**
     * @brief Take a resolution handle for @p slot at its CURRENT generation — the object
     *        @ref peer_link returns (#1013). Caller holds @ref peers_m_.
     *
     * Deduplicated per LIVE SESSION: two callers that resolve the same peer between two
     * claims share one handle, which is safe precisely because they resolved against the
     * same generation. Returns nullptr only when the pool could not be grown, and a
     * refused resolution is an honest "no such peer" rather than a handle that might
     * outlive its session.
     */
    [[nodiscard]] peer_resolution_t* acquire_resolution(session_t* slot);
    /**
     * @brief Retire @p slot's resolution handle, if it holds one — the session it named
     *        is over (@ref peers_m_ held).
     *
     * @param inert When true the handle is also unbound from the link, for the teardown
     *              path that LEAKS the slot shell rather than freeing it: the handle must
     *              land on valid, inert memory rather than dereference an abandoned slot.
     */
    void retire_resolution(session_t* slot, bool inert);

    // --- httpd trampolines (static; recover `this` from req->user_ctx / work arg) ---
    static esp_err_t ws_handler(httpd_req_t* req);  // the WS URI handler (data frames)
    /**
     * @brief `ws_pre_handshake_cb`: run @ref set_admission_cb's predicate against the
     *        parsed opening GET, before the server writes the 101.
     *
     * Registered at BOTH construction sites. Like @ref ws_handler it recovers the link
     * through the gate (`req->user_ctx`) and registers on the gate's barrier for the
     * duration of the predicate, so a concurrent destructor joins it instead of freeing
     * the members it reads.
     */
    static esp_err_t ws_pre_handshake(httpd_req_t* req);
    /**
     * @brief `ws_post_handshake_cb`: the server's call right after it writes the 101. For a
     *        handshake @ref ws_pre_handshake refused after the upgrade (#1857) it writes the
     *        close and answers `ESP_FAIL`, which has the server close the socket; for any
     *        other it answers `ESP_OK`.
     *
     * Registered at both construction sites beside @ref ws_pre_handshake, and resolved
     * through the gate and registered on its barrier the same way.
     */
    static esp_err_t ws_post_handshake(httpd_req_t* req);
    /** @brief Write the refusal close on the just-upgraded @p fd (httpd task only). */
    void refuse_upgraded(int fd);
    static void on_session_closed(void* slot_ctx);  // free_ctx_fn: a peer departed
    /** @brief The httpd_queue_work fn: flush the link behind @p gate_arg (its gate, never a
     *         frame), registered on the gate's depth while it runs. */
    static void tx_work(void* gate_arg);
    /** @brief What one frame write came to (@ref write_frame). */
    enum class tx_outcome_t : std::uint8_t {
        SENT, /**< @brief The whole frame is on the wire. */
        /** @brief The socket had no room for the rest of the frame. From a flush the frame
         *         stays held, with what the socket did take counted in its `sent`; from
         *         @ref send_now it means nothing was taken within the bound, so the frame is
         *         dropped and the session stalled (#2921). */
        HELD,
        FAILED /**< @brief A hard socket error, or a frame cut off part-way: the frame is lost
                *          and the session condemned (#2921, #951). */
    };
    /**
     * @brief Offer every session its turn on the wire, or @p only when given, never waiting on
     *        a socket; a session with frames still waiting goes round again, up to the bound
     *        the definition gives (httpd task only: from @ref tx_work, from a drain parked
     *        inside @ref pace_rx, from the handler entry, or from @ref run_here).
     * @return Whether any frame moved — written, finished, or released as a skip.
     */
    bool flush_egress(session_t* only = nullptr);
    /**
     * @brief Write @p s's frame on the wire and then at most one newer, never waiting on its
     *        socket; sets @p backlog when a third is waiting (httpd task only).
     * @return Whether any frame of this session moved.
     */
    bool flush_peer(session_t* s, bool& backlog);
    /** @brief What @ref run_here did with its work. */
    enum class here_t : std::uint8_t {
        OFF_TASK, /**< @brief The caller is not the httpd task: nothing ran, post it. */
        RAN,      /**< @brief The work ran in the call. */
        DEFERRED  /**< @brief On the httpd task inside a flush, or the gate is shut: nothing
                   *          ran, and nothing is to be posted. */
    };
    /**
     * @brief Run @p work in the call when the caller is the httpd task (#3091), registered on
     *        the gate's depth unless inside this link's handler frame, as @ref tx_work is.
     *
     * Inside a running flush the work does not run and a flush is owed to the link's next
     * event (@ref tx_held_). Any other task gets @ref here_t::OFF_TASK and posts the work.
     *
     * The httpd task is known once the link has run on it: its first handshake, frame or work
     * item. Before that, a call from an application's own work item on the httpd task reads as
     * another task's and posts once, as it would have before #3091; the link has no earlier
     * point that is certain without a post of its own.
     */
    here_t run_here(function_ref_t<void()> work);
    /** @brief Condemn the session @p to names as frozen (#2198), counted; httpd task only. */
    void close_frozen(const session_ref_t& to);
    /** @brief Write @p f to @p fd from `f.sent` on, inside one frame bracket: without waiting
     *         (@p nonblock, a flush) or within the send bound (finishing it ahead of a reply). */
    tx_outcome_t write_frame(httpd_handle_t h, int fd, session_t& s, tx_frame_t& f, bool nonblock);
    /** @brief The rest of @p f's wire bytes from `f.sent` on — its header, its gathered bytes
     *         and a retained value's links — through the session's send override. */
    static esp_err_t write_rest(httpd_handle_t h, int fd, const tx_frame_t& f);
    /** @brief Finish a frame a flush left part-way on @p slot's socket before anything else
     *         is written to it, within the send bound (httpd task only).
     *  @return False when it could not be finished (the session is then condemned). */
    bool finish_wire(session_t* slot, int fd);
    static void detach_work(void* req_arg);  // httpd_queue_work fn: teardown detach
    static void close_work(void* req_arg);   // httpd_queue_work fn: one close_peer

    // --- instance handlers (run on the httpd task) ---
    esp_err_t on_data_frame(httpd_req_t* req);  // recv one WS frame, (reassemble,) deliver
    /**
     * @brief Charge one inbound frame of @p frame_bytes to the current DRAIN, first waiting
     *        for this core's idle task to run if the drain's budget is already spent
     *        (ADR-0085; httpd task only).
     *
     * A drain is the run of frames this link consumes while its core never idles. The
     * budget is the build's `tr::net::kRxDrainFrames` / `tr::net::kRxDrainBytes`; either
     * one spent ends the drain. The wait blocks the httpd task on a semaphore the core's
     * idle hook gives, so the frame's payload, and everything queued behind it, stays in
     * the socket until then, and TCP flow control holds the peer. No timer, no clock read.
     * Compiled to nothing when both budgets are zero. Every frame is charged, control frames
     * (ping, close) included: each costs the same handler pass. A drain belongs to the core
     * it started on; a task that migrated starts a new one (see ADR-0085, dual core).
     *
     * The budget is the LINK's (#2958): every session's frames count toward it, and no
     * session's own count makes the drain wait, because the wait holds the task every session
     * shares. In-call replies never make it wait either: a session's replies past what lwIP can
     * hold unacknowledged for it go through its own queue (@ref send_in_call, ADR-0085 §7).
     * The wait ends at the core's next idle pass, or at the first @ref sweep or
     * @ref flush_held (@ref release_drain) after the wait began; a release made while no
     * drain waits is dropped. While this link is the only waiter on its core's idle gate, a
     * core whose idle task does not run holds the link for at most one application tick; a
     * second link parked on the same core can take that wake-up (the gate's semaphore is
     * binary), and this one then waits for the next. A frame that arrives while the task is
     * parked still waits for that park.
     *
     * The wait is also where this link's held frames go out while it lasts. The parked
     * task is the httpd task, the one that writes them, so a frame stored by another task
     * is flushed from inside the wait (@ref flush_egress) and the wait goes on: egress wakes the
     * park, and only an idle pass or the application's tick ends it, so no peer can buy ingress
     * by provoking egress.
     */
    void pace_rx(void* sess_ctx, std::size_t frame_bytes);
    /** @brief Make @p s a member of the drain tagged @p tag: a link whose drain has another tag
     *         starts this one, and a tally of another drain starts at zero (httpd task only;
     *         see @ref pace_rx). */
    void join_drain(session_t& s, std::uint16_t tag);
    /** @brief Wake a drain parked for idle so it flushes the frame just stored (any task; the
     *         producer's side of the idle-gate handshake, after the store). */
    void egress_posted() noexcept;
    /** @brief End a drain parked in @ref pace_rx from the application's tick (@ref sweep,
     *         @ref flush_held), as an idle pass would (#2958). Any task; never blocks. */
    void release_drain() noexcept;
    /**
     * @brief Turn @p fd into a peer slot: enforce `max_peers`, take a free or fresh slot,
     *        name it, stamp its identity and its authentication state (httpd task only;
     *        @ref peers_m_ must ALREADY be held).
     *
     * ONE claim, TWO edges (#1334). A plain @ref admission_verdict_t::ADMIT session is claimed
     * LAZILY, on its first data frame, because that is the first moment this link hears from it
     * at all — `esp_http_server` answers the 101 itself and never calls the URI handler for the
     * opening GET. A session the predicate answered @ref
     * admission_verdict_t::ADMIT_AUTHENTICATED for is claimed EAGERLY, in @ref
     * ws_pre_handshake, because its entitlement is already known there and the ledger that
     * used to carry the verdict across the gap could only bound it with a deadline it can never
     * answer (see @ref pending_).
     *
     * @param fd            The socket the session is claimed for.
     * @param authenticated The handshake already established this peer's entitlement, so the
     *                      session is claimed SERVED: no `auth_pending`, and — the point of
     *                      #1334 — nothing for the deadline sweep to fire on.
     *
     * @return the claimed slot, or nullptr when `max_peers` is spent. The refusal is answered
     *         by value because its COUNTING differs per edge: the first-frame caller counts it
     *         itself, while the pre-handshake caller folds it into the one refusal count the
     *         abandoned upgrade already carries (#1334 — never both).
     */
    [[nodiscard]] session_t* claim_session(int fd, bool authenticated);
    /**
     * @brief Recycle a departed peer's slot and report what the routing plane is still
     *        owed — the departed peer's NAME, or an empty name for nothing.
     *
     * Deliberately does NOT fire the departure notifier itself (#960). The caller holds
     * the handler gate to reach this at all, and the notifier is an unbounded foreign
     * callback into router → graph; firing it here would run it under that mutex. The
     * name comes back instead and @ref on_session_closed fires it with the gate released.
     */
    [[nodiscard]] slot_name_t reclaim_slot(session_t* slot, peer_handle_t& handle);
    /**
     * @brief Fire the routing plane's eviction hook for the departed @p peer.
     *
     * MUST be called with neither `peers_m_` nor the handler gate's mutex held — the
     * precondition `bus_link_t::notify_peer_down` documents. The caller keeps the link
     * alive across it by registering on the gate's barrier, not by holding its lock.
     * In FLAT mode the hook is the WHOLE link's, so it waits for the last open session
     * (@ref open_sessions, #889).
     */
    void notify_departed(peer_handle_t handle, std::string_view peer);
    /**
     * @brief Announce a newly claimed slot as a live, named session (#1223 step 2).
     *
     * The arrival twin of @ref notify_departed, and the ESP-side parity for
     * `slot_server_t::publish_peer_up`: this link has the same positional-slot plane
     * (@ref slot_name, first-free reuse), so it has the same slot-recycling identity problem
     * and needs the same anchor. Fired at the CLAIM edge — this link's "the session is now
     * usable" transition, which is the lazy first-frame claim for an ordinary session and the
     * pre-handshake for a session the admission predicate already authenticated (#1334) — and,
     * like its twin, with neither `peers_m_` nor the gate's mutex held, because the notifier
     * re-enters the graph.
     * FLAT mode announces no session: it has one routing identity for every tab it carries.
     * Its whole link comes up instead, when this session is the only one open (#2835).
     */
    void notify_arrived(peer_handle_t handle, std::string_view peer);
    /**
     * @brief How many slots are open — the flat mode's "is the link up" question (#889,
     *        #2835): none after the last departure, one at the first arrival.
     *
     * Asked by @ref notify_departed after @ref reclaim_slot has already cleared the
     * departing slot's `open` under `peers_m_`, so it never counts the departed session.
     * Takes `peers_m_`; must not be called holding it.
     */
    [[nodiscard]] std::size_t open_sessions() const;
    void deliver(peer_handle_t peer, std::span<const std::byte> frame);
    // ONE gather-copy behind the destination's waiting frames (a full queue refuses it,
    // counted), then the one doorbell (#2095, #2195, #2146). Drops the frame (counted,
    // never aborting) when the large class is spent, on OOM, or when the flush cannot be
    // posted. The destination is a SESSION, never a bare fd — see @ref session_ref_t.
    /** @brief Stage @p iov for @p to and ring the doorbell; @p in_call tags an in-call reply
     *         queued past its session's bound, which later in-call replies queue behind
     *         (#2971). */
    void queue_send(const session_ref_t& to, std::span<const std::span<const std::byte>> iov,
                    bool in_call = false);
    /**
     * @brief Queue a RETAINED frame to @p to (RFC-0028 §6.9): the WebSocket header and
     *        @p head are copied into the peer's waiting frame's inline buffer, and the frame
     *        keeps one reference to @p value, whose links the flush writes after them.
     *
     * Falls back to the gathered @ref queue_send when the header and head do not fit the
     * inline buffer; every other refusal is the same counted drop @ref queue_send makes.
     */
    void queue_send_retained(const session_ref_t& to,
                             std::span<const std::span<const std::byte>> head,
                             const graph::value_t& value, const graph::delivery_lane_t& lane);
    /**
     * @brief The one store every queued send makes: a reference to @p blk behind @p to's
     *        waiting frames under its `tx_m`, by @p lane (#2095, #2195). A SAMPLE replaces
     *        its path's waiting frame and a best-effort STREAM at its depth or the peer's
     *        cap sheds its oldest, both counted as `tx_conflated`; a full reliable or control
     *        lane, a full queue or a refused node draw refuses it, counted. A null @p blk is the
     * counted drop of a
     *        @p total -byte frame.
     * @return True when the frame reached @p to's queue, stored or refused there: the caller
     *         then rings @ref ring_doorbell, once for the whole burst (#2146), so a socket
     *         that reopened is offered what it holds.
     */
    [[nodiscard]] bool stage(const session_ref_t& to, tx_block_t* blk, std::size_t total,
                             const graph::delivery_lane_t& lane, bool in_call = false);
    /**
     * @brief A burst's ONE doorbell (#2146), after every frame of it is stored. On the httpd
     *        task it flushes in place (#3091): @p s after a directed send, every session
     *        after a broadcast (@p s null). From any other task it wakes a parked drain and
     *        posts the link's flush; when the control queue refuses the flush, every waiting
     *        frame still holding @p blk is taken back and counted.
     */
    void ring_doorbell(session_t* s, tx_block_t* blk, std::size_t total);
    /**
     * @brief The broadcast: snapshot every open, authenticated peer in on-stack chunks,
     *        store one shared block, built by @p build on the first destination, behind each
     *        one's waiting frames, then @ref ring_doorbell once. @p epoch is the link's epoch
     *        the frame is for, read at the send's entry and compared under the lock of each
     *        chunk's snapshot: in another one the rest of the fan-out is shed, counted.
     */
    void fan_out(function_ref_t<tx_block_t*()> build, std::size_t total,
                 const graph::delivery_lane_t& lane, std::uint32_t epoch);
    /** @brief Gather @p prefix then @p iov once into a new block (one reference, the
     *         caller's), keeping @p value when given; null when the large class is spent
     *         (counted) or `memory.io` refuses. */
    [[nodiscard]] tx_block_t* make_block(std::span<const std::byte> prefix,
                                         std::span<const std::span<const std::byte>> iov,
                                         const graph::value_t* value);
    /** @brief A retained frame's block (RFC-0028 §6.9): its WebSocket header and @p head,
     *         with @p value kept by reference. */
    [[nodiscard]] tx_block_t* make_retained(std::span<const std::span<const std::byte>> head,
                                            const graph::value_t& value);
    /** @brief Drop one reference to @p b (null is a no-op); the last frees it. Needs no link. */
    static void drop_block(tx_block_t* b);
    /** @brief Post this link's ONE flush to the httpd task unless one is already posted.
     *  @return False when the control queue refused it. */
    bool post_flush(httpd_handle_t h);
    /** @brief Count a frame of @p to's that a newer one replaced or shed, on the link and on
     *         the session it was gathered for (takes @ref peers_m_). */
    void note_tx_conflated(const session_ref_t& to);

    /**
     * @brief Send a directed reply to @p to RIGHT NOW — the fork @ref queue_send is not
     *        (httpd task, inside this link's handler frame; @ref peers_m_ must NOT be held).
     *
     * The #1494 fix. A reply serviced in-call is already on the task that owns the
     * descriptor, so marshalling it costs a gather-copy, a pool slot and a round through
     * the control mbox to arrive at the same socket write — and the mbox's one-message-per
     * -pass drain is what put that issue's throughput cliff at the pool depth (the in-call
     * reserve is claimable once per drain, not once per request, so a pipelining client's
     * reply falls into the general pool and an in-call send never waits). Off the queue,
     * a reply cannot be lost to a full pool, a full mbox or a fan-out's occupancy, and it
     * can strand no slot on any ESP-IDF. The definition carries the full argument.
     *
     * That holds up to the session's per-drain reply bound (ADR-0085 §7, #2942). A reply
     * past it goes through @ref queue_send like any other send, so it can be refused and
     * counted in @ref stats_t::enqueue_drops: by a full control lane or by a second large
     * block for the session. Staged, it is flushed in the call (@ref ring_doorbell). On a core
     * whose idle hook is not installed there is no drain and no bound: every reply is written
     * in-call.
     *
     * Accounted exactly as @ref flush_peer accounts a held frame: the same two liveness
     * tests, @ref note_tx_skip for a peer that is gone and @ref note_tx_result for a
     * result that names one. A single-span reply is written from the CALLER's memory with
     * no copy at all; a rope is gathered through the link's one reply scratch, used and
     * released inside this call and posted nowhere. A frame a flush left part-way on the
     * same socket is finished first (@ref finish_wire).
     *
     * A reply the socket took nothing of within the bound marks the session stalled, and a
     * whole one ends the stall (#2921): a stalled session's replies do not wait.
     *
     * @param to  The destination session, resolved and identity-checked by the caller.
     * @param iov The reply, as the rope's segments — sent as ONE WebSocket frame.
     */
    void send_in_call(const session_ref_t& to, std::span<const std::span<const std::byte>> iov);

    /** @brief Draw the once-per-link RX scratch (`memory.state`) and the in-call reply
     *         scratch frame and a declared large class (`memory.io`), at the sizes the
     *         constructor resolved. They are sized by the integrator's knobs, so a store
     *         that refuses any of them is a sizing bug: the constructor aborts naming it
     *         (`mem::exhausted_at_init`, ADR-0083, #1880). Per-peer frames are drawn per
     *         session slot instead (@ref peer_tx_bytes). */
    void alloc_buffers();
    /** @brief Empty @p frame of session @p s, dropping its block reference and, for a block
     *         of the large class, @p s's hold on it (#2908). Needs no link, so it is safe on
     *         any task that owns the frame. */
    static void release_frame(session_t& s, tx_frame_t& frame);
    /** @brief Return @p w, its frame already moved out or released, to where stage took
     *         it from: @p s's spare, or the egress store (#2195). Under `tx_m`. */
    void free_waiting(session_t& s, tx_wait_t* w);

    /**
     * @brief Per-session SEND accounting (takes @ref peers_m_ — callers must not hold
     *        it): @p out FAILED condemns the session at once; HELD (nothing taken within
     *        the bound) is a counted drop and nothing more (#2921).
     *
     * No count of timeouts closes a session: @ref send_in_call marks a session whose reply
     * was not taken stalled, its next replies are written without waiting (@ref send_now),
     * and one that stays stopped owes bytes to the application's liveness check
     * (@ref sweep), which closes it. Fed by every send that names a peer;
     * it is the peer's OWN socket that did not accept the bytes, so the destination is the
     * culprit by construction (#835). Keyed by @ref session_ref_t and not by fd: a
     * result carried back for a session that has since departed must strike NOBODY, and
     * charging it to whoever inherited the descriptor condemns a stranger (#954).
     */
    void note_tx_result(const session_ref_t& to, tx_outcome_t out, std::size_t bytes);

    /**
     * @brief Resolve @p to to the socket it may be sent on RIGHT NOW, or refuse it
     *        (takes @ref peers_m_ — callers must not hold it).
     *
     * The one question every producer and every queued send asks before spending anything
     * on a socket, and the checkpoint the fd-reuse hazard is closed at for everything that
     * happens AFTER a reference is minted (#954). It answers three at once, all of which
     * must hold: the reference still names the session it was minted for (@ref
     * session_ref_t::gen), that session is still open, and the link has not condemned it — the
     * link's OWN verdict, readable the instant it was reached, rather than the server's, which only
     * becomes true once a queued close it may never run has run.
     *
     * It cannot answer for the window BEFORE the mint: a caller that resolved a peer's
     * endpoint and is preempted before sending mints from the slot's generation as it is
     * THEN, so this check passes for whoever holds the slot at that moment. See
     * @ref session_ref_t and #1013.
     *
     * @retval -1  Do not send. The session departed, a DIFFERENT session now holds the
     *             slot (and possibly the same descriptor), or this one is condemned.
     */
    [[nodiscard]] int live_fd(const session_ref_t& to) const;

    /**
     * @brief Force @p fd's session closed without asking the control queue for anything
     *        (takes nothing; must run on the httpd task).
     *
     * `httpd_sess_trigger_close` is `httpd_queue_work(httpd_sess_close, …)` — the same
     * loopback control socket, drained by the same single task that is serialized behind
     * this fd's queued sends, and on the default non-blocking path an enqueue past that
     * socket's mbox is dropped inside lwIP while still reporting success. So a close
     * requested through it can be delayed by the backlog it exists to clear, or lost with
     * no error at all. `shutdown` is not a request of the server: it takes effect
     * immediately, makes every later write on the socket fail at once, and raises the
     * readable-at-EOF event that gets the session reaped through httpd's own select arm.
     * It never frees the descriptor, so httpd keeps sole ownership of the fd's lifetime.
     */
    void condemn(int fd);

    /**
     * @brief Count a frame the shared control queue would not take (takes nothing).
     *
     * The demoted half of the old accounting: a refused enqueue is charged to the link,
     * never to a session — see @ref enqueue_drops.
     */
    void note_enqueue_drop(int fd, std::size_t bytes);

    /**
     * @brief Count a delivered inbound MESSAGE on @p slot (takes @ref peers_m_ — callers
     *        must not hold it), at reassembly-complete granularity.
     *
     * Message granularity, not WS-fragment granularity, is the whole point: it makes a
     * sending client's `tx_frames` directly comparable with this side's `rx_frames`.
     * Called BEFORE the delivery, never after — the delivery runs the app in-call and the
     * app may destroy this link (#814), after which the slot is gone.
     *
     * A no-op, taking no lock and reading no clock, unless
     * `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` is on (#1663).
     */
    void note_rx_message(session_t* slot, std::size_t bytes);

    /** @brief Count an inbound message discarded before delivery (a refused fragment, chain
     *  or copy) on @p slot — takes @ref peers_m_. */
    void note_rx_drop(session_t* slot);

    /**
     * @brief Count a queued frame that @ref tx_work skipped rather than attempted
     *        (takes @ref peers_m_ — callers must not hold it).
     *
     * A skip is deliberately NOT evidence for the stall verdict (see
     * @ref note_tx_result): the peer departed, or it was already condemned and the
     * verdict is in. It IS still a frame this connection never received, so it belongs
     * in the cumulative count — that count answers "did anything get lost toward this
     * peer?", which the stall flag (cleared on every whole frame) never could.
     *
     * @p to is the destination identity minted when the frame was ENQUEUED, and its
     * `(slot, gen)` pair must still match for the charge to land — the same test
     * @ref live_fd makes. A skip fires exactly when a peer just departed, which is
     * exactly when lwIP recycles its descriptor number and the slot is reclaimed, so
     * charging by fd alone — or by slot pointer alone — would hand the departed peer's
     * lost frame to whichever fresh session inherited it (#954).
     */
    void note_tx_skip(const session_ref_t& to);

    /**
     * @brief Apply this link's whole per-socket policy to a freshly-upgraded socket.
     *
     * All of it on the peer's own fd, at admission and nowhere else: `SO_SNDTIMEO` of
     * @ref send_timeout_ms, `TCP_NODELAY`, `SO_KEEPALIVE` with the idle/interval/count
     * tunables that make a peer vanishing without a FIN detectable at all (#957 — no way an
     * inbound session ends is a timer, and an LRU purge fires on socket exhaustion rather
     * than on idleness, so such a peer otherwise holds its slot and one unit of
     * `max_peers` forever), and a send
     * override so a SHORT write is seen. Nothing touches the server's configuration, so
     * REST sockets on the same instance keep their long bound and the owner's keepalive
     * setting — and, by the same token, this link does not depend on an adopted server
     * having enabled keepalive.
     */
    void bound_socket(int fd) const;

    /**
     * @brief Sample the httpd task's free-stack high-water mark and, ONCE, name a thin
     *        one (#955). Runs on the httpd task, at the session-claim edge only.
     *
     * The stand-in for a check of precondition 1 of the adopting ctor: nothing can read an
     * adopted server's configured `stack_size`, but a task's minimum-ever free stack is
     * readable. The mark is a running MINIMUM, so a sample taken at a claim already
     * reflects every deep delivery the task has served before it — one connection late,
     * which is the price of not paying an O(free-stack) scan per frame.
     *
     * It cannot prevent the overflow it is looking for; it converts the resulting
     * stack-protection reboot from an unrelated-looking flake into a named cause. Latched
     * after one report so a misconfigured node logs once rather than per connection —
     * and so the scan itself stops once its answer is known.
     */
    void check_httpd_stack();

    /**
     * @brief The per-session send override (`httpd_send_func_t`): the default write,
     *        plus the check `esp_http_server` does not do.
     *
     * IDF treats any non-negative return from the send function as a delivered frame,
     * but lwIP returns the PARTIAL count when a bounded write expires mid-buffer. Half a
     * WebSocket frame on the wire destroys the framing for everything after it, so this
     * turns a short write into an error AND closes the session at once — the one case
     * where "drop the frame, keep the socket" is unsound, and one a short bound makes
     * more likely rather than less.
     *
     * It judges the FRAME, not just the buffer (#951). `esp_http_server` writes its own
     * frames (a PONG, a CLOSE echo) as two calls to this function — the header, then the
     * payload — and a frame the link left part-way is finished by a later write, so a write
     * that puts nothing on the wire loses a whole frame only when it is the frame's first. A
     * failure on a later one leaves the peer holding a header promising bytes that never
     * arrive, which is the same unparseable stream a short write produces and is judged the
     * same way. The frame boundary comes from the caller's bracket (@ref write_frame,
     * @ref send_now).
     */
    static int send_guarded(httpd_handle_t handle, int fd, const char* buf, std::size_t len,
                            int flags);
    /**
     * @brief @ref send_guarded over @p iovcnt parts as ONE `sendmsg` (#2891): the write every
     *        frame of the link's own takes, so a small frame is one TCP segment, header and
     *        payload together. Same verdicts, same return convention.
     */
    static int send_gathered(httpd_handle_t handle, int fd, ::iovec* iov, std::size_t iovcnt,
                             int flags);
    /** @brief Non-empty parts one write of @ref write_rest gathers: a gathered frame's header
     *         and payload, or a retained frame's head and two links. More take more writes. */
    static constexpr std::size_t kWriteParts = 3;

    /**
     * @brief Handle a detected stream desynchronisation on @p slot's socket: log it and
     *        close that session at once (takes @ref peers_m_).
     *
     * Takes the SLOT, not the fd. @ref send_guarded is inside the write when it calls
     * this, on the httpd task, so the server's own session table is authoritative about
     * who owns that descriptor at that instant and hands the slot over directly — no
     * generation check is needed here, and no fd-keyed rescan either (#954).
     *
     * @param cause    Which shape it was, for the log: a short write, or a frame truncated
     *                 after its header reached the wire (#951). One verdict, two causes.
     * @param on_wire  Bytes of the frame the socket accepted before the failure.
     * @param lost     Bytes of it that never left, and never will.
     */
    void note_send_desync(session_t* slot, const char* cause, std::size_t on_wire,
                          std::size_t lost);

    /**
     * @brief Draw the handler-admission gate from `memory.state` and point it at this link.
     *        A refusal aborts the constructor (`mem::exhausted_at_init`) before any handler
     *        is registered — the gate is what makes a registered handler safe to dispatch.
     */
    void open_gate();

    /**
     * @brief Teardown step ZERO: stop every dispatch into this link, and join the one
     *        that is already inside it.
     *
     * The barrier the URI unregister is not. `esp_http_server` copies the WebSocket
     * route (`handler` + `user_ctx`) into each session as it answers the handshake and
     * only clears it when that session is deleted, so unregistering the URI stops new
     * handshakes and nothing else: already-upgraded peers keep dispatching frames into
     * the handler with the registered `user_ctx`. Registering the GATE as that
     * `user_ctx` is what makes the pointer survivable — after this call the gate holds
     * no link, so a later dispatch is refused (httpd closes that socket) and a later
     * `free_ctx` is inert. The wait for an in-flight handler frame is deliberately
     * unbounded: unlike the session detach, which leaves the slots to its work item,
     * there is no hand-off for the link itself. A destructor running ON the server's task IS that
     * frame and skips the wait — the #814 case, and equally the proof that no other frame can be in
     * flight, since `esp_http_server` dispatches from one task.
     */
    void close_gate();

    /**
     * @brief Adopted-mode teardown step 1: retire the session contexts the adopted
     *        server would otherwise run a `free_ctx` on.
     *
     * Every admitted session carries `httpd_sess_set_ctx(handle, fd, slot,
     * on_session_closed)`, so an external server that outlives us would run that
     * `free_ctx` into freed memory on the peer's next disconnect (or at its own
     * `httpd_stop`). This clears each session's ctx AND free_ctx *from the server's own
     * task* — the only context in which the session table may be touched — via
     * @ref detach_work, then closes the sessions so their latched WS route goes with
     * them. It does not wait for that work (#2339): the armed slots move into the work
     * item, which frees them once it has detached them, and the item is freed by whichever
     * of it and this call finishes last. Run from the server task itself, it runs the work
     * inline instead. A queue refusal leaks the item's slots, neutralised. The one session it
     * can never detach is the request an in-flight handler is servicing — for that fd
     * `httpd_sess_set_ctx` edits the request, not the socket table, and the callback
     * runs after the destructor has returned — so that slot is neutralised too
     * (@ref abandon_session). Owning mode needs none of this: `httpd_stop` closes every
     * session synchronously, before any member dies.
     *
     * The same item carries the handler gate and frees it on the server's task when the
     * server lists no WebSocket client (#2202).
     */
    void detach_sessions();

    /**
     * @brief Adopted-mode teardown fallback: neutralise, never free, EVERY session slot.
     *
     * Reached only when @ref detach_sessions could not draw its work item, i.e. when the
     * server still holds the armed slots as session contexts and nothing will detach
     * them. Every slot is @ref neutralise d and then LEAKED, so the late callback lands
     * on valid, inert memory instead of a freed slot. Bounded (one shell per slot ever
     * opened), teardown-only, and loudly logged: the #815 precedent that a teardown must
     * leak rather than free under a live callback.
     */
    void abandon_sessions();

    /** @brief Neutralise and leak the single slot bound to @p fd — the in-flight
     *         request's session, which no detach can reach (see @ref detach_sessions). */
    void abandon_session(int fd);

    /** @brief Take a slot out of service without freeing it: clear its fd/open and cut its
     *         resolution handle loose, so a callback or a directed send that outlives the
     *         link lands on valid, inert memory. Caller holds @ref peers_m_. Non-static
     *         since #1013 — the handle it cuts loose belongs to the LINK's pool, not to
     *         the slot. */
    void neutralise(session_t* slot);

    /**
     * @brief The server handle. ATOMIC because the TX path is documented as safe to run
     *        past the destructor (@ref stage's teardown gate) and the destructor
     *        writes this while a producer task may be reading it — a data race, and UB by
     *        the memory model, on every build until #963. Relaxed: this orders nothing,
     *        it only makes the concurrent access defined.
     */
    std::atomic<httpd_handle_t> handle_{nullptr};  // nullptr => the instance never started
    std::uint16_t port_;
    std::size_t max_peers_;
    /** @brief Opening-handshake admission predicate + its opaque ctx; null admits every
     *         peer (the default). Read on the httpd task, from @ref ws_pre_handshake —
     *         see @ref set_admission_cb. */
    admission_fn_t admission_fn_ = nullptr;
    /** @brief The three-valued form of the same predicate; at most one of the two is ever
     *         non-null (@ref set_admission_cb clears the other). */
    admission_verdict_fn_t admission_verdict_fn_ = nullptr;
    void* admission_ctx_ = nullptr;
    /** @brief The close code an @ref admission_verdict_t::REFUSE_AFTER_UPGRADE refusal sends,
     *         resolved from the config at construction. */
    std::uint16_t refusal_code_ = kCloseTryAgainLater;
    /** @brief Its reason text, copied and cut to @ref kMaxCloseReasonBytes at construction —
     *         into the link itself, so it costs no allocation (#1880). */
    std::array<char, kMaxCloseReasonBytes> refusal_reason_{};
    /** @brief Bytes of @ref refusal_reason_ in use. */
    std::uint8_t refusal_reason_len_ = 0;
    /**
     * @brief One socket that passed admission, whose entitlement is NOT YET KNOWN, and which
     *        has not yet claimed a session — the row of the pending-handshake ledger.
     *
     * One fact about that gap: when this un-spoken socket stops being worth holding (#1247).
     * It used to carry a second — the handshake's verdict (#1245) — and no longer does, because
     * a session whose verdict is already ADMIT_AUTHENTICATED never enters the ledger at all: it
     * claims its slot at the 101 (#1334, @ref claim_session).
     */
    struct pending_handshake_t {
        int fd = -1; /**< @brief The socket the 101 was written on. */
        /** @brief The application's `now` at the first liveness check that saw this row
         *         (#2257), all-ones until one has; a check whose `deadline` is past it has
         *         @ref sweep_auth_deadlines close the socket if it has still said nothing. */
        std::uint64_t since = ~std::uint64_t{0};
    };
    /**
     * @brief Sockets whose entitlement is NOT YET KNOWN and which have not yet claimed a
     *        session. Entries `[0, pending_n_)` are live.
     *
     * Written in @ref ws_pre_handshake, consumed at the lazy claim in @ref on_data_frame and
     * reaped by @ref sweep_auth_deadlines — all three on the httpd task, under @ref peers_m_.
     * FIXED-SIZE (@ref kMaxPendingHandshakes) on purpose: this is a handoff between two points
     * of the SAME connection's setup, not a table.
     *
     * WHAT IS NOT IN IT (#1334). A handshake answered @ref
     * admission_verdict_t::ADMIT_AUTHENTICATED is not a question awaiting an answer — the answer
     * arrived with the opening GET — so such a socket claims its session immediately and is
     * bounded by nothing here. Carrying it in the ledger was the #1334 defect: the row's only
     * retirement paths are the first-frame claim and the deadline sweep, and a peer entitled to
     * be silent takes neither, so the sweep closed a valid authenticated session at the deadline
     * and 24 idle pre-authenticated links would have filled the ledger and refused every further
     * upgrade. Both follow from the row existing at all; the fix is that it does not.
     *
     * IT IS ALSO THE ONLY THING THAT SEES A SILENT UPGRADE. `esp_http_server` answers the
     * handshake internally and this link claims a session lazily, so a peer that completes the
     * 101 and then sends NOTHING has no `session_t` and is invisible to a sweep of `slots_` —
     * the defect #1247 reported, against a reference text that named "open sockets, say
     * nothing" as the attack the deadline stops. The row is stamped here, where the socket is
     * first known, so the deadline bounds the socket rather than the session.
     *
     * POPULATED ONLY WHEN AN AUTH HOOK IS INSTALLED. Without one there is no deadline to
     * enforce and a silent upgraded socket is the HTTP server's business exactly as before —
     * which is also what keeps the overflow refusal below unreachable on such a link.
     *
     * A FULL LEDGER REFUSES THE HANDSHAKE; see @ref kMaxPendingHandshakes for why that, and
     * not an assert on a size argued to be unreachable.
     */
    std::array<pending_handshake_t, kMaxPendingHandshakes> pending_{};
    /** @brief How many entries of @ref pending_ are live. */
    std::size_t pending_n_ = 0;
    /** @brief Post-handshake auth hook + its opaque ctx; null serves every session at once
     *         (the default) — see @ref set_auth_cb. Read on the httpd task, unlocked. */
    auth_fn_t auth_fn_ = nullptr;
    void* auth_ctx_ = nullptr;
    /** @brief The handle of the frame this link is delivering (@ref inbound_peer,
     *         @ref inbound_tally), written before each delivery on the httpd task. */
    peer_handle_t rx_peer_{};
    /** @brief The `deadline` of the last liveness check (#2257): written by
     *         @ref sweep, read by the @ref sweep_auth_deadlines it posts. */
    std::atomic<std::uint64_t> auth_cutoff_{0};
    std::atomic<std::uint32_t> auth_rejected_{0};
    std::atomic<std::uint32_t> auth_expired_{0};
    /** @brief See @ref stats_t::rx_drain_waits. Bumped on the httpd task. */
    std::atomic<std::uint32_t> rx_drain_waits_{0};
    /** @brief `httpd_queue_work` fn: run @ref sweep_auth_deadlines on the httpd task,
     *         resolving the link through the gate @p arg. */
    static void auth_sweep_work(void* arg);
    /**
     * @brief Close every session, and every un-spoken upgraded SOCKET, whose authentication
     *        record is older than the last liveness check's deadline, @ref auth_cutoff_
     *        (httpd task only; posted by @ref sweep).
     *
     * TWO SETS, because the resource is claimed lazily and the scarce one is the socket
     * (#1247). `slots_` holds the peers that spoke and then stalled; @ref pending_ holds the
     * ones that completed the 101 and said nothing, which have no `session_t` to walk and were
     * therefore bounded by nothing at all. A pending row is closed on the raw descriptor —
     * there is no slot to condemn — after the server's own `httpd_ws_get_fd_info` confirms a
     * websocket still lives there, so a row left behind by a socket that hung up cannot shut
     * down whoever was accepted onto the recycled number.
     *
     * Snapshots the expired sessions under @ref peers_m_ and closes them with the lock
     * RELEASED, because @ref close_session takes it again — the same shape every other
     * close path here uses.
     */
    void sweep_auth_deadlines();
    /**
     * @brief Close every upgraded socket that has said NOTHING past its deadline (httpd task
     *        only; @ref peers_m_ must NOT be held). @p cutoff is @ref sweep_auth_deadlines'
     *        one reading of @ref auth_cutoff_, so both halves judge against one deadline.
     *
     * Takes @ref peers_m_ per row and RELEASES it around the close, the same shape the session
     * half uses. Each row is retired before its close runs, so a tick that overlaps the next
     * cannot sweep the same descriptor twice.
     */
    void sweep_pending_handshakes(std::uint64_t cutoff);
    /**
     * @brief Hand one whole message from an unauthenticated session to the auth hook and act
     *        on the verdict (httpd task only; @ref peers_m_ must NOT be held).
     *
     * The hook runs with no lock of this link held: it is foreign code of unbounded duration
     * and the mutex it would otherwise sit under is the one the send path needs.
     */
    void on_auth_message(session_t* slot, std::span<const std::byte> body);
    /**
     * @brief Open @p fd's row in the pending-handshake ledger: the deadline by which this
     *        socket must have spoken (httpd task; takes @ref peers_m_).
     *
     * Any stale row for the same descriptor is REPLACED rather than duplicated: a descriptor
     * is reused the moment the kernel frees it, and a leftover from a handshake whose peer
     * never spoke must not charge whoever lands on that number next the previous connection's
     * half-elapsed deadline.
     *
     * @return false when the ledger is FULL — the refusal the caller turns into `ESP_FAIL`,
     *         abandoning the upgrade. Answered by value rather than asserted; see @ref
     *         kMaxPendingHandshakes.
     */
    [[nodiscard]] bool note_pending_handshake(int fd);
    /**
     * @brief Consume @p fd's ledger row, if it has one (httpd task; @ref peers_m_ must
     *        ALREADY be held — this runs inside the claim's critical section).
     *
     * Consuming rather than reading is what keeps the ledger a handoff: a row cannot outlive
     * the claim it was written for, and a claimed session is bounded by its own @ref session_t
     * deadline from here on. It answers nothing, because since #1334 the row carries nothing to
     * answer — a pre-authenticated session never opened one.
     */
    void take_pending_handshake(int fd) noexcept;
    /**
     * @brief Drop @p fd's ledger row without answering its verdict (httpd task; @ref peers_m_
     *        must ALREADY be held). Used by the sweep, which has already decided to close it.
     */
    void drop_pending_handshake(std::size_t at) noexcept;
    /**
     * @brief Send @p payload to @p slot's socket RIGHT NOW rather than through the work
     *        queue (httpd task only; @ref peers_m_ must NOT be held).
     *
     * The auth exchange was the first send path that is already ON the httpd task and
     * already holds its session, so it needs neither the pool nor `httpd_queue_work` — the
     * queue exists to marshal sends from OTHER tasks onto this one. Since #1494 the
     * directed reply travels the same way (@ref send_in_call). Bracketed like @ref tx_work's
     * send so a short write is judged by the same rule (@ref send_guarded). A stalled
     * session's frame is written without waiting, and one the socket took only part of is
     * finished within one bound (#2921).
     *
     * @return SENT, HELD (nothing taken within the bound: a drop, not a close) or FAILED
     *         (a hard error, or the frame cut off).
     *
     * @param on_wire Optional: receives the bracket's byte count for this frame. Non-zero
     *                after a failure is the DESYNC (#951) — the frame was announced and cut
     *                off, and the session has already been condemned inside the write — so
     *                a caller that logs an ordinary drop must not also log that one. The
     *                teardown callers pass nullptr: they are closing the session anyway.
     */
    tx_outcome_t send_now(session_t* slot, int fd, int ws_type, std::span<const std::byte> payload,
                          std::size_t* on_wire = nullptr);
    /**
     * @brief Send a WebSocket CLOSE with @p code and tear the session down (httpd task only;
     *        @ref peers_m_ must NOT be held).
     *
     * Order matters and is the whole reason this is not just @ref condemn: `condemn` is
     * `shutdown`, after which every write on the socket fails at once, so a close code
     * written afterwards never reaches the peer. The frame goes first, the shutdown second.
     */
    void close_session(session_t* slot, std::uint16_t code);
    /**
     * @brief Re-validate a close-work item's `(slot, gen)` identity and, if the named
     *        session is still the one holding the slot, run @ref close_session on it
     *        with @ref kCloseRevoked (httpd task only; @ref peers_m_ must NOT be held).
     *
     * The identity test is @ref live_fd's, made here rather than trusted from enqueue
     * time: the item drained arbitrarily later, and everything that can invalidate the
     * reference — the peer departing, the slot's reclaim, a new claim — runs on this
     * same task, so a reference that passes cannot go stale between the test and the
     * close. A reference that fails means the named session is already gone, which is
     * the outcome the caller asked for; nothing touches its successor (#954).
     */
    void close_ref(const session_ref_t& to);
    /** @brief The per-socket send bound applied at admission — see @ref send_timeout_ms. */
    std::uint32_t send_timeout_ms_ = 0;
    /** @brief Frames that never reached a socket, for this link's life — see @ref
     *         enqueue_drops. Relaxed: a diagnostic count, ordered against nothing. */
    std::atomic<std::uint32_t> enqueue_drops_{0};
    /**
     * @brief The rest of @ref stats_t. Relaxed like @ref enqueue_drops_ and for the same
     *        reason: each is a diagnostic tally ordered against nothing, and none of them
     *        sits on the per-frame path — every one is bumped on a refusal, a teardown, or
     *        a drop, so the steady-state send and receive legs are untouched (#953).
     */
    /** @brief Count+log an over-cap inbound frame, OUT OF LINE — see the definition for
     *         why the per-frame path must not carry a log call site (#994's lesson). */
    void note_rx_oversize(std::size_t len, std::size_t cap);
    /** @brief Count+log an RX payload allocation failure, out of line. */
    void note_rx_alloc_fail(std::size_t len);
    /** @brief Count+log an inbound frame whose receive segment could not be drawn, by cause:
     *         `rx_dropped_pool` for a bounded @ref rx_backend, `rx_dropped_alloc` otherwise.
     *         Out of line, for the same per-frame reason. */
    void note_rx_pool_refusal(std::size_t len);
    /** @brief See @ref stats_t::tx_conflated. */
    std::atomic<std::uint32_t> tx_conflated_{0};
    /** @brief See @ref stats_t::peers_frozen. */
    std::atomic<std::uint32_t> peers_frozen_{0};
    /** @brief See @ref stats_t::work_post_refused. Bumped by @ref post_flush and @ref sweep. */
    std::atomic<std::uint32_t> work_post_refused_{0};
    /** @brief A frame was left held on a full socket or still waiting after the last flush,
     *         or a flush is owed (httpd task writes, any task reads): what @ref sweep,
     *         @ref flush_held and the handler entry test first. */
    std::atomic<bool> tx_held_{false};
    /** @brief An in-call reply past its session's per-drain bound is staged (ADR-0085 §7,
     *         #2942): set by queue_send in a handler frame, and the frame's own return flushes
     *         it (ws_handler), in place and without waiting (#3091). Cleared by a full flush. */
    std::atomic<bool> replies_held_{false};
    /**
     * @brief A flush is posted to the httpd task and has not started its walk (#2095). Set by
     *        the poster (@ref post_flush), cleared by the flush before it walks, so the link
     *        has at most one item in the shared control queue however many frames it holds.
     */
    std::atomic<bool> flush_posted_{false};
    std::atomic<std::uint32_t> tx_to_dead_peer_{0};
    /** @brief See @ref stats_t::tx_send_failed. Bumped where the send result is judged. */
    std::atomic<std::uint32_t> tx_send_failed_{0};
    std::atomic<std::uint32_t> peers_refused_{0};
    std::atomic<std::uint32_t> sessions_condemned_{0};
    std::atomic<std::uint32_t> rx_dropped_oversize_{0};
    std::atomic<std::uint32_t> rx_dropped_alloc_{0};
    const bool peer_named_;
    bool owns_httpd_ = true;  // false when adopting an external server (dtor must not httpd_stop)
    /**
     * @brief A flush is running on the httpd task (httpd task only). A doorbell or a
     *        @ref sweep / @ref flush_held reached from inside it (an application log sink that
     *        publishes) leaves its frames staged for that flush or the link's next event
     *        instead of starting a second flush on the same stack.
     */
    bool flushing_ = false;
    /** @brief The handshake @ref ws_pre_handshake last answered `ESP_OK` for is refused after
     *         its upgrade; read and cleared by @ref ws_post_handshake (httpd task, under the
     *         gate's mutex). */
    bool refusing_upgrade_ = false;
    /** @brief Set at destructor entry: refuses new TX frames so nothing is held past the
     *         destructor. The RX side needs no such flag — @ref close_gate stops
     *         dispatch outright, and stopping it any earlier would only lose frames
     *         the link is still able to serve. */
    std::atomic<bool> stopping_{false};
    /**
     * @brief The `esp_http_server` task, latched the first time this link runs on it.
     *
     * `TaskHandle_t` as an opaque `void*` so the public header names no FreeRTOS type.
     * The teardown detach compares it against the current task: a destructor running ON
     * the adopting server's task can never see queued work drain (the work runs on the
     * task that would be sleeping in the dtor — the #814 deadlock), so it must do the
     * detach inline instead. Latched in the URI handler, which is the only way a session
     * — and therefore anything to detach — can exist at all.
     */
    std::atomic<void*> server_task_{nullptr};
    /** @brief The connection-state store, `memory.state` resolved (#1880). */
    mem::block_source_t* const state_src_;
    /** @brief The segments a borrowed link receives fragments into, drawn from
     *         @ref state_src_ (#2483). Never handed up: a borrowed link copies a completed
     *         message out and releases the fragments before delivering it. */
    mem::source_backend_t state_backend_{*state_src_};
    /** @brief The egress store, `memory.io` resolved (#1880). */
    mem::block_source_t* const io_src_;
    /** @brief The WS URI registered (unregistered by the adopting dtor), copied into
     *         `memory.state` at construction. */
    mem::string_t uri_;
    /** @brief Guards the slot vector and each slot's name/fd/open — the cross-thread
     *         reads (enumerate_peers / peer_link / a send's fd snapshot) against the
     *         httpd task's accept/close. The fragment assembler is httpd-task-only. */
    mutable tr::mutex_t peers_m_;
    /** @brief The link's epoch: moved under @ref peers_m_ by the departure of the last open
     *         session, and compared under it by @ref fan_out. */
    link_epoch_t epoch_;
    /**
     * @brief The session table, grown on demand from `memory.state` and recycled in place.
     *
     * Each entry is a session drawn from the same store and owned by this table: the
     * destructor returns them, and a teardown that cannot retire the server's callbacks
     * LEAKS them instead (@ref abandon_sessions).
     */
    mem::block_array_t<session_t*> slots_;
    /**
     * @brief The resolution-handle pool `peer_link` hands out of (#1013) — grown on
     *        demand, never shrunk, and recycled through @ref free_resolutions_.
     *
     * One entry per LIVE resolution plus @ref kResolutionSpare in quarantine, so the pool
     * is bounded by the socket budget and not by traffic: a handle is per RESOLUTION, but
     * a second resolution of the same live session reuses the first's, and every handle
     * comes back when its session ends. The entries are separately allocated for the
     * reason the slot shells are — the teardown that cannot retire the server's callbacks
     * LEAKS them rather than freeing memory a queued send may still address.
     */
    mem::block_array_t<peer_resolution_t*> resolutions_;
    /** @brief Retired handles, oldest first: `peer_link` recycles from the HEAD and
     *         @ref retire_resolution appends at the TAIL, so a handle just retired is the
     *         LAST one handed back out (see @ref kResolutionSpare). */
    peer_resolution_t* free_resolutions_ = nullptr;
    peer_resolution_t* free_resolutions_tail_ = nullptr; /**< @brief Its tail (peers_m_). */
    std::size_t free_resolutions_n_ = 0;                 /**< @brief Its length (peers_m_). */
    /**
     * @brief Retired handles kept in quarantine before any is recycled.
     *
     * A recycled handle is restamped for a DIFFERENT session, so a caller still holding
     * it would be back where #1013 started. The quarantine is what makes that unreachable
     * in practice rather than merely unlikely: `peer_link` grows the pool until this many
     * retired handles are queued ahead of the one it would reuse, so a caller would have
     * to be suspended between its resolve and its send across this many further session
     * departures on the whole link — the contract on `bus_link_t::peer_link` is resolve
     * per use, and one forward hop is what sits between the two.
     */
    static constexpr std::size_t kResolutionSpare = 4;
    /** @brief Once-allocated RX scratch (httpd-task-only, so lock-free by construction):
     *         a frame that fits reads here instead of a per-frame allocation. */
    fixed_array_t<std::byte> rx_scratch_;
    /** @brief The injected owning-RX source, or null for borrowed delivery — see
     *         @ref rx_backend. Written once by the constructor and never again, so the
     *         httpd task reads it with no synchronization at all. */
    mem::mem_backend_t* rx_backend_ = nullptr;
    std::atomic<std::uint32_t> rx_dropped_pool_{0}; /**< @brief @ref stats_t::rx_dropped_pool. */
    /**
     * @brief Deliver one OWNING message — one frame's segment, or a fragmented message's
     *        chained segments — to whichever sink this link's mode installed; the twin of
     *        @ref deliver, and never reached on a borrowed link.
     *
     * Separate from @ref deliver rather than a branch inside it, because @ref deliver IS the
     * borrowed hot path: the dispatch-inline cliff (#1223/#1250) is close enough that a
     * frame-rate seam does not get a test added to it in order to serve a mode it is not in.
     * A span-only sink gets a fragmented message flattened once into @ref rx_backend_.
     */
    void deliver_owned(peer_handle_t peer, view::rope_t frame);
    /** @brief Set once @ref check_httpd_stack has reported a thin stack — it then stops
     *         sampling. Plain `bool`: written and read only on the httpd task, like
     *         @ref rx_scratch_ and the fragment assembler. */
    bool stack_named_ = false;
    /** @brief Effective RX scratch capacity — the ctor's `rx_scratch_bytes` resolved
     *         against @ref kDefaultRxScratchBytes, and zeroed if the allocation failed so
     *         the size and the pointer can never disagree. */
    std::size_t rx_scratch_bytes_ = 0;
    /** @brief The low half of the idle-gate epoch the current drain began in (see
     *         @ref pace_rx). httpd task only, like @ref rx_scratch_. */
    std::uint16_t rx_drain_epoch_ = 0;
    /** @brief Sessions that have read a frame in the current drain; non-zero once a drain
     *         exists, which is what @ref send_in_call charges replies against. httpd task
     *         only. */
    std::uint16_t rx_drain_sessions_ = 0;
    /** @brief Units read in the current drain by every session, held at the budget: the one
     *         count that parks @ref pace_rx. httpd task only. */
    std::uint16_t rx_drain_units_ = 0;
    /** @brief Set by the application's tick (@ref release_drain, release order) to end a
     *         parked drain; cleared ONLY by the httpd task, in @ref pace_rx, as a wait begins,
     *         so a release made while no drain waits is dropped (#2958). */
    std::atomic<bool> rx_released_{false};
    /** @brief The in-call reply scratch, `tx_inline_bytes_` from `memory.io`: used only on
     *         the httpd task inside @ref send_in_call to gather a rope reply into one
     *         WebSocket frame. */
    fixed_array_t<std::byte> tx_scratch_block_;
    /** @brief Effective inline capacity of one TX frame — the ctor's `tx_inline_bytes`. */
    std::size_t tx_inline_bytes_ = 0;
    /**
     * @brief The LARGE size class's storage, one flat block of `tx_large_slots_` whole frame
     *        blocks (@ref large_stride each) — null when no class was declared (#1566).
     *
     * One block: allocated once per link and never grown. A frame in the band is built in
     * one of these, header and bytes, so it draws nothing else.
     */
    fixed_array_t<std::max_align_t> tx_large_;
    /** @brief One claimed flag per large buffer, claimed by CAS. A separate array rather
     *         than a member of a shell type: the large class lends a BUFFER to a frame and
     *         has no frame of its own. */
    fixed_array_t<std::atomic<bool>> tx_large_busy_;
    /** @brief Effective capacity of one large buffer — the ctor's `tx_large_bytes`, zeroed
     *         if the declaration was rejected or its allocation failed, so the size and the
     *         pointer can never disagree (the @ref rx_scratch_bytes_ discipline). */
    std::size_t tx_large_bytes_ = 0;
    /** @brief Effective large-buffer count — the ctor's `tx_large_slots`, zeroed on the
     *         same terms. */
    std::size_t tx_large_slots_ = 0;
    std::atomic<std::uint32_t> tx_large_peak_{0};    /**< @brief @ref stats_t::tx_large_peak. */
    std::atomic<std::uint32_t> tx_large_dropped_{0}; /**< @brief @ref stats_t::tx_large_dropped. */
    /**
     * @brief Claim a large buffer, setting @p flag to its claimed flag, or return nullptr when the
     * class is undeclared or every buffer of it is in flight.
     *
     * Callers treat a null exactly as they treat a failed `new (std::nothrow)`: the counted
     * drop. It never waits: nothing on the TX path does (#2095).
     */
    [[nodiscard]] void* claim_tx_large(std::atomic<bool>*& flag);
    /** @brief Bytes one buffer of the large class spans: a frame block's header, then
     *         `tx_large_bytes_`, each rounded to `max_align_t`. */
    [[nodiscard]] std::size_t large_stride() const noexcept;
    /** @brief Where a frame block's bytes start: its header, rounded to `max_align_t`. */
    [[nodiscard]] static std::size_t tx_block_header() noexcept;
    /** @brief Validate the declared large size class and allocate it — the tail of
     *         @ref alloc_buffers, out of line because a rejected or failed declaration is
     *         reported rather than clamped and that is three arms of prose. */
    void alloc_tx_large();
    /** @brief Re-sample @ref stats_t::tx_large_peak from the class's occupancy — called
     *         from @ref claim_tx_large, the only edge that can raise it. */
    void note_tx_large_peak();
    /**
     * @brief The handler-admission gate registered as the URI's `user_ctx` — every
     *        dispatch resolves this link through it (see @ref close_gate).
     *
     * A raw pointer, and deliberately so: in adopted mode it must OUTLIVE this link,
     * because the adopted server keeps routing to it until each latched session is
     * deleted and no API of ours can force that. The destructor frees it only when it
     * can prove nothing still holds it (owning mode, after `httpd_stop`).
     */
    /** @brief The latched-callback gate. ATOMIC for the reason on @ref handle_ — the
     *         destructor stores nullptr here while a producer may be reading it (#963). */
    std::atomic<gate_t*> gate_{nullptr};
};

}  // namespace tr::net
