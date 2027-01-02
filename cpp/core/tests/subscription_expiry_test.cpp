/**
 * @file
 * @brief `graph_t::expire_subscriptions`: the application's door that clears the subscription
 *        edges whose admitting subject no longer has READ.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * READ is tested when a subscription is admitted and on every read. An admitted edge delivers
 * until it is cleared or its link departs, so the application calls the door to apply a READ
 * grant that has ended to the edges already admitted. The door reads no clock: an ACE's
 * expiry is judged against the `now` the subject hook supplies, as at every gate. Assertions:
 *
 *   - an edge admitted under a leased READ grant delivers until the door runs after the lease
 *     has passed, and not afterwards, for a local target and for a target across a link;
 *   - the door clears nothing while the lease is live, and nothing with no subject hook;
 *   - the door removes no ACE: one past its expiry is still read back from `:acl` and still
 *     closes the vertex to everyone it does not name;
 *   - an `:acl` write that withdraws READ, followed by the door, clears the edge;
 *   - a subject hook answering `ACCESS_DENIED` for a holder has that holder's edges cleared;
 *   - a subject hook answering any other error has them kept, and judged again later;
 *   - a slot cleared and filled again while the door was judging it is left alone;
 *   - an edge the owner made itself, and an edge whose holder still has READ, are untouched,
 *     and the door walks every vertex of a tree;
 *   - the root is walked too, and holds no edge: no door admits one on `/`;
 *   - while a thread waits to take the map lock exclusively the door answers BACKPRESSURE and
 *     clears nothing, and a later call clears.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_children_test_door.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::check;
using tr::testing::make_value;

constexpr std::uint64_t kAdmitAt = 10;    /**< @brief `now` while the lease is live. */
constexpr std::uint64_t kExpiresAt = 100; /**< @brief The lease's `expires_ns`. */
constexpr std::uint64_t kLaterAt = 200;   /**< @brief `now` after the lease has passed. */

/** @brief A VALUE TLV over one byte. */
std::vector<std::byte> b_value_u8(std::uint8_t v) {
    const std::byte b{v};
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief A SUBSCRIBER TLV whose PATH names @p target. */
std::vector<std::byte> b_subscriber(std::string_view target) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({target}));
    return out;
}

/** @brief FIELD{ NAME "subscribers", VALUE u8 ELEMENT }: the `:subscribers[]` append. */
std::vector<std::byte> b_field_subscribers_append() {
    std::vector<std::byte> body;
    tr::wire::emit_name(body, "subscribers");
    const std::vector<std::byte> mode = b_value_u8(1);
    body.insert(body.end(), mode.begin(), mode.end());
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief One ACL holding one inheritable READ grant for @p subject; @p expires_ns 0 never
 *         expires. */
std::vector<std::byte> read_grant(std::string_view subject, std::uint64_t expires_ns = 0) {
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = tr::graph::subject_of(subject),
        .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::READ),
        .expires_ns = expires_ns};
    return tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
}

/** @brief What the test's subject hook answers with. */
struct seam_t {
    std::uint64_t now = kAdmitAt; /**< @brief The application's `now`. */
    std::string_view unnamed;     /**< @brief The caller the hook answers an error for. */
    tr::wire::err_t error = tr::wire::err_t::ACCESS_DENIED; /**< @brief That error. */
    void (*on_unnamed)(void*) = nullptr; /**< @brief Run once, before that error is answered. */
    void* on_unnamed_ctx = nullptr;      /**< @brief Its context. */
};

/** @brief The caller is its own subject; `now` and the refused caller come from @p ctx. */
std::expected<void, tr::wire::err_t> subject_at(void* ctx, std::string_view caller,
                                                tr::mem::bytes_t& out, std::uint64_t& now_ns) {
    auto* const seam = static_cast<seam_t*>(ctx);
    now_ns = seam->now;
    if (!seam->unnamed.empty() && caller == seam->unnamed) {
        if (auto* const fn = std::exchange(seam->on_unnamed, nullptr)) fn(seam->on_unnamed_ctx);
        return std::unexpected(seam->error);
    }
    return tr::testing::subject_into(out, caller);
}

/** @brief Does @p v hold the one-byte value @p byte? */
bool holds(graph_t& g, vertex_handle_t v, std::uint8_t byte) {
    const auto r = g.read(v);
    return r.has_value() && (*r)->only().bytes().back() == std::byte{byte};
}

/** @brief Write the one-byte value @p byte to @p v as the owner. */
bool put(graph_t& g, vertex_handle_t v, std::uint8_t byte) {
    return g.write(v, make_value(b_value_u8(byte))).has_value();
}

/** @brief The number of edges on @p v. */
std::size_t edges(graph_t& g, vertex_handle_t v) {
    const auto subs = tr::testing::read_subscribers(g, v);
    return subs ? subs->size() : 0;
}

/** @brief Append an edge @p src -> `/<target>` under @p caller. */
bool subscribe(graph_t& g, vertex_handle_t src, std::string_view target, std::string_view caller) {
    const auto field = path_t::parse("/x:subscribers[]");
    return g.write(src, field->field(), make_value(b_subscriber(target)), caller).has_value();
}

/** @brief Did the door clear exactly @p n edges? */
bool cleared(const tr::graph::result_t<std::size_t>& r, std::size_t n) {
    return r.has_value() && *r == n;
}

/** @brief An in-memory point-to-point transport recording every send. */
class fake_link_t : public transport_t {
   public:
    /** @brief Record one outbound frame. */
    void send(std::span<const std::byte> frame) override {
        const std::lock_guard lock(m_);
        sent_.emplace_back(frame.begin(), frame.end());
    }
    /** @brief Record one outbound frame, gathered. */
    void send(std::span<const std::span<const std::byte>> iov) override {
        const std::lock_guard lock(m_);
        std::vector<std::byte>& f = sent_.emplace_back();
        for (const std::span<const std::byte>& s : iov) f.insert(f.end(), s.begin(), s.end());
    }
    /** @brief Poke one inbound frame into the router-installed receiver. */
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    /** @brief Drain the recorded sends. */
    std::vector<std::vector<std::byte>> drain() {
        const std::lock_guard lock(m_);
        return std::exchange(sent_, {});
    }

   private:
    std::mutex m_;                             /**< @brief Guards @ref sent_. */
    std::vector<std::vector<std::byte>> sent_; /**< @brief Recorded outbound frames. */
};

/** @brief A local target: an edge admitted under a leased READ delivers until the door runs. */
void test_lease_passed_local_target() {
    std::printf("a leased READ grant passes, local target:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    check(put(g, src, 0x01), "the producer holds a value");
    check(g.write(path_t("/src:acl"), make_value(read_grant("party", kExpiresAt))).has_value(),
          "/src:acl holds one leased READ grant for `party`");

    check(g.read(src, "party").has_value(), "lease live: `party` may read /src");
    check(subscribe(g, src, "sink", "party"), "lease live: `party` subscribes /src -> /sink");
    check(put(g, src, 0x11) && holds(g, sink, 0x11), "lease live: a write is delivered");
    check(cleared(g.expire_subscriptions(), 0) && edges(g, src) == 1,
          "lease live: the door clears nothing");

    seam.now = kLaterAt;
    const auto refused = g.read(src, "party");
    check(!refused.has_value() && refused.error() == status_t::PERMISSION_DENIED,
          "lease passed: a read of /src by `party` is refused");
    check(!subscribe(g, src, "sink", "party"), "lease passed: a new subscribe is refused");
    check(put(g, src, 0x22) && holds(g, sink, 0x22),
          "lease passed: the admitted edge delivers until it is cleared");

    check(cleared(g.expire_subscriptions(), 1), "the door clears the one edge");
    check(edges(g, src) == 0, "the edge is gone from :subscribers[]");
    check(put(g, src, 0x33) && holds(g, sink, 0x22), "a later write is not delivered");
    check(g.delivery_drops().denied == 0, "nothing was counted as a denied delivery");
    check(cleared(g.expire_subscriptions(), 0), "a second call has nothing left to clear");
}

/** @brief A target across a link: the same, with the edge delivering back over the link. */
void test_lease_passed_remote_target() {
    std::printf("a leased READ grant passes, target across a link:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    fwd_router_t r(g, tr::net::boot_epoch_t{1});
    fake_link_t cli;
    check(r.attach_link("cli", cli), "link `cli` attached");
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(put(g, src, 0x01), "the producer holds a value");
    // A frame arriving over the point-to-point link `cli` runs under the caller `cli`.
    check(g.write(path_t("/src:acl"), make_value(read_grant("cli", kExpiresAt))).has_value(),
          "/src:acl holds one leased READ grant for `cli`");
    const std::vector<std::byte> request =
        b_fwd(fwd_op_t::WRITE, b_path({"src"}), b_path({"origin"}), b_field_subscribers_append(),
              std::vector<std::byte>{std::byte{0x04}, std::byte{0x40}, {}, {}});

    cli.inject(request);
    check(edges(g, src) == 1, "lease live: the subscribe over `cli` is admitted");
    (void)cli.drain();
    check(put(g, src, 0x11) && cli.drain().size() == 1, "lease live: a write is delivered");
    check(cleared(g.expire_subscriptions(), 0) && edges(g, src) == 1,
          "lease live: the door clears nothing");

    seam.now = kLaterAt;
    cli.inject(request);
    check(edges(g, src) == 1, "lease passed: a new subscribe over `cli` is refused");
    (void)cli.drain();
    check(put(g, src, 0x22) && cli.drain().size() == 1,
          "lease passed: the admitted edge delivers until it is cleared");

    check(cleared(g.expire_subscriptions(), 1), "the door clears the one edge");
    check(edges(g, src) == 0, "the edge is gone from :subscribers[]");
    check(put(g, src, 0x33) && cli.drain().empty(), "a later write sends nothing over `cli`");
}

/** @brief With no subject hook no gate is evaluated, and the door clears nothing. */
void test_no_subject_hook() {
    std::printf("no subject hook installed:\n");
    graph_t g;
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    check(g.write(path_t("/src:acl"), make_value(read_grant("other"))).has_value(),
          "/src:acl grants READ to `other` alone");
    check(subscribe(g, src, "sink", "party"), "`party` subscribes; nothing is gated");
    check(cleared(g.expire_subscriptions(), 0), "the door answers 0");
    check(put(g, src, 0x11) && holds(g, sink, 0x11), "the edge still delivers");
}

/** @brief The door removes no ACE: an expired one is still stored and still closes the vertex. */
void test_expired_ace_stays() {
    std::printf("an expired ACE is left in place:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    const std::vector<std::byte> acl = read_grant("party", kExpiresAt);
    check(put(g, src, 0x01) && g.write(path_t("/src:acl"), make_value(acl)).has_value(),
          "/src:acl holds one leased READ grant for `party`");
    check(subscribe(g, src, "sink", "party"), "`party` subscribes while the lease is live");
    check(!g.read(src, "other").has_value(), "lease live: /src is closed to `other`");

    seam.now = kLaterAt;
    check(cleared(g.expire_subscriptions(), 1), "lease passed: the door clears the edge");
    const auto stored = g.read(path_t("/src:acl"));
    check(stored.has_value() && std::ranges::equal((*stored)->only().bytes(), acl),
          "/src:acl reads back unchanged, the expired ACE included");
    const auto other = g.read(src, "other");
    check(!other.has_value() && other.error() == status_t::PERMISSION_DENIED,
          "/src is still closed to `other`");
    check(!g.read(src, "party").has_value(), "and to `party`");
    check(g.read(src).has_value(), "the owner reads it as before");
}

/** @brief The two steps of withdrawing READ: the `:acl` write, then the door. */
void test_acl_write_then_door() {
    std::printf("an :acl write withdraws READ, then the door:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    const vertex_handle_t top = g.register_vertex(path_t("/top"), role_t::STORED_VALUE);
    const vertex_handle_t leaf = g.register_vertex(path_t("/top/mid/leaf"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    const vertex_handle_t sink2 = g.register_vertex(path_t("/sink2"), role_t::STORED_VALUE);
    const vertex_handle_t sink3 = g.register_vertex(path_t("/sink3"), role_t::STORED_VALUE);
    check(put(g, top, 0x01) && put(g, leaf, 0x01), "two producers hold a value");
    // The grant is inherited: /top/mid/leaf carries no ACE of its own.
    std::vector<tr::graph::ace_t> both(2);
    both[0] = {.type = tr::graph::ace_type_t::ALLOW,
               .flags = tr::graph::kAceInherit,
               .subject = tr::graph::subject_of("party"),
               .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::READ)};
    both[1] = both[0];
    both[1].subject = tr::graph::subject_of("other");
    check(g.write(path_t("/top:acl"), make_value(tr::graph::encode_acl(both))).has_value(),
          "/top:acl grants READ to `party` and `other`, inherited below");
    check(subscribe(g, top, "sink", "party"), "`party` subscribes /top -> /sink");
    check(subscribe(g, leaf, "sink2", "party"), "`party` subscribes /top/mid/leaf -> /sink2");
    check(subscribe(g, leaf, "sink3", "other"), "`other` subscribes /top/mid/leaf -> /sink3");
    int local = 0;
    const auto own = g.subscribe(
        path_t("/top/mid/leaf"),
        [](void* ctx, const tr::graph::value_t&) { ++*static_cast<int*>(ctx); }, &local);
    check(own.has_value(), "the owner subscribes a callback to /top/mid/leaf");
    check(cleared(g.expire_subscriptions(), 0), "every holder has READ: the door clears nothing");

    check(g.write(path_t("/top:acl"), make_value(read_grant("other"))).has_value(),
          "step 1: /top:acl is rewritten to grant READ to `other` alone");
    check(!g.read(leaf, "party").has_value(), "a read by `party` is refused from then on");
    check(put(g, leaf, 0x11) && holds(g, sink2, 0x11),
          "the admitted edge delivers until it is cleared");
    check(cleared(g.expire_subscriptions(), 2),
          "step 2: the door clears both of `party`'s edges, on both vertices");
    check(edges(g, top) == 0 && edges(g, leaf) == 1, "`other`'s edge is kept");
    const int before = local;
    check(put(g, top, 0x22) && put(g, leaf, 0x22), "both producers are written");
    check(!holds(g, sink, 0x22) && !holds(g, sink2, 0x22), "nothing reaches `party`'s targets");
    check(holds(g, sink3, 0x22) && local == before + 1,
          "`other`'s target and the owner's callback get the write");
}

/** @brief `ACCESS_DENIED` from the subject hook: the caller is not a subject, so its edges go. */
void test_hook_denies_the_holder() {
    std::printf("the subject hook answers ACCESS_DENIED for a holder:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    fwd_router_t r(g, tr::net::boot_epoch_t{1});
    fake_link_t cli;
    check(r.attach_link("cli", cli), "link `cli` attached");
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    check(put(g, src, 0x01), "the producer holds a value (no :acl anywhere)");
    cli.inject(b_fwd(fwd_op_t::WRITE, b_path({"src"}), b_path({"origin"}),
                     b_field_subscribers_append(),
                     std::vector<std::byte>{std::byte{0x04}, std::byte{0x40}, {}, {}}));
    check(subscribe(g, src, "sink", "party"), "`party` subscribes /src -> /sink");
    check(edges(g, src) == 2, "and `cli` subscribes over its link: two edges");
    (void)cli.drain();

    seam.unnamed = "cli";
    check(cleared(g.expire_subscriptions(), 1), "the door clears the edge `cli` holds");
    check(edges(g, src) == 1, "`party`'s edge is kept");
    check(put(g, src, 0x11) && cli.drain().empty() && holds(g, sink, 0x11),
          "a write reaches `party`'s target and sends nothing over `cli`");
}

/** @brief Any other error from the subject hook is no answer: the edges are kept. */
void test_hook_error_keeps_the_edge() {
    std::printf("the subject hook answers another error for a holder:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    check(put(g, src, 0x01), "the producer holds a value");
    check(g.write(path_t("/src:acl"), make_value(read_grant("party"))).has_value(),
          "/src:acl grants READ to `party`");
    check(subscribe(g, src, "sink", "party"), "`party` subscribes /src -> /sink");

    seam.unnamed = "party";
    seam.error = tr::wire::err_t::FLOW_BACKPRESSURE;
    const auto refused = g.read(src, "party");
    check(!refused.has_value() && refused.error() == status_t::PERMISSION_DENIED,
          "a read by `party` is refused while the hook answers the error");
    check(cleared(g.expire_subscriptions(), 0) && edges(g, src) == 1, "the door keeps the edge");

    seam.unnamed = {};
    check(cleared(g.expire_subscriptions(), 0) && edges(g, src) == 1,
          "the hook answers again, READ is held: the door keeps the edge");
    check(put(g, src, 0x11) && holds(g, sink, 0x11), "and the edge delivers");
}

/** @brief What @ref refill_slot works on. */
struct refill_t {
    graph_t* g;          /**< @brief The graph. */
    vertex_handle_t src; /**< @brief The producer whose slot 0 is cleared and filled again. */
    bool done = false;   /**< @brief Both writes landed. */
};

/** @brief Clear slot 0 of the producer as its owner, then admit `other` into it. */
void refill_slot(void* ctx) {
    auto* const s = static_cast<refill_t*>(ctx);
    const auto slot = path_t::parse("/x:subscribers[0]");
    s->done =
        s->g->write(s->src, slot->field(), make_value({0x09, 0x00, 0x00, 0x00})).has_value() &&
        subscribe(*s->g, s->src, "sink2", "other");
}

/** @brief A slot that changes hands while the door judges it keeps its new edge. */
void test_reused_slot_is_left_alone() {
    std::printf("a slot is cleared and filled again while the door judges it:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t sink = g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    const vertex_handle_t sink2 = g.register_vertex(path_t("/sink2"), role_t::STORED_VALUE);
    check(put(g, src, 0x01), "the producer holds a value");
    check(subscribe(g, src, "sink", "party"), "`party` subscribes into slot 0");

    // The hook is run by the door's judgement of slot 0, outside every graph lock. Before it
    // answers, the owner clears the slot and `other` is admitted into it.
    refill_t refill{.g = &g, .src = src};
    seam.unnamed = "party";
    seam.on_unnamed = refill_slot;
    seam.on_unnamed_ctx = &refill;
    const auto swept = g.expire_subscriptions();
    check(refill.done, "during the judgement, slot 0 was cleared and `other` admitted into it");
    check(cleared(swept, 0), "the door clears nothing: the edge it judged is no longer there");
    check(edges(g, src) == 1, "slot 0 still holds `other`'s edge");
    check(put(g, src, 0x11) && holds(g, sink2, 0x11) && !holds(g, sink, 0x11),
          "a write reaches `other`'s target alone");
}

/** @brief A writer waiting for the map lock: the door yields to it and clears nothing. */
void test_yields_to_a_waiting_writer() {
    std::printf("a thread waits to take the map lock exclusively:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    check(put(g, src, 0x01) && subscribe(g, src, "sink", "party"), "`party` subscribes");
    seam.unnamed = "party";  // the door would clear the edge

    // The test holds the lock exclusively, so the registration below waits and is counted.
    tr::shared_mutex_t& m = tr::graph::graph_children_test_door_t::map_mutex(g);
    m.lock();
    std::thread writer([&g] {
        check(g.try_register_vertex(path_t("/late"), role_t::STORED_VALUE).has_value(),
              "the waiting registration lands once the lock is free");
    });
    while (tr::graph::graph_children_test_door_t::map_writers_waiting(g) == 0)
        std::this_thread::yield();
    std::thread door([&g] {
        const auto r = g.expire_subscriptions();
        check(!r.has_value() && r.error() == status_t::BACKPRESSURE,
              "the door answers BACKPRESSURE without taking its hold");
    });
    door.join();  // returns only because the door took no shared hold
    m.unlock();
    writer.join();
    check(edges(g, src) == 1, "the edge is still there");
    check(cleared(g.expire_subscriptions(), 1), "a later call clears it");
}

/** @brief The root is visited by the walk like any vertex; no door admits an edge on it. */
void test_root_holds_no_edge() {
    std::printf("the root:\n");
    graph_t g;
    seam_t seam;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {subject_at, &seam});
    (void)g.register_vertex(path_t("/sink"), role_t::STORED_VALUE);
    int local = 0;
    const auto own = g.subscribe(
        path_t("/"), [](void* ctx, const tr::graph::value_t&) { ++*static_cast<int*>(ctx); },
        &local);
    check(!own.has_value() && own.error() == status_t::NOT_FOUND,
          "a callback subscribe on `/` answers NOT_FOUND");
    const auto field = path_t::parse("/:subscribers[]");
    check(field.has_value() && !g.write(*field, make_value(b_subscriber("sink"))).has_value(),
          "a `/:subscribers[]` append is refused");
    check(!g.find(path_t("/").key()).has_value(), "`/` resolves to no handle");
    seam.unnamed = "party";
    check(cleared(g.expire_subscriptions(), 0), "the door walks the root and clears nothing");
}

}  // namespace

int main() {
    test_lease_passed_local_target();
    test_lease_passed_remote_target();
    test_no_subject_hook();
    test_expired_ace_stays();
    test_acl_write_then_door();
    test_hook_denies_the_holder();
    test_hook_error_keeps_the_edge();
    test_reused_slot_is_left_alone();
    test_yields_to_a_waiting_writer();
    test_root_holds_no_edge();
    return tr::testing::summary("subscription_expiry");
}
