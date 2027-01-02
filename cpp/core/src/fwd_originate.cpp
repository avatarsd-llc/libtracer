/**
 * @file
 * @brief `fwd_router_t::originate` — a node issues a forwarded READ or WRITE itself (#1645).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The REQUEST half of origination: frame building, arming and cancelling the caller's record.
 * The reply half (`reply_target`) stays in fwd_router.cpp beside the reply terminus it serves.
 * A TU of its own, and that is measured: added to fwd_router.cpp, this code re-partitioned
 * GCC's inline budget and grew the ratchet-pinned `route_fwd_forward<rope_cursor_t>` by 319 B
 * without touching it.
 */
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "fwd_reply.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/view.hpp"

namespace tr::net {

using graph::fwd_op_t;
using view::segment_ptr_t;
using view::view_t;

namespace {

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

}  // namespace

fwd_router_t::origin_t::~origin_t() {
    if (fwd_router_t* const r = owner_.load(std::memory_order_acquire); r != nullptr)
        (void)r->cancel(*this);
}

graph::result_t<void> fwd_router_t::originate(origin_t& slot, fwd_op_t op, const graph::path_t& dst,
                                              std::span<const std::byte> payload,
                                              const graph::path_t* reply_to) {
    const frame_scope_t scope;  // the send below may reach a child link
    // One rule for both opcodes: only a WRITE carries a payload, so "READ or WRITE" and "the
    // payload matches the opcode" are the same compare. AWAIT and REPLY sit above WRITE.
    if (std::to_underlying(op) > std::to_underlying(fwd_op_t::WRITE) ||
        payload.empty() == (op == fwd_op_t::WRITE))
        return std::unexpected(graph::status_t::TYPE_MISMATCH);
    if (dst.key().empty()) return std::unexpected(graph::status_t::INVALID_PATH);
    if (reply_to != nullptr) {
        // The reply must TERMINATE here: a route whose head names a mount would be forwarded
        // on by this node's own ingress instead of reaching the record.
        const graph::wire_target_split_t split = split_subscriber_target(reply_to->key());
        if (reply_to->key().empty() || !split.link.empty() || split.unroutable)
            return std::unexpected(graph::status_t::INVALID_PATH);
    }

    // The mount the `dst` names, whose link-down event ends the record (RFC-0030 §9.4).
    const std::span<const std::byte> dkey = dst.key();
    const child_registry_t::child_t* const door =
        registry_.longest_prefix([dkey](std::size_t i) { return packed_segment(dkey, i); });

    // Arm FIRST: the reply can arrive before the send below returns (a local terminus, a
    // synchronous link), and it must find the record.
    {
        const std::lock_guard lock(origin_m_);
        if (slot.owner_.load(std::memory_order_relaxed) != nullptr)
            return std::unexpected(graph::status_t::BACKPRESSURE);
        const std::uint32_t seq = origin_seq_.fetch_add(1, std::memory_order_relaxed);
        slot.seq_ = seq;
        if (reply_to != nullptr) {
            slot.route_ = reply_to->key();
        } else {
            // One packed record, `~o` + 8 hex digits of a per-router sequence: a valid segment
            // (`path::valid_segment` reserves none of its characters) that no mount begins
            // with, distinct for 2^32 requests, and nothing that names this node's memory.
            constexpr std::string_view kHex = "0123456789abcdef";
            std::array<std::byte, 16>& t = slot.token_;
            t[0] = std::byte{10};
            t[1] = std::byte{'~'};
            t[2] = std::byte{'o'};
            for (std::size_t i = 0; i < 8; ++i)
                t[3 + i] = static_cast<std::byte>(kHex[(seq >> (28 - 4 * i)) & 0xFu]);
            slot.route_ = std::span<const std::byte>(t.data(), 11);
        }
        slot.egress_ = {};  // in process, until the forward hop names the link it leaves by
        slot.to_ = {};
        slot.door_ = door != nullptr ? door->conn_slot : graph::link_pair_t::kNoConn;
        slot.next_ = origins_.load(std::memory_order_relaxed);
        slot.owner_.store(this, std::memory_order_release);
        origins_.store(&slot, std::memory_order_release);
    }

    // FWD{ VALUE op, PATH dst, FIELD?, PATH src, payload? } — sized exactly, emitted once.
    const std::size_t field_body = put_field_body(nullptr, dst.field());
    const std::size_t body = 5 + tlv_head_bytes(dkey.size()) + dkey.size() +
                             (field_body != 0 ? tlv_head_bytes(field_body) + field_body : 0u) +
                             tlv_head_bytes(slot.route_.size()) + slot.route_.size() +
                             payload.size();
    view::segment_ptr_t seg = view::segment_alloc(*egress_, tlv_head_bytes(body) + body);
    if (!seg) {
        (void)cancel(slot);
        return std::unexpected(graph::status_t::BACKPRESSURE);
    }
    std::byte* p = put_head(seg->bytes.data(), wire::type_t::FWD, true, body);
    p = put_value<1>(p, std::to_underlying(op));
    p = put_leaf(p, wire::type_t::PATH, dkey);
    if (field_body != 0) {
        p = put_head(p, wire::type_t::FIELD, true, field_body);
        p += put_field_body(p, dst.field());
    }
    p = put_leaf(p, wire::type_t::PATH, slot.route_);
    std::copy(payload.begin(), payload.end(), p);  // empty for a READ

    // The ONE ingress every frame takes, with no inbound link: an empty name is the node's own
    // origin, so a forward hop grows `src` by nothing and a local terminus hands its reply to
    // the record (`resolve_terminus`). The view lets a local WRITE store by reference.
    // The hop records its egress on `slot` before it sends (`note_origin_egress`), so a reply
    // is paired only if it comes back that way (RFC-0030 §9.2 rule 2). Saved and restored: a
    // reply sink may originate again on this thread, inside the send.
    const view_t frame = view_t::over(std::move(seg));
    origin_t* const outer = std::exchange(arming_, &slot);
    on_frame_impl({}, frame.bytes(), &frame, nullptr, peer_handle_t{});
    arming_ = outer;
    return {};
}

void fwd_router_t::arm_origin_egress(std::string_view inbound_name, const peer_route_t& egress,
                                     std::uint64_t to) noexcept {
    // A frame with an inbound link is a hop, not this node's request: a link the request's own
    // terminus write wakes may forward one on this thread before any originated hop runs.
    if (!inbound_name.empty()) return;
    origin_t* const slot = std::exchange(arming_, nullptr);
    if (slot == nullptr) return;
    const std::lock_guard lock(origin_m_);
    if (slot->owner_.load(std::memory_order_relaxed) != this) return;
    slot->egress_ = egress;
    slot->to_ = peer_handle_t::from_bits(to);  // the send's own `to`, not a second read
}

std::size_t fwd_router_t::end_origins(graph::link_pair_t link) noexcept {
    std::size_t ended = 0;
    // One record per pass, the lock released around its sink: the caller may re-originate on
    // the record, or cancel another, from inside it. An empty PATH is the answer's `src`.
    std::array<std::byte, 4> no_src{};
    (void)put_head(no_src.data(), wire::type_t::PATH, false, 0);
    // Only the records armed before the pass began: a sink that originates again through the
    // same mount arms a record this pass leaves alone. Read under the lock every arming takes.
    const std::uint32_t begun = [this] {
        const std::lock_guard lock(origin_m_);
        return origin_seq_.load(std::memory_order_relaxed);
    }();
    // A connection's departure (an epoch) also ends the records sent with no connection named,
    // to whichever connection the link had then.
    const bool connection = link.peer.index == link_epoch_t::kIndex;
    while (link.valid() && origins_.load(std::memory_order_acquire) != nullptr) {
        reply_fn_t fn = nullptr;
        void* ctx = nullptr;
        view::rope_t answer;
        {
            const std::lock_guard lock(origin_m_);
            origin_t* prev = nullptr;
            origin_t* o = origins_.load(std::memory_order_relaxed);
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

bool fwd_router_t::cancel(origin_t& slot) noexcept {
    const std::lock_guard lock(origin_m_);
    if (slot.owner_.load(std::memory_order_relaxed) != this) return false;
    for (origin_t *prev = nullptr, *o = origins_.load(std::memory_order_relaxed); o != nullptr;
         prev = o, o = o->next_) {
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
