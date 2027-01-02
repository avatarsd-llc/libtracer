/**
 * @file
 * @brief #1944 — a host-API read or write below a connection vertex reaches the remote
 *        (RFC-0030 §6): the graph's own `read` / `write` through a path object, with no wire
 *        bytes built by the caller, no fake inbound link and no shadow vertex.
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
 *     the synchronous write asks for no reply, so B sends nothing back;
 *   - a read below the door goes to B: the asynchronous form pairs B's answer to the caller's
 *     pending handle, and reads back what the write put there; the synchronous form sends
 *     nothing and answers `NOT_FOUND`;
 *   - B sees `src` = the origin's generated route and nothing else: the origin is not a hop,
 *     so no inbound mount is prepended and no made-up child name rides the frame;
 *   - a `:subscribers[]` append through the door, its entry identity and a clear by identity;
 *   - two outstanding requests answered in REVERSE order each get their own answer;
 *   - `cancel` (the caller's deadline) disarms the handle, and the late reply falls to the
 *     `on_reply` sink instead;
 *   - a local target answers at once and arms nothing;
 *   - the door's `:acl` gates a caller that is not the local owner;
 *   - the refusals.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_borrowed.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "peer_link_by_name.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::field_path_t;
using tr::graph::graph_t;
using tr::graph::path_object_t;
using tr::graph::path_t;
using tr::graph::pending_t;
using tr::graph::reply_kind_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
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
    /** @brief Report the link's connection down, as a transport does when it drops. */
    void down() const { notify_down(); }
    /** @brief The connection this link is in: a link whose connections follow one another. */
    [[nodiscard]] tr::net::peer_handle_t link_epoch() const noexcept override { return epoch; }
    tr::net::peer_handle_t epoch{}; /**< @brief Not valid: a link with no epoch, by default. */
    void send(std::span<const std::byte> frame) override {
        q_.emplace_back(frame.begin(), frame.end());
        spans_.clear();
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte> flat;
        spans_.assign(iov.begin(), iov.end());
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        q_.push_back(std::move(flat));
    }
    std::deque<std::vector<std::byte>> q_; /**< @brief Frames sent and not yet delivered. */
    /** @brief The spans the last gathered send was handed, as handed (their addresses). */
    std::vector<std::span<const std::byte>> spans_;
};

/** @brief An opaque `VALUE` TLV whose body is @p n bytes of a counting pattern. */
std::vector<std::byte> b_value_n(std::size_t n) {
    std::vector<std::byte> raw(n);
    for (std::size_t i = 0; i < n; ++i) raw[i] = static_cast<std::byte>(i * 7u);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief A heap-backed source that counts the draws it serves and their bytes. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : block_source_t("test_counting") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (refuse) return nullptr;
        ++draws;
        drawn += bytes;
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }
    bool refuse = false;   /**< @brief Refuse every draw (exhaustion). */
    int draws = 0;         /**< @brief Draws served. */
    std::size_t drawn = 0; /**< @brief Bytes those draws asked for. */
};

/** @brief What a record's sink saw: how many replies, and the last one's bytes and tree. */
struct got_t {
    int calls = 0;
    /** @brief The reply's bytes — owned here, since the decoded tree borrows from them. */
    std::vector<std::byte> bytes;
    std::optional<tr::wire::tlv_t> reply; /**< @brief Decoded over @ref bytes. */
};

/** @brief The record sink: copy the reply out of the rope, then decode the copy. */
void on_got(void* ctx, const tr::view::rope_t& reply) {
    auto* g = static_cast<got_t*>(ctx);
    ++g->calls;
    const tr::view::view_t m = reply.materialize();
    g->bytes.assign(m.bytes().begin(), m.bytes().end());
    g->reply.reset();
    if (auto d = tr::wire::decode(g->bytes)) g->reply = std::move(*d);
}

/** @brief The reply's `kind` (child 3), or 0xFF when there is none. */
std::uint8_t kind_of(const got_t& g) {
    if (!g.reply || g.reply->children.size() < 4) return 0xFF;
    return tr::detail::load_le<std::uint8_t>(g.reply->children[3].payload);
}

/** @brief The reply's `u32` result payload (child 4), if it carries one. */
std::optional<std::uint32_t> u32_of(const got_t& g) {
    if (!g.reply || g.reply->children.size() < 5) return std::nullopt;
    const auto& p = g.reply->children[4];
    if (p.type != type_t::VALUE || p.payload.size() != 4) return std::nullopt;
    return tr::detail::load_le<std::uint32_t>(p.payload);
}

/** @brief The error code an `ERROR` reply carries in its `STATUS{ ERROR{ VALUE u16 } }`. */
std::optional<std::uint16_t> err_of(const got_t& g) {
    if (kind_of(g) != static_cast<std::uint8_t>(reply_kind_t::ERROR) ||
        g.reply->children.size() < 5)
        return std::nullopt;
    const auto& st = g.reply->children[4];
    if (st.children.empty() || st.children[0].children.empty()) return std::nullopt;
    const auto& v = st.children[0].children[0].payload;
    if (v.size() != 2) return std::nullopt;
    return tr::detail::load_le<std::uint16_t>(v);
}

/** @brief The `u32` a vertex holds, if any. */
std::optional<std::uint32_t> stored_u32(const graph_t& g, vertex_handle_t v) {
    const auto ref = g.read(v);
    if (!ref || !*ref || (*ref)->link_count() != 1) return std::nullopt;
    const auto tlv = tr::wire::decode((*ref)->only());
    if (!tlv || tlv->payload.size() != 4) return std::nullopt;
    return tr::detail::load_le<std::uint32_t>(tlv->payload);
}

/** @brief A and B, each with one stored vertex, joined by two queues. */
struct pair_t {
    counting_source_t a_egress_src;                   /**< @brief Counts A's egress draws. */
    tr::mem::source_backend_t a_egress{a_egress_src}; /**< @brief A's egress plane. */
    counting_source_t a_rx;                           /**< @brief Counts A's rx draws. */
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga, {.rx = &a_rx, .egress = &a_egress}};
    fwd_router_t b{gb};
    queue_link_t a_to_b;  // A's child: what A sends toward B
    queue_link_t b_to_a;  // B's child: what B sends toward A
    vertex_handle_t temp = gb.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    vertex_handle_t hum = gb.register_vertex(*path_t::parse("/sensor/hum"), role_t::STORED_VALUE);
    vertex_handle_t probe = ga.register_vertex(*path_t::parse("/probe"), role_t::STORED_VALUE);
    int stray = 0;              /**< @brief Replies that reached A's `on_reply` sink. */
    std::vector<std::byte> src; /**< @brief The `src` B saw on the last request. */

    pair_t() {
        (void)a.attach_link("net/mem/b", a_to_b);
        (void)b.attach_link("net/mem/a", b_to_a);
        (void)gb.write(temp, make_value(b_value_u32(21)));
        (void)gb.write(hum, make_value(b_value_u32(55)));
        a.on_reply([](void* c, const tr::view::rope_t&) { ++static_cast<pair_t*>(c)->stray; },
                   this);
    }
    /** @brief Deliver A's queued frames to B, noting each one's `src` on the way. */
    void to_b() {
        while (!a_to_b.q_.empty()) {
            auto f = std::move(a_to_b.q_.front());
            a_to_b.q_.pop_front();
            if (const auto dec = tr::wire::decode(f); dec && dec->children.size() > 2)
                src = tr::wire::encode(dec->children[2]);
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
};

/** @brief A path object @p g makes for @p text (the test's paths are all valid). */
path_object_t path_of(graph_t& g, std::string_view text) { return std::move(*g.make_path(text)); }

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
    // The string form walks into the door the same way.
    check(n.ga.write(path_t("/net/mem/b/sensor/hum"), make_value(b_value_u32(66))).has_value(),
          "  the string form was sent");
    n.to_b();
    check(stored_u32(n.gb, n.hum) == 66u && !n.ga.find(path_t("/net/mem/b/sensor/hum").key()),
          "  ... applied at B, nothing made at A");
}

void remote_read() {
    std::printf("READ below the door: B answers into the pending handle\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    const auto r = n.ga.read(p, slot);
    check(r.has_value() && !r->has_value(), "  the asynchronous read went through the door");
    check(slot.armed(), "  handle armed while the request is outstanding");
    n.to_b();
    // B's src is exactly the origin's ONE generated record: the origin is no hop, so no
    // inbound mount was prepended and no made-up child name rides the frame.
    const auto src = tr::wire::decode(n.src);
    check(src && src->type == type_t::PATH && src->payload.size() == 12 &&
              src->payload[0] == std::byte{11} && src->payload[1] == std::byte{'~'} &&
              src->payload[2] == std::byte{'o'},
          "  src = the generated one-record `~o…` route, nothing else");
    n.to_a();
    check(got.calls == 1, "  handle sink ran once");
    check(kind_of(got) == static_cast<std::uint8_t>(reply_kind_t::RESULT), "  kind = RESULT");
    check(u32_of(got) == 21u, "  the stored value came back");
    check(!slot.armed(), "  handle disarmed by its reply");
    check(n.stray == 0, "  on_reply sink untouched");
    check(!n.ga.find(p.key()), "  no local vertex below the door");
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
    check(ack.calls == 1 && kind_of(ack) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "  RESULT into the handle");
    got_t got;
    pending_t rs{&on_got, &got};
    check(n.ga.read(p, rs).has_value(), "  read sent");
    n.to_b();
    n.to_a();
    check(u32_of(got) == 77u, "  the read answers what the write put at B");
    check(!n.ga.find(p.key()), "  and A still has no vertex below the door");
}

void remote_append() {
    std::printf("append (`:subscribers[]`): binds at B, deliveries reach reply_to\n");
    pair_t n;
    const path_t reply_to("/probe");
    got_t got;
    pending_t slot{&on_got, &got, &reply_to};
    const auto sub = b_subscriber({});
    // The append selector; a field path's step names are views into the path that holds it.
    const path_t append("/x:subscribers[]");
    const auto w =
        n.ga.write(path_of(n.ga, "/net/mem/b/sensor/temp"), append.field(), make_value(sub), slot);
    check(w.has_value() && *w, "  append sent");
    n.to_b();
    n.to_a();
    check(got.calls == 1 && kind_of(got) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "  RESULT into the handle");
    check(n.stray == 0, "  on_reply sink untouched");
    // The subscription is live: a write at B is delivered home to A's /probe.
    (void)n.gb.write(n.temp, make_value(b_value_u32(31)));
    n.to_a();
    check(stored_u32(n.ga, n.probe) == 31u, "  a write at B lands on A's /probe");
}

/** @brief An append's RESULT: its entry identity, one 8-byte VALUE (RFC-0030 §9.7). */
std::optional<tr::wire::pair_t> identity_of(const got_t& g) {
    if (!g.reply || g.reply->children.size() < 5) return std::nullopt;
    const auto& p = g.reply->children[4];
    if (p.type != type_t::VALUE || p.payload.size() != tr::wire::kPairBytes) return std::nullopt;
    return tr::wire::pair_load_le(p.payload);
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
    check(id && id->generation != 0, "  the RESULT is the entry's slot and generation");
    // The same append again, as a requester whose first reply was lost would send it.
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
    // Removal by identity, one round trip. A stale generation first: not_found, nothing goes.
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
    check(kind_of(refused) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "  a stale generation is refused");
    path_t exact = *entry;
    check(exact.set_generation(id->generation), "  the exact identity");
    got_t cleared;
    pending_t s3{&on_got, &cleared};
    check(n.ga.write(temp, exact.field(), make_value(clear), s3).has_value(), "  clear sent");
    n.to_b();
    n.to_a();
    check(kind_of(cleared) == static_cast<std::uint8_t>(reply_kind_t::RESULT), "  cleared");
    (void)n.gb.write(n.temp, make_value(b_value_u32(42)));
    check(n.b_to_a.q_.empty(), "  nothing delivers once it is gone");
    check(!path_t("/net/mem/b/sensor/temp").set_generation(1),
          "  a path with no [N] step takes no generation");
}

void reordered_replies() {
    std::printf("two outstanding READs answered in reverse order\n");
    pair_t n;
    got_t g1;
    got_t g2;
    pending_t s1{&on_got, &g1};
    pending_t s2{&on_got, &g2};
    check(n.ga.read(path_of(n.ga, "/net/mem/b/sensor/temp"), s1).has_value() &&
              n.ga.read(path_of(n.ga, "/net/mem/b/sensor/hum"), s2).has_value(),
          "  both sent");
    n.to_b();
    n.to_a(/*reversed=*/true);
    check(g1.calls == 1 && u32_of(g1) == 21u, "  first handle got temp");
    check(g2.calls == 1 && u32_of(g2) == 55u, "  second handle got hum");
}

void cancelled() {
    std::printf("cancel (the caller's deadline): the late reply goes to on_reply\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    got_t got;
    pending_t slot{&on_got, &got};
    check(n.ga.read(p, slot).has_value(), "  read sent");
    check(slot.cancel(), "  cancel disarmed an armed handle");
    check(!slot.cancel(), "  a second cancel finds nothing");
    n.to_b();
    n.to_a();
    check(got.calls == 0, "  handle sink did not run");
    check(n.stray == 1, "  the reply fell to on_reply");
    {
        got_t g2;
        pending_t scoped{&on_got, &g2};
        check(n.ga.read(p, scoped).has_value(), "  scoped read sent");
    }  // destroyed armed ⇒ cancelled
    n.to_b();
    n.to_a();
    check(n.stray == 2, "  a destroyed handle's reply fell to on_reply");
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
 * @brief The INTERIM a synchronous read through a door answers until #1946 (AWAIT/REPLY
 *        retire) gives it a waiter: NOT_FOUND, and nothing sent.
 *
 * Pinned so that #1946 has to flip this test on purpose: once a synchronous read can wait
 * for the remote's answer, it returns the remote's value here instead.
 */
void sync_read_interim() {
    std::printf("INTERIM until #1946: a synchronous read through a door answers NOT_FOUND\n");
    pair_t n;
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    check(n.ga.read(p).error() == status_t::NOT_FOUND, "  NOT_FOUND, though B holds the value");
    check(n.a_to_b.q_.empty(), "  nothing sent");
}

/** @brief A bus link whose peer table is one name, @c "alice", and which counts broadcasts. */
struct bus_double_t : transport_t, tr::net::bus_link_t {
    queue_link_t alice;         /**< @brief The one peer's directed endpoint. */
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
        if (name != "alice" || !alice_here) return nullptr;
        alice_here = !alice_leaves;
        return &alice;
    }
    void enumerate_peers(const tr::net::bus_link_t::peer_visitor_t& visit) const override {
        visit("alice");
    }
    [[nodiscard]] std::string_view peer_name(tr::net::peer_handle_t peer,
                                             std::span<char>) const override {
        return peer.valid() && peer.index == 0 ? std::string_view{"alice"} : std::string_view{};
    }
};

/**
 * @brief A request through a bus door whose residual names no peer (the bus's own NAME,
 *        RFC-0020) is refused to the caller with INVALID_PATH: never sent, never left armed.
 */
void bus_own_name() {
    std::printf("bus door: a residual that names no peer is refused, nothing armed\n");
    graph_t g;
    fwd_router_t r{g};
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

/**
 * @brief A bus peer that leaves between the door's check and the send: the forward hop's
 *        refusal comes back to the door's own reply token, answers the pending record with
 *        the error and disarms it, so the record is never left armed.
 */
void bus_peer_leaves() {
    std::printf("bus door: the peer leaves between the check and the send, the caller is told\n");
    graph_t g;
    fwd_router_t r{g};
    bus_double_t bus;
    (void)r.attach_link("net/ws/srv", bus);
    int stray = 0;
    r.on_reply([](void* c, const tr::view::rope_t&) { ++*static_cast<int*>(c); }, &stray);
    bus.alice_leaves = true;
    got_t got;
    pending_t slot{&on_got, &got};
    check(g.read(path_of(g, "/net/ws/srv/alice/sensor/temp"), slot).has_value(),
          "  the door saw the peer and sent the read");
    check(bus.alice.q_.empty() && bus.broadcasts == 0, "  ... which the forward hop refused");
    check(got.calls == 1 && kind_of(got) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "  the record got the refusal: one ERROR reply");
    check(!slot.armed(), "  ... and is disarmed, nothing left armed");
    check(stray == 0, "  the refusal did not reach the unpaired-reply sink");
    check(r.drop_stats().door_refused == 1, "  the hop's refusal is counted");
}

/** @brief A backend that serves @ref left allocations from the heap, then refuses. */
class budget_backend_t final : public tr::mem::mem_backend_t {
   public:
    budget_backend_t() noexcept : mem_backend_t("test_budget") {}
    [[nodiscard]] tr::view::segment_t* alloc(
        std::size_t size, tr::mem::alloc_hint_t hint = tr::mem::alloc_hint_t::NONE) override {
        if (left == 0) return nullptr;
        --left;
        return tr::mem::heap_backend().alloc(size, hint);
    }
    void destroy(tr::view::segment_t* seg) noexcept override {
        tr::mem::heap_backend().destroy(seg);
    }
    std::size_t left = static_cast<std::size_t>(-1); /**< @brief Allocations still served. */
};

/**
 * @brief The forward hop refuses a door request, and the egress cannot build the answer: the
 *        refusal is counted all the same (the no-silent-drop rule, #3587).
 */
void bus_peer_leaves_unanswered() {
    std::printf("bus door: a hop refusal that cannot be answered is still counted\n");
    graph_t g;
    budget_backend_t egress;
    fwd_router_t r{g, {.egress = &egress}};
    bus_double_t bus;
    (void)r.attach_link("net/ws/srv", bus);
    bus.alice_leaves = true;
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t p = path_of(g, "/net/ws/srv/alice/sensor/temp");
    egress.left = 0;  // the request's head is on the stack (#3441): nothing for the answer
    check(g.read(p, slot).has_value(), "  the door saw the peer and sent the read");
    check(bus.alice.q_.empty() && bus.broadcasts == 0, "  ... which the forward hop refused");
    check(got.calls == 0, "  no answer could be built");
    check(r.drop_stats().door_refused == 1, "  the refusal is counted");
    (void)slot.cancel();  // the caller's deadline
}

/** @brief A read of @p path through @p g's door into @p rec; true iff the door took it. */
bool door_read(graph_t& g, std::string_view path, pending_t& rec) {
    const auto p = g.make_path(path);
    return p && g.read(*p, rec).has_value();
}

void reply_only_on_its_request_link() {
    std::printf("a reply is accepted only on the link its request left by\n");
    pair_t n;
    queue_link_t a_to_c;  // a second link of A's, which the request does not take
    (void)n.a.attach_link("net/mem/c", a_to_c);
    got_t got;
    pending_t slot{&on_got, &got};
    check(door_read(n.ga, "/net/mem/b/sensor/temp", slot), "  the read went through the door");
    check(a_to_c.q_.empty(), "  the request left by net/mem/b alone");
    n.to_b();
    check(n.b_to_a.q_.size() == 1, "  B answered");
    const std::vector<std::byte> reply = n.b_to_a.q_.front();
    n.b_to_a.q_.clear();
    n.a.on_frame("net/mem/c", reply);
    check(got.calls == 0, "  the reply on net/mem/c is not paired with the record");
    check(n.stray == 0, "  ...and does not reach the on_reply sink either");
    check(slot.armed(), "  the record stays armed");
    check(n.a.drop_stats().reply_arrival_dropped == 1, "  the refused reply is counted");
    n.a.on_frame("net/mem/b", reply);
    check(got.calls == 1 && u32_of(got) == 21u, "  the same reply on net/mem/b is paired");
    check(!slot.armed() && n.stray == 0, "  disarmed by it, on_reply untouched");
    check(n.a.drop_stats().reply_arrival_dropped == 1, "  and it is not counted as refused");
}

/** @brief A bus with two peers, `n7` and `n8`, each with a queued directed endpoint, and a
 *         third, `n9`, that it names but has no endpoint for (a node whose entry lapsed). */
struct two_peer_bus_t : transport_t, tr::net::bus_link_t {
    queue_link_t n7; /**< @brief `peer_link("n7")`, handle index 0. */
    queue_link_t n8; /**< @brief `peer_link("n8")`, handle index 1. */
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    tr::net::bus_link_t* bus() override { return this; }
    transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    transport_t* peer_link(std::string_view name) override {
        return name == "n7" ? &n7 : name == "n8" ? &n8 : nullptr;
    }
    void enumerate_peers(const tr::net::bus_link_t::peer_visitor_t& visit) const override {
        visit("n7");
        visit("n8");
    }
    [[nodiscard]] std::string_view peer_name(tr::net::peer_handle_t h,
                                             std::span<char>) const override {
        if (!h.valid()) return {};
        return h.index == 0   ? std::string_view{"n7"}
               : h.index == 1 ? std::string_view{"n8"}
               : h.index == 2 ? std::string_view{"n9"}
                              : std::string_view{};
    }
    /** @brief Push @p frame up the bus's receiver as sent by the peer at @p index. */
    void inject(std::uint32_t index, std::span<const std::byte> frame) {
        peer_rx_.deliver_borrowed(tr::net::peer_handle_t{index, 1}, frame);
    }
};

void reply_only_from_its_request_peer() {
    std::printf("on a bus, a reply is accepted only from the peer its request was sent to\n");
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga};
    fwd_router_t b{gb};
    two_peer_bus_t bus;
    queue_link_t b_to_a;
    (void)a.attach_link("net/can/bus", bus);
    (void)b.attach_link("net/can/a", b_to_a);
    const vertex_handle_t temp =
        gb.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, make_value(b_value_u32(21)));
    int stray = 0;
    a.on_reply([](void* c, const tr::view::rope_t&) { ++*static_cast<int*>(c); }, &stray);
    got_t got;
    pending_t slot{&on_got, &got};
    check(door_read(ga, "/net/can/bus/n7/sensor/temp", slot), "  the read went through the door");
    check(bus.n7.q_.size() == 1 && bus.n8.q_.empty(), "  the request went to n7 alone");
    if (bus.n7.q_.empty()) return;
    b.on_frame("net/can/a", bus.n7.q_.front());
    check(b_to_a.q_.size() == 1, "  n7 answered");
    if (b_to_a.q_.empty()) return;
    const std::vector<std::byte> reply = b_to_a.q_.front();
    bus.inject(1, reply);
    check(got.calls == 0, "  the reply from n8 is not paired with the record");
    check(stray == 0, "  ...and does not reach the on_reply sink either");
    check(slot.armed(), "  the record stays armed");
    check(a.drop_stats().reply_arrival_dropped == 1, "  the refused reply is counted");
    bus.inject(0, reply);
    check(got.calls == 1 && u32_of(got) == 21u, "  the same reply from n7 is paired");
    check(!slot.armed() && stray == 0, "  disarmed by it, on_reply untouched");
    check(a.drop_stats().reply_arrival_dropped == 1, "  and it is not counted as refused");
}

void reply_from_a_peer_with_no_endpoint() {
    std::printf("a bus peer that resolves to no endpoint cannot answer a request\n");
    graph_t ga;
    fwd_router_t a{ga};
    two_peer_bus_t bus;
    (void)a.attach_link("net/can/bus", bus);
    int stray = 0;
    a.on_reply([](void* c, const tr::view::rope_t&) { ++*static_cast<int*>(c); }, &stray);
    got_t got;
    pending_t slot{&on_got, &got};
    // n9 has no endpoint, so the request leaves by no link: the door or its hop refuses it,
    // and the handle is not left armed.
    (void)door_read(ga, "/net/can/bus/n9/sensor/temp", slot);
    check(bus.n7.q_.empty() && bus.n8.q_.empty(), "  nothing was sent to a peer");
    check(!slot.armed(), "  the handle is not left armed");
    const int ended = got.calls;
    const auto reply = tr::testing::b_fwd_reply(reply_kind_t::RESULT, b_path({"~o100000000"}),
                                                b_path({"sensor", "temp"}), b_value_u32(21));
    bus.inject(2, reply);
    check(got.calls == ended, "  the reply from n9 pairs with nothing");
}

/** @brief A listener whose one slot, `s0`, is held by one session after another: the
 *         directed endpoint outlives the session, and the router routes by the session. */
struct slot_listener_t : transport_t, tr::net::bus_link_t {
    queue_link_t s0;           /**< @brief The slot's endpoint, every session's. */
    std::uint32_t session = 1; /**< @brief The generation of the session holding the slot. */
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    tr::net::bus_link_t* bus() override { return this; }
    transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return p.valid() && p.index == 0 ? &s0 : nullptr;
    }
    transport_t* peer_link(std::string_view name) override { return name == "s0" ? &s0 : nullptr; }
    tr::net::peer_route_t peer_route(std::string_view name) override {
        return {.link = peer_link(name), .session = tr::net::peer_handle_t{0, session}};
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
        peer_rx_.deliver_borrowed(tr::net::peer_handle_t{0, generation}, frame);
    }
};

void reply_only_from_its_request_session() {
    std::printf("on a listener, a reply is accepted only from the session its request used\n");
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga};
    fwd_router_t b{gb};
    slot_listener_t srv;
    queue_link_t b_to_a;
    (void)a.attach_link("net/tcp/srv", srv);
    (void)b.attach_link("net/tcp/a", b_to_a);
    const vertex_handle_t temp =
        gb.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, make_value(b_value_u32(21)));
    got_t got;
    pending_t slot{&on_got, &got};
    check(door_read(ga, "/net/tcp/srv/s0/sensor/temp", slot), "  the read went through the door");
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

void link_down_ends_the_record() {
    std::printf(
        "link down ends the record: TRANSPORT_DOWN, counted; a later reply pairs nothing\n");
    pair_t n;
    got_t got;
    pending_t slot{&on_got, &got};
    check(door_read(n.ga, "/net/mem/b/sensor/temp", slot), "  the read went through the door");
    n.to_b();  // B answers into its queue; the answer is held back
    n.a_to_b.down();
    check(got.calls == 1 && !slot.armed(), "  the record ended at link down");
    check(err_of(got) == static_cast<std::uint16_t>(tr::wire::err_t::TRANSPORT_DOWN),
          "  its caller got TRANSPORT_DOWN");
    check(n.a.origin_link_downs() == 1, "  the end is counted");
    // The link comes up again on the same transport, and the old answer arrives over it.
    n.a_to_b.epoch = tr::net::peer_handle_t{tr::net::link_epoch_t::kIndex, 2};
    n.to_a();
    check(got.calls == 1, "  the reply over the new connection pairs nothing");
    check(n.a.drop_stats().reply_arrival_dropped == 0 && n.stray == 1,
          "  it is an unmatched reply, for on_reply, not a refused one");
}

/** @brief A handle whose sink reads again through the same mount whenever it ends. */
struct again_t {
    graph_t* graph = nullptr;
    pending_t* slot = nullptr;
    int calls = 0;
};

void on_again(void* ctx, const tr::view::rope_t&) {
    auto* const a = static_cast<again_t*>(ctx);
    // Bounded, so a pass that kept ending what its sinks re-arm fails rather than hangs.
    if (++a->calls < 50) (void)door_read(*a->graph, "/net/mem/b/sensor/temp", *a->slot);
}

void link_down_pass_ends_only_what_it_found() {
    std::printf("a link-down pass ends only the records armed before it began\n");
    pair_t n;
    again_t again{.graph = &n.ga};
    pending_t slot{&on_again, &again};
    again.slot = &slot;
    check(door_read(n.ga, "/net/mem/b/sensor/temp", slot), "  the read went through the door");
    n.a_to_b.down();
    check(again.calls == 1, "  the record ended once, and the pass returned");
    check(slot.armed(), "  the request its sink sent again is armed, untouched by that pass");
    check(n.a.origin_link_downs() == 1, "  one end counted");
}

void reply_only_in_its_request_connection() {
    std::printf("a reply is accepted only in the connection its request was sent in\n");
    pair_t n;
    n.a_to_b.epoch = tr::net::peer_handle_t{tr::net::link_epoch_t::kIndex, 1};
    got_t got;
    pending_t slot{&on_got, &got};
    check(door_read(n.ga, "/net/mem/b/sensor/temp", slot), "  the read went through the door");
    n.to_b();
    // The transport reconnected without a link-down event reaching the router.
    n.a_to_b.epoch = tr::net::peer_handle_t{tr::net::link_epoch_t::kIndex, 2};
    const std::vector<std::byte> reply = n.b_to_a.q_.front();
    n.a.on_frame("net/mem/b", reply);
    check(got.calls == 0 && slot.armed(), "  the reply in connection 2 is not paired");
    check(n.a.drop_stats().reply_arrival_dropped == 1 && n.stray == 0,
          "  it is refused and counted");
    n.a_to_b.epoch = tr::net::peer_handle_t{tr::net::link_epoch_t::kIndex, 1};
    n.a.on_frame("net/mem/b", reply);
    check(got.calls == 1 && u32_of(got) == 21u, "  in connection 1 it is paired");
}

void remove_child_ends_the_record() {
    std::printf("remove_child ends the record; a new link at the same address pairs nothing\n");
    graph_t g;
    std::optional<queue_link_t> link;  // before the router, which it must outlive
    fwd_router_t a{g};
    int stray = 0;
    a.on_reply([](void* c, const tr::view::rope_t&) { ++*static_cast<int*>(c); }, &stray);
    link.emplace();
    const transport_t* const first = &*link;
    (void)a.attach_link("net/mem/x", *link);
    got_t got;
    pending_t slot{&on_got, &got};
    check(door_read(g, "/net/mem/x/sensor/temp", slot), "  the read went through the door");
    check(a.remove_child("net/mem/x"), "  the link is removed");
    check(got.calls == 1 && !slot.armed() &&
              err_of(got) == static_cast<std::uint16_t>(tr::wire::err_t::TRANSPORT_DOWN),
          "  the record ended, TRANSPORT_DOWN");
    check(a.origin_link_downs() == 1, "  the end is counted");
    link.reset();
    link.emplace();
    check(&*link == first, "  the new link sits at the old one's address");
    (void)a.attach_link("net/mem/x", *link);
    // The router's first handle carried the first token, `~o100000000`.
    const auto reply = tr::testing::b_fwd_reply(reply_kind_t::RESULT, b_path({"~o100000000"}),
                                                b_path({"sensor", "temp"}), b_value_u32(21));
    a.on_frame("net/mem/x", reply);
    check(got.calls == 1 && stray == 1, "  the late reply pairs nothing");
}

/** @brief Does @p v hold exactly @p bytes, in any number of links? */
bool holds(const graph_t& g, vertex_handle_t v, std::span<const std::byte> bytes) {
    const auto ref = g.read(v);
    if (!ref || !*ref) return false;
    const tr::view::view_t m = (*ref)->materialize();
    return std::ranges::equal(m.bytes(), bytes);
}

/** @brief @p whole cut into @p n links of about equal length, each a view of its block. */
tr::view::rope_t cut(const tr::view::view_t& whole, std::size_t n) {
    tr::view::rope_t r;
    const std::size_t step = whole.length / n;
    for (std::size_t i = 0; i < n; ++i)
        r.append(whole.subview(i * step, i + 1 == n ? whole.length - i * step : step));
    return r;
}

/** @brief Do the last spans of @p link's gathered send hand over @p payload's links, in order? */
bool sent_by_reference(const queue_link_t& link, const tr::view::rope_t& payload) {
    const std::vector<std::span<const std::byte>>& spans = link.spans_;
    const std::size_t links = payload.link_count();
    bool same = spans.size() > links;
    for (std::size_t i = 0; same && i < links; ++i) {
        const std::span<const std::byte> s = spans[spans.size() - links + i];
        same =
            s.data() == payload.links()[i].bytes().data() && s.size() == payload.links()[i].length;
    }
    return same;
}

void write_value_not_copied() {
    std::printf("#3441: a write through a door sends its value by reference\n");
    // 1, 4 and 16 KiB, and one past the u16 length, whose FWD header takes the u32 form.
    for (const std::size_t n :
         {std::size_t{1024}, std::size_t{4096}, std::size_t{16384}, std::size_t{70000}}) {
        pair_t n2;
        const tr::view::rope_t v(make_value(b_value_n(n)));
        got_t got;
        pending_t slot{&on_got, &got};
        check(n2.ga.write(path_of(n2.ga, "/net/mem/b/sensor/temp"), v, slot).has_value(),
              "  the write went through the door");
        check(n2.a_egress_src.draws == 0 && n2.a_rx.draws == 0,
              "  nothing drawn: the head is on the stack, the value is not copied");
        check(sent_by_reference(n2.a_to_b, v), "  the link gathers the caller's own block");
        n2.to_b();
        n2.to_a();
        check(got.calls == 1 && kind_of(got) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "  RESULT into the record");
        check(holds(n2.gb, n2.temp, v.only().bytes()), "  B stored the whole value");
    }
    // A value in several links: the frame's link table and the forward hop's gather table are
    // two small egress draws made before the handle is armed, and nothing comes from rx. Three
    // links fit the hop's stack gather; seven take the reserved table.
    for (const std::size_t links : {std::size_t{3}, std::size_t{7}}) {
        pair_t n2;
        const tr::view::view_t whole = make_value(b_value_n(4096));
        const tr::view::rope_t payload = cut(whole, links);
        got_t got;
        pending_t slot{&on_got, &got};
        check(n2.ga.write(path_of(n2.ga, "/net/mem/b/sensor/temp"), payload, slot).has_value(),
              "  a multi-link write went through the door");
        check(n2.a_egress_src.draws == 2 && n2.a_egress_src.drawn < 1024,
              "  two small egress draws: the frame's link table and the gather table");
        check(n2.a_rx.draws == 0, "  nothing drawn from rx");
        check(sent_by_reference(n2.a_to_b, payload),
              "  the link gathers each of the caller's links, in order");
        n2.to_b();
        n2.to_a();
        check(got.calls == 1 && kind_of(got) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "  RESULT into the record");
        check(holds(n2.gb, n2.temp, whole.bytes()), "  B stored the whole value");
    }
    {
        // Egress refuses the tables of a three-link value, then a long head: BACKPRESSURE each
        // time, with nothing armed and nothing sent; the handle arms once egress serves.
        pair_t n2;
        n2.a_egress_src.refuse = true;
        const tr::view::view_t whole = make_value(b_value_n(4096));
        got_t got;
        pending_t slot{&on_got, &got};
        check(n2.ga.write(path_of(n2.ga, "/net/mem/b/sensor/temp"), cut(whole, 3), slot).error() ==
                  status_t::BACKPRESSURE,
              "  tables refused: BACKPRESSURE");
        check(!slot.armed() && n2.a_to_b.q_.empty(), "  nothing armed, nothing sent");
        const std::string seg =
            "/" + std::string(60, 'x') + "/" + std::string(60, 'y') + "/" + std::string(60, 'z');
        check(n2.ga.write(path_of(n2.ga, "/net/mem/b" + seg), whole, slot).error() ==
                  status_t::BACKPRESSURE,
              "  long head refused: BACKPRESSURE");
        check(!slot.armed() && n2.a_to_b.q_.empty(), "  nothing armed, nothing sent");
        n2.a_egress_src.refuse = false;
        check(n2.ga.write(path_of(n2.ga, "/net/mem/b/sensor/temp"), whole, slot).has_value(),
              "  the same handle arms once egress serves");
    }
    {
        // A head too long for the stack buffer: one head-sized draw, never the value's.
        pair_t n2;
        // Three 60-byte segments: a `dst` key past the 160-byte stack head on its own.
        const std::string seg =
            "/" + std::string(60, 'x') + "/" + std::string(60, 'y') + "/" + std::string(60, 'z');
        (void)n2.gb.register_vertex(*path_t::parse(seg), role_t::STORED_VALUE);
        const tr::view::rope_t v(make_value(b_value_n(16384)));
        got_t got;
        pending_t slot{&on_got, &got};
        check(n2.ga.write(path_of(n2.ga, "/net/mem/b" + seg), v, slot).has_value(),
              "  a long-dst write went through the door");
        check(n2.a_egress_src.draws == 1 && n2.a_egress_src.drawn < 1024,
              "  one head-sized draw, not a value-sized one");
        check(sent_by_reference(n2.a_to_b, v), "  the value is still the caller's block");
        n2.to_b();
        n2.to_a();
        check(got.calls == 1 && kind_of(got) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "  RESULT into the record");
    }
}

void refusals() {
    std::printf("refusals\n");
    pair_t n;
    got_t got;
    pending_t slot{&on_got, &got};
    const path_object_t p = path_of(n.ga, "/net/mem/b/sensor/temp");
    check(n.ga.write(p, tr::view::rope_t{}, slot).error() == status_t::TYPE_MISMATCH,
          "  a WRITE with no value");
    {
        // A value in device memory: the CPU cannot read it, so it is refused before anything is
        // armed rather than armed and then dropped unrouted (#3441).
        tr::mem::borrowed_backend_t device(tr::mem::heap_source(), tr::mem::mem_space_t::DEVICE);
        std::vector<std::byte> bytes = b_value_u32(1);
        tr::view::segment_t* const seg = device.wrap(bytes);
        check(seg != nullptr, "  device segment wrapped");
        const tr::view::view_t dv{tr::view::segment_ptr_t::adopt(seg), 0, bytes.size()};
        check(n.ga.write(p, dv, slot).error() == status_t::TYPE_MISMATCH,
              "  a WRITE with a device value");
    }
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
        "#1944 — a host-API read or write below a connection vertex reaches the remote\n\n");
    remote_write();
    remote_read();
    write_then_read_back();
    remote_append();
    remote_unsubscribe_by_identity();
    reordered_replies();
    cancelled();
    local_target();
    door_acl();
    reply_only_on_its_request_link();
    if constexpr (tr::net::kBusLinks) {  // a bus build only
        reply_only_from_its_request_peer();
        reply_from_a_peer_with_no_endpoint();
        reply_only_from_its_request_session();
    }
    link_down_ends_the_record();
    link_down_pass_ends_only_what_it_found();
    reply_only_in_its_request_connection();
    remove_child_ends_the_record();
    refusals();
    write_value_not_copied();
    sync_read_interim();
    // A build with the bus module closed has no bus link to address by its own NAME.
    if constexpr (tr::net::kBusLinks) {
        bus_own_name();
        bus_peer_leaves();
        bus_peer_leaves_unanswered();
    }
    return tr::testing::summary("graph_door");
}
