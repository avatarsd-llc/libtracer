/**
 * @file
 * @brief `fwd_router_t::door` and this node's reply endpoint: a host-API read or write whose path
 *        crosses a connection vertex goes to that door's link (RFC-0030 §6.1, #1944), and the
 *        reply write that answers it is matched to its pending request (RFC-0030 §9, #1946).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The requester's half of a request through a door: frame building, the pending index (arming,
 * matching, cancelling and ending the caller's `graph::pending_t`), and the chain learning a
 * matched reply carries. A TU of its own, and that is measured: added to fwd_router.cpp, this
 * code re-partitioned GCC's inline budget and grew the ratchet-pinned
 * `route_fwd_forward<rope_cursor_t>` by 319 B without touching it.
 */
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "fwd_reply.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/fwd_frame_view.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/view.hpp"

namespace tr::net {

using graph::fwd_op_t;
using view::segment_ptr_t;
using view::view_t;

namespace {

/**
 * @brief The stack bytes a door request's head is written in: the FWD, op and `dst` headers,
 *        the optional `FIELD` and the `src` header. A selector of about 70 bytes fits. A
 *        strategy selector, not a limit: a head that does not fit is one head-sized segment from
 *        egress. `dst`, the reply path and the payload are never in it.
 */
constexpr std::size_t kDoorHeadBytes = 96;

/** @brief A TLV header's size for a @p body-byte body: the u16 form, or u32 past it. */
[[nodiscard]] constexpr std::size_t tlv_head_bytes(std::size_t body) noexcept {
    return body > 0xFFFFu ? 6u : 4u;
}

/** @brief Emit one TLV header (type, opt, LE length) at @p p; returns the advanced cursor. */
std::byte* put_head(std::byte* p, wire::type_t type, bool pl, std::size_t body) noexcept {
    const bool ll = body > 0xFFFFu;
    *p++ = static_cast<std::byte>(std::to_underlying(type));
    *p++ = static_cast<std::byte>(wire::opt_t{.pl = pl, .ll = ll}.encode());
    detail::store_le(std::span<std::byte>(p, ll ? 4u : 2u), static_cast<std::uint32_t>(body),
                     ll ? 4u : 2u);
    return p + (ll ? 4u : 2u);
}

/** @brief Emit a whole leaf TLV over @p body at @p p; returns the advanced cursor. */
std::byte* put_leaf(std::byte* p, wire::type_t type, std::span<const std::byte> body) noexcept {
    p = put_head(p, type, false, body.size());
    if (!body.empty()) std::memcpy(p, body.data(), body.size());
    return p + body.size();
}

/** @brief A little-endian @p v as a @p W-byte VALUE leaf at @p p (an index / index_mode). */
template <std::size_t W>
std::byte* put_value(std::byte* p, std::uint32_t v) noexcept {
    std::array<std::byte, W> raw{};
    detail::store_le(std::span<std::byte>(raw), v, W);
    return put_leaf(p, wire::type_t::VALUE, raw);
}

/**
 * @brief The FIELD selector body of @p field (RFC-0004 §C), the inverse of the terminus's
 *        `selector_to_field`: per step a NAME, then nothing (SCALAR), `u8 1` (`[]`, ELEMENT),
 *        `u8 2` (`[*]`, WILDCARD) or `u32 N, u8 1` (`[N]`). A path that carries a generation
 *        spells it after the first `[N]` index, `u32 N, u32 generation, u8 1` (RFC-0030 §9.7).
 *        With @p out null it only sizes.
 */
std::size_t put_field_body(std::byte* out, const graph::field_path_t& field) noexcept {
    constexpr std::size_t kU8 = 5;   // VALUE header + 1
    constexpr std::size_t kU32 = 8;  // VALUE header + 4
    std::size_t n = 0;
    std::optional<std::uint32_t> gen = field.steps.generation();
    for (const graph::field_step_t& s : field.steps) {
        const bool element = s.indexed && !s.append && !s.wildcard;
        const bool with_gen = element && gen.has_value();
        const std::size_t step = tlv_head_bytes(s.name.size()) + s.name.size() +
                                 (s.append || s.wildcard ? kU8
                                  : s.indexed            ? kU32 + kU8
                                                         : 0u) +
                                 (with_gen ? kU32 : 0u);
        if (out != nullptr) {
            std::byte* p =
                put_leaf(out + n, wire::type_t::NAME, std::as_bytes(std::span<const char>(s.name)));
            if (s.wildcard) {
                p = put_value<1>(p, 2);
            } else if (s.append) {
                p = put_value<1>(p, 1);
            } else if (s.indexed) {
                p = put_value<4>(p, s.index);
                if (with_gen) p = put_value<4>(p, *gen);
                p = put_value<1>(p, 1);
            }
        }
        if (with_gen) gen.reset();  // one entry per selector
        n += step;
    }
    return n;
}

/** @brief A pending-index slot's states, the low two bits of its word; above them the bits an
 *         end sets on a claimed slot (@ref kStop, @ref kDown), then the generation. */
constexpr std::uint32_t kFree = 0;      // no request
constexpr std::uint32_t kReserved = 1;  // a door is arming it
constexpr std::uint32_t kPending = 2;   // armed: a reply may match it
constexpr std::uint32_t kClaimed = 3;   // a reply, cancel or link down is ending or reading it
/** @brief Set by a cancel that found the slot claimed: the claimer ends it rather than put it back.
 */
constexpr std::uint32_t kStop = 4;
/** @brief Set by a departure that found the slot claimed: a claimer that would put it back ends
 *         it with `TRANSPORT_DOWN` instead. */
constexpr std::uint32_t kDown = 8;
/** @brief Where the generation starts in a slot's word. */
constexpr std::uint32_t kGenShift = 4;

/**
 * @brief The largest generation a word holds; the next one after it is 0 again.
 *
 * A slot's generation wraps and the slot is never retired. A reply carrying a generation from
 * before the wrap can still not end a later request in the slot, because three things hold
 * together: (a) a live record blocks its slot's reuse, so the slot's generation moves only
 * after its request ended; (b) every request ends when the connection it left on departs
 * (RFC-0030 §9.4), so no connection outlives a wrap of the requests sent over it; (c) a reply
 * matches only on its whole token and on the link, peer and connection its request used
 * (RFC-0030 §9.2). Drop any of the three and a wrap becomes unsafe: do not bring retirement back
 * in its place.
 */
constexpr std::uint32_t kGenMax = 0x0FFF'FFFFu;

[[nodiscard]] constexpr std::uint32_t word_of(std::uint32_t gen, std::uint32_t state) noexcept {
    return gen << kGenShift | state;
}

/** @brief The token's packed record: its length byte, then `~o` and 20 hex digits. */
constexpr std::size_t kTokenRecord = 1 + wire::kReplyTokenChars;

/** @brief Write @p v as @p Digits lowercase hex digits at @p out (unrolled: a fixed count). */
template <int Digits>
void put_hex(std::byte* out, std::uint32_t v) noexcept {
    constexpr std::string_view kHex = "0123456789abcdef";
    for (int i = Digits - 1; i >= 0; --i, v >>= 4) out[i] = static_cast<std::byte>(kHex[v & 0xF]);
}

/** @brief Read @p digits lowercase hex digits at @p in; `nullopt` for any other byte. */
template <int Digits>
[[nodiscard]] std::optional<std::uint32_t> get_hex(const std::byte* in) noexcept {
    std::uint32_t v = 0;
    for (int i = 0; i < Digits; ++i) {
        const auto c = static_cast<char>(in[i]);
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return std::nullopt;
        v = v << 4 | static_cast<std::uint32_t>(d);
    }
    return v;
}

/** @brief The three parts a token spells (RFC-0030 §9.1). */
struct token_t {
    std::uint32_t epoch; /**< @brief The requester's boot epoch. */
    std::uint32_t slot;  /**< @brief The pending-index slot. */
    std::uint32_t gen;   /**< @brief That slot's generation. */
};

/**
 * @brief The token that @p route ends in, when it is one this node mints for boot @p epoch:
 *        its last record is `~o` and 20 lowercase hex digits. `nullopt` for any other route.
 */
[[nodiscard]] std::optional<token_t> parse_token(std::span<const std::byte> route,
                                                 std::uint32_t epoch) noexcept {
    const std::span<const std::byte> rec = route.subspan(wire::reply_token_at(route));
    if (rec.size() != kTokenRecord) return std::nullopt;  // no token, or not one of ours
    const std::optional<std::uint32_t> at_epoch = get_hex<8>(rec.data() + 3);
    const std::optional<std::uint32_t> slot = get_hex<4>(rec.data() + 11);
    const std::optional<std::uint32_t> gen = get_hex<8>(rec.data() + 15);
    // A generation no slot word can hold names no request: it would alias one that can.
    if (at_epoch != epoch || !slot || !gen || *gen > kGenMax) return std::nullopt;
    return token_t{.epoch = epoch, .slot = *slot, .gen = *gen};
}

/** @brief True iff @p req is a subscribe request: a WRITE with a selector whose value is a
 *         `SUBSCRIBER` TLV, as the forward hop tells one (`is_subscribe_request`). */
[[nodiscard]] bool subscribe_request(const graph::door_request_t& req,
                                     std::size_t field_body) noexcept {
    const std::span<const view_t> links = req.payload.links();
    return req.op == fwd_op_t::WRITE && field_body != 0 && !links.empty() &&
           !links[0].bytes().empty() &&
           links[0].bytes()[0] ==
               static_cast<std::byte>(std::to_underlying(wire::type_t::SUBSCRIBER));
}

/** @brief The payload shape a record's op is answered with (RFC-0030 §8.6, §9.2 condition 3). */
constexpr std::uint8_t kShapeRead = 0;
constexpr std::uint8_t kShapeWrite = 1;
constexpr std::uint8_t kShapeEntry = 2;  // a `:subscribers` write: the entry identity, or empty

/** @brief True iff @p payload is a result of @p shape: a READ takes any one TLV, a WRITE the
 *         empty `STATUS`, a `:subscribers` write that or the 8-byte entry identity. */
[[nodiscard]] bool result_shape(wire::type_t type, std::size_t body, std::uint8_t shape) noexcept {
    if (shape == kShapeRead) return true;
    const bool ack = type == wire::type_t::STATUS && body == 0;
    const bool entry = type == wire::type_t::VALUE && body == 8;
    return ack || (shape == kShapeEntry && entry);
}

/** @brief The registered code whose `tr::` path is @p name (RFC-0002 §A); 0, which no code is,
 *         for a name outside the registry. */
[[nodiscard]] std::uint16_t code_of_path(std::string_view name) noexcept {
    constexpr std::array kCodes{wire::err_t::FRAME_TRUNCATED,  wire::err_t::FRAME_INVALID,
                                wire::err_t::FRAME_CRC_FAIL,   wire::err_t::TLV_NESTING_TOO_DEEP,
                                wire::err_t::PATH_NOT_FOUND,   wire::err_t::PATH_INVALID,
                                wire::err_t::PATH_IN_USE,      wire::err_t::SCHEMA_TYPE_MISMATCH,
                                wire::err_t::SCHEMA_NOT_FOUND, wire::err_t::FLOW_BACKPRESSURE,
                                wire::err_t::FLOW_TIMEOUT,     wire::err_t::FLOW_ADDRESS_SHIFT_GAP,
                                wire::err_t::ACCESS_DENIED,    wire::err_t::TRANSPORT_DOWN,
                                wire::err_t::VERSION_MISMATCH};
    const auto* const at = std::ranges::find(kCodes, name, &wire::err_path);
    return at != kCodes.end() ? std::to_underlying(*at) : 0u;
}

/** @brief The status a top-level `ERROR` payload carries, by its first child (RFC-0002 §B/§C):
 *         a 2-byte `VALUE` code, or a `NAME` holding the code's `tr::` path. A name outside
 *         the registry is an error this node cannot act on as sent, as an unknown code is.
 *         `nullopt` for an `ERROR` of any other shape. */
[[nodiscard]] std::optional<graph::status_t> error_of(std::span<const std::byte> wire,
                                                      mem::block_source_t& spill) noexcept {
    const std::expected<wire::tlv_node_t, wire::err_t> payload =
        wire::tlv_node_t::over(wire, spill);
    if (!payload) return std::nullopt;
    const wire::tlv_children_t ch = payload->children();
    if (ch.empty()) return std::nullopt;
    const wire::tlv_node_t id = *ch.begin();
    const bool code = id.type() == wire::type_t::VALUE && id.body().size() == 2;
    if (!code && id.type() != wire::type_t::NAME) return std::nullopt;
    return graph::status_of_error_code(code ? detail::load_le<std::uint16_t>(id.body())
                                            : code_of_path(detail::as_string_view(id.body())));
}

}  // namespace

/** @brief What a reply write carries, read off its frame (RFC-0030 §8.3). Spans borrow the frame.
 */
struct fwd_router_t::reply_write_t {
    std::span<const std::byte> route;     /**< @brief The `dst` body: the reply path, token last. */
    wire::type_t type{};                  /**< @brief The one payload TLV's type. */
    std::span<const std::byte> payload;   /**< @brief That TLV, whole. */
    std::size_t body = 0;                 /**< @brief Its body's length. */
    std::optional<graph::status_t> error; /**< @brief Set when the payload is an `ERROR`. */
    bool has_reverse = false;             /**< @brief A `PATH_REF_REVERSE` child is present. */
    std::span<const std::byte> reverse;   /**< @brief Its body. */
};

std::optional<fwd_router_t::reply_write_t> fwd_router_t::read_reply_write(
    std::span<const std::byte> frame, const fwd_pre_t* seen, mem::block_source_t& spill) noexcept {
    // The headers the ingress peek read are reused, and the ones past `src` are read once each,
    // with no tree walk: op WRITE, the `dst`, an EMPTY `src` with no selector (§9.2 condition
    // 4), then exactly one payload TLV and at most one reverse child, in either order (a child is
    // told by its type). A frame of any other shape is no reply to anything here.
    using wire::type_t;
    const wire::grammar::span_cursor_t cur{frame};
    fwd_pre_t own;
    const fwd_pre_t& pre = seen != nullptr ? *seen : (void(peek_fwd_dst_any(cur, own)), own);
    constexpr std::array<std::byte, 1> kWrite{std::byte{std::to_underlying(fwd_op_t::WRITE)}};
    const std::span<const std::byte> route =
        frame.subspan(pre.dst_body_off, pre.dst_end - pre.dst_body_off);
    // The child after `dst` is the `src`, with no selector before it; a missing one reads as a
    // selector, which a reply never has.
    const fwd_hdr_t src =
        read_fwd_header(cur, pre.after_dst).value_or(fwd_hdr_t{.type = type_t::FIELD});
    const std::size_t at = pre.after_dst + src.total;
    // A child that is not there reads as a reverse child of no bytes: a lone reverse child, or
    // two payloads, then fail the one compare below.
    constexpr fwd_hdr_t kNone{.type = type_t::PATH_REF_REVERSE};
    const fwd_hdr_t a = read_fwd_header(cur, at).value_or(kNone);
    const std::size_t next = at + a.total;
    const fwd_hdr_t b = next < pre.body_end ? read_fwd_header(cur, next).value_or(kNone) : kNone;
    const bool shape =
        pre.valid && std::ranges::equal(frame.subspan(pre.op_body_off, pre.op_body_len), kWrite) &&
        src.type == type_t::PATH && src.body_len == 0 && a.total != 0 &&
        next + b.total == pre.body_end &&
        (a.type == type_t::PATH_REF_REVERSE) != (b.type == type_t::PATH_REF_REVERSE);
    if (!shape) return std::nullopt;
    const std::array<const fwd_hdr_t*, 2> h{&a, &b};
    const bool pay_second = a.type == type_t::PATH_REF_REVERSE;
    const fwd_hdr_t& ph = *h[pay_second];
    const fwd_hdr_t& rh = *h[!pay_second];
    const std::span<const std::byte> payload =
        frame.subspan(at + static_cast<std::size_t>(pay_second) * a.total, ph.total);
    const bool is_error = ph.type == type_t::ERROR;
    const std::optional<graph::status_t> error = is_error ? error_of(payload, spill) : std::nullopt;
    if (is_error != error.has_value()) return std::nullopt;
    return reply_write_t{.route = route,
                         .type = ph.type,
                         .payload = payload,
                         .body = ph.body_len,
                         .error = error,
                         .has_reverse = rh.total != 0,
                         .reverse = frame.subspan(rh.body_off, rh.body_len)};
}

fwd_router_t::door_hop_t fwd_router_t::chain_hop(const graph::door_request_t& req,
                                                 std::span<std::byte> buf) const {
    // Only a request that asks for no reply leaves on a chain: a chain-spelled request answered
    // `NOT_FOUND` must be re-sent in canonical form (RFC-0030 §5.2 Fallback), and one that asks
    // for no reply is never answered. A request with a record goes canonical, and its matched
    // reply teaches the chain (§8.7), so one acknowledged operation through a path object binds
    // every unacknowledged write after it.
    const std::size_t len =
        req.pending == nullptr && req.path != nullptr ? req.path->chain(buf) : 0u;
    const std::span<const std::byte> chain = buf.first(len);
    // Element 0 is this node's PAIR for the door (§5.2): the door's one gate, then its link,
    // then the generation compare. A door that retired, or refuses, drops the chain, and the
    // caller walks the canonical bytes (§5.2 Fallback).
    const std::optional<wire::path_pair_t> e0 = wire::path_pair_at(chain, 0);
    transport_t* const link =
        e0 && len > wire::kPathPairRecordBytes
            ? bound_egress(*e0, {}, nullptr, {}, fwd_op_right(std::to_underlying(req.op)))
            : nullptr;
    if (link == nullptr) {
        if (len != 0) req.path->clear_chain();
        return {};
    }
    return door_hop_t{.link = link,
                      .to = link->link_epoch(),
                      .conn = e0->index,
                      .dst = chain.subspan(wire::kPathPairRecordBytes)};
}

graph::result_t<bool> fwd_router_t::door(const graph::door_request_t& req) {
    const frame_scope_t scope;  // the send below reaches a child link
    // The departures seen before the hop is read; `arm` asks again once the record is published.
    const std::uint32_t seen = departures_.load(std::memory_order_acquire);
    // Where the request leaves: on the chain its path object learned, where it may (element 0
    // names the door and the rest is the `dst` the remote reads, so the path is neither parsed
    // nor walked, RFC-0030 §5.2), else on the descent the forward path walks, over the key, so
    // the two agree on where the mount ends (ADR-0061).
    std::array<std::byte, graph::kPathChainCapacity> chain;
    const door_hop_t chained = chain_hop(req, chain);
    const graph::result_t<door_hop_t> found =
        chained.link != nullptr ? graph::result_t<door_hop_t>(chained) : door_hop(req.key, req.op);
    if (!found) return std::unexpected(found.error());
    const door_hop_t& hop = *found;
    // No link and no end: the path crosses no door, and the local miss stands.
    if (hop.link == nullptr && !hop.ends) return false;
    // Only a WRITE carries a value, so "READ or WRITE" and "the value matches the opcode" are
    // one compare; a value the CPU cannot read is not one a link can be handed.
    const std::size_t payload_len = req.payload.total_length();
    if ((req.op == fwd_op_t::WRITE) == (payload_len == 0) || !req.payload.all_host())
        return std::unexpected(graph::status_t::TYPE_MISMATCH);
    // The reply path the record gives: its delivery target, if any, then the token its slot
    // mints (RFC-0021 Amendment 4). None without a record.
    graph::pending_t* const rec = req.pending;
    using bytes_t = std::span<const std::byte>;
    const auto [back, token] =
        rec != nullptr
            ? std::pair<bytes_t, bytes_t>{rec->reply_to_ != nullptr ? rec->reply_to_->key()
                                                                    : bytes_t{},
                                          rec->token_}
            : std::pair<bytes_t, bytes_t>{};
    // The delivery target must TERMINATE here: one whose head names a mount would be forwarded
    // on by this node's own ingress instead of reaching the record. Any mount at all refuses it,
    // routable or not, a lasting name no session holds among them (its split names the mount
    // and is unroutable too).
    if (const graph::wire_target_split_t at = split_subscriber_target(back);
        !at.link.empty() || at.unroutable)
        return std::unexpected(graph::status_t::INVALID_PATH);
    // The door took the request and ends it (its link is gone), after the by-value answers, in
    // the order #1946's ingress gave them.
    if (hop.ends) return end_at_door(rec, *hop.ends);
    // With a record, one slot of the pending index, reserved before anything is built: its token
    // is the reply path's last segment. A full index, or a record already armed, is refused by
    // value. With no record `src` is the empty `PATH`: no reply is asked for, at any hop
    // (RFC-0030 §8.5).
    const std::optional<std::uint32_t> slot = reserve_for(rec);
    if (!slot) return std::unexpected(graph::status_t::BACKPRESSURE);
    const std::size_t route_len = back.size() + token.size();

    // FWD{ VALUE op, PATH dst, FIELD?, PATH src, payload? }, as the forward hop would have
    // rebuilt it: `dst` below the door, `src` grown by nothing (this node is the origin). Only
    // the headers and the selector are written, on the stack; `dst`, the reply path and the
    // payload's links are handed to the link where they are, so nothing is copied and, for a
    // head that fits the stack, nothing is drawn. A long selector draws its head from egress.
    const std::size_t field_body = put_field_body(nullptr, req.field);
    const std::size_t field_tlv =
        field_body + static_cast<std::size_t>(field_body != 0) * tlv_head_bytes(field_body);
    // A subscribe request carries the way back to its subscriber as a trailing
    // `PATH_REF_REVERSE` child, which the first hop creates seeded with the origin's own `src`
    // (RFC-0029 §7.1, RFC-0030 §8.4): the origin is that first hop, and adds no element of its
    // own. Its three entries are written always and sent only for a subscribe request.
    const std::size_t rev = static_cast<std::size_t>(subscribe_request(req, field_body));
    const std::size_t body = 5 + tlv_head_bytes(hop.dst.size()) + hop.dst.size() + field_tlv +
                             tlv_head_bytes(route_len) + route_len + payload_len +
                             rev * (4 + route_len);
    const std::size_t lead = tlv_head_bytes(body) + 5 + tlv_head_bytes(hop.dst.size());
    const std::size_t mid = field_tlv + tlv_head_bytes(route_len);
    alignas(view::segment_t) std::array<std::byte, sizeof(view::segment_t) + kDoorHeadBytes> buf;
    graph::reply_store_t store(buf, *egress_);
    const view_t head = view_t::over(view::segment_alloc(store, lead + mid + 4));
    // The link's table: the two head runs, `dst`, the reply path in two pieces, one entry per
    // payload link, then a subscribe's reverse child (its header and the reply path again). On
    // the stack while it fits; a wider payload draws it from egress.
    std::array<std::span<const std::byte>, kFwdMaxIov> inline_iov;
    iov_table_t<std::span<const std::byte>> table(inline_iov, *egress_);
    const std::size_t links = req.payload.link_count();
    std::span<const std::byte>* const iov = head.empty() ? nullptr : table.acquire(8 + links);
    if (iov == nullptr) {
        unreserve(rec, *slot);
        return std::unexpected(graph::status_t::BACKPRESSURE);
    }
    std::byte* const h = head.owner->bytes.data();  // the segment `head` holds, writable
    std::byte* p = put_head(h, wire::type_t::FWD, true, body);
    p = put_value<1>(p, std::to_underlying(req.op));
    p = put_head(p, wire::type_t::PATH, false, hop.dst.size());
    if (field_body != 0) {
        p = put_head(p, wire::type_t::FIELD, true, field_body);
        p += put_field_body(p, req.field);
    }
    p = put_head(p, wire::type_t::PATH, false, route_len);
    (void)put_head(p, wire::type_t::PATH_REF_REVERSE, false, route_len);
    iov[0] = {h, lead};
    iov[1] = hop.dst;
    iov[2] = {h + lead, mid};
    iov[3] = back;
    iov[4] = token;
    std::ranges::transform(req.payload.links(), iov + 5, [](const view_t& l) { return l.bytes(); });
    iov[5 + links] = {p, 4};
    iov[6 + links] = back;
    iov[7 + links] = token;
    const std::size_t entries = 5 + links + 3 * rev;
    // Armed before the send: the reply can arrive before the send returns (a synchronous link),
    // and it must find the record. The send names the session or connection the record keeps,
    // read once by the hop (RFC-0030 §9.2). A request whose link left while it was armed has
    // ended already, and nothing is sent.
    ::tr::detail::fire_fault_hook<::tr::detail::door_arm_hook_t>();
    if (!arm(rec, req, hop, *slot, seen)) return true;
    hop.link->send_on(hop.to.bits(), std::span<const std::span<const std::byte>>(iov, entries));
    return true;
}

graph::result_t<bool> fwd_router_t::end_at_door(graph::pending_t* rec,
                                                graph::status_t status) noexcept {
    // A request with no record asked for no reply, and ends in silence.
    if (rec == nullptr) return true;
    if (rec->armed()) return std::unexpected(graph::status_t::BACKPRESSURE);
    // The sink runs as a matched reply's does: the record reads armed until it has returned, and
    // may be armed again from inside it.
    const view::rope_t none;
    rec->delivering_.store(true, std::memory_order_relaxed);
    rec->fn_(rec->ctx_, graph::pending_outcome_t{.error = status, .payload = none});
    rec->delivering_.store(false, std::memory_order_release);
    return true;
}

std::optional<std::uint32_t> fwd_router_t::reserve_for(graph::pending_t* rec) noexcept {
    if (rec == nullptr) return 0u;  // no record, no slot: a request that asks for no reply
    if (rec->owner_.load(std::memory_order_acquire) != nullptr) return std::nullopt;
    const std::optional<std::uint32_t> slot = reserve_slot();
    if (!slot) return std::nullopt;
    // `~o` + epoch + slot + generation: minted, never hashed, and opaque to every other node
    // (RFC-0030 §9.1). A valid segment that no vertex, lasting name or mount may take.
    const std::uint32_t gen = pending_at(*slot)->word.load(std::memory_order_relaxed) >> kGenShift;
    std::array<std::byte, kTokenRecord>& t = rec->token_;
    t[0] = static_cast<std::byte>(wire::kReplyTokenChars);
    t[1] = std::byte{'~'};
    t[2] = std::byte{'o'};
    put_hex<8>(t.data() + 3, epoch_);
    put_hex<4>(t.data() + 11, *slot);
    put_hex<8>(t.data() + 15, gen);
    rec->slot_ = *slot;
    rec->gen_ = gen;
    return slot;
}

void fwd_router_t::unreserve(const graph::pending_t* rec, std::uint32_t slot) noexcept {
    if (rec == nullptr) return;
    pending_at(slot)->word.store(word_of(rec->gen_, kFree), std::memory_order_release);
}

bool fwd_router_t::arm(graph::pending_t* const to_arm, const graph::door_request_t& req,
                       const door_hop_t& hop, std::uint32_t slot, std::uint32_t seen) noexcept {
    if (to_arm == nullptr) return true;  // a request that asks for no reply arms nothing
    graph::pending_t& rec = *to_arm;
    // The record's egress is the link the request leaves by, and the session or connection the
    // send names, or on a link with several peers and no sessions the peer segment it is sent
    // to: a reply is accepted only on the link, and from the peer, its request used (RFC-0030
    // §9.2).
    rec.peer_ = hop.peer;
    rec.path_ = req.path != nullptr ? req.path->share() : nullptr;
    rec.shape_ = req.op == fwd_op_t::READ                                         ? kShapeRead
                 : !req.field.empty() && req.field.steps[0].name == "subscribers" ? kShapeEntry
                                                                                  : kShapeWrite;
    pending_slot_t& sl = *pending_at(slot);
    const bool by_name = !hop.peer.empty();
    sl.conn.store(hop.conn, std::memory_order_relaxed);
    sl.to_index.store(by_name ? kByName : hop.to.index, std::memory_order_relaxed);
    sl.to_gen.store(by_name ? 0u : hop.to.generation, std::memory_order_relaxed);
    rec.owner_.store(this, std::memory_order_release);
    sl.rec.store(&rec, std::memory_order_relaxed);
    sl.word.store(word_of(rec.gen_, kPending), std::memory_order_release);
    // The hop was read before the record was published, so a departure in between scanned the
    // index without it and cannot end it (RFC-0030 §9.4). Each side fences between its own
    // write and its read of the other's: a departure bumps `departures_` and then scans, this
    // publishes and then reads the count, so either the scan found the record or the count
    // moved. A moved count ends the request here, whichever link left: one that raced an
    // unrelated departure gets `TRANSPORT_DOWN` and is sent again by its caller. This covers
    // what a re-read of the link could not: a link with no epoch whose down leaves it
    // registered, and a session that leaves a listener.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (departures_.load(std::memory_order_relaxed) == seen) return true;
    end_down(sl, rec.gen_);
    return false;
}

// --- the pending index (RFC-0030 §9.1, §10.2) -------------------------------------------------

fwd_router_t::pending_slot_t* fwd_router_t::pending_at(std::uint32_t i) noexcept {
    const std::size_t chunk = i / kPendingSlots;
    if (chunk >= kPendingChunks) return nullptr;
    if (chunk == 0) return &pending_[i];
    pending_slot_t* const c = more_pending_[chunk - 1].load(std::memory_order_acquire);
    return c != nullptr ? &c[i % kPendingSlots] : nullptr;
}

std::optional<std::uint32_t> fwd_router_t::reserve_slot() noexcept {
    for (std::size_t chunk = 0; chunk < kPendingChunks; ++chunk) {
        pending_slot_t* slots =
            chunk == 0 ? pending_.data() : more_pending_[chunk - 1].load(std::memory_order_acquire);
        if (slots == nullptr) {
            // A chunk past the first, drawn once when every earlier slot is taken and published by
            // one compare-and-swap: a racing door that loses returns its block and uses the
            // winner's. Never freed before the router.
            void* const mem = link_src_->try_alloc(kPendingSlots * sizeof(pending_slot_t),
                                                   alignof(pending_slot_t));
            if (mem == nullptr) return std::nullopt;
            auto* const fresh = static_cast<pending_slot_t*>(mem);
            for (std::size_t i = 0; i < kPendingSlots; ++i) new (&fresh[i]) pending_slot_t{};
            pending_slot_t* expect = nullptr;
            if (more_pending_[chunk - 1].compare_exchange_strong(expect, fresh,
                                                                 std::memory_order_acq_rel)) {
                slots = fresh;
            } else {
                link_src_->release(mem, kPendingSlots * sizeof(pending_slot_t),
                                   alignof(pending_slot_t));
                slots = expect;
            }
        }
        for (std::size_t i = 0; i < kPendingSlots; ++i) {
            std::uint32_t w = slots[i].word.load(std::memory_order_relaxed);
            if ((w & 3u) != kFree) continue;
            if (slots[i].word.compare_exchange_strong(w, word_of(w >> kGenShift, kReserved),
                                                      std::memory_order_acq_rel))
                return static_cast<std::uint32_t>(chunk * kPendingSlots + i);
        }
    }
    return std::nullopt;
}

bool fwd_router_t::claim(pending_slot_t& slot, std::uint32_t g) noexcept {
    std::uint32_t w = word_of(g, kPending);
    return slot.word.compare_exchange_strong(w, word_of(g, kClaimed), std::memory_order_acq_rel);
}

bool fwd_router_t::release(pending_slot_t& slot, graph::pending_t& rec) noexcept {
    // The record is disarmed first, so a sink that runs next may arm it again; the slot is free
    // again only after, so no later request can be filed under a record still being read. The
    // generation is the slot's own, never one a frame spelled; it wraps (see `kGenMax`).
    const std::uint32_t g = rec.gen_;
    slot.rec.store(nullptr, std::memory_order_relaxed);
    graph::path_object_t::drop_share(rec.path_);
    rec.path_ = nullptr;
    rec.owner_.store(nullptr, std::memory_order_release);
    const std::uint32_t was =
        slot.word.exchange(word_of((g + 1) & kGenMax, kFree), std::memory_order_acq_rel);
    return (was & kStop) != 0;
}

void fwd_router_t::finish(pending_slot_t& slot, graph::pending_t& rec,
                          const graph::pending_outcome_t& out) noexcept {
    // Delivering until the sink, if any, has returned, so `armed` stays true until then: that is
    // the point a caller that cancelled may let the record go. A count, not a flag: the sink may
    // arm the record again and that request end inside it, and the inner end must not clear what
    // the outer still needs. A record a cancel marked runs no sink. Nothing here touches the
    // record after the count is taken down.
    const graph::pending_reply_fn_t fn = rec.fn_;
    void* const ctx = rec.ctx_;
    rec.delivering_.fetch_add(1, std::memory_order_relaxed);
    if (!release(slot, rec)) fn(ctx, out);
    rec.delivering_.fetch_sub(1, std::memory_order_release);
}

void fwd_router_t::unclaim(pending_slot_t& slot, graph::pending_t& rec) noexcept {
    ::tr::detail::fire_fault_hook<::tr::detail::pending_held_hook_t>();
    std::uint32_t w = word_of(rec.gen_, kClaimed);
    if (slot.word.compare_exchange_strong(w, word_of(rec.gen_, kPending),
                                          std::memory_order_acq_rel))
        return;
    // An end that met this claim marked it: the request ends here, in that end's place. A
    // cancel's runs no sink (`release` reads the stop bit); a departure's is `TRANSPORT_DOWN`.
    if ((w & kStop) == 0) count_drop(origin_link_down_);
    const view::rope_t none;
    finish(slot, rec,
           graph::pending_outcome_t{.error = graph::status_t::TRANSPORT_DOWN, .payload = none});
}

void fwd_router_t::end_down(pending_slot_t& slot, std::uint32_t g) noexcept {
    // Pending: claimed here, to end it. Claimed: marked, and whoever holds it ends it, the one
    // end that may not be lost while a reply reads it. Anything else has ended already.
    for (std::uint32_t w = slot.word.load(std::memory_order_acquire);;) {
        const bool pending = w == word_of(g, kPending);
        if (!pending && (w & ~(kStop | kDown)) != word_of(g, kClaimed)) return;
        if (!slot.word.compare_exchange_weak(w, pending ? word_of(g, kClaimed) : w | kDown,
                                             std::memory_order_acq_rel))
            continue;
        if (!pending) return;
        count_drop(origin_link_down_);
        const view::rope_t none;
        finish(slot, *slot.rec.load(std::memory_order_acquire),
               graph::pending_outcome_t{.error = graph::status_t::TRANSPORT_DOWN, .payload = none});
        return;
    }
}

graph::pending_t::cancel_t fwd_router_t::cancel(graph::pending_t& rec) noexcept {
    using cancel_t = graph::pending_t::cancel_t;
    if (rec.owner_.load(std::memory_order_acquire) != this) return cancel_t::NOT_ARMED;
    pending_slot_t* const slot = pending_at(rec.slot_);
    if (slot == nullptr) return cancel_t::NOT_ARMED;
    const std::uint32_t g = rec.gen_;
    // Never waits. A pending slot is ended here. A claimed one is marked, and whoever claimed it
    // ends it: a matched reply with its outcome, anything else with no sink. A compare-exchange
    // fails only when another thread changed the word, and the next pass reads what it wrote.
    std::uint32_t w = word_of(g, kPending);
    for (;;) {
        if (w == word_of(g, kPending)) {
            if (!slot->word.compare_exchange_weak(w, word_of(g, kClaimed),
                                                  std::memory_order_acq_rel))
                continue;
            (void)release(*slot, rec);
            return cancel_t::CANCELLED;
        }
        if ((w & ~(kStop | kDown)) != word_of(g, kClaimed)) return cancel_t::NOT_ARMED;
        if ((w & kStop) != 0 ||
            slot->word.compare_exchange_weak(w, w | kStop, std::memory_order_acq_rel))
            return cancel_t::IN_FLIGHT;
    }
}

void fwd_router_t::take_reply(std::span<const std::byte> frame, const view::view_t* frame_view,
                              const fwd_pre_t* pre, graph::link_pair_t in,
                              std::string_view peer) noexcept {
    // Everything a match reads from the frame, read first, with no record touched.
    const std::optional<reply_write_t> r = read_reply_write(frame, pre, *rx_);
    if (!r) return count_drop(reply_unmatched_);
    // The payload the sink is handed, taken before the record is claimed so a claim never waits
    // on an allocation: by reference off the owning view, else copied once.
    const std::span<const std::byte> pay = r->payload;
    const view::rope_t handed =
        frame_view != nullptr
            ? view::rope_t(frame_view->subview(static_cast<std::size_t>(pay.data() - frame.data()),
                                               pay.size()))
            : view::rope_t(view::over_bytes(pay, *flat_).value_or(view_t{}));
    if (handed.total_length() != pay.size()) return count_drop(flatten_dropped_);  // (#3587)
    // The whole token, epoch and generation with the slot, before anything is touched: only a
    // reply naming the request its slot holds now goes on. One that names a slot alone, or an
    // earlier request in it, changes nothing.
    // The ingress found the token record last in the route, so the route's last record is read
    // alone.
    const std::optional<token_t> t =
        parse_token(r->route.last(std::min(r->route.size(), kTokenRecord)), epoch_);
    pending_slot_t* const slot = t ? pending_at(t->slot) : nullptr;
    if (slot == nullptr || slot->word.load(std::memory_order_acquire) != word_of(t->gen, kPending))
        return count_drop(reply_unmatched_);
    // Then its arrival, off the egress the slot keeps, still unclaimed: the link, and the session
    // or connection (the arrival link's now, the one this reply came in on), its request used. A
    // reply that came back another way holds nothing from the request's own reply or its end
    // (§9.2 rule 2). Every request leaves by a link, so every reply arrives on one.
    const peer_handle_t to = slot->to();
    const peer_handle_t came =
        to.index == link_epoch_t::kIndex ? link_epoch_of(registry_.by_conn_slot(in.conn)) : in.peer;
    if (in.conn != slot->conn.load(std::memory_order_relaxed) || (to.valid() && to != came))
        return count_drop(reply_arrival_dropped_);
    // Claimed at the token's own generation: the record is this reply's to read (§9.2
    // conditions 1 and 3).
    if (!claim(*slot, t->gen)) return count_drop(reply_unmatched_);
    graph::pending_t& rec = *slot->rec.load(std::memory_order_acquire);
    if (std::atomic<std::size_t>* const dropped = mismatch(rec, *r, peer)) {
        unclaim(*slot, rec);
        return count_drop(*dropped);
    }
    // Learning (§8.7, Amendment 3 rule 5): the forward chain an acknowledged reply's reverse
    // child carries, behind this node's own element for the door the reply arrived through — the
    // door's PAIR, element 0 — into the path object's chain cache: taught to an object that holds
    // none, and re-taught to one whose chain differs (`learn` compares and writes only then).
    // Soft: a door with no PAIR to give, or a chain the cache cannot hold, teaches nothing.
    std::array<std::byte, graph::kPathChainCapacity> chain;
    const bool teach = r->has_reverse && !r->error && rec.path_ != nullptr;
    const std::optional<graph::vertex_slot_t> door =
        teach ? door_element(rec, to, in.conn, chain) : std::nullopt;
    const std::size_t len = wire::kPathPairRecordBytes + r->reverse.size();
    if (door && len <= chain.size()) {
        wire::path_pair_store(
            std::span<std::byte>(chain).first<wire::kPathPairRecordBytes>(),
            wire::path_pair_t{.index = door->index, .generation = door->generation});
        std::ranges::copy(r->reverse, chain.begin() + wire::kPathPairRecordBytes);
        (void)graph::path_object_t::learn_shared(rec.path_,
                                                 std::span<const std::byte>(chain).first(len));
    }
    finish(*slot, rec, graph::pending_outcome_t{.error = r->error, .payload = handed});
}

std::optional<graph::vertex_slot_t> fwd_router_t::door_element(const graph::pending_t& rec,
                                                               peer_handle_t to, std::uint32_t conn,
                                                               std::span<std::byte> buf) const {
    // A request sent to a bus peer names it by session or by name; a point-to-point one names
    // none, or its connection's epoch. A bus door is no egress for a chain (`bound_egress`),
    // so no chain is taught through one, and none is cleared on every write after.
    if (!rec.peer_.empty() || (to.valid() && to.index != link_epoch_t::kIndex)) return std::nullopt;
    // The held chain's element 0 while it names this door's current tenancy: honoured
    // lock-free, as a PAIR hop honours one (`deref_vertex_slot`). Only a first teach, or one
    // after the door was re-added, mints it, under the graph's map lock (`vertex_slot_at`).
    const std::optional<graph::vertex_slot_t> held = wire::path_pair_at(
        std::span<const std::byte>(buf).first(graph::path_object_t::chain_shared(rec.path_, buf)),
        0);
    if (held && held->index == conn && graph_.deref_vertex_slot(held->index, held->generation))
        return held;
    return graph_.vertex_slot_at(conn);
}

std::atomic<std::size_t>* fwd_router_t::mismatch(const graph::pending_t& rec,
                                                 const reply_write_t& r,
                                                 std::string_view peer) noexcept {
    // Its reply path is the reply's `dst` whole: the delivery target, then the record's own token,
    // every byte of it (see `kGenMax` for why a wrapped generation is safe only so).
    const std::span<const std::byte> prefix =
        rec.reply_to_ != nullptr ? rec.reply_to_->key() : std::span<const std::byte>{};
    const bool same_route =
        r.route.size() == prefix.size() + kTokenRecord &&
        std::ranges::equal(r.route.first(prefix.size()), prefix) &&
        std::memcmp(r.route.data() + prefix.size(), rec.token_.data(), kTokenRecord) == 0;
    // Its payload is the recorded op's shape, or an ERROR. A reply that names the request but
    // came from another peer of a link with several is the arrival drop of RFC-0030 §9.2 rule
    // 2; anything else matches nothing.
    if (!same_route || !(r.error || result_shape(r.type, r.body, rec.shape_)))
        return &reply_unmatched_;
    return rec.peer_.empty() || detail::as_string_view(rec.peer_) == peer ? nullptr
                                                                          : &reply_arrival_dropped_;
}

void fwd_router_t::end_pending_on(graph::link_pair_t link) noexcept {
    // Counted before the scan, with a full fence, so a request armed while this runs either is
    // seen by the scan or sees the count move (`arm`).
    departures_.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    // Every slot is visited once, and judged on the egress it keeps, with no claim: a request on
    // another link is never held, so no reply to it, and no other end, finds it taken. A slot
    // that moved on between the read and the end is not ended (`end_down` compares the
    // generation read).
    for (std::uint32_t i = 0; i < kPendingSlots * kPendingChunks; ++i) {
        pending_slot_t* const slot = pending_at(i);
        if (slot == nullptr) {
            i = static_cast<std::uint32_t>((i / kPendingSlots + 1) * kPendingSlots - 1);
            continue;
        }
        const std::uint32_t w = slot->word.load(std::memory_order_acquire);
        // A departure of one session ends the requests sent to that session, or over that link
        // when they named no peer; one of a connection (an epoch) ends those that connection
        // carried. One addressed to a peer by name (CAN) ends with the whole link.
        const std::uint64_t to = slot->to().bits();
        const bool mine = (w & 3u) >= kPending &&
                          slot->conn.load(std::memory_order_relaxed) == link.conn &&
                          (!link.peer.valid() || to == link.peer.bits() || to == 0);
        if (mine) end_down(*slot, w >> kGenShift);
    }
}

void fwd_router_t::end_all_pending() noexcept {
    for (std::uint32_t i = 0; i < kPendingSlots * kPendingChunks; ++i) {
        pending_slot_t* const slot = pending_at(i);
        if (slot == nullptr) continue;
        // A door still arming (reserved) or a match still reading (claimed) cannot outlive the
        // router: nothing may call into it while it is destroyed.
        const std::uint32_t w = slot->word.load(std::memory_order_acquire);
        if ((w & 3u) == kPending && claim(*slot, w >> kGenShift))
            (void)release(*slot, *slot->rec.load(std::memory_order_acquire));
    }
    for (std::atomic<pending_slot_t*>& chunk : more_pending_) {
        pending_slot_t* const c = chunk.exchange(nullptr, std::memory_order_acq_rel);
        if (c == nullptr) continue;
        for (std::size_t i = 0; i < kPendingSlots; ++i) c[i].~pending_slot_t();
        link_src_->release(c, kPendingSlots * sizeof(pending_slot_t), alignof(pending_slot_t));
    }
}

}  // namespace tr::net

namespace tr::graph {

// The pending handle's two calls into the door that armed it. They live with the door, so a
// graph that never arms one carries no reference to the router.

pending_t::~pending_t() {
    // Nothing here may wait for a reply or a link down still reading the record, and letting the
    // record go under it would be a use after free: destroying a record in flight is the
    // caller's error (cancel, then wait for `armed()` to turn false), and it fails loudly.
    if (cancel() == cancel_t::IN_FLIGHT || armed()) std::terminate();
}

pending_t::cancel_t pending_t::cancel() noexcept {
    net::fwd_router_t* const r = owner_.load(std::memory_order_acquire);
    return r != nullptr ? r->cancel(*this) : cancel_t::NOT_ARMED;
}

}  // namespace tr::graph
