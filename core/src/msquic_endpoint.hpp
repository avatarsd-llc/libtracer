/**
 * @file
 * @brief msquic_endpoint — the MODULE-PRIVATE msquic-mechanical base of the
 *        two QUIC transports (quic_transport_t and webtransport_transport_t).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * This header lives under src/ (not include/), the wt_h3.hpp precedent: it
 * includes msquic.h, so it can never be public API — it is shared only by the
 * two translation units of the `libtracer_quic` module target.
 *
 * Everything msquic-MECHANICAL the two transports used to restate lives here,
 * one home for each contract:
 *
 *   - The msquic object tree (api → registration → configuration, listener,
 *     connection → stream) and its handle-ownership discipline: a handle is
 *     closed by its own connection's final event. A connection closes itself on
 *     its SHUTDOWN_COMPLETE, with the frame stream it still holds; a webtransport
 *     stream closes itself on its own SHUTDOWN_COMPLETE. msquic allows a handle to
 *     be closed from its own callbacks. No callback closes another connection's
 *     handle; the listener only shuts a departed peer down. A stream that never
 *     started, and a dial that never started, are closed where they were opened.
 *   - The 4-step teardown ordering (ASan-audited): ListenerClose first (blocks
 *     until listener callbacks drain — no new peer can slip in), then
 *     ConnectionShutdown of the link's one connection (only queues; pending
 *     sends complete Canceled, freeing their buffers), then
 *     ConfigurationClose, then RegistrationClose (blocks until the connection
 *     has closed its own handle), then MsQuicClose.
 *   - The TSan annotations restating msquic's two happens-before contracts —
 *     StreamSend → SEND_COMPLETE buffer ownership, and the per-connection
 *     serialization of callbacks across msquic's worker threads — which TSan
 *     cannot see because libmsquic.so is not instrumented. No-ops outside
 *     TSan builds.
 *   - The one-copy TX contract (send_ctx_t): msquic owns the send buffer
 *     until SEND_COMPLETE (Canceled included), the seam's spans are only
 *     borrowed for the send() call, so ONE copy into the single owned heap
 *     buffer is unavoidable — and the only library-held buffer.
 *   - The RX length-prefix reassembly (the shared length_prefix_framer_t) and
 *     its delivery through the outer transport's receiver_slot_t.
 *   - The non-blocking dial (it returns once the handshake is started; msquic's
 *     CONNECTED and shutdown callbacks bring the link up or down, #2306) and the
 *     shared LISTEN bring-up (listener start + ephemeral-port resolution).
 *
 * The derived transports keep ONLY their variance points — stream
 * classification/adoption, how a stream closes itself, and (for webtransport) the
 * H3 handshake — expressed as the runtime virtuals below (appropriate per
 * ADR-0047 §4: peer arrival/departure is wiring-frequency, not hot-path).
 *
 * Threading model: msquic invokes all callbacks on its worker threads and
 * serializes them per connection, so the RX reassembly state needs no lock;
 * the handle slots are mutex-guarded exactly like tcp_transport_t, and the
 * receivers live in the outer transport_t's receiver_slot_t (which does its
 * own locking).
 */
#pragma once

#include <msquic.h>

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "libtracer/byteorder.hpp"
#include "libtracer/config_reader.hpp"
#include "libtracer/length_prefix_framer.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_string.hpp"
#include "libtracer/receiver_slot.hpp"
#include "libtracer/status.hpp"
#include "libtracer/tls_profile.hpp"
#include "libtracer/transport.hpp"
#include "libtracer/wait.hpp"

#if defined(__SANITIZE_THREAD__)
#define LIBTRACER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define LIBTRACER_TSAN 1
#endif
#endif
#ifdef LIBTRACER_TSAN
#include <sanitizer/tsan_interface.h>
#endif

namespace tr::net {

/** @brief TSan release edge on @p p (no-op outside TSan builds). */
inline void tsan_release(void* p) {
#ifdef LIBTRACER_TSAN
    __tsan_release(p);
#else
    (void)p;
#endif
}

/** @brief TSan acquire edge on @p p (no-op outside TSan builds). */
inline void tsan_acquire(void* p) {
#ifdef LIBTRACER_TSAN
    __tsan_acquire(p);
#else
    (void)p;
#endif
}

/**
 * @brief RAII edge for one msquic callback invocation: acquire on entry (see
 *        what the previous callback / the constructor published), release on
 *        exit (publish for the next callback and the destructor) — the
 *        per-connection serialization msquic guarantees, restated for TSan.
 */
struct tsan_cb_guard_t {
    void* p; /**< @brief The annotated address (the endpoint or a stream ctx). */
    /** @brief Acquire on callback entry. */
    explicit tsan_cb_guard_t(void* ptr) : p(ptr) { tsan_acquire(p); }
    /** @brief Release on callback exit. */
    ~tsan_cb_guard_t() { tsan_release(p); }
};

/** @brief The u32-LE length prefix TX writes (transport framing) — the SAME
 *         constant the RX reassembler consumes, aliased so the two widths
 *         cannot drift (transport_tcp.cpp does it this way too). */
inline constexpr std::size_t kPrefixBytes = length_prefix_framer_t::kPrefixBytes;
/** @brief App-layer connection-shutdown code: framing lost on the frame stream. */
inline constexpr std::uint64_t kAppErrMalformed = 0x1;

/**
 * @brief One in-flight send: the QUIC_BUFFER msquic reads from plus the owned
 *        bytes.
 *
 * msquic owns the bytes until SEND_COMPLETE (its documented buffer-lifetime
 * contract; Canceled included, so shutdown leaks nothing); the seam's spans
 * are only borrowed for the send() call, so ONE copy into this heap buffer is
 * unavoidable — and the only library-held buffer, freed by SEND_COMPLETE.
 * Used both for length-prefixed frame records and for raw handshake bytes.
 *
 * @par One block from the endpoint's egress store (#934, #1780)
 * The ctx and its bytes are ONE block drawn from @ref msquic_endpoint_t::tx_src — the
 * header here, the bytes right behind it — by @ref make_frame / @ref make_raw, and a
 * refusal is a null return. Failable is not a stylistic preference: the H3 handshake writes
 * this buffer from an msquic STREAM CALLBACK, i.e. from inside libmsquic's C frames, where a
 * `std::bad_alloc` has nowhere to unwind to and the module holds no `catch`. A throwing
 * constructor there is an unauthenticated peer's route to `std::terminate` on a tight heap,
 * which is exactly what the #934 audit set out to answer.
 */
struct send_ctx_t {
    QUIC_BUFFER buf{};                  /**< @brief The buffer descriptor handed to StreamSend. */
    mem::block_source_t* src = nullptr; /**< @brief The store the block came from. */
    std::size_t block_bytes = 0;        /**< @brief The block's size: header plus bytes. */

    /** @brief Returns a ctx's block to its store (the ctx is trivially destructible). */
    struct drop_t {
        /** @brief Release @p c's block. */
        void operator()(send_ctx_t* c) const noexcept {
            c->src->release(c, c->block_bytes, alignof(send_ctx_t));
        }
    };
    /** @brief The sole owner of one ctx until msquic takes it. */
    using ptr_t = std::unique_ptr<send_ctx_t, drop_t>;

    /** @brief The owned bytes, right behind the header. */
    [[nodiscard]] std::byte* bytes() noexcept { return reinterpret_cast<std::byte*>(this + 1); }

    /**
     * @brief A length-prefixed frame record: prefix ++ @p frame_len bytes the caller then
     *        fills. Nothrow.
     * @retval nullptr @p src refused the block — the caller sheds the frame and counts it.
     */
    [[nodiscard]] static ptr_t make_frame(mem::block_source_t& src,
                                          std::size_t frame_len) noexcept {
        ptr_t ctx = make_sized(src, kPrefixBytes + frame_len);
        if (!ctx) return nullptr;
        detail::store_le(std::span(ctx->bytes(), kPrefixBytes),
                         static_cast<std::uint32_t>(frame_len));
        return ctx;
    }

    /**
     * @brief Raw bytes (H3 handshake material) — no prefix. Nothrow.
     * @retval nullptr @p src refused the block — the caller refuses the handshake step
     *                 rather than aborting the node.
     */
    [[nodiscard]] static ptr_t make_raw(mem::block_source_t& src,
                                        std::span<const std::uint8_t> raw) noexcept {
        ptr_t ctx = make_sized(src, raw.size());
        if (!ctx) return nullptr;
        if (!raw.empty()) std::memcpy(ctx->bytes(), raw.data(), raw.size());
        return ctx;
    }

   private:
    /** @brief The shared nothrow body of both factories: one block holding the header and
     *         @p total armed bytes. */
    [[nodiscard]] static ptr_t make_sized(mem::block_source_t& src, std::size_t total) noexcept {
        const std::size_t block_bytes = sizeof(send_ctx_t) + total;
        void* block = src.try_alloc(block_bytes, alignof(send_ctx_t));
        if (block == nullptr) return nullptr;
        ptr_t ctx(::new (block) send_ctx_t{});
        ctx->src = &src;
        ctx->block_bytes = block_bytes;
        ctx->buf.Length = static_cast<std::uint32_t>(total);
        ctx->buf.Buffer = reinterpret_cast<uint8_t*>(ctx->bytes());
        return ctx;
    }
};
static_assert(std::is_trivially_destructible_v<send_ctx_t>);

/**
 * @brief The msquic-mechanical endpoint base each QUIC transport's impl_t
 *        derives from (the posix_endpoint_t precedent, msquic-flavored).
 *
 * Owns the msquic object tree, the shared bring-up (open_common / dial /
 * listen_start), the link-state callbacks, the one-peer listener admission,
 * the RX reassembly + delivery, the one-copy TX path, and the 4-step teardown.
 * Members are public on purpose: this is an implementation-detail base of the
 * module's pimpl structs (exactly the access their all-public impl_t members
 * had before the extraction), never
 * visible outside the two TUs and their target.
 *
 * @warning Derived impl_t destructors MUST call @ref teardown as their first
 *          act: until it returns, callbacks still dispatch to the derived
 *          object's virtuals, so it must still be alive.
 */
class msquic_endpoint_t {
   public:
    /** @brief The largest frame the length prefix may announce — the shared
     *         length_prefix_framer_t::kDefaultMaxFrame (16 MiB), restated by both
     *         public transport classes. */
    static constexpr std::size_t kMaxFrame = length_prefix_framer_t::kDefaultMaxFrame;

    /** @brief Constructs inert: no msquic state opened yet. */
    msquic_endpoint_t() = default;

    msquic_endpoint_t(const msquic_endpoint_t&) = delete;
    msquic_endpoint_t& operator=(const msquic_endpoint_t&) = delete;

    /**
     * @name msquic object tree (parent → child): api → registration →
     *       configuration, listener, connection → stream. All handles owned
     *       here (see the file header for the ownership discipline).
     * @{
     */
    const QUIC_API_TABLE* api = nullptr; /**< @brief The msquic API table (MsQuicOpen2). */
    HQUIC reg = nullptr;                 /**< @brief The registration handle. */
    HQUIC config = nullptr;              /**< @brief The configuration (ALPN + credential). */
    HQUIC listener = nullptr;            /**< @brief LISTEN mode only. */
    bool listen = false;                 /**< @brief LISTEN (vs DIAL) role flag. */
    bool open_ok = false; /**< @brief DIAL: handshake+stream up; LISTEN: listener started. */
    std::uint16_t bound_port = 0; /**< @brief LISTEN: the resolved bound UDP port. */
    /** @} */

    /**
     * @name RX segment source for frame reassembly (ADR-0042 §2) + counters.
     * @{
     */
    mem::mem_backend_t* backend = nullptr; /**< @brief The injected RX memory seam. */
    /** @brief The egress store every in-flight send's @ref send_ctx_t is drawn from
     *         (`link_memory_t::io`, default the net sub-pool — #1780). */
    mem::block_source_t* tx_src = &mem::net_source();
    std::size_t max_frame = kMaxFrame; /**< @brief This connection's frame cap, `:settings
                                                   max_frame` resolved through
                                                   `length_prefix_framer_t::configured_cap`
                                                   (tighten-only, #1035). It bounds BOTH
                                                   directions: RX through
                                                   `length_prefix_framer_t::feed`, and TX
                                                   through both @ref send_frame overloads
                                                   (#1409). */
    /**
     * @brief This connection's shed-frame counters (#932, #2482): word-wide relaxed atomics
     *        (core/STYLE.md §Introspection clause 5), where they used to be 64-bit.
     *
     * `dropped_rx`: frames dropped because the RX backend was exhausted (backpressure).
     * `malformed_rx`: length prefixes announcing more than @ref max_frame; each shuts the
     * connection down. `dropped_tx`: outbound frames shed before the wire: over THIS
     * CONNECTION's @ref max_frame, no peer stream to write to, or a `StreamSend` msquic
     * refused.
     *
     * The first `dropped_tx` class used to be measured against @ref kMaxFrame, the 16 MiB
     * PROTOCOL maximum, rather than the per-connection cap (#1409): a conformant peer then
     * read a prefix beyond its own configured cap, counted `malformed_rx` and shut the
     * connection DOWN, so an over-cap local send was a link teardown rather than a shed frame.
     * `max_frame` is `configured_cap`-clamped at construction, so the correction can only
     * tighten.
     *
     * `dropped_tx` counts the PROTOCOL-frame path only (@ref send_frame). H3 handshake
     * material goes out through @ref send_raw, which is not a frame the router believed it
     * sent, so a refusal there is a connection-setup failure rather than a dropped frame.
     */
    drop_tally_t<> drops;
    /** @} */

    /**
     * @brief The outer transport's delivery-tier slot (receiver_slot.hpp):
     *        tier select and its own locking live there. Wired to the
     *        transport_t base's rx_ at construction.
     */
    receiver_slot_t<>* rx = nullptr;

    /**
     * @name The single live peer: its connection + frame stream. conn_m guards
     *       the slots; a slot is cleared under conn_m before its handle is closed
     *       on a final event, so a handle read under conn_m is open.
     * @{
     */
    std::mutex conn_m;            /**< @brief Guards conn / frame_stream (and derived slots). */
    HQUIC conn = nullptr;         /**< @brief The live peer's connection handle. */
    HQUIC frame_stream = nullptr; /**< @brief The adopted frame channel send() writes to. */
    std::atomic<bool> up{false};  /**< @brief CONNECTED .. shutdown (the link state). */
    /** @} */

    /**
     * @name Peer-departure eviction seam (RFC-0009 §D extended to peer
     *       departure — #453 for ws/tcp, #455 for quic/webtransport). The
     *       tcp_transport_t departure discipline, msquic-flavored: fire the
     *       outer transport's link-state notifier when the ONE peer's connection
     *       goes down, but NEVER during our own teardown. Purely host-side — no
     *       wire bytes.
     * @{
     */
    /** @brief The link-state notifier fn (a thunk to the outer transport_t::notify_up or
     *         notify_down, by @p up), wired at construction. */
    using link_state_fn_t = void (*)(void* ctx, bool up);
    link_state_fn_t link_state_fn = nullptr; /**< @brief The outer thunk (null ⇒ never
                                                         notifies). */
    void* link_state_ctx = nullptr;          /**< @brief Its ctx — the outer transport. */
    /** @brief The link is up at CONNECTED, so the base reports the up there. Webtransport
     *         clears it: its link is up only once its session is, and it reports that up
     *         itself (@ref fire_link_up, #2835). */
    bool up_at_connected = true;
    /** @brief Set true once @ref teardown begins, BEFORE any handle is closed:
     *         the tcp_transport_t `stop_` guard. A connection-shutdown callback
     *         that drains during our own teardown must not fire the notifier (it
     *         would re-enter a routing plane being disposed). */
    std::atomic<bool> stopping{false};
    /** @brief Armed when a dial starts (a DIAL link's whole life, its failed handshake
     *         included, ends in ONE down fire) or by the up (@ref fire_link_up), and
     *         consumed by that one departure fire: a listen peer that never came up flowed
     *         no frames (nothing to evict), and the SHUTDOWN_COMPLETE trailing a hangup
     *         must not re-fire. */
    std::atomic<bool> link_established{false};
    /** @} */

    /**
     * @name Pre-sink delivery gate (ADR-0081 §2 — the msquic arm).
     *
     * `transport_vertex_t::make_connection` installs the receiver AFTER the link
     * object exists, so a peer that pushes inside that span reaches an empty
     * `receiver_slot_t` and is dropped with no counter moving (#1025/#1101). This
     * endpoint has no receive thread to withhold — msquic's worker drives every
     * RECEIVE — so "not delivered yet" is expressed as **not consumed**: the
     * frame stream's bytes stay in msquic's flow-control window, and stream-level
     * flow control backpressures the peer. NOTHING is parked library-side (ADR-0042
     * §2 — the standing no-library-internal-buffers commitment).
     * @{
     */
    /** @brief True while delivery is held: the frame stream's RECEIVE events must
     *         consume ZERO bytes. Set before the frame channel can exist, cleared
     *         by @ref open_delivery_gate (the transport's `start_receiving()`). */
    std::atomic<bool> rx_held{false};
    /** @} */

    /**
     * @brief RX frame reassembly across msquic RECEIVE chunks. Touched only on
     *        the frame stream's callback (msquic serializes per-connection
     *        callbacks) and reset by the listener when it admits a new peer, which it
     *        does only once the previous connection has closed itself.
     */
    length_prefix_framer_t framer_;

    /** @brief Reset the RX reassembly state for a new peer. */
    void reset_rx() { framer_.reset(); }

    /** @brief Shut the live connection down with app-layer @p code (no close: the
     *         connection closes itself on its final event). Under @ref conn_m, so the
     *         handle cannot close in between; ConnectionShutdown only queues, and runs
     *         no callback here. */
    void shutdown_conn(std::uint64_t code) {
        const std::lock_guard lock(conn_m);
        if (conn != nullptr)
            api->ConnectionShutdown(conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, code);
    }

    /**
     * @brief Fire the outer transport's link-state notifier for a DEPARTED peer
     *        — once per established connection, and NEVER during our own
     *        teardown.
     *
     * The tcp_transport_t departure discipline (transport_tcp.cpp's
     * `if (!stop_.load()) notify_down()`), msquic-flavored: @ref stopping gates
     * out our own teardown/destructor (firing there would re-enter a graph being
     * disposed), and the @ref link_established latch fires exactly once —
     * skipping a link that never came up, and the trailing SHUTDOWN_COMPLETE
     * after the first fire. Called from a connection callback with no conn_m
     * held: the notifier re-enters the routing plane, which takes graph locks (the transport.hpp
     * set_link_state_notifier contract).
     */
    void fire_link_down() {
        if (stopping.load(std::memory_order_relaxed)) return;  // our own teardown
        if (!link_established.exchange(false, std::memory_order_relaxed)) return;  // once, if up
        if (link_state_fn != nullptr) link_state_fn(link_state_ctx, false);
    }

    /** @brief Fire the outer transport's link-state notifier with an up: the link's one
     *         connection, a new one after construction or after a departure, can carry
     *         frames now (#2835). Never during our own teardown; from a callback, with no
     *         conn_m held, the @ref fire_link_down discipline. */
    void fire_link_up() {
        // Arms the down's latch: a link that reported up owes exactly one down. A listen
        // peer that never came up flowed no frames, and reports neither.
        link_established.store(true, std::memory_order_relaxed);
        if (stopping.load(std::memory_order_relaxed)) return;  // our own teardown
        if (link_state_fn != nullptr) link_state_fn(link_state_ctx, true);
    }

    /** @brief True while pre-sink ingress must stay in msquic's window: the
     *         caller MUST consume zero bytes of the chunk it was about to
     *         deliver (partial consume — msquic re-indicates it on re-enable). */
    [[nodiscard]] bool delivery_held() const noexcept {
        return rx_held.load(std::memory_order_acquire);
    }

    /**
     * @brief Hold or release RECEIVE callbacks on ONE stream (msquic's per-stream
     *        receive enable/disable — the ADR-0081 §2 native window).
     *
     * Advisory on the disabling side: msquic always delegates this to the
     * connection's worker, so a RECEIVE already queued is still indicated
     * (StreamReceiveSetEnabled.md). The RELIABLE hold is the zero-byte drain at
     * the delivery site, which @ref delivery_held drives; this call is what tells
     * msquic to stop offering more (and, on the release side, to re-indicate what
     * the drain left behind).
     */
    void set_stream_receive(HQUIC s, bool enabled) {
        if (api != nullptr && s != nullptr)
            (void)api->StreamReceiveSetEnabled(s, enabled ? TRUE : FALSE);
    }

    /**
     * @brief Open this link's delivery gate — the `transport_t::start_receiving()`
     *        meaning ADR-0081 gives every transport, msquic-flavored.
     *
     * Idempotent, and inert on a link that never came up (no frame stream to
     * re-enable) — `transport_vertex_t::make_connection` arms every link it wires
     * unconditionally. The re-enable happens UNDER @ref conn_m on purpose: the
     * final event nulls `frame_stream` under the same lock before it closes the stream, so
     * the handle read here cannot be one that is already closing. Safe under
     * conn_m because StreamReceiveSetEnabled never runs a callback inline.
     */
    void open_delivery_gate() {
        if (!rx_held.exchange(false, std::memory_order_acq_rel)) return;  // never held / already
        const std::lock_guard lock(conn_m);
        set_stream_receive(frame_stream, true);
    }

    /**
     * @brief Feed one msquic RECEIVE chunk through the shared length-prefix
     *        reassembler (length_prefix_framer_t).
     *
     * Each reassembled frame goes up through the slot: tier select (owning
     * rope sink, else the same segment bytes borrowed) lives in
     * receiver_slot.hpp. A malformed (oversize) prefix cannot be re-framed:
     * it is counted and the connection is shut down.
     *
     * @return False when the connection was shut down, or the link is shut — the caller
     *         stops consuming this event's remaining chunks.
     */
    bool on_rx_chunk(const std::uint8_t* p, std::size_t n) {
        if (stopping.load(std::memory_order_relaxed)) return false;  // shut: delivers nothing
        const auto res = framer_.feed(
            *backend, max_frame, reinterpret_cast<const std::byte*>(p), n,
            [this](view::segment_ptr_t seg, std::size_t len) {
                // aggregate init, not over().subview(): the const subview
                // copies the handle, so the discarded temporary would
                // hold a 2nd reference across the whole receiver callback
                // (#845).
                rx->deliver(view::view_t{std::move(seg), 0, len});
            },
            // At decision time, so a frame delivered later in this same chunk cannot
            // reach an observer before the drop that preceded it is counted (#1255).
            [this] { drops.count_dropped_rx(); });
        if (res.malformed) {
            drops.count_malformed_rx();
            shutdown_conn(kAppErrMalformed);
            return false;
        }
        return true;
    }

    /**
     * @name TX — the one-copy contract (see @ref send_ctx_t).
     * @{
     */

    /** @brief The SEND_COMPLETE tail: msquic is done with the send buffer
     *         (Canceled included) — the one library-held buffer's lifetime
     *         ends exactly here. Pairs with the sender's tsan_release. */
    static void complete_send(void* client_ctx) {
        tsan_acquire(client_ctx);
        send_ctx_t::drop_t{}(static_cast<send_ctx_t*>(client_ctx));
    }

    /**
     * @brief The ownership-transfer dance, in ONE place: hand a filled
     *        @ref send_ctx_t to msquic on @p stream.
     *
     * On success msquic owns the buffer until SEND_COMPLETE (which deletes the
     * ctx); on failure no event will ever fire, so the unique_ptr frees it
     * here. Every send on this endpoint — raw handshake bytes and both
     * length-prefixed record overloads — funnels through this, so a correction
     * to the dance is made once.
     *
     * @return Whether msquic took the buffer. A false is a send that never reached
     *         the wire; only the frame path counts it (@ref submit_frame), because a
     *         refused handshake write is a setup failure, not a shed frame.
     */
    [[nodiscard]] bool submit(HQUIC stream, send_ctx_t::ptr_t ctx) {
        tsan_release(ctx.get());  // pairs with SEND_COMPLETE's acquire
        if (!QUIC_SUCCEEDED(api->StreamSend(stream, &ctx->buf, 1, QUIC_SEND_FLAG_NONE, ctx.get())))
            return false;
        (void)ctx.release();
        return true;
    }

    /**
     * @brief Submit a filled length-prefixed record on the live peer's frame
     *        stream — the locked half both @ref send_frame overloads share.
     *
     * No-op until a peer's frame stream is up (and after teardown) — drop, like
     * tcp. Thread-safe: the stream slot is read under @ref conn_m.
     *
     * Both shed paths — no stream, and a `StreamSend` msquic refused — count
     * `drop_stats().dropped_tx`, so the caller's frame is never lost silently (#932).
     */
    void submit_frame(send_ctx_t::ptr_t ctx) {
        const std::lock_guard lock(conn_m);
        if (frame_stream == nullptr) {  // no peer stream (yet / anymore) — drop
            drops.count_dropped_tx();
            return;
        }
        if (!submit(frame_stream, std::move(ctx))) drops.count_dropped_tx();
    }

    /**
     * @brief Send raw @p bytes (H3 handshake material — no prefix) on @p stream; msquic
     *        owns the buffer until SEND_COMPLETE.
     *
     * @p bytes is only BORROWED: the copy into the ctx completes before this returns, so
     * a caller may pass a view of static storage (the constant handshake preambles) or of
     * a local it owns.
     *
     * @return Whether the bytes reached msquic. A false is either a tight heap (the copy
     *         was refused, nothrow — #934) or a `StreamSend` msquic declined; both are
     *         connection-setup failures the caller dispositions, never a shed frame, so
     *         nothing is counted here.
     */
    [[nodiscard]] bool send_raw(HQUIC stream, std::span<const std::uint8_t> bytes) {
        send_ctx_t::ptr_t ctx = send_ctx_t::make_raw(*tx_src, bytes);
        if (!ctx) return false;
        return submit(stream, std::move(ctx));
    }

    /**
     * @brief Send @p frame as one length-prefixed record on the frame stream.
     *
     * ONE copy into the buffer msquic owns until SEND_COMPLETE; the locked
     * hand-off is @ref submit_frame's (shared with the scatter-gather
     * overload, so both produce the same record and the same ownership
     * transfer).
     */
    void send_frame(std::span<const std::byte> frame) {
        // THIS connection's cap, not the 16 MiB protocol maximum (#1409): a conformant peer
        // reads the prefix against the very same configured number, so anything past it is
        // a record the peer would count `malformed_rx` on and tear the connection down for.
        if (frame.size() > max_frame) {
            drops.count_dropped_tx();
            return;
        }
        // The one library-held buffer, and the one allocation on the TX path: failable
        // (#934), so a tight heap sheds the frame with a counter instead of aborting.
        send_ctx_t::ptr_t ctx = send_ctx_t::make_frame(*tx_src, frame.size());
        if (!ctx) {
            drops.count_dropped_tx();
            return;
        }
        if (!frame.empty()) std::memcpy(ctx->bytes() + kPrefixBytes, frame.data(), frame.size());
        submit_frame(std::move(ctx));
    }

    /**
     * @brief Scatter-gather send: the prefix + every span as ONE record.
     *
     * ONE gather copy: msquic's multi-buffer StreamSend cannot help here
     * because every QUIC_BUFFER must outlive the call (until SEND_COMPLETE)
     * while the seam's spans are borrowed only for this call — so the rope's
     * spans are gathered once into the single owned send buffer, behind the
     * prefix.
     */
    void send_frame(std::span<const std::span<const std::byte>> iov) {
        std::size_t total = 0;
        for (const auto& s : iov) total += s.size();
        if (total > max_frame) {  // this connection's cap — see the span overload (#1409)
            drops.count_dropped_tx();
            return;
        }
        send_ctx_t::ptr_t ctx = send_ctx_t::make_frame(*tx_src, total);  // failable (#934)
        if (!ctx) {
            drops.count_dropped_tx();
            return;
        }
        std::size_t off = kPrefixBytes;
        for (const auto& s : iov) {
            if (s.empty()) continue;
            std::memcpy(ctx->bytes() + off, s.data(), s.size());
            off += s.size();
        }
        submit_frame(std::move(ctx));
    }
    /** @} */

    /**
     * @name Bring-up (shared by both roles and both transports).
     * @{
     */

    /**
     * @brief Shared bring-up: the api table, registration, and configuration
     *        (with the mode's credential).
     *
     * Returns false with everything not-yet-opened left null, so
     * @ref teardown unwinds partial construction cleanly.
     *
     * @param reg_name The msquic registration app name (per-transport).
     * @param alpn     The ALPN the endpoint negotiates (per-transport).
     */
    bool open_common(const char* reg_name, const QUIC_BUFFER& alpn, const QUIC_SETTINGS& settings,
                     const QUIC_CREDENTIAL_CONFIG& cred) {
        if (QUIC_FAILED(MsQuicOpen2(&api))) {
            api = nullptr;
            return false;
        }
        const QUIC_REGISTRATION_CONFIG reg_cfg{reg_name, QUIC_EXECUTION_PROFILE_LOW_LATENCY};
        if (QUIC_FAILED(api->RegistrationOpen(&reg_cfg, &reg))) return false;
        if (QUIC_FAILED(api->ConfigurationOpen(reg, &alpn, 1, &settings, sizeof(settings), nullptr,
                                               &config)))
            return false;
        return !QUIC_FAILED(api->ConfigurationLoadCredential(config, &cred));
    }

    /**
     * @brief DIAL bring-up up to the start of the QUIC handshake: client credential
     *        (CA bundle or the DEV-ONLY no-verify escape), open_common,
     *        ConnectionOpen/Start.
     *
     * Returns as soon as msquic accepts the start; it never waits for the handshake
     * (#2306). The link is not up until msquic's CONNECTED callback, and a handshake
     * that fails ends in the connection's shutdown callback, which fires the link-down
     * notifier once. How long a handshake may take is msquic's own
     * `HandshakeIdleTimeoutMs`; an app that wants a tighter deadline drives it from its
     * own clock.
     *
     * @return True when the handshake was started; on false the caller returns
     *         with open_ok still false and teardown() unwinds what opened.
     */
    bool dial(const char* reg_name, const QUIC_BUFFER& alpn, const QUIC_SETTINGS& settings,
              std::string_view ca_file, bool insecure_no_verify, std::string_view peer_host,
              std::uint16_t peer_port) {
        // msquic reads C strings: NUL-terminated copies from the egress store, held for the
        // calls below (msquic copies what it keeps). A refused copy fails the dial.
        mem::string_t ca(*tx_src);
        mem::string_t host(*tx_src);
        if (!ca.assign(ca_file) || !host.assign(peer_host)) return false;
        QUIC_CREDENTIAL_CONFIG cred{};
        cred.Type = QUIC_CREDENTIAL_TYPE_NONE;
        unsigned flags = QUIC_CREDENTIAL_FLAG_CLIENT;
        if (insecure_no_verify) {
            flags |= QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;  // DEV ONLY (self-signed)
        } else if (!ca_file.empty()) {
            flags |= QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE;
            cred.CaCertificateFile = ca.c_str();
        }
        cred.Flags = static_cast<QUIC_CREDENTIAL_FLAGS>(flags);
        if (!open_common(reg_name, alpn, settings, cred)) return false;

        if (QUIC_FAILED(api->ConnectionOpen(reg, &msquic_endpoint_t::conn_cb, this, &conn))) {
            conn = nullptr;
            return false;
        }
        // The dial's one down fire is armed BEFORE the start: a handshake that fails at once
        // lands its shutdown callback while ConnectionStart is still returning.
        link_established.store(true, std::memory_order_relaxed);
        // Read before the callbacks are published: once started, the connection's final
        // event may clear `conn` while ConnectionStart is still returning.
        HQUIC const c = conn;
        tsan_release(this);  // publish the constructed endpoint to the callbacks
        if (QUIC_FAILED(api->ConnectionStart(c, config, QUIC_ADDRESS_FAMILY_UNSPEC, host.c_str(),
                                             peer_port))) {
            link_established.store(false, std::memory_order_relaxed);  // nothing started
            // Never started, so closed where it was opened. The close delivers the
            // connection's final event with AppCloseInProgress set, and conn_cb then leaves
            // the handle alone.
            {
                const std::lock_guard lock(conn_m);
                conn = nullptr;
            }
            api->ConnectionClose(c);
            return false;
        }
        return true;
    }

    /**
     * @brief LISTEN bring-up: certificate credential, open_common,
     *        ListenerOpen/Start, and the ephemeral-port resolution. Sets
     *        @ref open_ok on success (bad cert/key paths fail HERE, in
     *        ConfigurationLoadCredential).
     */
    bool listen_start(const char* reg_name, const QUIC_BUFFER& alpn, const QUIC_SETTINGS& settings,
                      std::string_view cert_file, std::string_view key_file,
                      std::uint16_t bind_port) {
        listen = true;
        // C strings for msquic, as in @ref dial: read during ConfigurationLoadCredential.
        mem::string_t cert_path(*tx_src);
        mem::string_t key_path(*tx_src);
        if (!cert_path.assign(cert_file) || !key_path.assign(key_file)) return false;
        QUIC_CERTIFICATE_FILE cert{};
        cert.PrivateKeyFile = key_path.c_str();
        cert.CertificateFile = cert_path.c_str();
        QUIC_CREDENTIAL_CONFIG cred{};
        cred.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
        cred.Flags = QUIC_CREDENTIAL_FLAG_NONE;
        cred.CertificateFile = &cert;
        if (!open_common(reg_name, alpn, settings, cred)) return false;

        if (QUIC_FAILED(api->ListenerOpen(reg, &msquic_endpoint_t::listener_cb, this, &listener))) {
            listener = nullptr;
            return false;
        }
        QUIC_ADDR addr{};
        QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_UNSPEC);
        QuicAddrSetPort(&addr, bind_port);
        tsan_release(this);  // publish the constructed endpoint to the callbacks
        if (QUIC_FAILED(api->ListenerStart(listener, &alpn, 1, &addr))) return false;

        // Resolve an ephemeral bind (port 0) to the actual bound port.
        std::uint32_t len = sizeof(addr);
        if (QUIC_SUCCEEDED(api->GetParam(listener, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &len, &addr)))
            bound_port = QuicAddrGetPort(&addr);
        open_ok = true;
        return true;
    }
    /** @} */

    /**
     * @brief The `shut_down` of a QUIC link, on any thread: it only shuts down; it waits for
     *        nothing and closes nothing. Stops delivery and departures, refuses
     *        new peers, and shuts the live connection down (which waits for nothing). Every
     *        handle stays owned and open until the destructor's @ref teardown.
     */
    void shut() noexcept {
        if (api == nullptr) return;
        stopping.store(true, std::memory_order_relaxed);
        shutdown_conn(0);
    }

    /**
     * @brief The 4-step teardown (the msquic contract, ASan-audited — see the
     *        file header). MUST be called by the derived impl_t destructor as
     *        its FIRST act: callbacks dispatch to its virtuals until this returns.
     */
    void teardown() noexcept {
        if (api == nullptr) return;  // MsQuicOpen2 failed — nothing to unwind
        // ListenerClose and RegistrationClose wait for callbacks, so a teardown runs off
        // every callback thread: from the destructor, the one join.
        assert(!on_callback_thread() && "a QUIC teardown runs off every callback thread");
        // Our own teardown: latch the departure guard BEFORE any shutdown, so a
        // shutdown callback draining below cannot fire the link-state notifier into a
        // routing plane being disposed (the tcp_transport_t `stop_` guard — fire only on
        // a REMOTE departure).
        stopping.store(true, std::memory_order_relaxed);
        // 1. Stop accepting: ListenerClose blocks until listener callbacks drain, so no
        //    new peer is admitted after it.
        if (listener != nullptr) api->ListenerClose(listener);
        // 2. Shut the link's connection down: `conn` is every connection this link has,
        //    since a listener admits a new peer only once the previous one has closed
        //    itself. In-flight sends complete Canceled, buffers freed. This only queues;
        //    msquic's own close period bounds how long the connection takes to reach its
        //    final event, where it closes its streams and itself.
        {
            const std::lock_guard lock(conn_m);
            if (conn != nullptr)
                api->ConnectionShutdown(conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
        }
        // 3+4. Parents last: configuration, then the registration, which blocks until every
        //    connection has closed its own handle, then the api table itself.
        if (config != nullptr) api->ConfigurationClose(config);
        if (reg != nullptr) api->RegistrationClose(reg);
        // Every callback has drained (RegistrationClose waits for the last connection's
        // final event) — take their published writes before the members (framer_ et al.)
        // destruct, AND before the two stores below. The acquire sits ahead of them
        // deliberately (#1163): `api` is read by callbacks, so clearing it after this point
        // would be a write with no happens-before edge to those reads, and TSan reports it
        // as a race against a callback that has in fact already finished. Nothing here is
        // ordering-sensitive at run time — RegistrationClose is the real barrier — so the
        // annotation goes where it makes the claim true.
        tsan_acquire(this);
        MsQuicClose(api);
        api = nullptr;
    }

    /**
     * @name Variance points (runtime virtuals — ADR-0047 §4 wiring-frequency).
     * @{
     */

    /** @brief CONNECTED hook, just before `up` is set: a dialer opens its streams here
     *         (the handshake is complete), and webtransport's server its H3 face. */
    virtual void on_connected(HQUIC c) { (void)c; }

    /** @brief The peer opened a stream — classify/adopt it (the per-transport
     *         variance). Runs on a connection callback, under the cb guard. */
    virtual QUIC_STATUS on_peer_stream_started(HQUIC c, QUIC_CONNECTION_EVENT* ev) = 0;

    /** @brief Connection-down hook (any shutdown event), after `up` clears and
     *         before the departure fire (webtransport clears its session). */
    virtual void on_conn_down() {}

    /** @} */

    /**
     * @name msquic callbacks (worker threads; serialized per connection).
     * @{
     */

    /** @brief The connection callback: link-state flags, the CONNECTED and down
     *         hooks, and dispatch to the stream-adoption virtual. */
    static QUIC_STATUS QUIC_API conn_cb(HQUIC conn_h, void* ctx, QUIC_CONNECTION_EVENT* ev) {
        auto* self = static_cast<msquic_endpoint_t*>(ctx);
        const tsan_cb_guard_t guard(self);         // msquic serializes callbacks (see file top)
        const callback_thread_scope_t delivering;  // a teardown made here waits for nothing
        switch (ev->Type) {
            case QUIC_CONNECTION_EVENT_CONNECTED:
                // The hook first: a dialer's frame stream is in place before link_up() says
                // so, so a sender that waited for up is not dropped for a missing stream.
                self->on_connected(conn_h);
                self->up.store(true, std::memory_order_relaxed);
                if (self->up_at_connected) self->fire_link_up();  // after link_up() says so
                return QUIC_STATUS_SUCCESS;
            case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED:
                return self->on_peer_stream_started(conn_h, ev);
            case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
            case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
            case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
                // Link down (a failed dial lands here too).
                self->up.store(false, std::memory_order_relaxed);
                self->on_conn_down();
                // Departure seam: the one peer's connection went down under us —
                // evict its subscriber edges. Guarded so our own teardown (and a
                // link that never came up) does not fire, deduped so the trailing
                // SHUTDOWN_COMPLETE does not re-fire.
                self->fire_link_down();
                if (ev->Type != QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE) return QUIC_STATUS_SUCCESS;
                // The connection's final event: it closes the frame stream it still holds
                // and then itself, here on its own thread, where msquic runs each close
                // inline. Both slots are cleared first, so nothing reads either handle once
                // it closes.
                {
                    HQUIC stream = nullptr;
                    {
                        const std::lock_guard lock(self->conn_m);
                        if (self->conn == conn_h) {
                            stream = std::exchange(self->frame_stream, nullptr);
                            self->conn = nullptr;
                        }
                    }
                    if (stream != nullptr) self->api->StreamClose(stream);
                }
                // A dial that never started was closed where it was opened (@ref dial).
                if (!ev->SHUTDOWN_COMPLETE.AppCloseInProgress) self->api->ConnectionClose(conn_h);
                return QUIC_STATUS_SUCCESS;
            default:
                return QUIC_STATUS_SUCCESS;
        }
    }

    /** @brief The listener callback: one-peer admission, RX reset, then adopt +
     *         configure the new connection. */
    static QUIC_STATUS QUIC_API listener_cb(HQUIC /*listener*/, void* ctx,
                                            QUIC_LISTENER_EVENT* ev) {
        auto* self = static_cast<msquic_endpoint_t*>(ctx);
        const tsan_cb_guard_t guard(self);  // msquic serializes callbacks (see file top)
        const callback_thread_scope_t delivering;
        if (ev->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) return QUIC_STATUS_SUCCESS;
        if (self->stopping.load(std::memory_order_relaxed)) return QUIC_STATUS_CONNECTION_REFUSED;

        // ONE peer at a time (the tcp_transport_t / ws_server_transport_t model): a new
        // peer is admitted only once the previous connection has closed itself, which
        // clears `conn`. Until then the new one is refused, and a previous peer that is
        // not up is shut down so that it closes. The check and the install share one
        // hold of conn_m, so two arrivals cannot both take the slot. Once `conn` is
        // clear, the previous connection has reported its departure and its last RX
        // callback has run, so the RX state is safe to reset for the new peer.
        HQUIC c = ev->NEW_CONNECTION.Connection;
        {
            const std::lock_guard lock(self->conn_m);
            if (self->conn != nullptr) {
                if (!self->up.load(std::memory_order_relaxed))
                    self->api->ConnectionShutdown(self->conn, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT,
                                                  0);
                return QUIC_STATUS_CONNECTION_REFUSED;
            }
            self->conn = c;
        }
        self->reset_rx();

        self->api->SetCallbackHandler(c, reinterpret_cast<void*>(&msquic_endpoint_t::conn_cb),
                                      self);
        const QUIC_STATUS st = self->api->ConnectionSetConfiguration(c, self->config);
        if (QUIC_FAILED(st)) {
            // msquic tears the refused connection down, and no event of it reaches conn_cb.
            const std::lock_guard lock(self->conn_m);
            self->conn = nullptr;
        }
        return st;
    }
    /** @} */

   protected:
    /** @brief Protected, non-virtual: the derived impl_t is never deleted
     *         through a base pointer, and teardown() must run from the derived
     *         destructor (while the virtuals still dispatch). */
    ~msquic_endpoint_t() = default;
};

/**
 * @brief The app profile a `quic` or `webtransport` creation SPEC selects, or the
 *        config error that refuses the SPEC; the one selection both TLS kinds share.
 *
 * The SPEC names a profile with its kind-private `tls` key (NAME <profile>); the app's
 * table decides what that name means. A name the table does not hold is a config error,
 * answered before any file is opened, so the status says nothing about the filesystem.
 * So is a stale config still carrying a retired `ca`/`cert`/`key` path key, under any
 * value type: skipping it would quietly move a dial that pinned a private CA onto the
 * system trust store, so it is refused, never skipped. Run once per connection creation,
 * never on the frame path.
 *
 * @param profiles The app's table (the factory's view of it).
 * @param cfg      The SPEC's kind-private config.
 * @return The selected profile; nullptr when the SPEC names none and the table holds no
 *         default (empty-name) profile. TYPE_MISMATCH for a retired key or an unknown name.
 */
[[nodiscard]] inline graph::result_t<const tls_profile_t*> select_tls_profile(
    std::span<const tls_profile_t> profiles, const wire::config_reader_t& cfg) noexcept {
    const std::string_view name = cfg.name("tls").value_or(std::string_view{});
    const tls_profile_t* const prof = find_tls_profile(profiles, name);
    if (cfg.has("ca") || cfg.has("cert") || cfg.has("key") || (prof == nullptr && !name.empty()))
        return std::unexpected(graph::status_t::TYPE_MISMATCH);
    return prof;
}

}  // namespace tr::net
