/**
 * @file
 * @brief `fwd_router_t::door` — a host-API read or write whose path crosses a connection vertex
 *        goes to that door's link (RFC-0030 §6.1, #1944).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The REQUEST half of a request through a door: frame building, arming and cancelling the
 * caller's `graph::pending_t`.
 * The reply half (`reply_target`) stays in fwd_router.cpp beside the reply terminus it serves.
 * A TU of its own, and that is measured: added to fwd_router.cpp, this code re-partitioned
 * GCC's inline budget and grew the ratchet-pinned `route_fwd_forward<rope_cursor_t>` by 319 B
 * without touching it.
 */
#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "fwd_reply.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_frame_view.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/view.hpp"

namespace tr::net {

using graph::fwd_op_t;
using view::segment_ptr_t;
using view::view_t;

namespace {

/** @brief A minted return route's packed bytes: one record of `~o` and nine hex digits. */
constexpr std::size_t kTokenBytes = 12;

/**
 * @brief The stack bytes the door builds a request's head in: the FWD header, the op, `dst`,
 *        the optional `FIELD` and `src` (#3441).
 *
 * A `dst` of about 120 bytes with a minted `src` fits. A strategy selector, not a limit: a head
 * that does not fit is built in one head-sized segment from `egress`. The payload is never in
 * it.
 */
constexpr std::size_t kDoorHeadBytes = 160;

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

/**
 * @brief Segment @p i of a packed `PATH` body (`[u8 len][bytes]` records), or none past its
 *        end: the registry's mount walk over a `dst` this node spells itself.
 */
std::optional<std::string_view> packed_segment(std::span<const std::byte> key, std::size_t i) {
    std::size_t at = 0;
    for (; i != 0 && at < key.size(); --i) at += 1 + std::to_integer<std::size_t>(key[at]);
    const std::size_t len = at < key.size() ? std::to_integer<std::size_t>(key[at]) : 0;
    if (at >= key.size() || at + 1 + len > key.size()) return std::nullopt;
    return std::string_view(reinterpret_cast<const char*>(key.data() + at + 1), len);
}

/** @brief The connection-vertex slot of the mount @p c, or `link_pair_t::kNoConn` for none. */
std::uint32_t conn_slot_of(const child_registry_t::child_t* c) noexcept {
    return c != nullptr ? c->conn_slot : graph::link_pair_t::kNoConn;
}

}  // namespace

graph::result_t<bool> fwd_router_t::door(const graph::door_request_t& req) {
    const frame_scope_t scope;  // the send below may reach a child link
    // Only a path that crosses a mount is a door's to carry; anything else is the local miss
    // it already was. The descent is the one the forward path walks, so the walk that decides
    // and the walk that routes agree on where the mount ends (ADR-0061). A first hop that
    // resolves no current peer (the bus's own NAME, RFC-0020, or a lasting name no session
    // holds) is one the forward hop would refuse with a reply to a route that leads nowhere, so
    // it is refused here, to the caller, and counted, before anything is armed: never sent,
    // never left armed. Past that, a split names a mount exactly when its link is set or it is
    // unroutable, never both: a mount named exactly is its connection vertex, which the local
    // walk found already, so an unroutable split here is a bus peer the forward hop resolves.
    const graph::wire_target_split_t split = split_subscriber_target(req.key);
    if (split.refused) {
        count_drop(door_refused_);
        return std::unexpected(graph::status_t::INVALID_PATH);
    }
    if (split.link.empty() != split.unroutable) return false;
    // Only a WRITE carries a value, so "READ or WRITE" and "the value matches the opcode" are
    // one compare; a value the CPU cannot read is not one this door can copy.
    const std::size_t payload_len = req.payload.total_length();  // one walk of the links
    if ((req.op == fwd_op_t::WRITE) == (payload_len == 0) || !req.payload.all_host())
        return std::unexpected(graph::status_t::TYPE_MISMATCH);
    // The caller's return route, which must TERMINATE here: one whose head names a mount would
    // be forwarded on by this node's own ingress instead of reaching the record. Any mount at all
    // refuses it, routable or not, a lasting name no session holds among them (its split names
    // the mount and is unroutable too).
    graph::pending_t* const slot = req.pending;
    const std::span<const std::byte> back =
        slot != nullptr && slot->reply_to_ != nullptr ? slot->reply_to_->key() : req.key.first(0);
    if (const graph::wire_target_split_t at = split_subscriber_target(back);
        !at.link.empty() || at.unroutable)
        return std::unexpected(graph::status_t::INVALID_PATH);
    // A record with no return route of its own gets a minted one-record route. With no record
    // `src` is the empty `PATH`: no reply is asked for. The span is chosen here, so the frame is
    // sized by it; the token's bytes are written under the lock below.
    const bool mint = slot != nullptr && back.empty();
    const std::span<const std::byte> route =
        mint ? std::span<const std::byte>(slot->token_.data(), kTokenBytes) : back;

    // The head of FWD{ VALUE op, PATH dst, FIELD?, PATH src, payload? }, its length covering
    // the payload, sized exactly: on the stack while it fits, else in one head-sized egress
    // segment. The payload's bytes are never copied: its links follow the head's in the frame
    // rope, and the forward hop gathers them into the send (#3441).
    //
    // A payload of more than one link needs two tables, both drawn from egress here: the
    // frame's own link table (past the rope's inline links), and the forward hop's gather
    // table, which for a frame with no inbound link comes from this reservation and not from
    // `rx`. The gather emits at most 2 * kFwdMaxIov regions plus one per link boundary. A
    // payload of one link reserves neither: the frame stays inline, and its gather fits the
    // hop's stack table. Everything is drawn before the record is armed, in one exit, so a
    // refusal leaves nothing to disarm and the forward hop has nothing left to draw.
    const std::size_t field_body = put_field_body(nullptr, req.field);
    const std::size_t head_body = 5 + tlv_head_bytes(req.key.size()) + req.key.size() +
                                  (field_body != 0) * tlv_head_bytes(field_body) + field_body +
                                  tlv_head_bytes(route.size()) + route.size();
    const std::size_t body = head_body + payload_len;
    // The stack buffer holds the segment header too; a head that does not fit draws from egress.
    alignas(view::segment_t) std::array<std::byte, sizeof(view::segment_t) + kDoorHeadBytes> buf;
    graph::reply_store_t store(buf, *egress_);
    view_t head = view_t::over(view::segment_alloc(store, tlv_head_bytes(body) + head_body));
    const std::size_t links = 1 + req.payload.link_count();
    view::rope_t frame(*egress_);
    gather_spill_t spill(*egress_);
    bool reserved = !head.empty();
    reserved &= frame.try_reserve(links);
    reserved &= spill.reserve(static_cast<std::size_t>(links > 2) * (2 * kFwdMaxIov + links));
    if (!reserved) return std::unexpected(graph::status_t::BACKPRESSURE);

    // Arm before the send: the reply can arrive before the send returns (a synchronous link),
    // and it must find the record.
    if (slot != nullptr) {
        // The mount the `dst` names, whose link-down event ends the handle (RFC-0030 §9.4).
        const std::span<const std::byte> dkey = req.key;
        const std::uint32_t door = conn_slot_of(
            registry_.longest_prefix([dkey](std::size_t i) { return packed_segment(dkey, i); }));
        const std::lock_guard lock(origin_m_);
        if (slot->owner_.load(std::memory_order_relaxed) != nullptr)
            return std::unexpected(graph::status_t::BACKPRESSURE);
        // `~o` and nine hex digits of a per-router sequence with bit 32 set, so always nine: a
        // valid segment (`path::valid_segment` reserves none of its characters) that no mount
        // begins with, distinct for 2^32 requests, and nothing that names this node's memory.
        std::array<std::byte, 16>& t = slot->token_;
        t[0] = std::byte{kTokenBytes - 1};
        t[1] = std::byte{'~'};
        t[2] = std::byte{'o'};
        const std::uint32_t seq = origin_seq_.fetch_add(1, std::memory_order_relaxed);
        (void)std::to_chars(reinterpret_cast<char*>(t.data() + 3),
                            reinterpret_cast<char*>(t.data() + kTokenBytes),
                            std::uint64_t{seq} | (std::uint64_t{1} << 32), 16);
        slot->seq_ = seq;
        slot->route_ = route;
        slot->via_ = nullptr;  // in process, until the forward hop names the link it leaves by
        slot->to_ = {};
        slot->door_ = door;
        slot->next_ = origins_.load(std::memory_order_relaxed);
        slot->owner_.store(this, std::memory_order_release);
        origins_.store(slot, std::memory_order_release);
    }
    std::byte* p = put_head(head.owner->bytes.data(), wire::type_t::FWD, true, body);
    p = put_value<1>(p, std::to_underlying(req.op));
    p = put_leaf(p, wire::type_t::PATH, req.key);
    if (field_body != 0) {
        p = put_head(p, wire::type_t::FIELD, true, field_body);
        p += put_field_body(p, req.field);
    }
    (void)put_leaf(p, wire::type_t::PATH, route);

    // The ONE ingress every frame takes, with no inbound link: an empty name is the node's own
    // origin, so the forward hop grows `src` by nothing. The rope tier, so the hop gathers the
    // head and the caller's payload links into the send with no copy (#3441); the span tier
    // would need them contiguous. The hop records its egress on the handle before it sends
    // (`arm_origin_egress`), so a reply is paired only if it comes back that way (RFC-0030 §9.2
    // rule 2). Saved and restored: a reply sink may make another request on this thread, inside
    // the send.
    frame.append(std::move(head));
    frame.concat(req.payload);
    graph::pending_t* const outer = std::exchange(arming_, slot);
    on_frame_rope_impl({}, std::move(frame), nullptr, {}, &spill);
    arming_ = outer;
    return true;
}

void fwd_router_t::arm_origin_egress(std::string_view inbound_name, const peer_route_t& egress,
                                     std::uint64_t to) noexcept {
    // A frame with an inbound link is a hop, not this node's request: a link the request's own
    // terminus write wakes may forward one on this thread before any originated hop runs.
    if (!inbound_name.empty()) return;
    graph::pending_t* const slot = std::exchange(arming_, nullptr);
    if (slot == nullptr) return;
    const std::lock_guard lock(origin_m_);
    if (slot->owner_.load(std::memory_order_relaxed) != this) return;
    slot->via_ = egress.link;
    slot->to_ = peer_handle_t::from_bits(to);  // the send's own `to`, not a second read
}

std::size_t fwd_router_t::end_origins(graph::link_pair_t link) noexcept {
    std::size_t ended = 0;
    // One record per pass, the lock released around its sink: the caller may make another request
    // on the handle, or cancel another, from inside it. An empty PATH is the answer's `src`.
    std::array<std::byte, 4> no_src{};
    (void)put_head(no_src.data(), wire::type_t::PATH, false, 0);
    // Only the records armed before the pass began: a sink that makes another request through
    // the same mount arms a record this pass leaves alone. Read under the lock every arming takes.
    const std::uint32_t begun = [this] {
        const std::lock_guard lock(origin_m_);
        return origin_seq_.load(std::memory_order_relaxed);
    }();
    // A connection's departure (an epoch) also ends the records sent with no connection named,
    // to whichever connection the link had then.
    const bool connection = link.peer.index == link_epoch_t::kIndex;
    while (link.valid() && origins_.load(std::memory_order_acquire) != nullptr) {
        graph::pending_reply_fn_t fn = nullptr;
        void* ctx = nullptr;
        view::rope_t answer;
        {
            const std::lock_guard lock(origin_m_);
            graph::pending_t* prev = nullptr;
            graph::pending_t* o = origins_.load(std::memory_order_relaxed);
            for (; o != nullptr; prev = o, o = o->next_)
                if (o->door_ == link.conn && static_cast<std::int32_t>(o->seq_ - begun) < 0 &&
                    (!link.peer.valid() || o->to_ == link.peer || (connection && !o->to_.valid())))
                    break;
            if (o == nullptr) break;
            // The answer is built while the record still owns its route: its `dst` is that
            // route, as a reply arriving home would carry it.
            const std::size_t n = tlv_head_bytes(o->route_.size()) + o->route_.size();
            if (view::segment_ptr_t seg = view::segment_alloc(*egress_, n)) {
                (void)put_leaf(seg->bytes.data(), wire::type_t::PATH, o->route_);
                answer = graph::assemble_error_reply(
                    {.dst_wire = std::span<const std::byte>(seg->bytes.data(), n),
                     .src_wire = no_src},
                    graph::status_t::TRANSPORT_DOWN, *egress_);
            }
            if (prev != nullptr)
                prev->next_ = o->next_;
            else
                origins_.store(o->next_, std::memory_order_release);
            fn = o->fn_;
            ctx = o->ctx_;
            o->next_ = nullptr;
            o->owner_.store(nullptr, std::memory_order_release);
        }
        ++ended;
        count_drop(origin_link_down_);
        if (answer.link_count() != 0)
            fn(ctx, answer);
        else
            count_drop(assemble_dropped_);
    }
    return ended;
}

bool fwd_router_t::cancel(graph::pending_t& slot) noexcept {
    const std::lock_guard lock(origin_m_);
    if (slot.owner_.load(std::memory_order_relaxed) != this) return false;
    for (graph::pending_t *prev = nullptr, *o = origins_.load(std::memory_order_relaxed);
         o != nullptr; prev = o, o = o->next_) {
        if (o != &slot) continue;
        if (prev != nullptr)
            prev->next_ = o->next_;
        else
            origins_.store(o->next_, std::memory_order_release);
        break;
    }
    slot.next_ = nullptr;
    slot.owner_.store(nullptr, std::memory_order_release);
    return true;
}

}  // namespace tr::net

namespace tr::graph {

// The pending handle's two calls into the door that armed it. They live with the door, so a
// graph that never arms one carries no reference to the router.

pending_t::~pending_t() { (void)cancel(); }

bool pending_t::cancel() noexcept {
    net::fwd_router_t* const r = owner_.load(std::memory_order_acquire);
    return r != nullptr && r->cancel(*this);
}

}  // namespace tr::graph
