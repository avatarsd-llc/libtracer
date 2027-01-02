/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/ws/transport_ws.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <string_view>
#include <utility>

#include "libtracer/common/frame_ingress.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/platform/random.hpp"
#include "libtracer/platform/socket.hpp"
#include "libtracer/ws/ws.hpp"
#include "libtracer/ws/ws_assembler.hpp"
#include "libtracer/ws/ws_framing.hpp"
#include "socket_send.hpp"

namespace tr::net {

namespace {

/**
 * @brief The most frames one header-first read of a session completes (#3154): the body in
 *        progress, then whole frames inside the header slot it reads past it, each at least a
 *        masked client frame's 2 + 4 header bytes.
 */
constexpr int kFramesPerRead = 1 + static_cast<int>(ws::kMaxClientFrameHeader / (2 + 4));

// Each read starts only on an idle egress, so the session's own read replies waiting in the
// control lane are at most one read's. Beside them, one answer per AWAIT the session has
// parked, which a writer's thread produces whenever the awaited vertex changes. Both fit, so
// neither sheds the other (#3154, #3197).
static_assert(kFramesPerRead + static_cast<int>(graph::config_t::kMaxAwaitsPerLink) <=
                  kEgressControlDepth,
              "one read's replies and the session's AWAIT answers must fit the control lane");

/**
 * @brief What a CLOSE reply carries (RFC 6455 §5.5.1, #3126): the status code of the CLOSE it
 *        answers, its first two bytes, or nothing when that CLOSE had none.
 *
 * The reply goes through the egress control lane and the connection is torn down on the same
 * turn, as before. The driving thread has flushed any held frame on that turn already, so with
 * room in the peer's window the reply goes out whole at once; behind a frame the window still
 * holds, it is dropped with the connection rather than held for a peer that is not reading.
 * A CLOSE an end sends of its own ends its connection too, so an answer to one is not waited
 * for.
 */
std::span<const std::byte> ws_close_echo(std::span<const std::byte> payload) noexcept {
    return payload.size() >= 2 ? payload.first(2) : std::span<const std::byte>{};
}

/** @brief The bytes of @p b as text. */
std::string_view as_text(const mem::bytes_t& b) noexcept {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

/** @brief The bytes of @p s. */
std::span<const std::byte> as_bytes(std::string_view s) noexcept {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

/**
 * @brief Bind @p subject into @p buf, a slot's handshake buffer, as the session's subject: the
 *        one check and copy both doors take, the admission hook's answer and an ACCEPT (#3501).
 *
 * @p admitted is the hook's own verdict: an admitting verdict, or an ACCEPT. A session the
 * hook did not admit binds nothing, so each door judges its verdict and its subject in this
 * one step. The subject is copied into a block of exactly its size, drawn from the buffer's
 * source, and the old block is given back only after the copy, so a subject that is a slice of
 * the request the buffer still holds is read whole. An empty subject leaves the buffer empty,
 * holding no block.
 *
 * @retval false Not @p admitted; or the subject is longer than `kMaxSubjectChars`, holds a
 *               control character (below 0x20, or 0x7F), or its block was refused. The buffer
 *               is unchanged and the caller refuses the session, so a subject is never
 *               shortened into another one.
 */
bool bind_subject(mem::bytes_t& buf, std::string_view subject, bool admitted) noexcept {
    mem::bytes_t bound(buf.source());
    if (!admitted || subject.size() > ws_server_transport_t::kMaxSubjectChars ||
        std::ranges::any_of(
            subject, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == '\x7f'; }) ||
        !bound.resize_for_overwrite(subject.size()))
        return false;
    std::ranges::copy(as_bytes(subject), bound.data());
    buf = std::move(bound);
    return true;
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

/** @brief The `101` reply around the 28-character accept value: its text before and after. */
constexpr std::string_view kUpgradeHead =
    "HTTP/1.1 101 Switching Protocols\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Accept: ";
constexpr std::string_view kUpgradeTail = "\r\n\r\n";

/** @brief The header that selects a sealed end's subprotocol. */
constexpr std::string_view kProtocolHead = "\r\nSec-WebSocket-Protocol: ";

/** @brief The longest subprotocol a sealed server selects. */
constexpr std::size_t kMaxProtocolChars = 32;

/** @brief The one close code a sealed end sends, whatever ended the connection: a reason
 *         would tell a peer that has proven nothing what its message met (reference/23 §13.8). */
constexpr std::uint16_t kCloseSealed = 1000;

/** @brief The `101` reply's buffer, sized from exactly its pieces, so it cannot come up short. */
using upgrade_reply_t = text_buf_t<kUpgradeHead.size() + ws::kAcceptKeyChars + kUpgradeTail.size() +
                                   (kWsSeal ? kProtocolHead.size() + kMaxProtocolChars : 0)>;

// A sealed end's half of this file compiles to nothing in a build without the seam, so that such
// a build's objects, and what each is charged for, are those of a build that never had it.

/**
 * @brief One binary frame of @p bytes from @p src: its header, then what @p fill writes in place.
 * @param key   A client's masking key; null: a server's frame.
 * @param whole False leaves the masking to `ws_seal_t::finish`, after what it still changes.
 */
egress_frame_t* framed(mem::block_source_t& src, std::size_t bytes, const std::uint32_t* key,
                       bool whole, ws_fill_t fill) {
    if constexpr (kWsSeal) {
        std::array<std::byte, ws::kMaxServerFrameHeader> header{};
        const std::size_t n = ws::encode_frame_header(header, ws::opcode_t::BINARY, bytes);
        std::array<std::uint8_t, 4> mask{};
        if (key != nullptr) {
            header[1] |= std::byte{0x80};
            std::memcpy(mask.data(), key, mask.size());
        }
        const std::size_t head = n + (key != nullptr ? mask.size() : 0);
        return egress_frame_t::make(src, head + bytes, [&](std::span<std::byte> out) {
            std::memcpy(out.data(), header.data(), n);
            std::memcpy(out.data() + n, mask.data(), head - n);
            if (!fill(out.subspan(head))) return std::size_t{0};
            if (whole && key != nullptr) ws::detail::xor_mask(out.subspan(head), mask);
            return out.size();
        });
    }
    return nullptr;
}

/**
 * @brief The frame of @p parts , @p total bytes, for the connection of @p slot .
 * @param now True inside the connection's writer role, with nothing ahead of the frame: it is
 *            sealed here, one of a single part straight out of the caller's bytes. False: it
 *            waits as it is, and is sealed where it lies when it is written.
 */
egress_frame_t* sealed_frame(mem::block_source_t& src, ws_seal_t& seal, ws_seal_slot_t& slot,
                             std::span<const std::span<const std::byte>> parts, std::size_t total,
                             const std::uint32_t* key, bool now) {
    egress_frame_t* const f =
        framed(src, total + ws_seal_t::kSealBytes, key, now, [&](std::span<std::byte> body) {
            if (now && parts.size() == 1) return seal.seal(slot, parts[0], body);
            std::size_t at = ws_seal_t::kSealHead;
            for (const std::span<const std::byte>& p : parts) {
                if (!p.empty()) std::memcpy(body.data() + at, p.data(), p.size());
                at += p.size();
            }
            return !now || seal.seal(slot, body.subspan(ws_seal_t::kSealHead, total), body);
        });
    if (f != nullptr && !now) f->owe(seal, &slot);
    return f;
}

/** @brief Whether the upgrade @p verdict admits may go on. A sealed server selects its
 *         subprotocol in @p reply , and refuses a request that does not offer it: such a peer is
 *         never served in the clear. */
template <bool On>
bool agree(const detail::ws_seal_ref_t<On>& seal, ws_admission_t verdict, std::string_view request,
           upgrade_reply_t& reply) {
    if (verdict == ws_admission_t::REFUSE) return false;
    if (seal.get() == nullptr) return true;
    reply << kProtocolHead << seal.protocol;
    return reply.ok &&
           ws::has_token(ws::header_value(request, "sec-websocket-protocol").value_or(""),
                         seal.protocol);
}

/** @brief Whether the connection is served at its 101: as @p serve says on a plain server. A
 *         sealed one is served by the message that proves it. */
template <bool On>
bool served_at_upgrade(const detail::ws_seal_ref_t<On>& seal, bool serve) {
    return seal.get() == nullptr && serve;
}

/** @brief Tell a sealed connection's seal that its upgrade, once @p agreed , is complete and its
 *         101 is out, so that the seal's first message follows the 101 and precedes any the peer
 *         may send. */
template <bool On>
void tell_opened(const detail::ws_seal_ref_t<On>& seal, peer_handle_t handle,
                 detail::ws_seal_state_t<On>& state, bool agreed) {
    ws_seal_t* const sealed = seal.get();
    if (sealed != nullptr && agreed) sealed->opened(handle.index, handle.generation, state.slot());
}

/** @brief The most one handshake read asks for: a browser's Upgrade request fits, and the
 *         request buffer grows by no more than this past what has arrived. */
constexpr std::size_t kHandshakeReadBytes = 1024;

/**
 * @brief One read of an opening-handshake header block into @p buf: the server's Upgrade
 *        request and the client's `101` alike.
 *
 * The PRE-AUTH budget is applied to the read, not to the buffer afterwards (#934): the socket
 * is asked for no more than the room @p budget leaves, so the block never passes it by a byte.
 * The budget bounds the header block only: once CRLFCRLF is in hand, what follows it is frame
 * bytes, bounded by the frame cap, and what of them did not fit is still on the socket.
 * @return The block's length through its CRLFCRLF once it is whole, the tail past it frame
 *         bytes; 0 while it is not whole; -1 when the connection must close: the peer closed
 *         or failed, the store refused the room (`dropped_rx`), or the budget is spent with no
 *         end in hand (`malformed_rx`, the count-then-close an over-cap frame gets).
 */
std::ptrdiff_t read_header_block(int fd, mem::bytes_t& buf, std::size_t budget,
                                 drop_tally_t<>& drops) {
    const std::size_t have = buf.size();
    if (have == budget) {
        drops.count_malformed_rx();
        return -1;
    }
    const std::size_t room = std::min(budget - have, kHandshakeReadBytes);
    if (!buf.resize_for_overwrite(have + room)) {
        drops.count_dropped_rx();
        return -1;
    }
    const ssize_t n = ::recv(fd, buf.data() + have, room, 0);
    // Shrinking to what arrived never draws, so it cannot fail.
    (void)buf.resize_for_overwrite(have + static_cast<std::size_t>(n > 0 ? n : 0));
    if (n <= 0) return -1;
    const std::size_t end = as_text(buf).find("\r\n\r\n");
    return end == std::string_view::npos ? 0 : static_cast<std::ptrdiff_t>(end + 4);
}

/** @brief Inline iovec capacity for a scatter-gather send before the overflow store:
 *         a FWD forward/reply gathers only a few spans, so the common broadcast
 *         never allocates (the shared `%iov_table.hpp` bound, as tcp/udp). */
constexpr std::size_t kMaxServerIov = kMaxInlineIov;

/**
 * @brief Build the scatter-gather iovec for one server→client frame: entry 0 is the frame
 *        @p header , encoded here, the payload @p iov spans follow, then @p value 's links
 *        (empty spans skipped).
 *
 * Server frames are UNMASKED (RFC 6455 §5.1), so the payload bytes ride straight to
 * the wire with no copy. The entry storage comes from @p table — the caller's stack array
 * while the span count fits, a NOTHROW overflow block when it does not; @p table and
 * @p header must outlive the write, since the returned iovec aliases them.
 *
 * @param table      The entry store (its inline array is the no-allocation fast path).
 * @param header     Room for the frame header (its bytes are aliased).
 * @param iov        The payload spans to gather after the header.
 * @param value      A retained value whose links end the payload, or null.
 * @return The assembled gather, or an empty one when the overflow store refused: the caller
 *         DROPS the frame. The entry count is `link count x region count`, chosen by the
 *         SENDING peer (`fwd_router.cpp`'s rope arm), so this is peer-reachable; a
 *         truncated frame on the wire would be worse than none (#848).
 */
std::span<const ::iovec> build_server_iov(iov_table_t<::iovec>& table,
                                          std::array<std::byte, ws::kMaxServerFrameHeader>& header,
                                          std::span<const std::span<const std::byte>> iov,
                                          const graph::value_t* value) {
    ::iovec* vec = table.acquire(iov.size() + 1 + (value != nullptr ? value->link_count() : 0));
    if (vec == nullptr) return {};
    std::size_t total = 0;
    ::iovec* at = vec + 1;
    const auto put = [&](std::span<const std::byte> s) {
        if (s.empty()) return;  // no empty entry, as socket_send takes them (#3235)
        *at++ = ::iovec{const_cast<std::byte*>(s.data()), s.size()};
        total += s.size();
    };
    for (const std::span<const std::byte>& s : iov) put(s);
    if (value != nullptr)
        for (const view::view_t& l : value->links()) put(l.bytes());
    vec[0] = ::iovec{header.data(), ws::encode_frame_header(header, ws::opcode_t::BINARY, total)};
    return {vec, at};
}

}  // namespace

bool ws_seal_t::finish(void* at, std::span<std::byte> frame) {
    const ws::header_t h = ws::detail::decode_header(frame, false, ws::kNoPayloadCap);
    const std::span<std::byte> body = frame.subspan(h.size);
    if (!seal(*static_cast<ws_seal_slot_t*>(at), body.subspan(kSealHead, body.size() - kSealBytes),
              body))
        return false;
    if (h.masked) ws::detail::xor_mask(body, h.mask_key);
    return true;
}

/**
 * @brief One peer slot: the WebSocket half of a single inbound client's connection
 *        state.
 *
 * The protocol-agnostic half — fd/open/handle/endpoint and the threading rule that
 * governs them — is `slot_server_t::session_base_t`'s; this adds the handshake
 * accumulation, the frame-ingress state (the header being read and the body's segment while
 * it fills), the current frame's header, the fragment reassembler and the directed facade
 * object. All but the facade are recv-thread-only, like every protocol buffer a slot
 * carries. WS reads the shared rule with ONE addition of its own: the slot is
 * published NOT-open and opens only once its `101` is on the wire (`read_handshake` below).
 */
struct ws_server_transport_t::session_t : slot_server_t::session_base_t {
    /** @brief A fresh slot of @p server (its @ref slot_server_t::session_kind_t): the
     *         handshake buffer drawn from the server's session store (#1780), the fragment
     *         chain from its rx source, and the directed facade wired to it. */
    explicit session_t(slot_server_t& server) noexcept
        : hs_buf(static_cast<ws_server_transport_t&>(server).slots_.source()),
          assembler(*static_cast<ws_server_transport_t&>(server).backend_) {
        endpoint.slot_ = this;
    }
    mem::bytes_t hs_buf; /**< @brief HTTP Upgrade request accumulation. */
    /** @brief Frame ingress (ADR-0087 §1): no stream buffer, the body lands in its segment.
     *         A read stops at each header, so one read completes at most @ref kFramesPerRead
     *         frames, and a pass stops reading once the session's egress holds a frame
     *         (#3154). */
    frame_ingress_t<ws::kMaxClientFrameHeader> ingress;
    ws_rx_frame_t frame;         /**< @brief The header of the frame being received. */
    ws_assembler_t assembler;    /**< @brief RFC 6455 fragment reassembly. */
    peer_endpoint_t endpoint;    /**< @brief The directed facade `peer_link` returns. */
    session_counters_t counters; /**< @brief This tenancy's traffic (#2152). */
    /** @brief The server's seal's state of this connection, when the build carries the seam. */
    [[no_unique_address]] detail::ws_seal_state_t<kWsSeal> sealed;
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
        return length_prefix_framer_t::effective_cap(*link.backend_, limit());
    }
    /** @brief The most this session may announce, whatever the backend can hold: `max_frame`,
     *         and a pending session, which carries only its credential, less (#2152). */
    [[nodiscard]] std::size_t limit() const {
        return s.pending.load(std::memory_order_relaxed)
                   ? std::min<std::size_t>(link.max_frame_, kWsPendingMaxMessage)
                   : link.max_frame_;
    }
    /** @brief The largest message a sealed connection accepts now; 0 on a plain server. */
    [[nodiscard]] std::size_t sealed_bound() const {
        return link.seal_.get() == nullptr ? 0 : s.sealed.slot().bound;
    }
    /** @brief The receive source. */
    [[nodiscard]] mem::mem_backend_t& rx() const { return *link.backend_; }
    /** @brief Count a frame that broke the rules (#872, #1060). */
    void malformed() const { link.drops_.count_malformed_rx(); }
    /** @brief Count a frame or message of @p bytes over @ref cap (#3534): malformed past
     *         @ref limit, else one the backend cannot hold, which is backpressure (#932). */
    void oversize(std::size_t bytes) const {
        link.oversize_.fetch_add(1, std::memory_order_relaxed);
        if (bytes > limit())
            malformed();
        else
            dropped();
    }
    /** @brief Count a body the source refused, the link's and the session's. */
    void dropped() const {
        link.drops_.count_dropped_rx();
        s.counters.rx_drops.fetch_add(1, std::memory_order_relaxed);
    }

    /** @brief Send one control frame built on the STACK: the payload is <= 125 bytes, so it
     *         cannot fail to be built (#848). Through the session's egress like any other
     *         frame (#2144): never a wait on the driving thread, and never interleaved with a
     *         frame in flight. */
    void reply(ws::opcode_t op, std::span<const std::byte> payload) const {
        link.control(s, op, payload);
    }
    /** @brief Answer a PING with a PONG carrying its payload. */
    void pong(std::span<const std::byte> payload) const { reply(ws::opcode_t::PONG, payload); }
    /** @brief Send a CLOSE with the status code @p payload starts with: the answer to a CLOSE
     *         (RFC 6455 §5.5.1, #3126), or this end's own (#3534). See @ref ws_close_echo. */
    void closing(std::span<const std::byte> payload) const {
        reply(ws::opcode_t::CLOSE, ws_close_echo(payload));
    }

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
        // A shut link delivers nothing (#2813): a message behind the one whose callback was in
        // flight across shut_down is framed by this same pass, and dropped here, counted (#3199).
        if (link.shut()) return link.drops_.count_dropped_rx();
        // A sealed connection's messages reach its seal, which serves the session on the
        // message that proves it; what comes back is the frame, in the segment it arrived in.
        if (ws_seal_t* const seal = link.seal_.get()) {
            if (s.condemned.load(std::memory_order_relaxed)) return link.drops_.count_dropped_rx();
            message = tr::view::rope_t(seal->open(s.handle.index, s.handle.generation,
                                                  s.sealed.slot(), std::move(message.links()[0])));
            if (message.links()[0].empty()) return;
        }
        // A pending session's messages reach its auth hook, and nothing else (#2152); once it
        // is closing (answered busy, rejected or expired) they reach nothing, counted (#3199).
        if (s.pending.load(std::memory_order_relaxed))
            return s.condemned.load(std::memory_order_relaxed)
                       ? link.drops_.count_dropped_rx()
                       : link.authenticate(s, std::move(message));
        link.delivering_ = s.handle;
        const auto bytes = static_cast<std::uint32_t>(message.total_length());
        const bool delivered =
            link.bus_mode()
                ? link.deliver_to_peer_rope(s.handle, std::move(message), *link.backend_)
                : link.rx_.deliver_rope(std::move(message), *link.backend_);
        link.drops_.count_dropped_rx(static_cast<std::size_t>(!delivered));
        (delivered ? s.counters.rx_frames : s.counters.rx_drops)
            .fetch_add(1, std::memory_order_relaxed);
        s.counters.rx_bytes.fetch_add(delivered ? bytes : 0U, std::memory_order_relaxed);
        link.delivering_ = {};
    }
};

ws_server_transport_t::ws_server_transport_t(std::uint16_t bind_port,
                                             const ws_server_config_t& config)
    : stream_server_base_t(config.max_peers, config.peer_named, config.memory.io_or_default(),
                           config.memory.state_or_default(), config.wait, kind_of<session_t>()),
      backend_(config.memory.rx) {
    // Tighten-only (#1035, #934): neither exceeds its 32-bit default.
    max_frame_ =
        static_cast<std::uint32_t>(length_prefix_framer_t::configured_cap(config.max_frame));
    max_handshake_ = static_cast<std::uint32_t>(handshake_cap(config.max_handshake));
    http_ = config.http;
    admission_ = config.admission;
    // Unset, every handshake is admitted: the one hook the handshake calls, never a null test.
    if (admission_.fn == nullptr)
        admission_.fn = [](void*, int, std::span<const std::byte>) {
            return ws_admission_result_t{
                .verdict = ws_admission_t::ADMIT, .subject = {}, .name = {}};
        };
    auth_ = config.auth;
    seal_.set(config.seal, config.subprotocol);
    max_sockets_ = config.max_sockets;
    busy_ = config.busy_response.data();
    busy_len_ = static_cast<std::uint16_t>(config.busy_response.size());
    // A busy response past the 16-bit length refuses the configuration: never cut short.
    if (config.busy_response.size() > UINT16_MAX || !bind_listen(bind_port)) return;
    // A sealed server is served by its owner's constructor, once the seal can be called.
    if (seal_.get() != nullptr) return;
    // A refused poll-loop spawn (#2288) leaves the listener inert: ok() false.
    if (!serve(config.recv_stack, config.memory.stack_or_default())) close_listen();
}

bool ws_server_transport_t::serve_sealed(const ws_server_config_t& config) {
    if (serve(config.recv_stack, config.memory.stack_or_default())) return true;
    close_listen();
    return false;
}

ws_server_transport_t::~ws_server_transport_t() {
    // FIRST: the driving thread dispatches this class's variance points, so the link must
    // be off the wait (and a fallback thread joined) while the derived object is still whole.
    // ~slot_server_t closes the listen socket and sweeps the slot fds after this body.
    stop_and_join();
}

transport_t& ws_server_transport_t::endpoint_of(session_base_t& s) noexcept {
    return static_cast<session_t&>(s).endpoint;
}

transport_drop_stats_t ws_server_transport_t::peer_endpoint_t::drop_stats() const noexcept {
    return server_of(*slot_).drop_stats();
}

bool ws_server_transport_t::on_accept(session_base_t& base, int fd) {
    // No Nagle (#3225): a reply or a frame behind an unacknowledged one never waits on the
    // peer's delayed ACK. A producer that bursts holds its writes (`more_follows_t`) instead.
    detail::set_nodelay(fd);

    session_t& s = static_cast<session_t&>(base);
    s.hs_buf.clear();
    s.ingress.reset();
    s.assembler.reset();
    // A seal hears of the connection in the order its generation was drawn (#3668).
    if (ws_seal_t* const seal = seal_.get())
        seal->accepted(s.handle.index, s.handle.generation, s.sealed.slot());
    for (std::atomic<std::uint32_t>* c :
         {&s.counters.rx_frames, &s.counters.rx_bytes, &s.counters.rx_drops, &s.counters.tx_frames,
          &s.counters.tx_bytes, &s.counters.tx_drops})
        c->store(0, std::memory_order_relaxed);  // a new tenancy has moved nothing
    // A WS slot is published NOT-open: its 101 has not been written yet, so nothing may
    // send on it. `read_handshake` opens it once the response is out — the handshake
    // variance, localised here and there alone — and leaves it pending while it owes a
    // credential.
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
    if (ws_seal_t* const seal = seal_.get()) seal->gone(s.sealed.slot());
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
    send_on(0, iov);
}

void ws_server_transport_t::send_on(std::uint64_t to,
                                    std::span<const std::span<const std::byte>> iov) {
    send_record(nullptr, iov, nullptr, {}, epoch_.of(to));
}

void ws_server_transport_t::send(std::span<const std::span<const std::byte>> head,
                                 const graph::value_t& value, const graph::delivery_lane_t& lane) {
    send_to(0, head, value, lane);
}

void ws_server_transport_t::send_to(std::uint64_t to,
                                    std::span<const std::span<const std::byte>> head,
                                    const graph::value_t& value,
                                    const graph::delivery_lane_t& lane) {
    send_record(nullptr, head, &value, lane, epoch_.of(to));
}

void ws_server_transport_t::send_record(session_base_t* to,
                                        std::span<const std::span<const std::byte>> parts,
                                        const graph::value_t* value,
                                        const graph::delivery_lane_t& lane, std::uint32_t tenancy) {
    if (ws_seal_t* const seal = seal_.get()) {
        if (value == nullptr) return send_sealed(*seal, to, parts, lane, tenancy);
        bool gathered = false;  // false after a refused gather table: the frame is lost, count it
        lower_retained(egress_source(), parts, *value,
                       [&](std::span<const std::span<const std::byte>> iov) {
                           gathered = true;
                           send_sealed(*seal, to, iov, lane, tenancy);
                       });
        if (!gathered) drops_.count_dropped_tx();
        return;
    }
    // Encode the ONE server frame header for the whole gathered payload, then hand
    // [header, span0, span1, ...] to every open peer (@p to null) or to the one session as a
    // single gathered write — no flatten, no re-copy (server frames are UNMASKED, RFC 6455
    // §5.1), each peer through its own egress (ADR-0087 §2).
    std::array<std::byte, ws::kMaxServerFrameHeader> header{};
    std::array<::iovec, kMaxServerIov + 1> gather_inline;
    iov_table_t<::iovec> gather_table(gather_inline, egress_source());
    const std::span<const ::iovec> rec = build_server_iov(gather_table, header, parts, value);
    if (rec.empty()) {  // gather store exhausted => drop the frame, and count it (#932)
        drops_.count_dropped_tx();
        return;
    }

    // Every idle peer writes this ONE gather (read-only, #932), and a peer that has to wait
    // gets one shared frame of it in that vertex's ring; sheds and stalls are counted.
    // Every session here is a session_t: its counters are named with no dispatch.
    const auto counters = [](session_base_t& s) { return &static_cast<session_t&>(s).counters; };
    if (to == nullptr)
        broadcast(rec, value, lane, tenancy, counters);
    else  // shed unless it is still this generation
        send_session(*to, rec, value, lane, tenancy, counters(*to));
}

void ws_server_transport_t::send_sealed(ws_seal_t& seal, session_base_t* to,
                                        std::span<const std::span<const std::byte>> parts,
                                        const graph::delivery_lane_t& lane, std::uint32_t tenancy) {
    // Each receiver has its own keys, so a broadcast seals once per open session, and no
    // frame is shared.
    std::size_t total = 0;
    for (const std::span<const std::byte>& s : parts) total += s.size();
    if (!seal.admits(total)) return;
    const auto one = [&](session_base_t& s, const std::atomic<std::uint32_t>& word) {
        seal_to(static_cast<session_t&>(s), parts, total, lane, word, tenancy);
    };
    if (to != nullptr) return one(*to, to->gen_seq);
    std::size_t unopened = 0;
    for (session_base_t* s = first_.load(std::memory_order_acquire); s != nullptr;
         s = s->next.load(std::memory_order_acquire)) {
        if (s->open.load(std::memory_order_acquire))
            one(*s, epoch_.word());
        else
            unopened += s->fd.load(std::memory_order_relaxed) >= 0;
    }
    if (unopened != 0) drops_.count_dropped_tx(unopened);
}

void ws_server_transport_t::seal_to(session_t& s, std::span<const std::span<const std::byte>> parts,
                                    std::size_t total, const graph::delivery_lane_t& lane,
                                    const std::atomic<std::uint32_t>& word, std::uint32_t want) {
    if constexpr (kWsSeal) {
        bool now = false;
        egress_once_t once([&] {
            return sealed_frame(*io_src_, *seal_.get(), s.sealed.slot(), parts, total, nullptr,
                                now);
        });
        send_with(
            s, once,
            [&](int fd, function_ref_t<egress_frame_t*()> built) {
                now = true;
                const egress_frame_t* const f = built();
                return f == nullptr ? egress_step_t{0, false, true} : write_frame(fd, *f, 0);
            },
            total + ws_seal_t::kSealBytes, lane, word, want, &s.counters);
    }
}

egress_frame_t* ws_server_transport_t::make_message(std::size_t bytes, ws_fill_t fill) {
    return framed(*io_src_, bytes, nullptr, true, fill);
}

void ws_server_transport_t::send_message(std::uint32_t at, egress_frame_t* f) {
    if constexpr (kWsSeal) {
        if (f == nullptr) return;
        session_t& s = static_cast<session_t&>(*slots_[at]);
        egress_once_t once([f] { return f; });
        (void)once();  // owned from here
        send_with(
            s, once,
            [&](int fd, function_ref_t<egress_frame_t*()> /*built*/) {
                return write_frame(fd, *f, 0);
            },
            f->size(), {}, s.gen_seq, s.gen_seq.load(std::memory_order_relaxed), &s.counters);
    }
}

void ws_server_transport_t::send_empty(std::uint32_t at) {
    session_t& s = static_cast<session_t&>(*slots_[at]);
    seal_to(s, {}, 0, {}, s.gen_seq, s.gen_seq.load(std::memory_order_relaxed));
}

void ws_server_transport_t::prove(std::uint32_t at, std::uint32_t bound) {
    session_t& s = static_cast<session_t&>(*slots_[at]);
    s.sealed.slot().bound = bound;
    const std::lock_guard lock(peers_m_);
    s.live_since = UINT64_MAX;
}

bool ws_server_transport_t::serve_as(std::uint32_t at, std::string_view subject) {
    session_t& s = static_cast<session_t&>(*slots_[at]);
    if (!bind_subject(s.hs_buf, subject, true)) return false;
    publish_peer_up(s, open_session(s, {}, true));
    return true;
}

void ws_server_transport_t::close_sealed(std::uint32_t at) {
    const std::lock_guard lock(peers_m_);
    session_t& s = static_cast<session_t&>(*slots_[at]);
    // A slot torn down meanwhile is un-named, or on a shut link already shut: there is nothing
    // left to close.
    if (s.handle.valid()) close_with(s, kCloseSealed);
}

void ws_server_transport_t::each_sealed(function_ref_t<bool(ws_seal_slot_t&)> fn) {
    const std::lock_guard lock(peers_m_);
    for (session_base_t* const base : slots_) {
        session_t& s = static_cast<session_t&>(*base);
        if (fn(s.sealed.slot()) && s.handle.valid()) close_with(s, kCloseSealed);
    }
}

void ws_server_transport_t::peer_endpoint_t::send(std::span<const std::byte> frame) {
    // One span through the gathered path — the same delegation as the broadcast override
    // (#848): no per-send vector, no payload copy.
    const std::span<const std::byte> one[1] = {frame};
    send(std::span<const std::span<const std::byte>>(one));
}

void ws_server_transport_t::peer_endpoint_t::send(std::span<const std::span<const std::byte>> iov) {
    send_to(0, iov);
}

void ws_server_transport_t::peer_endpoint_t::send_to(
    std::uint64_t reply_to, std::span<const std::span<const std::byte>> iov) {
    static_cast<ws_server_transport_t&>(server_of(*slot_))
        .send_record(slot_, iov, nullptr, {}, generation_for(slot_->gen_seq, reply_to));
}

void ws_server_transport_t::peer_endpoint_t::send_to(
    std::uint64_t to, std::span<const std::span<const std::byte>> head, const graph::value_t& value,
    const graph::delivery_lane_t& lane) {
    static_cast<ws_server_transport_t&>(server_of(*slot_))
        .send_record(slot_, head, &value, lane, generation_for(slot_->gen_seq, to));
}

void ws_server_transport_t::peer_endpoint_t::send(std::span<const std::span<const std::byte>> head,
                                                  const graph::value_t& value,
                                                  const graph::delivery_lane_t& lane) {
    send_to(0, head, value, lane);
}

read_end_t ws_server_transport_t::on_readable(session_base_t& base, int fd) {
    session_t& s = static_cast<session_t&>(base);
    // The egress opens with the 101: before it, the bytes are the handshake.
    if (s.egress.closed()) return read_handshake(s, fd);
    framing_t end{*this, s, s.frame, s.assembler};
    ws_framing_t<framing_t> framing{end};
    // Past the 101, frame ingress reads each header first and each body straight into its
    // exact segment (ADR-0087 §1). Each read starts on an idle egress (read_pass) and completes
    // at most kFramesPerRead frames, which the control lane always has room for, beside an
    // answer to each AWAIT the session has parked (#3197): the session's own read replies and
    // AWAIT answers are never shed.
    return read_pass(s, [&] { return s.ingress.read(fd, *backend_, framing); });
}

read_end_t ws_server_transport_t::read_handshake(session_t& s, int fd) {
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
        return read_end_t::CLOSED;
    }
    const std::size_t room = std::min<std::size_t>(max_handshake_ - have, kHandshakeReadBytes);
    if (!s.hs_buf.resize_for_overwrite(have + room)) {  // the session store refused: shed
        drops_.count_dropped_rx();
        return read_end_t::CLOSED;
    }
    // Looked at first, then taken up to the request's end only: frames pipelined behind it
    // stay on the socket for frame ingress, under its per-read bound (#3154).
    const ssize_t n = ::recv(fd, s.hs_buf.data() + have, room, MSG_PEEK | MSG_DONTWAIT);
    // Shrinking to what arrived never draws, so it cannot fail.
    (void)s.hs_buf.resize_for_overwrite(have + static_cast<std::size_t>(std::max<ssize_t>(n, 0)));
    if (n <= 0) return read_end_of(n);  // 0: the peer closed the TCP connection
    const std::size_t hdr_end = as_text(s.hs_buf).find("\r\n\r\n");
    const std::size_t take =
        hdr_end == std::string_view::npos ? static_cast<std::size_t>(n) : hdr_end + 4 - have;
    (void)s.hs_buf.resize_for_overwrite(have + take);
    if (::recv(fd, s.hs_buf.data() + have, take, MSG_DONTWAIT) != static_cast<ssize_t>(take))
        return read_end_t::FAILED;
    if (hdr_end == std::string_view::npos) return read_end_t::DRAINED;  // keep accumulating

    if (answered_busy(s, fd)) return read_end_t::DRAINED;  // torn down once its answer is out
    const std::string_view key =
        ws::header_value(as_text(s.hs_buf).substr(0, hdr_end + 4), "sec-websocket-key")
            .value_or("");
    if (key.empty()) {
        // Not an upgrade: the raw-HTTP seam (#2152). Off the wait first, so the application
        // may close the socket at once, then out of the slot, whose teardown then closes
        // nothing; the request bytes are lent for the call. The slot is emptied under the
        // peer lock, as teardown un-names one, so a liveness check or close_peer, which hold
        // it, acts on this fd wholly before the hand-off or finds the slot empty after it.
        // The wait is left first and apart: the two locks are never held together here.
        if (http_.fn == nullptr) return read_end_t::CLOSED;
        waiter().disarm(s);
        int fd = -1;
        {
            const std::lock_guard lock(peers_m_);
            s.handle = peer_handle_t{};  // never announced
            fd = s.fd.exchange(-1, std::memory_order_acq_rel);
        }
        http_.fn(http_.ctx, fd, std::span<const std::byte>(s.hs_buf.data(), s.hs_buf.size()));
        return read_end_t::CLOSED;
    }
    // Built on the stack, before the subject is bound, which gives back the request the key is
    // read from.
    upgrade_reply_t resp;
    resp << kUpgradeHead << ws::accept_key(key);
    // The admission hook sees the request before any reply; unset, every handshake is admitted.
    // The request leaves the slot's buffer before the session opens: an open session's buffer
    // holds only the subject a credential binds, which peer_subject reads off this thread. A
    // subject that fails the check refuses the handshake as REFUSE does.
    const ws_admission_result_t admitted =
        admission_.fn(admission_.ctx, fd, std::span<const std::byte>(s.hs_buf.data(), hdr_end + 4));
    const bool agreed =
        agree(seal_, admitted.verdict, as_text(s.hs_buf).substr(0, hdr_end + 4), resp);
    resp << kUpgradeTail;
    const std::span<const std::byte> bytes = resp.bytes();
    // Served at its 101 unless it owes a credential, is refused after the upgrade, or is sealed.
    // Only a session served now takes its name now.
    const bool serve = served_at_upgrade(
        seal_, admitted.verdict == ws_admission_t::ADMIT_AUTHENTICATED ||
                   (admitted.verdict == ws_admission_t::ADMIT && auth_.fn == nullptr));
    if (!bind_identity(s, admitted, agreed, serve)) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        return read_end_t::CLOSED;
    }
    // The reply is the session's FIRST frame: its egress opens with the 101 held on the
    // wire, so no frame can go ahead of it, and `open` is stored before the reply is
    // written, so every send that follows a peer which has read it finds the slot open.
    // The write never waits: a reply the socket cuts short finishes on writability.
    const bool first_open = open_named(s, bytes, serve);
    // The seam that makes the line above testable: here the response is out AND the slot
    // is published, so a send that lands in this instant must reach the peer. Move the
    // store below this point and the same probe reads an empty socket — that is the
    // regression this hook exists to redden (`ws_transport_test`, the handshake race).
    ::tr::detail::fire_fault_hook<detail::ws_peer_published_hook_t>();
    // The WS slot's OPEN transition is here, not at accept — so this is where its arrival
    // seam fires (#1223), before any frame is read, so a session that departs inside its very
    // first read still sees its arrival announced ahead of its departure. A pending session
    // announces itself when its credential is accepted.
    if (serve) publish_peer_up(s, first_open);
    if (admitted.verdict == ws_admission_t::REFUSE_AFTER_UPGRADE) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        close_with(s, admission_.refusal_close_code, true, admission_.refusal_close_reason);
        return read_end_t::DRAINED;  // torn down once the 101 and the CLOSE are out
    }
    tell_opened(seal_, s.handle, s.sealed, agreed);
    return read_end_t::DRAINED;
}

bool ws_server_transport_t::answered_busy(session_t& s, int fd) {
    // Past max_sockets, a connection not among the oldest the server holds is answered busy
    // and closed; no other connection is touched (#3199). Age is the tenancy's generation,
    // drawn from one process counter at each accept, compared as a serial number.
    const std::uint32_t mine = s.gen_seq.load(std::memory_order_relaxed);
    const auto older = [mine](const session_base_t* o) {
        return o->fd.load(std::memory_order_relaxed) >= 0 &&
               static_cast<std::int32_t>(o->gen_seq.load(std::memory_order_relaxed) - mine) < 0;
    };
    if (max_sockets_ == 0 ||
        static_cast<std::size_t>(std::count_if(slots_.begin(), slots_.end(), older)) < max_sockets_)
        return false;
    busy_n_.fetch_add(1, std::memory_order_relaxed);
    // With kWsBusyUpgrade a request that is an upgrade is answered 101, for a CLOSE a browser
    // can read (#3414). Built before the read below reuses the request's bytes.
    [[maybe_unused]] upgrade_reply_t resp;
    bool upgraded = false;
    if constexpr (kWsBusyUpgrade) {
        const std::string_view key =
            ws::header_value(as_text(s.hs_buf), "sec-websocket-key").value_or("");
        upgraded = !key.empty();
        if (upgraded) resp << kUpgradeHead << ws::accept_key(key) << kUpgradeTail;
    }
    // What else it sent is read off first, within the handshake budget, so the shut-down that
    // follows the response is orderly: lwIP resets a connection shut with unread bytes, and
    // the reset can cost the client the response.
    for (std::size_t left = max_handshake_, got = 1; left > 0 && got > 0; left -= got)
        got = static_cast<std::size_t>(std::max<ssize_t>(
            ::recv(fd, s.hs_buf.data(), std::min(left, s.hs_buf.size()), MSG_DONTWAIT), 0));
    if (upgraded) {
        (void)open_session(s, resp.bytes(), false);
        close_with(s, ws::kCloseTryAgainLater);
        return true;
    }
    // With no response the session never opens: its egress stays closed and the shut-down is
    // at once.
    if (busy_len_ != 0) (void)open_session(s, std::span<const std::byte>(busy_, busy_len_), false);
    close_after_flush(s, busy_len_ == 0);
    return true;
}

ws_server_transport_t::stats_t ws_server_transport_t::stats() const noexcept {
    return {.peers_refused = peers_refused(),
            .busy_refused = busy_n_.load(std::memory_order_relaxed),
            .auth_rejected = rejected_.load(std::memory_order_relaxed),
            .auth_expired = expired_.load(std::memory_order_relaxed),
            .request_expired = unasked_.load(std::memory_order_relaxed),
            .rx_dropped_oversize = oversize_.load(std::memory_order_relaxed),
            .lost = lost_.load(std::memory_order_relaxed),
            .cut_frame = cut_.load(std::memory_order_relaxed),
            .socket_error = error_.load(std::memory_order_relaxed)};
}

slot_server_t::session_counters_t* ws_server_transport_t::counters_of(
    session_base_t& s) const noexcept {
    return &static_cast<session_t&>(s).counters;
}

void ws_server_transport_t::on_closed(const egress_closed_t& lost, bool error) noexcept {
    lost_.fetch_add(lost.lost, std::memory_order_relaxed);
    cut_.fetch_add(lost.cut ? 1U : 0U, std::memory_order_relaxed);
    error_.fetch_add(!lost.cut && (error || lost.gone) ? 1U : 0U, std::memory_order_relaxed);
}

std::string_view ws_server_transport_t::peer_subject(peer_handle_t peer,
                                                     std::span<char> scratch) const {
    // The bound subject lives in the slot's handshake buffer, bound at the 101 by the
    // admission hook's answer and again by an ACCEPT, and written before the session is
    // served: asked on the driving thread or under peers_m_ for a served session, it is never
    // written meanwhile.
    if (peer.valid() && peer.index < slots_.size()) {
        const session_t& s = static_cast<const session_t&>(*slots_[peer.index]);
        if (s.handle == peer && !s.hs_buf.empty())
            return std::string_view(reinterpret_cast<const char*>(s.hs_buf.data()),
                                    s.hs_buf.size());
    }
    return slot_server_t::peer_subject(peer, scratch);
}

void ws_server_transport_t::control(session_t& s, ws::opcode_t op,
                                    std::span<const std::byte> payload) {
    // Built on the STACK: the payload is <= 125 bytes, so it cannot fail to be built (#848).
    // Through the session's egress like any other frame (#2144): never a wait, and never
    // interleaved with a frame in flight.
    std::array<std::byte, ws::kMaxServerControlFrame> frame_bytes{};
    const std::size_t len = ws::encode_server_control(frame_bytes, op, payload);
    const ::iovec v{frame_bytes.data(), len};
    send_session(s, std::span<const ::iovec>(&v, 1), nullptr, {},
                 s.gen_seq.load(std::memory_order_relaxed), &s.counters);
}

void ws_server_transport_t::close_with(session_t& s, std::uint16_t code, bool shut,
                                       std::string_view reason) {
    // The close frame goes first, through the egress (a session that never reached its 101
    // has none, and is only shut down), and the socket is shut once it is written. The next
    // pass reads the end and tears the session down. The code, then the reason cut to the
    // control frame's bound.
    std::array<std::byte, 2 + kMaxCloseReason> payload{std::byte(code >> 8),
                                                       std::byte(code & 0xFFU)};
    std::size_t len = std::min(reason.size(), kMaxCloseReason);
    // A cut inside a UTF-8 sequence backs off to its first byte: a reason must be valid UTF-8
    // (RFC 6455 §5.5.1), and a browser fails the connection on one that is not. With no whole
    // character before the bound, the reason is empty and the code goes alone.
    while (len > 0 && len < reason.size() &&
           (static_cast<std::uint8_t>(reason[len]) & 0xC0U) == 0x80U)
        --len;
    std::copy_n(reinterpret_cast<const std::byte*>(reason.data()), len, payload.data() + 2);
    if (!s.egress.closed())
        control(s, ws::opcode_t::CLOSE, std::span<const std::byte>(payload.data(), 2 + len));
    if (shut) close_after_flush(s, false);
}

void ws_server_transport_t::on_closing(session_base_t& base, bool expired) {
    // Under peers_m_, on the application's thread, before the caller's own shutdown. One
    // whose egress has not opened has not completed its request: the request window (#3199).
    (base.egress.closed() ? unasked_ : expired_)
        .fetch_add(expired ? 1U : 0U, std::memory_order_relaxed);
    const std::uint16_t code = expired ? kCloseAuthTimeout : kCloseRevoked;
    close_with(static_cast<session_t&>(base), seal_.get() == nullptr ? code : kCloseSealed, false);
}

template <class Result>
[[gnu::always_inline]] inline bool ws_server_transport_t::bind_identity(session_t& s,
                                                                        const Result& result,
                                                                        bool admitted, bool serve) {
    if constexpr (graph::kLastingNames == 0)
        return bind_subject(s.hs_buf, result.subject, admitted);
    // The name first: it may be a slice of the request, which binding the subject gives back. It
    // is the session's before it is served, so a subscription that waits for the name delivers
    // ahead of the session's first frame.
    if (admitted &&
        (!serve || std::string_view(result.name).empty() || name_session(s.handle, result.name)) &&
        bind_subject(s.hs_buf, result.subject, admitted))
        return true;
    (void)name_session(s.handle, {});
    return false;
}

[[gnu::always_inline]] inline bool ws_server_transport_t::open_named(
    session_t& s, std::span<const std::byte> first, bool serve) {
    if constexpr (graph::kLastingNames == 0) return open_session(s, first, serve);
    const peer_handle_t handle = s.handle;  // cleared by an open that a shut-down refuses
    const bool first_open = open_session(s, first, serve);
    // Such a session announces no departure, so its name is taken back here.
    if (!s.open.load(std::memory_order_acquire)) (void)name_session(handle, {});
    return first_open;
}

void ws_server_transport_t::authenticate(session_t& s, tr::view::rope_t message) {
    // One whole message, at most kWsPendingMaxMessage bytes; a refused flatten is a shed
    // message like any other, and the session stays pending.
    const std::expected<tr::view::view_t, tr::view::flatten_err_t> flat =
        message.try_materialize(*backend_);
    if (!flat) return drops_.count_dropped_rx();
    const ws_auth_result_t r =
        auth_.fn(auth_.ctx, s.fd.load(std::memory_order_relaxed), flat->bytes());
    if (!r.reply.empty()) {
        const std::span<const std::byte> part = r.reply;
        send_record(&s, std::span<const std::span<const std::byte>>(&part, 1), nullptr, {},
                    s.gen_seq.load(std::memory_order_relaxed));
    }
    if (r.verdict == ws_auth_verdict_t::CONTINUE) return;
    // An ACCEPT binds its subject into the slot's handshake buffer before the session is
    // served; one that fails the check is answered as a REJECT, as is a name it may not have.
    if (!bind_identity(s, r, r.verdict == ws_auth_verdict_t::ACCEPT, true)) {
        rejected_.fetch_add(1, std::memory_order_relaxed);
        return close_with(s, kCloseAuthFailed);
    }
    publish_peer_up(s, open_named(s, {}, true));
}

// ---------------------------------------------------------------------------
// ws_client_transport_t — the dial-out half.
// ---------------------------------------------------------------------------

/**
 * @brief The client's connection state (ADR-0087 §1), drawn from `memory.state`: the opening
 *        handshake's key and reply buffer until the `101`, then the frame header in progress,
 *        fragment reassembly and frame ingress. Its frame ingress is sized for a masked header
 *        too: RFC 6455 forbids a masked server frame, but the shared rules unmask one rather
 *        than stall on a header the slot could not hold.
 */
struct ws_client_transport_t::rx_t {
    /** @brief Until the 101: the request's nonce and the reply's header block. */
    struct handshake_t {
        std::array<std::byte, 16> nonce{}; /**< @brief Sec-WebSocket-Key, before its base64. */
        mem::bytes_t buf; /**< @brief The `101` reply's header block, drawn from `memory.state`. */
    };
    /** @brief From the 101: the frame header in progress and fragment reassembly. */
    struct open_t {
        ws_rx_frame_t frame{};    /**< @brief The header of the frame being received. */
        ws_assembler_t assembler; /**< @brief RFC 6455 fragment reassembly. */
    };
    /** @brief Starts in the handshake half, the reply buffer drawing from @p state. */
    explicit rx_t(mem::block_source_t& state) noexcept
        : hs{.nonce = {}, .buf = mem::bytes_t(state)} {}
    /** @brief Destroyed in the frame half: the link opens it first (@ref open). */
    ~rx_t() { op.~open_t(); }
    rx_t(const rx_t&) = delete;
    rx_t& operator=(const rx_t&) = delete;
    /** @brief End the handshake half, releasing its reply buffer, and start the frame half,
     *         its reassembly drawing from @p rx , the receive seam. */
    void open(mem::block_source_t& rx) noexcept {
        hs.~handshake_t();
        new (&op) open_t{.frame = {}, .assembler = ws_assembler_t(rx)};
    }
    // One phase at a time in the same bytes: the handshake state is dead after the 101, and
    // the frame state idle before it. The link's phase_ names which is live.
    union {
        handshake_t hs; /**< @brief Live while the link's phase is not `kOpen`. */
        open_t op;      /**< @brief Live once it is. */
    };
    /** @brief Frame ingress. */
    frame_ingress_t<ws::kMaxClientFrameHeader> ingress;
};

bool ws_client_config_t::request_ok() const noexcept {
    const auto text = [](std::string_view v, bool name) {
        return v.size() <= kMaxRequestChars && std::ranges::all_of(v, [name](char c) {
                   return c > ' ' && c < '\x7F' && c != '#' &&
                          !(name && (c == '/' || c == '?' || c == '@'));
               });
    };
    return text(server_name, true) && text(path, false) && (path.empty() || path.front() == '/');
}

ws_client_transport_t::ws_client_transport_t(std::string_view host, std::uint16_t port,
                                             const ws_client_config_t& config)
    // Every masked frame this link sends is egress store (#1661, #2267): drawn from
    // `memory.io` per send, not from the process heap, and never kept past its write. The
    // egress opens below, with the upgrade request as its first frame.
    : stream_endpoint_t(config.memory.io_or_default(), false, config.wait),
      backend_(config.memory.rx),
      recv_stack_(config.recv_stack),
      stack_src_(&config.memory.stack_or_default()) {
    // Wire the BASE's egress store to the same one, before anything can send: the gather
    // temporary of `transport_t::send(iov)` and this class's masked frames are then one
    // store, not two. First statement on purpose, before anything can send.
    set_egress_source(config.memory.io_or_default());
    max_frame_ = length_prefix_framer_t::configured_cap(config.max_frame);  // tighten-only (#1035)
    // One home for the resolution, shared with the accept side (#934): a dialled server is
    // no more trusted with our pre-auth memory than a peer that dialled us.
    max_handshake_ = ws_server_transport_t::handshake_cap(config.max_handshake);
    seal_.set(config.seal, config.subprotocol);
    // Seed the per-frame masking-key stream with something that varies between
    // connections: one read of the platform's RNG per dial, mixed with this address (#2305). Not
    // crypto-strong — RFC 6455 masking exists for proxy/cache safety, not to defend against
    // a peer. A failed read (no entropy yet, early in boot) leaves the address-only mix;
    // there is no clock fallback, because the library reads no clock.
    std::uint64_t seed = 0;
    if (!tr::random_fill(std::as_writable_bytes(std::span(&seed, 1)))) seed = 0;
    seed ^= reinterpret_cast<std::uintptr_t>(this);
    mask_state_.store(static_cast<std::uint32_t>(seed ^ (seed >> 32)), std::memory_order_relaxed);

    rx_state_ =
        mem::make_poly<rx_t>(config.memory.state_or_default(), config.memory.state_or_default());
    sockaddr_in peer{};
    peer.sin_family = AF_INET;
    peer.sin_port = htons(port);
    if (!rx_state_ || !config.request_ok() || !parse_ipv4(host, peer.sin_addr)) return;

    // A fresh 16-byte nonce (RFC 6455 §4.1) base64'd into Sec-WebSocket-Key.
    std::array<std::byte, 16>& nonce = rx_state_->hs.nonce;
    std::uint64_t s = seed ^ 0xD1B54A32D192ED03ull;
    for (auto& b : nonce) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        b = static_cast<std::byte>((s >> 56) & 0xFFu);
    }
    std::array<char, ws::base64_len(16)> key_text{};
    const std::string_view key(key_text.data(), ws::base64_into(nonce, key_text));
    std::array<char, 8> port_text{};
    const std::string_view port_view(
        port_text.data(),
        static_cast<std::size_t>(
            std::to_chars(port_text.data(), port_text.data() + port_text.size(), port).ptr -
            port_text.data()));
    // The request is the connection's FIRST frame, as the server's 101 is its own: the egress
    // opens with it held, and the turn the connect completes on writes it. Every send before
    // the 101 is a counted drop (`egress_send`), so no frame goes ahead of it or before the
    // reply (RFC 6455 §4.1). Gathered from its pieces into that one frame, so neither the path
    // nor the name is copied anywhere else, and neither is bounded by a buffer here.
    const auto piece = [](std::string_view t) {
        return ::iovec{const_cast<char*>(t.data()), t.size()};
    };
    constexpr std::string_view kEnd = "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    std::array<::iovec, 9 + 2 * std::size_t{kWsSeal}> req{
        piece("GET "),
        piece(config.path.empty() ? std::string_view("/") : config.path),
        piece(" HTTP/1.1\r\nHost: "),
        piece(config.server_name.empty() ? host : config.server_name),
        piece(":"),
        piece(port_view),
        piece("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "),
        piece(key),
        piece(kEnd)};
    if constexpr (kWsSeal) {
        req[8] = piece(kProtocolHead.substr(0, seal_.protocol.empty() ? 0 : kProtocolHead.size()));
        req[9] = piece(seal_.protocol);
        req[10] = piece(kEnd);
    }
    egress_frame_t* const first = frame_of(req);
    const int fd = first != nullptr ? ::socket(AF_INET, SOCK_STREAM, 0) : -1;
    egress_.open(peer_, first);
    // No Nagle (#3225), as on an accepted session; a refused socket (-1) takes no option.
    detail::set_nodelay(fd);
    // The ok() fact (#1059): the dial started. The connect and the opening handshake complete
    // on the wait, and link_up() rises with the 101 (#2857).
    if (fd >= 0 && start_dial(fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)))
        phase_.store(kHandshake, std::memory_order_relaxed);
    // Two-phase bring-up (#1025): the socket goes on the wait in `start_receiving()`, never
    // here. A wait begun here could decode a message the server pushed on connect before the
    // owner installs a sink, and the empty slot would drop it silently.
}

bool ws_client_transport_t::start_receiving() {
    const int fd = conn_fd_.load(std::memory_order_relaxed);
    if (fd < 0) return true;  // the dial did not start: nothing to serve, and ok() says so
    // One-shot: `posix_endpoint_t::start` may be called at most once per endpoint, and this
    // is reachable both from the constructor (one-phase) and from an owner that calls it
    // unconditionally on every link it wires.
    if (recv_started_.exchange(true, std::memory_order_relaxed)) return true;
    // Write interest is armed for the first turn: writability is how the connect reports it
    // completed (#2857), and that turn writes the upgrade request.
    if (start(recv_stack_, *stack_src_) && attach(src_, fd, &ws_client_transport_t::on_conn, true))
        return true;
    // A refused wait (#2288) is the connection dying before its first message: closed, and
    // ok() false. The owner hears it from the return, not from a link-down fired under
    // whatever lock it holds while it wires the link.
    teardown_peer(fd);
    phase_.store(kNoDial, std::memory_order_relaxed);
    return false;
}

ws_client_transport_t::~ws_client_transport_t() {
    stop_and_join();  // FIRST: a callback touches conn_fd_
    // A dial that never saw its 101 still holds the handshake half: open the frame half, the
    // one the connection state is destroyed in. No callback runs any more to race it.
    if (rx_state_ && phase_.load(std::memory_order_relaxed) != kOpen) rx_state_->open(*backend_);
    // A leftover fd (one never put on the wait) is closed by ~stream_endpoint_t after this
    // body.
}

void ws_client_transport_t::shut_down() { shut_down_stream(); }

std::uint32_t ws_client_transport_t::next_mask_key() {
    // A Weyl step through a 32-bit integer hash → a varied (non-crypto) masking key per frame.
    std::uint32_t z = mask_state_.fetch_add(0x9E3779B9u, std::memory_order_relaxed) + 0x9E3779B9u;
    z = (z ^ (z >> 16)) * 0x7FEB352Du;
    z = (z ^ (z >> 15)) * 0x846CA68Bu;
    return z ^ (z >> 16);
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
    // first, or, past a link I/O pool block, as the socket takes them (#3505). An unusually wide
    // record takes the base's general lowering (the copy path).
    std::array<std::span<const std::byte>, kMaxInlineIov> parts;
    const std::size_t n = retained_parts(parts, head, value);
    if (n > parts.size()) {
        transport_t::send(head, value, lane);
        return;
    }
    send_masked(std::span<const std::span<const std::byte>>(parts.data(), n), lane, &value);
}

namespace {

/** @brief Masks a kept value's bytes on their way out (`egress_frame_t::stage_t`): the key and
 *         where the payload starts are read back from the frame's own header. */
[[maybe_unused]] void mask_stage(std::byte* out, std::span<const std::byte> in,
                                 std::span<const std::byte> head, std::size_t at) noexcept {
    const ws::header_t h = ws::decode_header(head, ws::kNoPayloadCap);
    (void)ws::detail::mask_copy(out, in, h.mask_key, at - h.size);
}

}  // namespace

void ws_client_transport_t::send_masked(std::span<const std::span<const std::byte>> frame,
                                        const graph::delivery_lane_t& lane,
                                        const graph::value_t* value) {
    // One MASKED record per frame, through the link's egress (ADR-0087 §2). A client frame
    // MUST be masked (RFC 6455 §5.1), so unlike every server-side send this one cannot write
    // the caller's bytes by reference: they are gathered and masked in ONE pass
    // (`ws::detail::mask_copy`, #2145) into the one frame `once` draws from the link's own
    // egress source (#2267). On a build with a link I/O pool, a published value too long for the
    // pool's widest block (#3505) is kept by reference instead, and masked through what the block
    // has left as the socket takes it: its vertex and other subscribers share those bytes, so
    // they are only read. Either way the draw comes before the first byte is written, so a
    // refused one drops the frame whole (#848, #932) and the stream never holds half a frame for
    // want of memory. A write the socket holds keeps the SAME frame on the wire, and a publisher
    // that arrives while a write is in flight shares it, so the link keeps no buffer between
    // sends. The writer never waits (#2252).
    const std::uint32_t epoch = epoch_.of(0);  // before anything is drawn
    std::size_t len = 0;
    for (const std::span<const std::byte>& part : frame) len += part.size();
    // A sealed frame is one block of its own bytes, never the staged form below: its cipher runs
    // over the whole message, at the frame's first write, and the mask goes on after it.
    if (ws_seal_t* const seal = seal_.get()) {
        if (seal->admits(len)) seal_to(frame, len, lane, epoch);
        return;
    }
    const std::uint32_t key = next_mask_key();
    egress_once_t once([&]() -> egress_frame_t* {
        const std::size_t wire = ws::detail::client_frame_bytes(len);
        // A pool of 64 B blocks alone has no room for a header, a head and a window to mask in.
        if constexpr (mem::kLinkIoBytes != 0 && mem::kLinkIoBlockBytes >= 128) {
            constexpr std::size_t kRoom = mem::kLinkIoBlockBytes - sizeof(egress_frame_t);
            // At least half the block is left to mask the value through; a head that long has no
            // business in front of a value, and takes the copy.
            if (value != nullptr && wire > kRoom && wire - value->total_length() <= kRoom / 2) {
                const auto head = frame.first(frame.size() - value->link_count());
                return egress_frame_t::make(
                    *io_src_, kRoom,
                    [&](std::span<std::byte> out) {
                        return ws::detail::put_client_frame(out, ws::opcode_t::BINARY, head, key,
                                                            true, value->total_length());
                    },
                    value, &mask_stage);
            }
        }
        return egress_frame_t::make(*io_src_, wire, [&](std::span<std::byte> out) {
            return ws::detail::put_client_frame(out, ws::opcode_t::BINARY, frame, key, true);
        });
    });
    egress_send(
        once,
        [&](int fd, function_ref_t<egress_frame_t*()> /*built: once, called directly*/) {
            const egress_frame_t* const f = once();
            // No block for the frame => a counted drop (#932), nothing written.
            if (f == nullptr) return egress_step_t{0, false, true};
            return write_frame(fd, *f, 0);
        },
        epoch, lane);
}

void ws_client_transport_t::seal_to(std::span<const std::span<const std::byte>> parts,
                                    std::size_t total, const graph::delivery_lane_t& lane,
                                    std::uint32_t epoch) {
    if constexpr (kWsSeal) {
        const std::uint32_t key = next_mask_key();
        bool now = false;
        egress_once_t once([&] {
            return sealed_frame(*io_src_, *seal_.get(), seal_state_.slot(), parts, total, &key,
                                now);
        });
        egress_send(
            once,
            [&](int fd, function_ref_t<egress_frame_t*()> built) {
                now = true;
                const egress_frame_t* const f = built();
                return f == nullptr ? egress_step_t{0, false, true} : write_frame(fd, *f, 0);
            },
            epoch, lane);
    }
}

egress_frame_t* ws_client_transport_t::make_message(std::size_t bytes, ws_fill_t fill) {
    const std::uint32_t key = next_mask_key();
    return framed(*io_src_, bytes, &key, true, fill);
}

void ws_client_transport_t::send_message(std::uint32_t /*at*/, egress_frame_t* f) {
    if constexpr (kWsSeal) {
        if (f == nullptr) return;
        egress_once_t once([f] { return f; });
        (void)once();  // owned from here
        egress_send(
            once,
            [&](int fd, function_ref_t<egress_frame_t*()> /*built*/) {
                return write_frame(fd, *f, 0);
            },
            epoch_.of(0));
    }
}

void ws_client_transport_t::send_empty(std::uint32_t /*at*/) { seal_to({}, 0, {}, epoch_.of(0)); }

std::uint64_t ws_client_transport_t::packed_address(std::string_view host,
                                                    std::uint16_t port) noexcept {
    in_addr ip{};
    (void)parse_ipv4(host, ip);
    return (std::uint64_t{ip.s_addr} << 16) | port;
}

bool ws_client_transport_t::close_sealed() {
    if constexpr (kWsSeal) {
        const std::uint32_t epoch = epoch_.of(0);
        std::array<std::byte, ws::kMaxClientControlFrame> bytes{};
        const std::array<std::byte, 2> code{std::byte(kCloseSealed >> 8),
                                            std::byte(kCloseSealed & 0xFFU)};
        const ::iovec v{bytes.data(), ws::encode_client_control(bytes, ws::opcode_t::CLOSE, code,
                                                                next_mask_key())};
        const std::span<const ::iovec> rec(&v, 1);
        egress_once_t once([&] { return frame_of(rec); });
        egress_send(
            once,
            [&](int fd, function_ref_t<egress_frame_t*()> built) {
                return write_gather(fd, rec, built);
            },
            epoch);
        // Shut down inside the writer role, as the liveness check does it: the driving thread's
        // next pass reads the end and runs the ordinary teardown.
        return egress_.condemn_held(
            peer_, [this] { condemn_fd(conn_fd_.load(std::memory_order_acquire)); }, true,
            [&] { return epoch_.word().load(std::memory_order_acquire) == epoch; },
            [this] { arm_write(src_); });
    }
    return true;
}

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
    /** @brief The largest message a sealed link accepts; 0 on a plain one. */
    [[nodiscard]] std::size_t sealed_bound() const {
        return link.seal_.get() == nullptr ? 0 : link.seal_state_.slot().bound;
    }
    /** @brief The receive source. */
    [[nodiscard]] mem::mem_backend_t& rx() const { return *link.backend_; }
    /** @brief Count a frame that broke the rules (#872, #1060). */
    void malformed() const { link.drops_.count_malformed_rx(); }
    /** @brief Count a frame or message of @p bytes over @ref cap (#3534): malformed past
     *         `max_frame`, else one the backend cannot hold, which is backpressure (#932). */
    void oversize(std::size_t bytes) const {
        if (bytes > link.max_frame_)
            malformed();
        else
            dropped();
    }
    /** @brief Count a body the source refused (receiver pays). */
    void dropped() const { link.drops_.count_dropped_rx(); }

    /** @brief Send one control frame, masked like client data frames, and built on the
     *         STACK, so it cannot fail to be built (#848). Through the egress like any frame
     *         (#2144): never interleaved with a publisher's record, and never waiting (#2252). */
    void reply(ws::opcode_t op, std::span<const std::byte> payload) const {
        std::array<std::byte, ws::kMaxClientControlFrame> frame_bytes{};
        const std::size_t len =
            ws::encode_client_control(frame_bytes, op, payload, link.next_mask_key());
        const ::iovec v{frame_bytes.data(), len};
        const std::span<const ::iovec> rec(&v, 1);
        egress_once_t once([&] { return link.frame_of(rec); });
        link.egress_send(
            once,
            [&](int wfd, function_ref_t<egress_frame_t*()> built) {
                return link.write_gather(wfd, rec, built);
            },
            link.epoch_.of(0));
    }
    /** @brief Answer a PING with a PONG carrying its payload. */
    void pong(std::span<const std::byte> payload) const { reply(ws::opcode_t::PONG, payload); }
    /** @brief Send a CLOSE with the status code @p payload starts with: the answer to a CLOSE
     *         (RFC 6455 §5.5.1, #3126), or this end's own (#3534). See @ref ws_close_echo. */
    void closing(std::span<const std::byte> payload) const {
        reply(ws::opcode_t::CLOSE, ws_close_echo(payload));
    }

    /** @brief Hand one whole message up: a single-link rope reaches a span-only sink
     *         borrowed, a fragmented one materializes once, in the slot, from this link's rx
     *         source. A message no sink took (a refused materialize, #2504) is a
     *         `dropped_rx`. */
    void hand_up(tr::view::rope_t message) const {
        // A shut link delivers nothing (#2813): a message behind the one whose callback shut
        // the link down, or was in flight across it, is framed by this same pass, and dropped,
        // counted (#3199).
        if (link.shut()) return link.drops_.count_dropped_rx();
        if (ws_seal_t* const seal = link.seal_.get()) {
            message = tr::view::rope_t(
                seal->open(0, 0, link.seal_state_.slot(), std::move(message.links()[0])));
            if (message.links()[0].empty()) return;
        }
        link.drops_.count_dropped_rx(
            static_cast<std::size_t>(!link.rx_.deliver_rope(std::move(message), *link.backend_)));
    }
};

bool ws_client_transport_t::read_upgrade(int fd) {
    // The opening handshake's reply, through the reader the server's request takes. Validated
    // against the header block alone: the tail may be arbitrary frame bytes, and neither the
    // `101` search nor the header scan may take a match out of them. A rejection is a dial
    // that failed: the link goes down, and a self-healed link dials again.
    rx_t& rx = *rx_state_;
    const std::ptrdiff_t hdr_len = read_header_block(fd, rx.hs.buf, max_handshake_, drops_);
    if (hdr_len <= 0) return hdr_len == 0;
    const auto hdr_end = static_cast<std::size_t>(hdr_len);
    std::array<char, ws::base64_len(16)> key{};
    const std::size_t key_len = ws::base64_into(rx.hs.nonce, key);
    const std::string_view header = as_text(rx.hs.buf).substr(0, hdr_end);
    ws_seal_t* const seal = seal_.get();
    if (!ws::upgrade_accepted(header, std::string_view(key.data(), key_len)) ||
        (seal != nullptr && (ws::header_value(header, "sec-websocket-protocol") != seal_.protocol ||
                             ws::header_value(header, "sec-websocket-extensions").has_value())) ||
        finish_dial(fd) != dial_turn_t::UP)
        return false;
    // The phase switch: the reply leaves the handshake half, which ends, and the frame half
    // starts in its bytes. Bytes the server sent behind its 101 are the start of the frame
    // stream: frame ingress takes them exactly as if they had come off the socket, then the
    // reply buffer goes back.
    const mem::bytes_t reply = std::move(rx.hs.buf);
    rx.open(*backend_);
    phase_.store(kOpen, std::memory_order_relaxed);
    // A sealed link is up once its session is, which its seal reports.
    if (seal == nullptr)
        notify_up();
    else
        seal->opened(0, 0, seal_state_.slot());
    framing_t end{*this, rx.op.frame, rx.op.assembler};
    ws_framing_t<framing_t> framing{end};
    return rx.ingress.feed(
               std::span<const std::byte>(reply.data() + hdr_end, reply.size() - hdr_end),
               *backend_, framing) >= 0;
}

void ws_client_transport_t::on_conn(void* ctx, wait_source_t& /*self*/, std::uint8_t ready) {
    auto& link = *static_cast<ws_client_transport_t*>(static_cast<posix_endpoint_t*>(ctx));
    rx_t& rx = *link.rx_state_;
    const auto open = [&link] { return link.phase_.load(std::memory_order_relaxed) == kOpen; };
    // Until the 101 (#2857) the turns are the connect ending, then the reply: the first
    // writable turn writes the upgrade request and readable turns collect the reply. A
    // connect that failed is a hangup, so its turn reads, and that read fails. Past it, a read
    // is false for a peer that closed, a read error, a CLOSE, or an RFC 6455 breach (§7.1.7),
    // which is what stops the server we dialled from naming our memory budget (#872).
    if (link.peer_turn(
            ready,
            [&](int fd) {
                if (!open()) return link.read_upgrade(fd);
                framing_t end{link, rx.op.frame, rx.op.assembler};
                ws_framing_t<framing_t> framing{end};
                return rx.ingress.read(fd, *link.backend_, framing) >= read_end_t::DRAINED;
            },
            [&] { return rx.ingress.mid_frame() || (open() && rx.op.assembler.assembling()); }))
        return;
    // Departure seam (RFC-0009 §D extended): every death of the one connection lands here, so
    // report the link down, after the teardown and with no lock held. A dial that never came up
    // reports only if the liveness check has not abandoned it, and so reported it, first.
    const bool report = !link.dial_pending() || link.finish_dial(-1) == dial_turn_t::FAILED;
    link.depart();  // off the wait, then close the egress, reset and close
    if (ws_seal_t* const seal = link.seal_.get()) seal->gone(link.seal_state_.slot());
    if (report) link.notify_down();
}

}  // namespace tr::net
