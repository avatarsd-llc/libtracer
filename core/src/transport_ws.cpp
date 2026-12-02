/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/transport_ws.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

#include "libtracer/frame_ingress.hpp"
#include "libtracer/iov_table.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/rope.hpp"
#include "libtracer/ws.hpp"
#include "libtracer/ws_assembler.hpp"
#include "libtracer/ws_framing.hpp"

namespace tr::net {

namespace {

/** @brief The bytes of @p b as text. */
std::string_view as_text(const mem::bytes_t& b) noexcept {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

/** @brief The bytes of @p s. */
std::span<const std::byte> as_bytes(std::string_view s) noexcept {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

/** @brief A fixed text buffer filled by appending — the handshake's request/response, built
 *         on the stack (#1780). @c ok turns false when a piece does not fit. */
template <std::size_t N>
struct text_buf_t {
    std::array<char, N> text{}; /**< @brief The characters. */
    std::size_t len = 0;        /**< @brief How many are used. */
    bool ok = true;             /**< @brief False once a piece did not fit. */

    /** @brief Append @p s (or mark the buffer overflowed). */
    text_buf_t& operator<<(std::string_view s) noexcept {
        if (s.size() > N - len) {
            ok = false;
            return *this;
        }
        std::memcpy(text.data() + len, s.data(), s.size());
        len += s.size();
        return *this;
    }
    /** @brief The text so far, as bytes. */
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
        return as_bytes(std::string_view(text.data(), len));
    }
};

/** @brief The most one handshake read asks for: a browser's Upgrade request fits, and the
 *         request buffer grows by no more than this past what has arrived. */
constexpr std::size_t kHandshakeReadBytes = 1024;

/** @brief Inline iovec capacity for a scatter-gather send before the overflow store:
 *         a FWD forward/reply gathers only a few spans, so the common broadcast
 *         never allocates (the shared `%iov_table.hpp` bound, as tcp/udp). */
constexpr std::size_t kMaxServerIov = kMaxInlineIov;

/**
 * @brief Build the scatter-gather iovec for one server→client frame: entry 0 is the
 *        pre-encoded frame @p header (its first @p header_len bytes), the payload
 *        @p iov spans follow (empty spans skipped).
 *
 * Server frames are UNMASKED (RFC 6455 §5.1), so the payload bytes ride straight to
 * the wire with no copy. The entry storage comes from @p table — the caller's stack array
 * while the span count fits, a NOTHROW overflow block when it does not; @p table and
 * @p header must outlive the write, since the returned iovec aliases them.
 *
 * @param table      The entry store (its inline array is the no-allocation fast path).
 * @param header     The already-encoded frame header buffer (its bytes are aliased).
 * @param header_len The number of valid header bytes in @p header.
 * @param iov        The payload spans to gather after the header.
 * @retval {nullptr, 0} The overflow store refused — the caller DROPS the frame. The entry
 *                      count is `link count x region count`, chosen by the SENDING peer
 *                      (`fwd_router.cpp`'s rope arm), so this is peer-reachable; a
 *                      truncated frame on the wire would be worse than none (#848).
 * @return `{vec, count}` — the assembled iovec array and its entry count.
 */
std::pair<::iovec*, std::size_t> build_server_iov(
    iov_table_t<::iovec>& table, std::array<std::byte, ws::kMaxServerFrameHeader>& header,
    std::size_t header_len, std::span<const std::span<const std::byte>> iov) {
    ::iovec* vec = table.acquire(iov.size() + 1);
    if (vec == nullptr) return {nullptr, 0};
    vec[0] = ::iovec{header.data(), header_len};
    std::size_t n = 1;
    for (const std::span<const std::byte>& s : iov) {
        if (s.empty()) continue;  // an empty span is a no-op gather entry
        vec[n++] = ::iovec{const_cast<std::byte*>(s.data()), s.size()};
    }
    return {vec, n};
}

}  // namespace

/**
 * @brief One peer slot: the WebSocket half of a single inbound client's connection
 *        state.
 *
 * The protocol-agnostic half — fd/open/name/endpoint and the threading rule that
 * governs them — is `slot_server_t::session_base_t`'s; this adds the handshake
 * accumulation, the frame-ingress state (the header being read and the body's segment while
 * it fills), the current frame's header, the fragment reassembler and the directed facade
 * object. All but the facade are recv-thread-only, like every protocol buffer a slot
 * carries. WS reads the shared rule with ONE addition of its own: the slot is
 * published NOT-open and opens only once its `101` is on the wire (`read_handshake` below).
 */
struct ws_server_transport_t::session_t : slot_server_t::session_base_t {
    /** @brief Draw the handshake buffer from @p src — the server's session store (#1780) —
     *         and the fragment chain from @p rx, the server's rx source. */
    session_t(mem::block_source_t& src, mem::block_source_t& rx) noexcept
        : hs_buf(src), assembler(rx) {}
    mem::bytes_t hs_buf; /**< @brief HTTP Upgrade request accumulation. */
    /** @brief Frame ingress (ADR-0087 §1): no stream buffer, the body lands in its segment. */
    frame_ingress_t<ws::kMaxClientFrameHeader> ingress;
    ws_rx_frame_t frame;      /**< @brief The header of the frame being received. */
    ws_assembler_t assembler; /**< @brief RFC 6455 fragment reassembly. */
    peer_endpoint_t endpoint; /**< @brief The directed facade `peer_link` returns. */
};

/**
 * @brief The WS server's end of the shared receive rules (@ref ws_framing_t): one peer's
 *        stream state, this server's cap and counters, an unmasked PONG, and delivery
 *        tagged by the constructed mode.
 */
struct ws_server_transport_t::framing_t {
    ws_server_transport_t& link; /**< @brief The server (its counters, sinks and lock). */
    session_t& s;                /**< @brief The peer the bytes came from. */
    ws_rx_frame_t& frame;        /**< @brief That peer's frame header in progress. */
    ws_assembler_t& assembler;   /**< @brief That peer's fragment reassembly. */

    /** @brief The receive cap, resolved from the two INJECTED resources on every header
     *         (one virtual call, the tcp_transport_t::serve idiom) rather than cached: it is
     *         what stops a declared 64-bit length from naming the receiver's memory, so it
     *         must be the live answer, not a snapshot. */
    [[nodiscard]] std::size_t cap() const {
        return length_prefix_framer_t::effective_cap(*link.backend_, link.max_frame_);
    }
    /** @brief Count a frame that broke the rules. */
    void malformed() const { link.drops_.count_malformed_rx(); }
    /** @brief Count a body the source refused. */
    void dropped() const { link.drops_.count_dropped_rx(); }

    /** @brief Answer a PING with a PONG built on the STACK: the payload is <= 125 bytes, so
     *         the reply cannot fail to be built (#848). */
    void pong(std::span<const std::byte> payload) const {
        std::array<std::byte, ws::kMaxServerControlFrame> pong{};
        const std::size_t plen = ws::encode_server_control(pong, ws::opcode_t::PONG, payload);
        // Through the session's egress like any other frame (#2144): never a wait on the
        // driving thread, and never interleaved with a frame in flight.
        const ::iovec pv{pong.data(), plen};
        link.send_to(s, std::span<const ::iovec>(&pv, 1));
    }
    /** @brief A CLOSE is not answered: the connection is torn down at once. */
    void closing(std::span<const std::byte>) const {}

    /**
     * @brief Hand one whole message up.
     *
     * The constructed MODE picks the slot (#889): peer-named servers deliver tagged with the
     * sending peer's handle (the ADR-0044 bus precedence, what the router wires), flat
     * servers deliver point-to-point under the link's own registered name. `bus_mode()` is
     * that flag conjoined with whether this BUILD carries a bus module at all (#375
     * deliverable 3), and the peer-tier call is the STATIC seam of #1438, so the per-frame
     * path gained no dispatch. A single-link rope reaches a span-only sink borrowed, so the
     * tier needs no choosing here; a fragmented one materializes once, from this server's rx
     * source.
     *
     * The FLAT tier carries no per-frame tag by construction, so the WHO the subject seam
     * needs is stamped here instead (#375 Part 2, ADR-0082): the session's handle, on the
     * driving thread, immediately before the delivery that consumes it, and cleared once it is
     * handed up, so the field names a session only while that session's frame is being
     * delivered (#1915). A message no sink took (a refused materialize, #2504) is a
     * `dropped_rx`.
     */
    void hand_up(tr::view::rope_t message) const {
        link.delivering_ = s.handle;
        const bool delivered =
            link.bus_mode()
                ? link.deliver_to_peer_rope(s.handle, std::move(message), *link.backend_)
                : link.rx_.deliver_rope(std::move(message), *link.backend_);
        link.drops_.count_dropped_rx(static_cast<std::size_t>(!delivered));
        link.delivering_ = {};
    }
};

ws_server_transport_t::ws_server_transport_t(std::uint16_t bind_port,
                                             const ws_server_config_t& config)
    : stream_server_base_t(config.max_peers, config.peer_named, config.memory.io_or_default(),
                           config.memory.state_or_default(), config.wait),
      backend_(config.memory.rx) {
    max_frame_ = length_prefix_framer_t::configured_cap(config.max_frame);  // tighten-only (#1035)
    max_handshake_ = handshake_cap(config.max_handshake);                   // tighten-only (#934)
    if (!bind_listen(bind_port)) return;
    // A refused poll-loop spawn (#2288) leaves the listener inert: ok() false.
    if (!serve(config.recv_stack, config.memory.stack_or_default())) close_listen();
}

ws_server_transport_t::~ws_server_transport_t() {
    // FIRST: the driving thread dispatches this class's variance points, so the link must
    // be off the wait (and a fallback thread joined) while the derived object is still whole.
    // ~slot_server_t closes the listen socket and sweeps the slot fds after this body.
    stop_and_join();
}

mem::poly_ptr_t<slot_server_t::session_base_t> ws_server_transport_t::make_session() {
    mem::poly_ptr_t<session_t> slot =
        mem::make_poly<session_t>(slots_.source(), slots_.source(), *backend_);
    if (!slot) return nullptr;
    slot->endpoint.slot_ = slot.get();
    return slot;
}

transport_t& ws_server_transport_t::endpoint_of(session_base_t& s) noexcept {
    return static_cast<session_t&>(s).endpoint;
}

transport_drop_stats_t ws_server_transport_t::peer_endpoint_t::drop_stats() const noexcept {
    return slot_ == nullptr ? transport_drop_stats_t{} : server_of(*slot_).drop_stats();
}

bool ws_server_transport_t::on_accept(session_base_t& base, int fd) {
    (void)fd;  // no per-socket option of its own: WS rides the shared stream setup

    session_t& s = static_cast<session_t&>(base);
    s.hs_buf.clear();
    s.ingress.reset();
    s.assembler.reset();
    // A WS slot is published NOT-open: its 101 has not been written yet, so nothing may
    // send on it. `on_readable` opens it once the response is out — the handshake
    // variance, localised here and there alone.
    return false;
}

void ws_server_transport_t::on_slot_reset(session_base_t& base) {
    session_t& s = static_cast<session_t&>(base);
    // Return the blocks, not just the sizes (#934). A slot is RECYCLED for the next accept,
    // so a `clear()` alone left whatever capacity the worst pre-auth peer grew the handshake
    // buffer to attached to the slot for the process lifetime — one sweep across every
    // slot was a permanent max_peers x budget tax that no refusal ever gave back.
    s.hs_buf = mem::bytes_t(s.hs_buf.source());
    s.ingress.reset();
    s.assembler.reset();
}

bool ws_server_transport_t::mid_frame(const session_base_t& base) const {
    // A peer owes its opening handshake until the 101 opens the session.
    const session_t& s = static_cast<const session_t&>(base);
    return !s.open.load(std::memory_order_relaxed) || s.ingress.mid_frame() ||
           s.assembler.assembling();
}

void ws_server_transport_t::send(std::span<const std::byte> frame) {
    // One span, same wire bytes — the gathered path is the ONE implementation (the
    // tcp_transport_t::send idiom). A server frame is UNMASKED (RFC 6455 §5.1), so the
    // caller's payload rides to the wire untouched behind a stack-built header: this
    // removes the per-send `std::vector` (a peer-reachable abort() under -fno-exceptions,
    // #848) AND a full payload memcpy, at the same one writev per peer.
    const std::span<const std::byte> one[1] = {frame};
    send(std::span<const std::span<const std::byte>>(one));
}

void ws_server_transport_t::send(std::span<const std::span<const std::byte>> iov) {
    send_record(nullptr, iov, nullptr, {});
}

void ws_server_transport_t::send(std::span<const std::span<const std::byte>> head,
                                 const graph::value_t& value, const graph::delivery_lane_t& lane) {
    send_retained(nullptr, head, value, lane);
}

void ws_server_transport_t::send_retained(session_base_t* to,
                                          std::span<const std::span<const std::byte>> head,
                                          const graph::value_t& value,
                                          const graph::delivery_lane_t& lane,
                                          std::uint32_t tenancy) {
    std::array<std::span<const std::byte>, kMaxServerIov> parts;
    const std::size_t n = retained_parts(parts, head, value);
    if (n > parts.size()) {  // too wide for the stack table: the base's copy path
        lower_retained(egress_source(), head, value,
                       [&](std::span<const std::span<const std::byte>> iov) {
                           send_record(to, iov, nullptr, {}, tenancy);
                       });
        return;
    }
    send_record(to, std::span<const std::span<const std::byte>>(parts.data(), n), &value, lane,
                tenancy);
}

void ws_server_transport_t::send_record(session_base_t* to,
                                        std::span<const std::span<const std::byte>> parts,
                                        const graph::value_t* value,
                                        const graph::delivery_lane_t& lane, std::uint32_t tenancy) {
    // Encode the ONE server frame header for the whole gathered payload, then hand
    // [header, span0, span1, ...] to every open peer (@p to null) or to the one session as a
    // single gathered write — no flatten, no re-copy (server frames are UNMASKED, RFC 6455
    // §5.1), each peer through its own egress (ADR-0087 §2).
    std::size_t total = 0;
    for (const std::span<const std::byte>& s : parts) total += s.size();
    std::array<std::byte, ws::kMaxServerFrameHeader> header{};
    const std::size_t hlen = ws::encode_frame_header(header, ws::opcode_t::BINARY, total);

    std::array<::iovec, kMaxServerIov + 1> gather_inline;
    iov_table_t<::iovec> gather_table(gather_inline, egress_source());
    const auto [vec, n] = build_server_iov(gather_table, header, hlen, parts);
    if (vec == nullptr) {  // gather store exhausted => drop the frame, and count it (#932)
        drops_.count_dropped_tx();
        return;
    }

    // Every idle peer writes this ONE gather (read-only, #932), and a peer that has to wait
    // gets one shared frame of it in that vertex's ring; sheds and stalls are counted.
    const std::span<const ::iovec> rec(vec, n);
    if (to == nullptr)
        broadcast(rec, value, lane);
    else
        send_to(*to, rec, value, lane, tenancy);  // a departed or reused slot: shed
}

void ws_server_transport_t::peer_endpoint_t::send(std::span<const std::byte> frame) {
    // One span through the gathered path — the same delegation as the broadcast override
    // (#848): no per-send vector, no payload copy.
    const std::span<const std::byte> one[1] = {frame};
    send(std::span<const std::span<const std::byte>>(one));
}

void ws_server_transport_t::peer_endpoint_t::send(std::span<const std::span<const std::byte>> iov) {
    if (slot_ != nullptr)
        static_cast<ws_server_transport_t&>(server_of(*slot_)).send_record(slot_, iov, nullptr, {});
}

void ws_server_transport_t::peer_endpoint_t::send_to(
    std::uint64_t reply_to, std::span<const std::span<const std::byte>> iov) {
    if (slot_ != nullptr)
        static_cast<ws_server_transport_t&>(server_of(*slot_))
            .send_record(slot_, iov, nullptr, {}, peer_handle_t::from_bits(reply_to).generation);
}

void ws_server_transport_t::peer_endpoint_t::send_to(
    std::uint64_t to, std::span<const std::span<const std::byte>> head, const graph::value_t& value,
    const graph::delivery_lane_t& lane) {
    if (slot_ != nullptr)
        static_cast<ws_server_transport_t&>(server_of(*slot_))
            .send_retained(slot_, head, value, lane, peer_handle_t::from_bits(to).generation);
}

void ws_server_transport_t::peer_endpoint_t::send(std::span<const std::span<const std::byte>> head,
                                                  const graph::value_t& value,
                                                  const graph::delivery_lane_t& lane) {
    if (slot_ != nullptr)
        static_cast<ws_server_transport_t&>(server_of(*slot_))
            .send_retained(slot_, head, value, lane);
}

void ws_server_transport_t::on_readable(session_base_t& base, int fd) {
    session_t& s = static_cast<session_t&>(base);
    framing_t end{*this, s, s.frame, s.assembler};
    ws_framing_t<framing_t> framing{end};
    // Past the 101, frame ingress reads each header first and each body straight into its
    // exact segment (ADR-0087 §1). Either phase answers false for a peer that closed or broke
    // the protocol, and both tear down through the one teardown.
    const bool keep = s.open.load(std::memory_order_relaxed)
                          ? s.ingress.read(fd, *backend_, framing)
                          : read_handshake(s, fd);
    if (!keep) teardown_slot(s);
}

bool ws_server_transport_t::read_handshake(session_t& s, int fd) {
    // Opening handshake: read the HTTP Upgrade request straight into the slot's request
    // buffer until CRLFCRLF, under the deployment's PRE-AUTH budget. The peer here has
    // completed a TCP connect and nothing else — no ACL, no subscription, no router — so the
    // buffer never grows past the budget: refuse early, never carefully allocate (#934).
    const std::size_t have = s.hs_buf.size();
    if (have == max_handshake_) {
        // The budget is spent and the request has not ended. Count it, then close — the same
        // disposition an over-cap frame declaration gets, and for the same reason (#838's
        // shape, ruled for this path 2026-08-15): backpressure would let the attacker's own
        // stall hold the slot, and a silent drop would leave the attack invisible to every
        // counter.
        drops_.count_malformed_rx();
        return false;
    }
    const std::size_t room = std::min(max_handshake_ - have, kHandshakeReadBytes);
    if (!s.hs_buf.resize_for_overwrite(have + room)) {  // the session store refused: shed
        drops_.count_dropped_rx();
        return false;
    }
    const ssize_t n = ::recv(fd, s.hs_buf.data() + have, room, 0);
    // Shrinking to what arrived never draws, so it cannot fail.
    (void)s.hs_buf.resize_for_overwrite(have + static_cast<std::size_t>(n > 0 ? n : 0));
    if (n <= 0) return false;  // peer closed the TCP connection, or error
    const std::size_t hdr_end = as_text(s.hs_buf).find("\r\n\r\n");
    if (hdr_end == std::string_view::npos) return true;  // keep accumulating

    const std::string_view key =
        ws::header_value(as_text(s.hs_buf).substr(0, hdr_end + 4), "sec-websocket-key");
    if (key.empty()) return false;
    // Built on the stack: the reply is fixed text plus the 28-character accept value, and
    // the buffer is sized from exactly those pieces, so it cannot come up short.
    static constexpr std::string_view kHead =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    static constexpr std::string_view kTail = "\r\n\r\n";
    text_buf_t<kHead.size() + ws::kAcceptKeyChars + kTail.size()> resp;
    resp << kHead << ws::accept_key(key) << kTail;
    const std::span<const std::byte> bytes = resp.bytes();
    // The reply is the session's FIRST frame: its egress opens with the 101 held on the
    // wire, so no frame can go ahead of it, and `open` is stored before the reply is
    // written, so every send that follows a peer which has read it finds the slot open.
    // The write never waits: a reply the socket cuts short finishes on writability.
    open_session(s, bytes);
    // The seam that makes the line above testable: here the response is out AND the slot
    // is published, so a send that lands in this instant must reach the peer. Move the
    // store below this point and the same probe reads an empty socket — that is the
    // regression this hook exists to redden (`ws_transport_test`, the handshake race).
    if constexpr (graph::kFaultInjection) {
        if (detail::ws_peer_published_hook != nullptr) detail::ws_peer_published_hook();
    }
    // The WS slot's OPEN transition is here, not at accept — so this is where its arrival
    // seam fires (#1223). Before the pipelined frames are fed, so a session that departs inside the
    // very first drain still sees its arrival announced ahead of its departure.
    publish_peer_up(s);
    // Bytes pipelined past the header are the start of the frame stream: frame ingress
    // takes them exactly as if they had come off the socket.
    framing_t end{*this, s, s.frame, s.assembler};
    ws_framing_t<framing_t> framing{end};
    const bool ok = s.ingress.feed(std::span<const std::byte>(s.hs_buf.data() + hdr_end + 4,
                                                              s.hs_buf.size() - hdr_end - 4),
                                   *backend_, framing) >= 0;
    s.hs_buf = mem::bytes_t(s.hs_buf.source());
    return ok;
}

// ---------------------------------------------------------------------------
// ws_client_transport_t — the dial-out half.
// ---------------------------------------------------------------------------

ws_client_transport_t::ws_client_transport_t(std::string_view host, std::uint16_t port,
                                             const ws_client_config_t& config)
    // Every masked frame this link sends is egress store (#1661, #2267): drawn from
    // `memory.io` per send, not from the process heap, and never kept past its write.
    : stream_endpoint_t(config.memory.io != nullptr ? *config.memory.io : mem::net_source(),
                        config.wait),
      backend_(config.memory.rx),
      pipelined_(config.memory.state_or_default()),
      recv_stack_(config.recv_stack),
      stack_src_(&config.memory.stack_or_default()) {
    mem::block_source_t* const egress_src = config.memory.io;
    const std::size_t max_frame = config.max_frame;
    const std::size_t max_handshake = config.max_handshake;
    // Wire the BASE's egress store to the same one, before anything can send: the gather
    // temporary of `transport_t::send(iov)` and this class's masked frames are then one
    // store, not two. First statement on purpose, before anything can send.
    if (egress_src != nullptr) set_egress_source(*egress_src);
    max_frame_ = length_prefix_framer_t::configured_cap(max_frame);  // tighten-only (#1035)
    // One home for the resolution, shared with the accept side (#934): a dialled server is
    // no more trusted with our pre-auth memory than a peer that dialled us.
    max_handshake_ = ws_server_transport_t::handshake_cap(max_handshake);
    // Seed the per-frame masking-key stream with something that varies between
    // connections: one OS entropy read per dial, mixed with this address (#2305). Not
    // crypto-strong — RFC 6455 masking exists for proxy/cache safety, not to defend against
    // a peer. A failed read (ENOSYS, or EAGAIN early in boot) leaves the address-only mix;
    // there is no clock fallback, because the library reads no clock.
    std::uint64_t seed = 0;
    if (::getrandom(&seed, sizeof(seed), GRND_NONBLOCK) != static_cast<ssize_t>(sizeof(seed)))
        seed = 0;
    seed ^= reinterpret_cast<std::uintptr_t>(this);
    mask_state_.store(seed, std::memory_order_relaxed);

    // The connect is begun here; the wait concludes it and runs the opening handshake as two
    // readiness turns (#2304): nothing blocks. ok() says the dial began, link_up() that the
    // 101 opened the connection, and the link-state notifier reports either end. Two-phase
    // bring-up (#1025): the socket goes on the wait in `start_receiving()`, never here, so a
    // message the server pushes on connect has a sink to land in.
    dial_fd_ = dial_start(host, port);
    came_up_ = dial_fd_ >= 0;
}

bool ws_client_transport_t::start_receiving() {
    const int fd = dial_fd_;
    if (fd < 0) return true;  // the dial failed: nothing to serve, and ok() says so
    // One-shot: `posix_endpoint_t::start` may be called at most once per endpoint, and this
    // is reachable from an owner that calls it unconditionally on every link it wires.
    if (recv_started_.exchange(true, std::memory_order_relaxed)) return true;
    rx_state_ = mem::make_poly<rx_t>(pipelined_.source(), *backend_);
    // Armed for write: the connect concludes on the socket's first writable (or hang-up).
    if (rx_state_ && start(recv_stack_, *stack_src_) &&
        attach(src_, fd, &ws_client_transport_t::on_dial, true))
        return true;
    // A refused receive state or wait (#2288) is the dial dying before it concluded: closed,
    // and ok() false. The owner hears it from the return, not from a link-down fired under
    // whatever lock it holds while it wires the link.
    ::close(dial_fd_.exchange(-1));
    came_up_ = false;
    return false;
}

void ws_client_transport_t::fail_dial() {
    dial_fd_.store(-1);
    depart();  // off the wait, closed; every send meanwhile was a counted drop
    notify_down();
}

void ws_client_transport_t::on_dial(void* ctx, wait_source_t& self, std::uint8_t ready) {
    (void)ready;  // writable or hung up: either concludes the connect, as SO_ERROR says
    auto& link = *static_cast<ws_client_transport_t*>(static_cast<posix_endpoint_t*>(ctx));
    if (link.shut_seq()) return;  // a shut link keeps its socket for the destructor
    const int fd = self.fd.load(std::memory_order_relaxed);
    // The Upgrade request, then the 101 on the next readable turn (`on_answer`).
    if (!dial_connected(fd) || !link.send_upgrade(fd)) {
        link.fail_dial();
        return;
    }
    self.fire = &ws_client_transport_t::on_answer;  // the driving thread's own record
    link.waiter().want_write(self, false);
}

void ws_client_transport_t::on_answer(void* ctx, wait_source_t& self, std::uint8_t ready) {
    (void)ready;
    auto& link = *static_cast<ws_client_transport_t*>(static_cast<posix_endpoint_t*>(ctx));
    if (link.shut_seq()) return;
    const int fd = self.fd.load(std::memory_order_relaxed);
    const int got = link.read_answer(fd);
    if (got == 0) return;  // the header block is not in yet: the next readable turn reads on
    if (got < 0) {
        link.fail_dial();
        return;
    }
    // Open. The bytes the server pipelined behind its 101 are fed on the connection's first
    // turn, armed so it comes at once on a socket that may stay quiet.
    link.dial_fd_.store(-1);
    link.connected_.store(true, std::memory_order_relaxed);
    link.open_dialed(fd, &ws_client_transport_t::on_conn, link.pipelined_.size() != 0);
    link.notify_up();
}

ws_client_transport_t::~ws_client_transport_t() {
    stop_and_join();  // FIRST: a callback touches conn_fd_
    // A leftover fd (one never put on the wait) is closed by ~stream_endpoint_t after this
    // body; a dial that never opened is ours.
    if (const int fd = dial_fd_.exchange(-1); fd >= 0) ::close(fd);
}

void ws_client_transport_t::shut_down() { shut_down_stream(); }

std::uint32_t ws_client_transport_t::next_mask_key() {
    // SplitMix64 step → a varied (non-crypto) 32-bit masking key per frame.
    std::uint64_t z = mask_state_.fetch_add(0x9E3779B97F4A7C15ull, std::memory_order_relaxed) +
                      0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return static_cast<std::uint32_t>(z);
}

void ws_client_transport_t::send(std::span<const std::byte> frame) {
    const std::span<const std::byte> one[1] = {frame};
    send_masked(one, {});
}

void ws_client_transport_t::send(std::span<const std::span<const std::byte>> iov) {
    send_masked(iov, {});
}

void ws_client_transport_t::send(std::span<const std::span<const std::byte>> head,
                                 const graph::value_t& value, const graph::delivery_lane_t& lane) {
    // The record's spans on the stack, masked as they are gathered (#2145): never flattened
    // first. An unusually wide record takes the base's general lowering (the copy path).
    std::array<std::span<const std::byte>, kMaxInlineIov> parts;
    const std::size_t n = retained_parts(parts, head, value);
    if (n > parts.size()) {
        transport_t::send(head, value, lane);
        return;
    }
    send_masked(std::span<const std::span<const std::byte>>(parts.data(), n), lane);
}

void ws_client_transport_t::send_masked(std::span<const std::span<const std::byte>> frame,
                                        const graph::delivery_lane_t& lane) {
    // One MASKED record per frame, through the link's egress (ADR-0087 §2). A client frame
    // MUST be masked (RFC 6455 §5.1), so unlike every server-side send this one cannot gather
    // the caller's bytes by reference: its wire bytes are written once, gathered and masked in
    // ONE pass (`ws::detail::mask_copy`, #2145), into the one frame `once` draws from the
    // link's own egress source (#2267). The idle writer writes that frame and lets it go; a
    // write the socket holds keeps the SAME frame on the wire, never a second masked copy; a
    // publisher that arrives while a write is in flight shares it. So the link keeps no
    // buffer between sends, and exhaustion drops the frame (#848, #932) instead of aborting
    // under -fno-exceptions. The writer never waits (#2252).
    const std::uint32_t key = next_mask_key();
    std::size_t len = 0;
    for (const std::span<const std::byte>& part : frame) len += part.size();
    egress_once_t once([&] {
        return egress_frame_t::make(
            *io_src_, ws::detail::client_frame_bytes(len), [&](std::span<std::byte> out) {
                return ws::detail::put_client_frame(out, ws::opcode_t::BINARY, frame, key, true);
            });
    });
    egress_send(
        once,
        [&](int fd) {
            const egress_frame_t* const f = once();
            // No block for the frame => a counted drop (#932), nothing written.
            if (f == nullptr) return egress_step_t{0, false, true};
            return write_frame(fd, *f, 0);
        },
        lane);
}

/** @brief The 24-character `Sec-WebSocket-Key` (RFC 6455 §4.1) of the 16-byte nonce drawn
 *         from @p seed, into @p text. */
static std::string_view upgrade_key(std::uint64_t seed,
                                    std::array<char, ws::base64_len(16)>& text) {
    std::array<std::byte, 16> nonce{};
    std::uint64_t s = seed ^ 0xD1B54A32D192ED03ull;
    for (auto& b : nonce) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        b = static_cast<std::byte>((s >> 56) & 0xFFu);
    }
    return {text.data(), ws::base64_into(nonce, text)};
}

bool ws_client_transport_t::send_upgrade(int fd) {
    pipelined_.clear();
    // The key's seed is kept until the 101 is read, which is checked against it.
    key_seed_ = mask_state_.load(std::memory_order_relaxed);
    std::array<char, ws::base64_len(16)> key_text{};
    const std::string_view key = upgrade_key(key_seed_, key_text);
    // The Host header names the peer the socket connected to: an IPv4 literal and a port.
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    std::array<char, INET_ADDRSTRLEN> host_text{};
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &plen) < 0 ||
        ::inet_ntop(AF_INET, &peer.sin_addr, host_text.data(), host_text.size()) == nullptr)
        return false;
    const std::string_view host(host_text.data());
    std::array<char, 8> port_text{};
    const std::string_view port_view(
        port_text.data(), static_cast<std::size_t>(
                              std::to_chars(port_text.data(), port_text.data() + port_text.size(),
                                            ntohs(peer.sin_port))
                                  .ptr -
                              port_text.data()));
    // Built on the stack (#1780): fixed text plus at most 15 + 5 + 24 characters; 192 holds
    // the worst case (160) with room, and a request that did not fit is never sent.
    text_buf_t<192> req;
    req << "GET / HTTP/1.1\r\nHost: " << host << ":" << port_view
        << "\r\nUpgrade: websocket\r\n"
           "Connection: Upgrade\r\n"
           "Sec-WebSocket-Key: "
        << key << "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    // Nonblocking (#2252): the request is far smaller than a fresh socket's send buffer, so a
    // socket that does not take all of it at once is not one to dial. No sender can race it:
    // the fd is not published to conn_fd_ until the 101 has opened the connection.
    return req.ok && write_all(fd, req.bytes()).outcome == write_outcome_t::COMPLETE;
}

int ws_client_transport_t::read_answer(int fd) {
    // The response header block (CRLFCRLF), accumulated in `pipelined_` across readable turns.
    // The PRE-AUTH budget is applied to the READ rather than to the buffer afterwards (#934):
    // ask the socket for only what is left of it, so the accumulation never passes the budget.
    // Exhausted with no CRLFCRLF in hand: the server is not answering a handshake, counted.
    // Read straight into `pipelined_`'s tail, a window at a time: no stack buffer on the
    // driving thread, and no copy.
    const std::size_t have = pipelined_.size();
    const std::size_t room = max_handshake_ - have;
    if (room == 0) {
        drops_.count_malformed_rx();
        return -1;
    }
    const std::size_t want = std::min<std::size_t>(room, 512);
    if (!pipelined_.resize_for_overwrite(have + want)) return -1;  // the source refused
    const ssize_t n = ::recv(fd, pipelined_.data() + have, want, MSG_DONTWAIT);
    const bool later = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    // Back to what was read (a shrink, which never draws).
    (void)pipelined_.resize_for_overwrite(have + static_cast<std::size_t>(n > 0 ? n : 0));
    if (later) return 0;
    if (n <= 0) return -1;  // peer closed / error
    const std::size_t hdr_end = as_text(pipelined_).find("\r\n\r\n");
    if (hdr_end == std::string_view::npos) return 0;
    // Validate against the HEADER BLOCK alone: the tail may be arbitrary frame bytes, and
    // neither the `101` search nor the header scan may take a match out of them.
    std::array<char, ws::base64_len(16)> key_text{};
    if (!ws::upgrade_accepted(as_text(pipelined_).substr(0, hdr_end + 4),
                              upgrade_key(key_seed_, key_text)))
        return -1;
    // Bytes past the header are the start of the frame stream, already off the socket: they
    // stay, alone, for the connection's first turn, exactly as the accept side carries them.
    pipelined_.erase_front(hdr_end + 4);
    return 1;
}

/**
 * @brief The client's receive state across readiness turns. Its frame ingress is sized for a
 *        masked header too: RFC 6455 forbids a masked server frame, but the shared rules
 *        unmask one rather than stall on a header the slot could not hold.
 */
struct ws_client_transport_t::rx_t {
    /** @brief Reassembly draws from @p rx , the link's receive seam. */
    explicit rx_t(mem::block_source_t& rx) noexcept : assembler(rx) {}
    ws_rx_frame_t frame{};    /**< @brief The header of the frame being received. */
    ws_assembler_t assembler; /**< @brief RFC 6455 fragment reassembly. */
    frame_ingress_t<ws::kMaxClientFrameHeader> ingress; /**< @brief Frame ingress. */
};

/**
 * @brief The dial-out client's end of the shared receive rules (@ref ws_framing_t): the one
 *        connection's stream state, this link's cap and counters, a masked PONG, and
 *        delivery to its one slot.
 */
struct ws_client_transport_t::framing_t {
    ws_client_transport_t& link; /**< @brief The client (its counters, sink and egress). */
    ws_rx_frame_t& frame;        /**< @brief The header of the frame being received. */
    ws_assembler_t& assembler;   /**< @brief Fragment reassembly. */

    /** @brief The receive cap, resolved from the injected backend and `max_frame` exactly as
     *         the server resolves it: a dialled peer gets no more credit than an accepted
     *         one. */
    [[nodiscard]] std::size_t cap() const {
        return length_prefix_framer_t::effective_cap(*link.backend_, link.max_frame_);
    }
    /** @brief Count a frame that broke the rules (#872, #1060). */
    void malformed() const { link.drops_.count_malformed_rx(); }
    /** @brief Count a body the source refused (receiver pays). */
    void dropped() const { link.drops_.count_dropped_rx(); }

    /** @brief Answer a PING: a client PONG is masked like client data frames, and built on
     *         the STACK, so the reply cannot fail to be built (#848). */
    void pong(std::span<const std::byte> payload) const {
        std::array<std::byte, ws::kMaxClientControlFrame> pong{};
        const std::size_t plen =
            ws::encode_client_control(pong, ws::opcode_t::PONG, payload, link.next_mask_key());
        // Through the egress like any frame (#2144): never interleaved with a publisher's
        // record, and never waiting (#2252).
        const ::iovec pv{pong.data(), plen};
        const std::span<const ::iovec> rec(&pv, 1);
        egress_once_t once([&] { return link.frame_of(rec); });
        link.egress_send(once, [&](int wfd) { return link.write_gather(wfd, rec); });
    }
    /** @brief A CLOSE is not answered: the connection is torn down at once. */
    void closing(std::span<const std::byte>) const {}

    /** @brief Hand one whole message up: a single-link rope reaches a span-only sink
     *         borrowed, a fragmented one materializes once, in the slot, from this link's rx
     *         source. A message no sink took (a refused materialize, #2504) is a
     *         `dropped_rx`. */
    void hand_up(tr::view::rope_t message) const {
        link.drops_.count_dropped_rx(
            static_cast<std::size_t>(!link.rx_.deliver_rope(std::move(message), *link.backend_)));
    }
};

void ws_client_transport_t::on_conn(void* ctx, wait_source_t& self, std::uint8_t ready) {
    (void)self;
    auto& link = *static_cast<ws_client_transport_t*>(static_cast<posix_endpoint_t*>(ctx));
    framing_t end{link, link.rx_state_->frame, link.rx_state_->assembler};
    ws_framing_t<framing_t> framing{end};
    // The bytes the server pipelined behind its 101 are the start of the frame stream: a peer
    // that pushes its state on connect and then goes quiet must still get that message
    // delivered, so the first turn feeds them, then releases them.
    bool alive = link.pipelined_.size() == 0 ||
                 link.rx_state_->ingress.feed(
                     std::span<const std::byte>(link.pipelined_.data(), link.pipelined_.size()),
                     *link.backend_, framing) >= 0;
    link.pipelined_ = mem::bytes_t(link.pipelined_.source());
    // False for a peer that closed, a read error, a CLOSE, or an RFC 6455 breach (§7.1.7),
    // which is what stops the server we dialled from naming our memory budget (#872).
    alive = alive &&
            link.peer_turn(
                ready,
                [&](int fd) { return link.rx_state_->ingress.read(fd, *link.backend_, framing); },
                [&link] {
                    return link.rx_state_->ingress.mid_frame() ||
                           link.rx_state_->assembler.assembling();
                });
    if (alive) return;
    link.depart();  // off the wait, then close the egress, reset and close
    // Liveness (#1059): every death of the one connection lands here — peer CLOSE, remote
    // hangup, receive error, RFC 6455 breach — so this is the ONE place link_up() flips
    // false. Cleared BEFORE the departure seam fires, so a notifier that turns around and
    // polls the link reads the state it was just told about.
    link.connected_.store(false, std::memory_order_relaxed);
    // Departure seam (RFC-0009 §D extended): the one connection died under us, so report the
    // link down (after teardown, no locks held). A local shut_down takes the link off the wait
    // first, so only a callback already in flight can still get here after it.
    link.notify_down();
}

}  // namespace tr::net
