/**
 * @file
 * @brief #1944 / #1946 — a host-API read or write below a connection vertex reaches the remote
 *        (RFC-0030 §6), and its reply is a remote write matched to its request (§8, §9).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Two nodes, A and B, joined by an in-memory link whose frames queue until the test pumps
 * them, so a reply arrives AFTER the host-API call returns — the asynchronous shape every real
 * transport has. A mounts the link as `/net/mem/b`, B as `/net/mem/a`.
 *
 * What is pinned:
 *   - a write below the door is applied at B and no local vertex appears below the door at A;
 *     the synchronous write asks for no reply (an empty `src`), so B sends nothing back;
 *   - a read below the door goes to B, whose reply write matches the caller's pending handle
 *     by its token; the synchronous form sends nothing and answers `NOT_FOUND`;
 *   - B sees `src` = the one token segment: the origin is not a hop;
 *   - a matched reply teaches the path object its chain, element 0 the door's PAIR;
 *   - the matching rule (§9.2, §9.3): unmatched, duplicate, late (cancel, link down),
 *     pre-boot, wrong link, wrong bus peer, wrong shape and a reply that asks for one are all
 *     dropped and counted; exactly once under a cancel/answer race; a full index refuses;
 *   - a `:subscribers[]` append with a delivery target (RFC-0021 Amendment 4): the ack matches
 *     by token and never lands in the target, deliveries do, and a delivery that overtakes the
 *     ack does not confuse the match; minting a `~o` name is refused;
 *   - a local target answers at once and arms nothing; the door's `:acl`; the refusals, and a
 *     request this node's own hop refuses ends its record with no frame (#3696).
 */

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/peer_names.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "peer_link_by_name.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace tr::graph {
/** @brief The test's door into a path object: how many times its seqlock was written. */
struct path_object_test_door_t {
    static std::uint32_t seq(const path_object_t& p) {
        return p.b_->seq.load(std::memory_order_acquire);
    }
};
}  // namespace tr::graph

namespace tr::net {
/** @brief The test's door into the router: seed every slot's generation, so a wrap is reached
 *         without ending 2^28 requests. */
struct fwd_router_test_door_t {
    static void seed_generations(fwd_router_t& r, std::uint32_t gen) {
        for (std::uint32_t i = 0; i < fwd_router_t::kPendingSlots; ++i)
            r.pending_at(i)->word.store(gen << 4, std::memory_order_relaxed);
    }
};
}  // namespace tr::net

namespace {

using tr::graph::field_path_t;
using tr::graph::graph_t;
using tr::graph::path_object_t;
using tr::graph::path_t;
using tr::graph::pending_outcome_t;
using tr::graph::pending_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::peer_handle_t;
using tr::net::transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_path;
using tr::testing::check;
using tr::testing::make_value;

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> raw(4);
    tr::detail::store_le<std::uint32_t>(raw, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief `SUBSCRIBER{ PATH target }` — the minimal wire subscriber. */
std::vector<std::byte> b_subscriber(const std::vector<std::byte>& target) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, target);
    return out;
}

/** @brief A link that QUEUES every frame sent over it until the test pumps it. */
class queue_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        q_.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte> flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        q_.push_back(std::move(flat));
    }
    std::deque<std::vector<std::byte>> q_; /**< @brief Frames sent and not yet delivered. */
};

/** @brief What a record's sink saw: how many ends, the last one's error and payload bytes. */
struct got_t {
    int calls = 0;
    std::optional<status_t> error;
    std::vector<std::byte> payload; /**< @brief The payload TLV, copied out of the rope. */
};

/** @brief The record sink: copy the outcome out. */
void on_got(void* ctx, const pending_outcome_t& out) {
    auto* g = static_cast<got_t*>(ctx);
    ++g->calls;
    g->error = out.error;
    const tr::view::view_t m = out.payload.materialize();
    g->payload.assign(m.bytes().begin(), m.bytes().end());
}

/** @brief The `u32` a result payload carries, if it is a 4-byte `VALUE`. */
std::optional<std::uint32_t> u32_of(const got_t& g) {
    const auto tlv = tr::wire::decode(g.payload);
    if (g.error || !tlv || tlv->type != type_t::VALUE || tlv->payload.size() != 4)
        return std::nullopt;
    return tr::detail::load_le<std::uint32_t>(tlv->payload);
}

/** @brief True for the empty `STATUS` a WRITE is acknowledged with. */
bool acked(const got_t& g) {
    const auto tlv = tr::wire::decode(g.payload);
    return !g.error && tlv && tlv->type == type_t::STATUS && tlv->payload.empty() &&
           tlv->children.empty();
}

/** @brief An append's result: its entry identity, one 8-byte VALUE (RFC-0030 §9.7). */
std::optional<tr::wire::pair_t> identity_of(const got_t& g) {
    const auto tlv = tr::wire::decode(g.payload);
    if (g.error || !tlv || tlv->type != type_t::VALUE ||
        tlv->payload.size() != tr::wire::kPairBytes)
        return std::nullopt;
    return tr::wire::pair_load_le(tlv->payload);
}

/** @brief The `u32` a vertex holds, if any. */
std::optional<std::uint32_t> stored_u32(const graph_t& g, vertex_handle_t v) {
    const auto ref = g.read(v);
    if (!ref || !*ref || (*ref)->link_count() != 1) return std::nullopt;
    const auto tlv = tr::wire::decode((*ref)->only());
    if (!tlv || tlv->payload.size() != 4) return std::nullopt;
    return tr::detail::load_le<std::uint32_t>(tlv->payload);
}

/** @brief A and B, each with stored vertices, joined by two queues; A also mounts a second,
 *         unconnected link, `/net/mem/c`, for the wrong-link case. */
struct pair_t {
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{7}};
    queue_link_t a_to_b;  // A's child: what A sends toward B
    queue_link_t b_to_a;  // B's child: what B sends toward A
    queue_link_t a_to_c;  // A's other child, whose far end says nothing
    vertex_handle_t temp = gb.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    vertex_handle_t hum = gb.register_vertex(*path_t::parse("/sensor/hum"), role_t::STORED_VALUE);
    vertex_handle_t probe = ga.register_vertex(*path_t::parse("/probe"), role_t::STORED_VALUE);
    std::vector<std::byte> src; /**< @brief The `src` B saw on the last request. */

    pair_t() {
        (void)a.attach_link("net/mem/b", a_to_b);
        (void)a.attach_link("net/mem/c", a_to_c);
        (void)b.attach_link("net/mem/a", b_to_a);
        (void)gb.write(temp, make_value(b_value_u32(21)));
        (void)gb.write(hum, make_value(b_value_u32(55)));
    }
    /** @brief Deliver A's queued frames to B, noting each one's `src` on the way. */
    void to_b() {
        while (!a_to_b.q_.empty()) {
            auto f = std::move(a_to_b.q_.front());
            a_to_b.q_.pop_front();
            if (const auto dec = tr::wire::decode(f); dec && dec->children.size() > 2)
                src =
                    tr::wire::encode(dec->children[dec->children[2].type == type_t::FIELD ? 3 : 2]);
            b.on_frame("net/mem/a", f);
        }
    }
    /** @brief Deliver B's queued frames to A, newest first when @p reversed. */
    void to_a(bool reversed = false) {
        while (!b_to_a.q_.empty()) {
            std::vector<std::byte> f;
            if (reversed) {
                f = std::move(b_to_a.q_.back());
                b_to_a.q_.pop_back();
            } else {
                f = std::move(b_to_a.q_.front());
                b_to_a.q_.pop_front();
            }
            a.on_frame("net/mem/b", f);
        }
    }
    /** @brief B's next queued frame toward A, taken off the queue. */
    std::vector<std::byte> take_reply() {
        auto f = std::move(b_to_a.q_.front());
        b_to_a.q_.pop_front();
        return f;
    }
    [[nodiscard]] std::size_t unmatched() const { return a.drop_stats().reply_unmatched; }
    /** @brief Replies that named a pending request but came back another way (§9.2 rule 2). */
    [[nodiscard]] std::size_t arrival() const { return a.drop_stats().reply_arrival_dropped; }
};

/** @brief A path object @p g makes for @p text (the test's paths are all valid). */
path_object_t path_of(graph_t& g, std::string_view text) { return std::move(*g.make_path(text)); }

/** @brief A reply write addressed to @p token with @p payload, as B would send it. */
std::vector<std::byte> forged_reply(const std::string& token, std::span<const std::byte> payload) {
    const std::array<std::string_view, 1> segs{token};
    return tr::testing::b_fwd_reply(b_path(segs), payload);
}

/** @brief The token of the request B saw last: the last record of its `src`. */
std::string last_token(const pair_t& n) {
    const auto src = tr::wire::decode(n.src);
    if (!src || src->payload.size() < 1 + tr::wire::kReplyTokenChars) return {};
    const std::size_t at = src->payload.size() - tr::wire::kReplyTokenChars;
    return {reinterpret_cast<const char*>(src->payload.data() + at), tr::wire::kReplyTokenChars};
}

void remote_write() {
    std::printf("WRITE below the door: applied at B, no shadow vertex at A, no reply asked\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    check(n.ga.write(p, make_value(b_value_u32(99))).has_value(), "  the write was sent");
    check(n.a_to_b.q_.size() == 1, "  one frame toward B");
    n.to_b();
    check(stored_u32(n.gb, n.temp) == 99u, "  B stored the value");
    check(!n.ga.find(p.key()) && !n.ga.resolve(p), "  no local vertex below the door");
    const auto src = tr::wire::decode(n.src);
    check(src && src->type == type_t::PATH && src->payload.empty(),
          "  src is empty: the synchronous write asks for no reply");
    check(n.b_to_a.q_.empty(), "  B sent nothing back");
    check(n.ga.write(path_t("/net/mem/b/sensor/hum"), make_value(b_value_u32(66))).has_value(),
          "  the string form was sent");
    n.to_b();
    check(stored_u32(n.gb, n.hum) == 66u && !n.ga.find(path_t("/net/mem/b/sensor/hum").key()),
          "  ... applied at B, nothing made at A");
}

void remote_read() {
    std::printf("READ below the door: B's reply write matches the pending handle\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    const auto r = n.ga.read(p, slot);
    check(r.has_value() && !r->has_value(), "  the asynchronous read went through the door");
    check(slot.armed(), "  handle armed while the request is outstanding");
    n.to_b();
    // B's src is exactly the origin's ONE token record: the origin is no hop.
    const auto src = tr::wire::decode(n.src);
    check(src && src->type == type_t::PATH &&
              src->payload.size() == 1 + tr::wire::kReplyTokenChars &&
              src->payload[0] == std::byte{tr::wire::kReplyTokenChars} &&
              src->payload[1] == std::byte{'~'} && src->payload[2] == std::byte{'o'},
          "  src = the one `~o…` token record, nothing else");
    check(last_token(n).substr(2, 8) == "00000001", "  the token carries A's boot epoch");
    check(n.b_to_a.q_.size() == 1, "  B answered with one frame");
    const auto reply = tr::testing::read_reply(n.b_to_a.q_.front());
    check(reply.ok && reply.result(), "  ... a reply write: WRITE, empty src, the value, 0x15");
    n.to_a();
    check(got.calls == 1 && u32_of(got) == 21u, "  the stored value came back, once");
    check(!slot.armed(), "  handle disarmed by its reply");
    check(n.unmatched() == 0, "  nothing unmatched");
    check(!n.ga.find(p.key()), "  no local vertex below the door");
    // Learning (§8.7): element 0 is the door's PAIR, then B's PAIR for the vertex it read.
    std::array<std::byte, tr::graph::kPathChainCapacity> chain{};
    const std::size_t len = p.chain(chain);
    check(len == 2 * tr::wire::kPathPairRecordBytes, "  the chain is two PAIRs");
    const auto e0 = tr::wire::path_pair_at(std::span<const std::byte>(chain).first(len), 0);
    const auto conn = n.ga.find(path_t("/net/mem/b").key());
    const auto door = conn ? n.ga.vertex_slot(*conn) : std::nullopt;
    check(e0 && door && e0->index == door->index && e0->generation == door->generation,
          "  element 0 is the door's PAIR");
    const auto e1 = tr::wire::path_pair_at(std::span<const std::byte>(chain).first(len),
                                           tr::wire::kPathPairRecordBytes);
    const auto at_b = n.gb.vertex_slot(n.temp);
    check(e1 && at_b && e1->index == at_b->index, "  element 1 is B's PAIR for the vertex");
}

void write_then_read_back() {
    std::printf("write, then read it back: both go to B\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t ack;
    pending_t ws{&on_got, &ack};
    const auto w = n.ga.write(p, make_value(b_value_u32(77)), ws);
    check(w.has_value() && *w, "  the asynchronous write went through the door");
    n.to_b();
    n.to_a();
    check(ack.calls == 1 && acked(ack), "  the empty STATUS acknowledges it");
    got_t got;
    pending_t rs{&on_got, &got};
    check(n.ga.read(p, rs).has_value(), "  read sent");
    n.to_b();
    n.to_a();
    check(u32_of(got) == 77u, "  the read answers what the write put at B");
    check(!n.ga.find(p.key()), "  and A still has no vertex below the door");
}

void remote_append() {
    std::printf("append with a delivery target (RFC-0021 Amendment 4)\n");
    pair_t n;
    const path_t reply_to("/probe");
    got_t got;
    pending_t slot{&on_got, &got, &reply_to};
    const auto sub = b_subscriber({});
    const path_t append("/x:subscribers[]");
    const auto w =
        n.ga.write(path_of(n.ga, "/net/mem/b/sensor/temp"), append.field(), make_value(sub), slot);
    check(w.has_value() && *w, "  append sent");
    n.to_b();
    const auto src = tr::wire::decode(n.src);
    check(src && src->payload.size() == 6 + 1 + tr::wire::kReplyTokenChars,
          "  src = the target, then the token");
    n.to_a();
    check(got.calls == 1 && identity_of(got), "  the ack matched by its token: the identity");
    check(!stored_u32(n.ga, n.probe), "  the ack did not land in the target");
    (void)n.gb.write(n.temp, make_value(b_value_u32(31)));
    n.to_a();
    check(stored_u32(n.ga, n.probe) == 31u, "  a write at B is delivered to A's /probe");
    check(n.unmatched() == 0, "  the delivery is no reply");
}

void delivery_overtakes_ack() {
    std::printf("a delivery that overtakes the ack does not confuse the match\n");
    pair_t n;
    const path_t reply_to("/probe");
    got_t got;
    pending_t slot{&on_got, &got, &reply_to};
    const auto sub = b_subscriber({});
    const path_t append("/x:subscribers[]");
    check(n.ga.write(path_of(n.ga, "/net/mem/b/sensor/temp"), append.field(), make_value(sub), slot)
              .has_value(),
          "  append sent");
    n.to_b();
    (void)n.gb.write(n.temp, make_value(b_value_u32(44)));
    check(n.b_to_a.q_.size() == 2, "  the ack, then a delivery, wait toward A");
    n.to_a(/*reversed=*/true);
    check(stored_u32(n.ga, n.probe) == 44u, "  the delivery landed in the target first");
    check(got.calls == 1 && identity_of(got), "  the ack still matched its own record");
    check(n.unmatched() == 0, "  nothing unmatched");
}

void remote_unsubscribe_by_identity() {
    std::printf("append answers its identity; a retry finds it; a clear by identity removes it\n");
    pair_t n;
    const path_t reply_to("/probe");
    const auto sub = b_subscriber({});
    const path_object_t temp = path_of(n.ga, "/net/mem/b/sensor/temp");
    const path_t append_at("/x:subscribers[]");
    const field_path_t& append = append_at.field();
    got_t got;
    pending_t slot{&on_got, &got, &reply_to};
    check(n.ga.write(temp, append, make_value(sub), slot).has_value(), "  append accepted");
    n.to_b();
    n.to_a();
    const auto id = identity_of(got);
    check(id && id->generation != 0, "  the result is the entry's slot and generation");
    got_t again;
    pending_t retry{&on_got, &again, &reply_to};
    check(n.ga.write(temp, append, make_value(sub), retry).has_value(), "  retry accepted");
    n.to_b();
    n.to_a();
    check(id && identity_of(again) && identity_of(again)->index == id->index &&
              identity_of(again)->generation == id->generation,
          "  the retry answers the same entry");
    (void)n.gb.write(n.temp, make_value(b_value_u32(41)));
    check(n.b_to_a.q_.size() == 1, "  one delivery per write");
    n.to_a();
    if (!id) return;
    const auto entry = path_t::parse("/x:subscribers[" + std::to_string(id->index) + "]");
    check(entry.has_value(), "  the entry's address parses");
    if (!entry) return;
    path_t stale = *entry;
    check(stale.set_generation(id->generation + 1), "  a [N] address takes a generation");
    const std::vector<std::byte> clear{std::byte{0x09}, std::byte{0}, std::byte{0}, std::byte{0}};
    got_t refused;
    pending_t s2{&on_got, &refused};
    check(n.ga.write(temp, stale.field(), make_value(clear), s2).has_value(), "  stale clear sent");
    n.to_b();
    n.to_a();
    check(refused.error == status_t::NOT_FOUND, "  a stale generation is refused");
    path_t exact = *entry;
    check(exact.set_generation(id->generation), "  the exact identity");
    got_t cleared;
    pending_t s3{&on_got, &cleared};
    check(n.ga.write(temp, exact.field(), make_value(clear), s3).has_value(), "  clear sent");
    n.to_b();
    n.to_a();
    check(cleared.calls == 1 && !cleared.error, "  cleared");
    (void)n.gb.write(n.temp, make_value(b_value_u32(42)));
    check(n.b_to_a.q_.empty(), "  nothing delivers once it is gone");
}

void reordered_replies() {
    std::printf("two outstanding READs answered in reverse order\n");
    pair_t n;
    got_t g1;
    got_t g2;
    pending_t s1{&on_got, &g1};
    pending_t s2{&on_got, &g2};
    const path_object_t temp = path_of(n.ga, "/net/mem/b/sensor/temp");
    const path_object_t hum = path_of(n.ga, "/net/mem/b/sensor/hum");
    check(n.ga.read(temp, s1).has_value() && n.ga.read(hum, s2).has_value(), "  both sent");
    n.to_b();
    n.to_a(/*reversed=*/true);
    check(g1.calls == 1 && u32_of(g1) == 21u, "  first handle got temp");
    check(g2.calls == 1 && u32_of(g2) == 55u, "  second handle got hum");
}

void unmatched_replies() {
    std::printf("unmatched, duplicate, pre-boot, wrong link, wrong shape: dropped and counted\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    n.to_b();
    const std::string token = last_token(n);
    const std::vector<std::byte> answer = n.take_reply();
    // A token no record holds: another slot, the same epoch.
    const auto value = b_value_u32(5);
    n.a.on_frame("net/mem/b", forged_reply(tr::testing::reply_token(1, 5, 0), value));
    check(n.unmatched() == 1 && slot.armed(), "  an unknown token: dropped, the record kept");
    // The right token from a previous boot.
    std::string pre = token;
    pre.replace(2, 8, "00000009");
    n.a.on_frame("net/mem/b", forged_reply(pre, value));
    check(n.unmatched() == 2 && slot.armed(), "  a pre-boot epoch: dropped");
    // The right reply over the wrong link.
    n.a.on_frame("net/mem/c", answer);
    check(n.arrival() == 1 && n.unmatched() == 2 && slot.armed() && got.calls == 0,
          "  the right reply on another link: dropped, counted as an arrival drop");
    // A reply that asks for a reply is none.
    {
        const std::array<std::string_view, 1> segs{token};
        const std::array<std::string_view, 1> back{"x"};
        n.a.on_frame("net/mem/b", tr::testing::b_fwd(tr::graph::fwd_op_t::WRITE, b_path(segs),
                                                     b_path(back), {}, value));
    }
    check(n.unmatched() == 3 && slot.armed(), "  a write to the token that asks for a reply");
    // The answer, on its own link, matches; its duplicate does not.
    n.a.on_frame("net/mem/b", answer);
    check(got.calls == 1 && u32_of(got) == 21u && !slot.armed(), "  the answer matches");
    n.a.on_frame("net/mem/b", answer);
    check(n.unmatched() == 4 && got.calls == 1, "  its duplicate is dropped");
    // A write whose ack is answered with a READ-shaped payload.
    got_t w;
    pending_t ws{&on_got, &w};
    check(n.ga.write(p, make_value(b_value_u32(8)), ws).has_value(), "  write sent");
    n.to_b();
    n.a.on_frame("net/mem/b", forged_reply(last_token(n), value));
    check(n.unmatched() == 5 && ws.armed() && n.arrival() == 1,
          "  a value answering a WRITE: wrong shape");
    n.to_a();
    check(w.calls == 1 && acked(w), "  the real ack still matches");
}

void cancelled_and_late() {
    std::printf("cancel and link down end a request; the late reply is dropped\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    check(slot.cancel() == pending_t::cancel_t::CANCELLED, "  cancel ended an armed handle");
    check(slot.cancel() == pending_t::cancel_t::NOT_ARMED, "  a second cancel finds nothing");
    n.to_b();
    n.to_a();
    check(got.calls == 0 && n.unmatched() == 1, "  the late reply: no sink, counted");
    {
        got_t g2;
        pending_t scoped{&on_got, &g2};
        check(n.ga.read(p, scoped).has_value(), "  scoped read sent");
    }  // destroyed armed ⇒ cancelled
    n.to_b();
    n.to_a();
    check(n.unmatched() == 2, "  a destroyed handle's reply is dropped");
    got_t down;
    pending_t d{&on_got, &down};
    check(n.ga.read(p, d).has_value(), "  read sent");
    n.a.link_down("net/mem/b");
    check(down.calls == 1 && down.error == status_t::TRANSPORT_DOWN && !d.armed(),
          "  link down ends it: TRANSPORT_DOWN");
    n.to_b();
    n.to_a();
    check(n.unmatched() == 3 && down.calls == 1, "  its late reply is dropped");
}

/** @brief A @ref queue_link_t whose connections follow one another under one name, as a dialled
 *         stream link's do: its epoch moves when a connection goes, which it reports. */
class epoch_link_t : public queue_link_t {
   public:
    [[nodiscard]] peer_handle_t link_epoch() const noexcept override { return epoch.handle(); }
    void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept override {
        down_fn = fn;
        down_ctx = ctx;
    }
    /** @brief The connection went and another came; the departure is reported only when
     *         @p told. */
    peer_handle_t reconnect(bool told) {
        const peer_handle_t old = link_epoch();
        epoch.move();
        if (told) down_fn(down_ctx, old, {}, 0);
        return old;
    }
    tr::net::link_epoch_t epoch;
    session_down_fn_t down_fn = nullptr;
    void* down_ctx = nullptr;
};

void reconnect_ends_the_request() {
    std::printf("a reconnect ends the requests of the connection that went (§9.4)\n");
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{7}};
    epoch_link_t a_to_b;
    queue_link_t b_to_a;
    const vertex_handle_t temp =
        gb.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, make_value(b_value_u32(21)));
    (void)a.attach_link("net/mem/b", a_to_b);
    (void)b.attach_link("net/mem/a", b_to_a);
    const auto to_b = [&] {
        for (; !a_to_b.q_.empty(); a_to_b.q_.pop_front())
            b.on_frame("net/mem/a", a_to_b.q_.front());
    };
    const auto to_a = [&] {
        for (; !b_to_a.q_.empty(); b_to_a.q_.pop_front())
            a.on_frame("net/mem/b", b_to_a.q_.front());
    };
    const path_object_t p = path_of(ga, "/net/mem/b/sensor/temp");
    peer_handle_t first{};
    {
        // The reply is carried by the next connection before the departure is heard.
        got_t got;
        pending_t slot{&on_got, &got};
        check(ga.read(p, slot).has_value(), "  read sent on the first connection");
        to_b();
        first = a_to_b.reconnect(/*told=*/false);
        to_a();
        check(got.calls == 0 && slot.armed() && a.drop_stats().reply_arrival_dropped == 1 &&
                  a.drop_stats().reply_unmatched == 0,
              "  a reply on the next connection does not pair: an arrival drop, still armed");
        a_to_b.down_fn(a_to_b.down_ctx, first, {}, 0);
        check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
              "  the departure, heard late, ends it: TRANSPORT_DOWN");
        check(a.origin_link_downs() == 1, "  the end is counted");
    }
    {
        got_t got;
        pending_t slot{&on_got, &got};
        check(ga.read(p, slot).has_value(), "  read sent");
        to_b();
        (void)a_to_b.reconnect(/*told=*/true);
        check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
              "  the connection's departure ends it: TRANSPORT_DOWN");
        to_a();
        check(got.calls == 1 && a.drop_stats().reply_unmatched == 1 && a.origin_link_downs() == 2,
              "  its reply on the next connection finds no request: dropped, counted");
    }
    got_t got;
    pending_t slot{&on_got, &got};
    check(ga.read(p, slot).has_value(), "  read sent on the new connection");
    a_to_b.down_fn(a_to_b.down_ctx, first, {}, 0);
    check(got.calls == 0 && slot.armed(), "  a departure of an earlier connection ends nothing");
    to_b();
    to_a();
    check(got.calls == 1 && u32_of(got) == 21u, "  ... and answered on it");
}

/** @brief A handle whose sink reads again through the same mount whenever it ends. */
struct again_t {
    graph_t* g = nullptr;
    const path_object_t* p = nullptr;
    pending_t* rec = nullptr;
    int calls = 0;
};

void on_again(void* ctx, const pending_outcome_t&) {
    auto* const a = static_cast<again_t*>(ctx);
    // Bounded, so a pass that kept ending what its sinks re-arm fails rather than hangs.
    if (++a->calls < 50) (void)a->g->read(*a->p, *a->rec);
}

void link_down_pass_ends_only_what_it_found() {
    std::printf("a link-down pass ends only the requests pending before it began\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    again_t again{.g = &n.ga, .p = &p};
    pending_t rec{&on_again, &again};
    again.rec = &rec;
    check(n.ga.read(p, rec).has_value(), "  read sent");
    n.a.link_down("net/mem/b");
    check(again.calls == 1, "  the request ended once, and the pass returned");
    check(rec.armed(), "  the request its sink sent again is pending, untouched by that pass");
    check(n.a.origin_link_downs() == 1, "  one end counted");
    (void)rec.cancel();
}

void remove_child_ends_the_request() {
    std::printf("remove_child ends the request; a new link at the same address matches nothing\n");
    graph_t g;
    std::optional<queue_link_t> link;  // before the router, which it must outlive
    fwd_router_t a{g, tr::net::boot_epoch_t{1}};
    link.emplace();
    const transport_t* const first = &*link;
    (void)a.attach_link("net/mem/x", *link);
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t p = path_of(g, "/net/mem/x/sensor/temp");
    check(g.read(p, slot).has_value() && link->q_.size() == 1, "  read sent");
    std::string token;
    if (const auto req = tr::wire::decode(link->q_.front()); req && req->children.size() > 2) {
        const auto& src = req->children[2].payload;
        if (src.size() >= tr::wire::kReplyTokenChars)
            token.assign(
                reinterpret_cast<const char*>(src.data() + src.size() - tr::wire::kReplyTokenChars),
                tr::wire::kReplyTokenChars);
    }
    check(a.remove_child("net/mem/x"), "  the link is removed");
    check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
          "  the request ended, TRANSPORT_DOWN");
    check(a.origin_link_downs() == 1, "  the end is counted");
    link.reset();
    link.emplace();
    check(&*link == first, "  the new link sits at the old one's address");
    (void)a.attach_link("net/mem/x", *link);
    a.on_frame("net/mem/x", forged_reply(token, b_value_u32(21)));
    check(got.calls == 1 && a.drop_stats().reply_unmatched == 1,
          "  the late reply matches nothing, counted");
}

void held_chain_replaced_when_stale() {
    std::printf("a held chain is re-taught only by an acknowledged reply whose chain differs\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    n.to_b();
    n.to_a();
    std::array<std::byte, tr::graph::kPathChainCapacity> chain{};
    const std::size_t len = p.chain(chain);
    check(len == 2 * tr::wire::kPathPairRecordBytes, "  the first reply taught a chain");
    const std::uint32_t written = tr::graph::path_object_test_door_t::seq(p);
    check(n.ga.read(p, slot).has_value(), "  read again");
    n.to_b();
    n.to_a();
    check(got.calls == 2 && tr::graph::path_object_test_door_t::seq(p) == written,
          "  the same chain again changes nothing and costs no write");
    // A reply to the next request carries another chain: B's own reply with its PAIR re-spelled.
    check(n.ga.read(p, slot).has_value(), "  read a third time");
    n.to_b();
    const auto at_b = n.gb.vertex_slot(n.temp);
    std::vector<std::byte> reply = n.take_reply();
    if (at_b) {
        std::array<std::byte, tr::wire::kPathPairRecordBytes> was{};
        std::array<std::byte, tr::wire::kPathPairRecordBytes> moved{};
        tr::wire::path_pair_store(
            was, tr::wire::path_pair_t{.index = at_b->index, .generation = at_b->generation});
        tr::wire::path_pair_store(moved, tr::wire::path_pair_t{.index = 9, .generation = 9});
        const auto at = std::search(reply.begin(), reply.end(), was.begin(), was.end());
        if (at != reply.end()) std::copy(moved.begin(), moved.end(), at);
    }
    n.a.on_frame("net/mem/b", reply);
    check(got.calls == 3 && !got.error, "  the reply matched");
    std::array<std::byte, tr::graph::kPathChainCapacity> now{};
    const std::size_t now_len = p.chain(now);
    const auto e1 = tr::wire::path_pair_at(std::span<const std::byte>(now).first(now_len),
                                           tr::wire::kPathPairRecordBytes);
    check(now_len == 2 * tr::wire::kPathPairRecordBytes && e1 && e1->index == 9 &&
              tr::graph::path_object_test_door_t::seq(p) != written,
          "  a different chain replaces the held one");
    // An error reply teaches nothing.
    const std::uint32_t before = tr::graph::path_object_test_door_t::seq(p);
    check(n.ga.read(p, slot).has_value(), "  read a fourth time");
    n.to_b();
    n.b_to_a.q_.clear();
    const std::string token4 = last_token(n);  // the view below must not outlive it
    const std::array<std::string_view, 1> segs4{token4};
    n.a.on_frame("net/mem/b",
                 tr::testing::b_fwd_reply(b_path(segs4), tr::testing::b_error(0x0020), {}));
    std::array<std::byte, tr::graph::kPathChainCapacity> after{};
    const std::size_t after_len = p.chain(after);
    check(got.calls == 4 && got.error == status_t::NOT_FOUND,
          "  the ERROR reply matched and ended the request");
    check(after_len == now_len &&
              std::ranges::equal(std::span(after).first(after_len), std::span(now).first(now_len)),
          "  ... and taught nothing: the held chain is unchanged");
}

void string_form_error() {
    std::printf("an ERROR may name its tr:: identity instead of its code (RFC-0002 §B/§C)\n");
    const auto name_error = [](std::string_view path) {
        std::vector<std::byte> name;
        tr::wire::emit_name(name, path);
        std::vector<std::byte> out;
        tr::wire::emit_tlv(out, type_t::ERROR, opt_t{.pl = true}, name);
        return out;
    };
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    n.to_b();
    n.b_to_a.q_.clear();
    n.a.on_frame("net/mem/b", forged_reply(last_token(n), name_error("tr::path::not_found")));
    check(got.calls == 1 && got.error == status_t::NOT_FOUND,
          "  NAME tr::path::not_found reads as the code 0x0020 does");
    check(n.ga.read(p, slot).has_value(), "  read again");
    n.to_b();
    n.b_to_a.q_.clear();
    n.a.on_frame("net/mem/b", forged_reply(last_token(n), name_error("tr::vendor::odd")));
    check(got.calls == 2 && got.error == status_t::INVALID_PATH,
          "  a name outside the registry reads as an unknown code does");
    check(n.unmatched() == 0, "  neither was dropped");
}

void chain_with_a_token_is_not_learned() {
    std::printf("a reply whose reverse child names a reply token teaches nothing\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    n.to_b();
    std::vector<std::byte> reply = n.take_reply();
    // B's reverse child re-spelled as a NAME that is a reply token, as a confused responder
    // might seed it from the request's `src`.
    const auto dec = tr::wire::decode(reply);
    const std::string token = last_token(n);
    std::vector<std::byte> rev;
    (void)tr::wire::emit_path_segment(rev, token);
    const std::array<std::string_view, 1> segs{token};
    n.a.on_frame("net/mem/b", tr::testing::b_fwd_reply(b_path(segs), b_value_u32(21), rev));
    std::array<std::byte, tr::graph::kPathChainCapacity> chain{};
    check(got.calls == 1 && p.chain(chain) == 0, "  the reply is answered, and no chain is held");
    (void)dec;
}

/** @brief The door-arm seam's body: the link's connection is replaced, and its departure
 *         reported, between the door's read of it and the record's arming. */
struct reconnect_at_arm_t {
    static inline epoch_link_t* link = nullptr;
    static void run() noexcept {
        tr::detail::door_arm_hook_t::hook = nullptr;
        (void)link->reconnect(/*told=*/true);
    }
};

void armed_across_a_reconnect() {
    std::printf("a request armed across a reconnect ends at once, TRANSPORT_DOWN\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        graph_t ga;
        fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
        epoch_link_t a_to_b;
        (void)a.attach_link("net/mem/b", a_to_b);
        const path_object_t p = path_of(ga, "/net/mem/b/sensor/temp");
        got_t got;
        pending_t slot{&on_got, &got};
        reconnect_at_arm_t::link = &a_to_b;
        tr::detail::door_arm_hook_t::hook = reconnect_at_arm_t::run;
        (void)ga.read(p, slot);
        tr::detail::door_arm_hook_t::hook = nullptr;
        check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
              "  the request ended: its connection departed before it was armed");
        check(a.origin_link_downs() == 1, "  the end is counted");
        got_t again;
        pending_t next{&on_got, &again};
        check(ga.read(p, next).has_value() && next.armed(),
              "  the slot is free again: the next request is armed");
        (void)next.cancel();
    }
}

/** @brief A seam body that runs @ref fn once, then disarms itself. */
template <class Tag>
struct once_t {
    static inline std::function<void()> fn;
    static inline int fired = 0;
    static void run() noexcept {
        Tag::hook = nullptr;
        ++fired;
        fn();
    }
    static void arm(std::function<void()> f) {
        fn = std::move(f);
        fired = 0;
        Tag::hook = run;
    }
};
using at_arm_t = once_t<tr::detail::door_arm_hook_t>;
using while_held_t = once_t<tr::detail::pending_held_hook_t>;

void link_down_at_arm() {
    std::printf("a request armed while its link, one with no epoch, goes down ends at once\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        pair_t n;
        const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
        got_t got;
        pending_t slot{&on_got, &got};
        at_arm_t::arm([&] { n.a.link_down("net/mem/b"); });
        (void)n.ga.read(p, slot);
        check(at_arm_t::fired == 1, "  the link went down between the hop's read and the arming");
        check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
              "  the request ended, TRANSPORT_DOWN");
        check(n.a_to_b.q_.empty() && n.a.origin_link_downs() == 1,
              "  nothing was sent, and the end is counted");
    }
}

/** @brief A listener whose one slot, `s0`, is held by one session after another: the
 *         directed endpoint outlives the session, and the router routes by the session. */
struct slot_listener_t : transport_t, tr::net::bus_link_t {
    queue_link_t s0;           /**< @brief The slot's endpoint, every session's. */
    std::uint32_t session = 1; /**< @brief The generation of the session holding the slot. */
    session_down_fn_t down_fn = nullptr;
    void* down_ctx = nullptr;
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    tr::net::bus_link_t* bus() override { return this; }
    void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept override {
        down_fn = fn;
        down_ctx = ctx;
    }
    transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return p.valid() && p.index == 0 ? &s0 : nullptr;
    }
    transport_t* peer_link(std::string_view name) override { return name == "s0" ? &s0 : nullptr; }
    tr::net::peer_route_t peer_route(std::string_view name) override {
        return {.link = peer_link(name), .session = tr::net::peer_handle_t{{0, session}}};
    }
    void enumerate_peers(const tr::net::bus_link_t::peer_visitor_t& visit) const override {
        visit("s0");
    }
    [[nodiscard]] std::string_view peer_name(tr::net::peer_handle_t h,
                                             std::span<char>) const override {
        return h.valid() && h.index == 0 ? std::string_view{"s0"} : std::string_view{};
    }
    /** @brief Push @p frame up the receiver as sent by session @p generation of slot 0. */
    void inject(std::uint32_t generation, std::span<const std::byte> frame) {
        peer_rx_.deliver_borrowed(tr::net::peer_handle_t{{0, generation}}, frame);
    }
    /** @brief Session @p generation of slot 0 leaves. */
    void leave(std::uint32_t generation) {
        down_fn(down_ctx, tr::net::peer_handle_t{{0, generation}}, "s0", 0);
    }
};

void reply_only_from_its_request_session() {
    std::printf("on a listener, a reply is accepted only from the session its request used\n");
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{7}};
    slot_listener_t srv;
    queue_link_t b_to_a;
    (void)a.attach_link("net/tcp/srv", srv);
    (void)b.attach_link("net/tcp/a", b_to_a);
    const vertex_handle_t temp =
        gb.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, make_value(b_value_u32(21)));
    got_t got;
    pending_t slot{&on_got, &got};
    check(ga.read(path_of(ga, "/net/tcp/srv/s0/sensor/temp"), slot).has_value(),
          "  the read went through the door");
    check(srv.s0.q_.size() == 1, "  the request went to session 1 of slot s0");
    if (srv.s0.q_.empty()) return;
    b.on_frame("net/tcp/a", srv.s0.q_.front());
    check(b_to_a.q_.size() == 1, "  s0 answered");
    if (b_to_a.q_.empty()) return;
    const std::vector<std::byte> reply = b_to_a.q_.front();
    srv.inject(2, reply);  // a successor session in the same slot
    check(got.calls == 0 && slot.armed(), "  the reply from session 2 is not paired");
    check(a.drop_stats().reply_arrival_dropped == 1, "  the refused reply is counted");
    srv.inject(1, reply);
    check(got.calls == 1 && u32_of(got) == 21u, "  the same reply from session 1 is paired");
    check(a.drop_stats().reply_arrival_dropped == 1, "  and it is not counted as refused");
}

void session_leaves_at_arm() {
    std::printf("a request armed while its session leaves the listener ends at once\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        graph_t ga;
        fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
        slot_listener_t srv;
        (void)a.attach_link("net/tcp/srv", srv);
        got_t got;
        pending_t slot{&on_got, &got};
        at_arm_t::arm([&] { srv.leave(1); });
        (void)ga.read(path_of(ga, "/net/tcp/srv/s0/sensor/temp"), slot);
        check(at_arm_t::fired == 1, "  the session left between the hop's read and the arming");
        check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
              "  the request ended, TRANSPORT_DOWN");
        check(srv.s0.q_.empty() && a.origin_link_downs() == 1,
              "  nothing was sent, and the end is counted");
    }
}

void departure_while_a_reply_reads() {
    std::printf("a departure while a reply reads the record still ends it\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        pair_t n;
        const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
        got_t got;
        pending_t slot{&on_got, &got};
        check(n.ga.write(p, make_value(b_value_u32(8)), slot).has_value(), "  write sent");
        n.to_b();
        // A value answering a WRITE names the request whole and comes back its way, so it is
        // read, and matches nothing: the link goes while it holds the record.
        while_held_t::arm([&] { n.a.link_down("net/mem/b"); });
        n.a.on_frame("net/mem/b", forged_reply(last_token(n), b_value_u32(5)));
        check(while_held_t::fired == 1, "  the link went down while the reply held the record");
        check(got.calls == 1 && got.error == status_t::TRANSPORT_DOWN && !slot.armed(),
              "  the request ended, TRANSPORT_DOWN, when the reply let it go");
        check(n.a.origin_link_downs() == 1 && n.unmatched() == 1,
              "  the end is counted once, the reply as unmatched");
    }
}

void two_departures_at_once() {
    std::printf("two links departing at once end every request on either, once\n");
    if constexpr (tr::graph::kFaultInjection) {
        // One departure runs inside the other's pass: an earlier pass held every record it met.
        pair_t n;
        got_t g1;
        got_t g2;
        pending_t r1{&on_got, &g1};
        pending_t r2{&on_got, &g2};
        (void)n.ga.read(path_of(n.ga, "/net/mem/b/sensor/temp"), r1);
        (void)n.ga.read(path_of(n.ga, "/net/mem/c/sensor/temp"), r2);
        while_held_t::arm([&] { n.a.link_down("net/mem/b"); });
        n.a.link_down("net/mem/c");
        if (while_held_t::fired == 0) n.a.link_down("net/mem/b");
        tr::detail::pending_held_hook_t::hook = nullptr;
        check(g1.calls == 1 && g2.calls == 1 && !r1.armed() && !r2.armed(),
              "  nested: both requests ended, once each");
    }
    int wrong = 0;
    for (int i = 0; i < 200; ++i) {
        pair_t n;
        got_t g1;
        got_t g2;
        pending_t r1{&on_got, &g1};
        pending_t r2{&on_got, &g2};
        (void)n.ga.read(path_of(n.ga, "/net/mem/b/sensor/temp"), r1);
        (void)n.ga.read(path_of(n.ga, "/net/mem/c/sensor/temp"), r2);
        std::atomic<bool> go{false};
        std::thread other([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            n.a.link_down("net/mem/c");
        });
        go.store(true, std::memory_order_release);
        n.a.link_down("net/mem/b");
        other.join();
        wrong += g1.calls != 1 || g2.calls != 1 || r1.armed() || r2.armed();
    }
    check(wrong == 0, "  concurrent: every request ended exactly once");
}

void reply_during_a_departure_pass() {
    std::printf("a reply that lands while another link's departure runs still pairs\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        pair_t n;
        got_t got;
        pending_t slot{&on_got, &got};
        (void)n.ga.read(path_of(n.ga, "/net/mem/b/sensor/temp"), slot);
        n.to_b();
        const std::vector<std::byte> answer = n.take_reply();
        while_held_t::arm([&] { n.a.on_frame("net/mem/b", answer); });
        n.a.link_down("net/mem/c");
        check(while_held_t::fired == 0, "  the pass held no record on another link");
        tr::detail::pending_held_hook_t::hook = nullptr;
        if (got.calls == 0) n.a.on_frame("net/mem/b", answer);
        check(got.calls == 1 && u32_of(got) == 21u && n.unmatched() == 0,
              "  the reply paired, and nothing was dropped");
    }
}

void stale_generation_holds_nothing() {
    std::printf("a reply to the next generation of a slot holds nothing\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        pair_t n;
        got_t got;
        pending_t slot{&on_got, &got};
        (void)n.ga.read(path_of(n.ga, "/net/mem/b/sensor/temp"), slot);
        n.to_b();
        const std::string token = last_token(n);
        const std::vector<std::byte> answer = n.take_reply();
        // The same epoch and slot, the next generation, from the request's own link.
        const std::uint32_t gen =
            token.size() == tr::wire::kReplyTokenChars
                ? static_cast<std::uint32_t>(std::stoul(token.substr(14, 8), nullptr, 16))
                : 0u;
        char next[9];
        (void)std::snprintf(next, sizeof next, "%08x", gen + 1);
        while_held_t::arm([&] { n.a.on_frame("net/mem/b", answer); });
        n.a.on_frame("net/mem/b", forged_reply(token.substr(0, 14) + next, b_value_u32(7)));
        check(while_held_t::fired == 0 && n.unmatched() == 1 && slot.armed() && got.calls == 0,
              "  it claimed nothing: dropped, the request still armed");
        tr::detail::pending_held_hook_t::hook = nullptr;
        if (got.calls == 0) n.a.on_frame("net/mem/b", answer);
        check(got.calls == 1 && u32_of(got) == 21u, "  the real reply pairs");
    }
}

/** @brief A sink that reads again once and has that read answered inside itself. */
struct nested_t {
    pair_t* n = nullptr;
    const path_object_t* p = nullptr;
    pending_t* rec = nullptr;
    int calls = 0;
    bool armed_after_inner = false;
};

void on_nested(void* ctx, const pending_outcome_t&) {
    auto* const s = static_cast<nested_t*>(ctx);
    if (++s->calls != 1) return;
    (void)s->n->ga.read(*s->p, *s->rec);
    s->n->to_b();
    s->n->to_a();  // the inner request ends here, inside this sink
    s->armed_after_inner = s->rec->armed();
}

void nested_end_inside_a_sink() {
    std::printf("an end inside a sink leaves the record armed until the outer sink returns\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    nested_t s{.n = &n, .p = &p};
    pending_t rec{&on_nested, &s};
    s.rec = &rec;
    check(n.ga.read(p, rec).has_value(), "  read sent");
    n.to_b();
    n.to_a();
    check(s.calls == 2, "  both requests ended, the second inside the first's sink");
    check(s.armed_after_inner, "  armed() read true after the inner end, the outer sink running");
    check(!rec.armed(), "  and false once the outer sink returned");
}

void cancel_answer_race() {
    std::printf("exactly once: an answer and a cancel race\n");
    int twice = 0;
    int neither = 0;
    int in_flight = 0;
    for (int i = 0; i < 200; ++i) {
        pair_t n;
        const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
        got_t got;
        pending_t slot{&on_got, &got};
        (void)n.ga.read(p, slot);
        n.to_b();
        const std::vector<std::byte> answer = n.take_reply();
        std::atomic<bool> go{false};
        std::thread reply([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            n.a.on_frame("net/mem/b", answer);
        });
        go.store(true, std::memory_order_release);
        const pending_t::cancel_t c = slot.cancel();  // never waits on the reply's claim
        reply.join();
        // A cancel that marked the record in flight ended it too: the reader runs no sink.
        const int ends = got.calls + (c != pending_t::cancel_t::NOT_ARMED ? 1 : 0);
        twice += ends > 1;
        neither += ends == 0 || slot.armed();
        in_flight += c == pending_t::cancel_t::IN_FLIGHT;
    }
    check(twice == 0 && neither == 0, "  every request ended exactly once");
    std::printf("  (%d of 200 cancels found the reply reading the record)\n", in_flight);
    // A reply that claims the record and then does not match (it came in on another link) puts
    // it back, unless a cancel marked it meanwhile: then it ends there, with no sink.
    int left_armed = 0;
    int sunk = 0;
    for (int i = 0; i < 200; ++i) {
        pair_t n;
        const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
        got_t got;
        pending_t slot{&on_got, &got};
        (void)n.ga.read(p, slot);
        n.to_b();
        const std::vector<std::byte> answer = n.take_reply();
        std::atomic<bool> go{false};
        std::thread reply([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            n.a.on_frame("net/mem/c", answer);
        });
        go.store(true, std::memory_order_release);
        const pending_t::cancel_t c = slot.cancel();
        reply.join();
        left_armed += slot.armed() || c == pending_t::cancel_t::NOT_ARMED;
        sunk += got.calls;
    }
    check(left_armed == 0 && sunk == 0,
          "  a cancel racing a claim that does not match: ended every time, no sink");
}

void cancel_then_destroy() {
    std::printf("the documented protocol: cancel, poll armed(), destroy, with the reply running\n");
    int wrong = 0;
    for (int i = 0; i < 200; ++i) {
        pair_t n;
        const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
        got_t got;
        auto rec = std::make_unique<pending_t>(&on_got, &got);
        (void)n.ga.read(p, *rec);
        n.to_b();
        const std::vector<std::byte> answer = n.take_reply();
        std::atomic<bool> go{false};
        std::thread reply([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            n.a.on_frame("net/mem/b", answer);
        });
        go.store(true, std::memory_order_release);
        const pending_t::cancel_t c = rec->cancel();
        while (rec->armed()) {
        }  // the caller's own wait, outside the library
        rec.reset();  // destroyed while the replying thread may still be running
        reply.join();
        wrong += got.calls + (c != pending_t::cancel_t::NOT_ARMED ? 1 : 0) != 1;
    }
    check(wrong == 0, "  every record ended once, and none was read after it was destroyed");
}

void forged_generation() {
    std::printf("a token whose generation no slot can hold matches nothing and retires nothing\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    n.to_b();
    const std::string token = last_token(n);
    check(token.size() == tr::wire::kReplyTokenChars, "  the request carries a token");
    // The same slot and the generation plus 2^28: the same low bits a slot word keeps.
    const std::uint32_t gen =
        token.size() == tr::wire::kReplyTokenChars
            ? static_cast<std::uint32_t>(std::stoul(token.substr(14, 8), nullptr, 16))
            : 0u;
    char alias[9];
    (void)std::snprintf(alias, sizeof alias, "%08x", gen + 0x1000'0000u);
    const std::string forged = token.substr(0, 14) + alias;
    const std::vector<std::byte> value = b_value_u32(7);
    for (int i = 0; i < 8; ++i) n.a.on_frame("net/mem/b", forged_reply(forged, value));
    check(got.calls == 0 && slot.armed() && n.unmatched() == 8,
          "  eight aliased replies: none matched, the request still armed");
    n.to_a();
    check(got.calls == 1 && u32_of(got) == 21u, "  the real reply still matches");
    constexpr std::size_t kSlots =
        tr::graph::config_t::kPendingSlots * tr::graph::config_t::kPendingChunks;
    std::vector<got_t> gots(kSlots);
    std::deque<pending_t> more;
    int refused = 0;
    for (std::size_t i = 0; i < kSlots; ++i) {
        more.emplace_back(&on_got, &gots[i]);
        refused += !n.ga.read(p, more.back()).has_value();
    }
    check(refused == 0, "  and every slot of the index still takes a request");
    for (pending_t& m : more) (void)m.cancel();
}

void wrapped_generation() {
    std::printf("a generation wraps: the reused slot matches its new request, not a stale reply\n");
    pair_t n;
    tr::net::fwd_router_test_door_t::seed_generations(n.a, 0x0FFF'FFFFu);
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t old_got;
    pending_t old_rec{&on_got, &old_got};
    check(n.ga.read(p, old_rec).has_value(), "  read sent at the last generation");
    n.to_b();
    check(last_token(n).ends_with("0fffffff"), "  its token spells generation 0x0fffffff");
    const std::vector<std::byte> stale = n.take_reply();
    check(old_rec.cancel() == pending_t::cancel_t::CANCELLED, "  cancelled before its reply");
    got_t got;
    pending_t rec{&on_got, &got};
    check(n.ga.read(p, rec).has_value(), "  the slot is reused");
    n.to_b();
    check(last_token(n).ends_with("00000000"), "  ... at generation 0: it wrapped");
    n.a.on_frame("net/mem/b", stale);
    check(got.calls == 0 && old_got.calls == 0 && rec.armed() && n.unmatched() == 1,
          "  the pre-wrap reply on the same connection matches nothing");
    n.to_a();
    check(got.calls == 1 && u32_of(got) == 21u, "  the new request's own reply matches");
}

void index_full() {
    std::printf("a full pending index refuses by value, before anything is sent\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    constexpr std::size_t kSlots =
        tr::graph::config_t::kPendingSlots * tr::graph::config_t::kPendingChunks;
    std::vector<got_t> gots(kSlots + 1);
    std::deque<pending_t> slots;
    for (std::size_t i = 0; i < kSlots + 1; ++i) slots.emplace_back(&on_got, &gots[i]);
    for (std::size_t i = 0; i < kSlots; ++i) (void)n.ga.read(p, slots[i]);
    check(n.a_to_b.q_.size() == kSlots, "  every slot's request went out");
    check(n.ga.read(p, slots[kSlots]).error() == status_t::BACKPRESSURE && !slots[kSlots].armed(),
          "  one more is refused BACKPRESSURE, nothing armed");
    check(n.a_to_b.q_.size() == kSlots, "  ... and nothing sent");
    n.to_b();
    n.to_a();
    int answered = 0;
    for (std::size_t i = 0; i < kSlots; ++i) answered += gots[i].calls;
    check(answered == static_cast<int>(kSlots), "  every one was answered");
    check(n.ga.read(p, slots[kSlots]).has_value(), "  a freed slot takes the next request");
}

void reserved_token_names() {
    std::printf("minting a `~o` name is refused\n");
    graph_t g;
    check(!path_t::parse("/dev/~oabc").has_value(), "  a path segment");
    check(!g.make_path("/~o00000001000000000001").has_value(), "  a path object");
    check(!g.try_register_vertex(path_t("/dev"), role_t::STORED_VALUE).has_value() ||
              !path_t::parse("/dev/~o1").has_value(),
          "  a vertex name");
    check(!tr::graph::valid_segment("~opeer") && !tr::net::valid_lasting_name("~opeer"),
          "  a segment, and so a lasting name");
    check(tr::graph::valid_segment("a~o") && path_t::parse("/dev/a~o").has_value(),
          "  only the prefix is reserved");
}

void local_target() {
    std::printf("a local target answers at once and arms nothing\n");
    pair_t n;
    (void)n.ga.write(n.probe, make_value(b_value_u32(7)));
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t p = path_of(n.ga, "/probe");
    const auto r = n.ga.read(p, slot);
    check(r.has_value() && r->has_value(), "  the value, not a pending request");
    const auto w = n.ga.write(p, make_value(b_value_u32(8)), slot);
    check(w.has_value() && !*w && stored_u32(n.ga, n.probe) == 8u, "  the write applied here");
    check(got.calls == 0 && !slot.armed() && n.a_to_b.q_.empty(), "  unarmed, nothing on the wire");
}

void door_acl() {
    std::printf("the door's :acl gates a caller that is not the local owner\n");
    pair_t n;
    n.ga.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                  {&tr::testing::caller_is_subject_into, nullptr});
    const std::string_view admin = "admin";
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::as_bytes(std::span<const char>(admin.data(), admin.size())),
        .access_mask = tr::graph::kAceRights,
        .expires_ns = 0,
    };
    const auto acl = tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
    check(n.ga.write(path_t("/net/mem/b:acl"), make_value(acl)).has_value(),
          "  the owner set the door's :acl");
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    check(n.ga.write(p, make_value(b_value_u32(5)), "guest").error() == status_t::PERMISSION_DENIED,
          "  a guest is refused at the door");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot, "guest").error() == status_t::PERMISSION_DENIED && !slot.armed(),
          "  ... for a read too, with nothing armed");
    check(n.a_to_b.q_.empty(), "  nothing sent for the guest");
    check(n.ga.write(p, make_value(b_value_u32(6)), "admin").has_value(), "  admin passes");
    n.to_b();
    check(stored_u32(n.gb, n.temp) == 6u, "  ... and B applied it");
}

/**
 * @brief The INTERIM a synchronous read through a door answers until #1946's second slice gives
 *        it a waiter: NOT_FOUND, and nothing sent.
 */
void sync_read_interim() {
    std::printf("INTERIM until the waiter slice: a synchronous read through a door is NOT_FOUND\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    check(n.ga.read(p).error() == status_t::NOT_FOUND, "  NOT_FOUND, though B holds the value");
    check(n.a_to_b.q_.empty(), "  nothing sent");
}

/** @brief A bus link whose peer table is @c "alice" and @c "bob", and which counts broadcasts. */
struct bus_double_t : transport_t, tr::net::bus_link_t {
    queue_link_t alice;         /**< @brief The first peer's directed endpoint. */
    queue_link_t bob;           /**< @brief The second peer's directed endpoint. */
    std::size_t broadcasts = 0; /**< @brief Frames sent on the bus endpoint itself. */
    bool alice_here = true;     /**< @brief Whether @c alice is a current peer. */
    /** @brief @c alice leaves right after the next lookup finds her: the door's check sees her,
     *         the forward hop that follows does not. */
    bool alice_leaves = false;
    void send(std::span<const std::byte>) override { ++broadcasts; }
    void send(std::span<const std::span<const std::byte>>) override { ++broadcasts; }
    tr::net::bus_link_t* bus() override { return this; }
    transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    transport_t* peer_link(std::string_view name) override {
        if (name == "bob") return &bob;
        if (name != "alice" || !alice_here) return nullptr;
        alice_here = !alice_leaves;
        return &alice;
    }
    void enumerate_peers(const tr::net::bus_link_t::peer_visitor_t& visit) const override {
        visit("alice");
        visit("bob");
    }
    /** @brief Deliver @p f as the bus would, from the peer at @p index (0 alice, 1 bob). */
    void from(std::uint32_t index, std::span<const std::byte> f) {
        peer_rx_.deliver_borrowed(tr::net::peer_handle_t{index, 1}, f);
    }
    [[nodiscard]] std::string_view peer_name(tr::net::peer_handle_t peer,
                                             std::span<char>) const override {
        if (!peer.valid()) return {};
        return peer.index == 0   ? std::string_view{"alice"}
               : peer.index == 1 ? std::string_view{"bob"}
                                 : std::string_view{};
    }
};

/**
 * @brief A request through a bus door whose residual names no peer (the bus's own NAME,
 *        RFC-0020) is refused to the caller with INVALID_PATH: never sent, never left armed.
 */
void bus_own_name() {
    std::printf("bus door: a residual that names no peer is refused, nothing armed\n");
    graph_t g;
    fwd_router_t r{g, tr::net::boot_epoch_t{1}};
    bus_double_t bus;
    (void)r.attach_link("net/ws/srv", bus);
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t own = path_of(g, "/net/ws/srv/sensor/temp");
    check(g.read(own, slot).error() == status_t::INVALID_PATH && !slot.armed(),
          "  an async read is refused, with nothing armed");
    check(g.write(own, make_value(b_value_u32(1))).error() == status_t::INVALID_PATH,
          "  a sync write is refused too");
    check(bus.broadcasts == 0 && bus.alice.q_.empty(), "  nothing sent, nothing broadcast");
    check(r.drop_stats().door_refused == 2, "  each refusal is counted");
    check(g.read(path_of(g, "/net/ws/srv/alice/sensor/temp"), slot).has_value() && slot.armed(),
          "  a peer name below the same bus still goes through the door");
    check(bus.alice.q_.size() == 1 && bus.broadcasts == 0, "  ... directed to that peer");
    check(r.drop_stats().door_refused == 2, "  ... and counts no refusal");
}

/** @brief A reply from the wrong peer behind the right bus door is dropped (RFC-0030 §9.2). */
void bus_wrong_peer() {
    std::printf("bus door: a reply is accepted only from the peer its request went to\n");
    graph_t g;
    fwd_router_t r{g, tr::net::boot_epoch_t{1}};
    bus_double_t bus;
    (void)r.attach_link("net/ws/srv", bus);
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t p = path_of(g, "/net/ws/srv/alice/sensor/temp");
    check(g.read(p, slot).has_value() && bus.alice.q_.size() == 1, "  the read went to alice");
    const auto req = tr::wire::decode(bus.alice.q_.front());
    check(req && req->children.size() > 2, "  ... as one request");
    if (!req) return;
    const std::vector<std::byte> dst = tr::wire::encode(req->children[2]);
    const auto value = b_value_u32(3);
    const std::vector<std::byte> answer = tr::testing::b_fwd_reply(dst, value);
    // The frames arrive as the bus delivers them, each from its own peer.
    bus.from(1, answer);
    check(slot.armed() && got.calls == 0 && r.drop_stats().reply_arrival_dropped == 1 &&
              r.drop_stats().reply_unmatched == 0,
          "  bob's reply to alice's request: dropped, counted as an arrival drop");
    bus.from(0, answer);
    check(got.calls == 1 && u32_of(got) == 3u && !slot.armed(), "  alice's reply matches");
}

/** @brief The most draws this backend hands out before it refuses. */
struct budget_backend_t : tr::mem::mem_backend_t {
    int left;
    explicit budget_backend_t(int n) : mem_backend_t("budget"), left(n) {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (left <= 0) return nullptr;
        --left;
        return ::operator new(bytes, std::align_val_t(align), std::nothrow);
    }
    void release(void* p, std::size_t, std::size_t align) noexcept override {
        ::operator delete(p, std::align_val_t(align));
    }
};

/**
 * @brief A bus peer that leaves between the door's check and the send: this node's own forward
 *        hop refuses the request, and the refusal ends the record with its status and no frame,
 *        even when the egress would refuse one (#3696): never left armed, counted.
 */
void bus_peer_leaves() {
    std::printf("bus door: the peer leaves between the check and the send, the caller is told\n");
    graph_t g;
    budget_backend_t egress{1};  // the request's own segment, and nothing more
    fwd_router_t r{g, tr::net::boot_epoch_t{1}, {.egress = &egress}};
    bus_double_t bus;
    (void)r.attach_link("net/ws/srv", bus);
    bus.alice_leaves = true;
    got_t got;
    pending_t slot{&on_got, &got};
    check(g.read(path_of(g, "/net/ws/srv/alice/sensor/temp"), slot).has_value(),
          "  the door saw the peer and sent the read");
    check(bus.alice.q_.empty() && bus.broadcasts == 0, "  ... which the forward hop refused");
    check(got.calls == 1 && got.error == status_t::INVALID_PATH,
          "  the record ended with the refusal");
    check(!slot.armed(), "  ... and is disarmed, with an egress that had nothing left");
    check(r.drop_stats().door_refused == 1, "  the hop's refusal is counted");
}

void refusals() {
    std::printf("refusals\n");
    pair_t n;
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    check(n.ga.write(p, tr::view::rope_t{}, slot).error() == status_t::TYPE_MISMATCH,
          "  a WRITE with no value");
    const path_t via_mount("/net/mem/b/x");
    got_t g2;
    pending_t bad{&on_got, &g2, &via_mount};
    check(n.ga.read(p, bad).error() == status_t::INVALID_PATH, "  reply_to through a mount");
    check(n.ga.read(path_of(n.ga, "/nowhere/x"), slot).error() == status_t::NOT_FOUND &&
              n.ga.write(path_of(n.ga, "/nowhere/x"), make_value(b_value_u32(1))).error() ==
                  status_t::NOT_FOUND,
          "  a path that crosses no door is the local miss");
    check(!slot.armed() && !bad.armed() && n.a_to_b.q_.empty(), "  nothing armed, nothing sent");
    check(n.ga.read(p, slot).has_value(), "  first read");
    check(n.ga.read(p, slot).error() == status_t::BACKPRESSURE, "  an armed handle is refused");
    check(n.a_to_b.q_.size() == 1, "  only the first went out");
}

}  // namespace

int main() {
    std::printf(
        "#1944 / #1946 — a host-API request below a connection vertex reaches the remote, and "
        "its reply is a remote write matched to it\n\n");
    remote_write();
    remote_read();
    held_chain_replaced_when_stale();
    string_form_error();
    chain_with_a_token_is_not_learned();
    write_then_read_back();
    remote_append();
    delivery_overtakes_ack();
    remote_unsubscribe_by_identity();
    reordered_replies();
    unmatched_replies();
    cancelled_and_late();
    link_down_pass_ends_only_what_it_found();
    remove_child_ends_the_request();
    reconnect_ends_the_request();
    armed_across_a_reconnect();
    link_down_at_arm();
    departure_while_a_reply_reads();
    two_departures_at_once();
    reply_during_a_departure_pass();
    stale_generation_holds_nothing();
    nested_end_inside_a_sink();
    cancel_answer_race();
    cancel_then_destroy();
    forged_generation();
    wrapped_generation();
    index_full();
    reserved_token_names();
    local_target();
    door_acl();
    refusals();
    sync_read_interim();
    // A build with the bus module closed has no bus link to address by its own NAME.
    if constexpr (tr::net::kBusLinks) {
        bus_own_name();
        bus_wrong_peer();
        bus_peer_leaves();
        reply_only_from_its_request_session();
        session_leaves_at_arm();
    }
    return tr::testing::summary("graph_door");
}
