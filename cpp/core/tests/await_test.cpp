/**
 * @file
 * @brief #3713 — `await` is a one-shot subscription (RFC-0030 §10.4), locally and below a door,
 *        and a synchronous read through a door waits only on an application-supplied waiter.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * What is pinned:
 *   - the producer honours `delivery_policy` bit 8: the first delivery ends the entry in the same
 *     step, and no second one leaves, for a callback edge, a wire append with a local target, a
 *     latched one-shot and under concurrent writers (exactly one delivery);
 *   - a local await ends once with the first value; a cancel before it ends it with no sink and
 *     leaves no entry;
 *   - an await below a door installs one entry on the remote, ends once with the first value
 *     written there, and leaves no entry; a cancel clears the remote entry by its identity; a
 *     link down ends it once with `TRANSPORT_DOWN` and the remote evicts the entry; the
 *     router's teardown ends it with no sink;
 *   - a synchronous read through a door answers `NOT_SUPPORTED`; with the std block's waiter it
 *     returns the remote value, and a deadline the application passed ends it as `TIMEOUT`.
 */

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/platform/waiter.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using namespace std::chrono_literals;
using tr::graph::await_t;
using tr::graph::delivery_policy_t;
using tr::graph::graph_t;
using tr::graph::path_object_t;
using tr::graph::path_t;
using tr::graph::pending_outcome_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::testing::check;
using tr::testing::make_value;
using tr::wire::opt_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
bytes_t b_value_u32(std::uint32_t v) {
    bytes_t raw(4);
    tr::detail::store_le<std::uint32_t>(raw, v);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief The `u32` a `VALUE` TLV in @p bytes holds, if it is one. */
std::optional<std::uint32_t> u32_in(std::span<const std::byte> bytes) {
    const auto tlv = tr::wire::decode(bytes);
    if (!tlv || tlv->type != type_t::VALUE || tlv->payload.size() != 4) return std::nullopt;
    return tr::detail::load_le<std::uint32_t>(tlv->payload);
}

/** @brief What an await's sink saw: how many ends, the last one's error and value. */
struct got_t {
    std::atomic<int> calls{0};
    std::optional<status_t> error;
    std::optional<std::uint32_t> value;
};

/** @brief The await sink: copy the outcome out. */
void on_got(void* ctx, const pending_outcome_t& out) {
    auto* g = static_cast<got_t*>(ctx);
    g->error = out.error;
    const tr::view::view_t m = out.payload.materialize();
    g->value = out.error ? std::nullopt : u32_in(m.bytes());
    g->calls.fetch_add(1, std::memory_order_release);
}

/** @brief The `u32` @p v holds, if any. */
std::optional<std::uint32_t> stored(const graph_t& g, vertex_handle_t v) {
    const auto ref = g.read(v);
    if (!ref || !*ref) return std::nullopt;
    return u32_in((*ref)->flatten().bytes());
}

/** @brief A callback sink that counts its deliveries. */
void count(void* ctx, const tr::graph::value_t&) {
    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
}

/** @brief `SUBSCRIBER{ PATH target, SETTINGS{ NAME "delivery_policy" VALUE u16 } }`. */
bytes_t b_subscriber(std::string_view target, std::uint16_t policy) {
    bytes_t name;
    tr::wire::emit_tlv(name, type_t::NAME, opt_t{},
                       std::as_bytes(std::span<const char>("delivery_policy", 15)));
    bytes_t word(2);
    tr::detail::store_le<std::uint16_t>(word, policy);
    tr::wire::emit_tlv(name, type_t::VALUE, opt_t{}, word);
    bytes_t body;
    const path_t at(target);
    tr::wire::emit_tlv(body, type_t::PATH, opt_t{}, at.key());
    tr::wire::emit_tlv(body, type_t::SETTINGS, opt_t{.pl = true}, name);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

// --- the producer honours one_shot -------------------------------------------------------------

void one_shot_callback_edge() {
    std::printf("a one-shot callback edge delivers once and is gone\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/s"), role_t::STORED_VALUE);
    std::atomic<int> n{0};
    const auto sub = g.subscribe(path_t("/s"), &count, &n,
                                 delivery_policy_t{.bits = delivery_policy_t::kOneShot});
    check(sub.has_value() && g.own_subs(v) == 1, "  installed: one entry");
    (void)g.write(v, make_value({0x01}));
    check(n.load() == 1 && g.own_subs(v) == 0, "  the first write delivers and ends the entry");
    (void)g.write(v, make_value({0x02}));
    check(n.load() == 1, "  a second write delivers nothing");
    check(!g.unsubscribe(*sub).has_value(), "  the handle names no entry any more");
}

void one_shot_wire_append() {
    std::printf("subscriber/policy-one-shot: an append with one_shot delivers once\n");
    graph_t g;
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    const vertex_handle_t dst = g.register_vertex(path_t("/log/temp"), role_t::STORED_VALUE);
    const bytes_t rec = tr::testing::vector_bytes("subscriber/policy-one-shot");
    check(rec == b_subscriber("/log/temp", delivery_policy_t::kOneShot),
          "  the vector's bytes are this builder's");
    check(g.write(src, path_t("/src:subscribers[]").field(), make_value(rec)).has_value(),
          "  the append is admitted");
    check(g.own_subs(src) == 1, "  one entry on the producer");
    const auto listed = g.read(src, path_t("/src:subscribers[0]").field());
    check(listed.has_value(), "  :subscribers[0] reads the entry back");
    (void)g.write(src, make_value(b_value_u32(5)));
    check(stored(g, dst) == 5u && g.own_subs(src) == 0, "  one delivery, and the entry is gone");
    const auto after = g.read(src, path_t("/src:subscribers[0]").field());
    check(!after.has_value(), "  :subscribers[0] names nothing now");
    (void)g.write(src, make_value(b_value_u32(6)));
    check(stored(g, dst) == 5u, "  a second write delivers nothing: the target keeps 5");
}

void one_shot_latch() {
    std::printf("a one-shot durability_request is ended by its latch\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/l"), role_t::STORED_VALUE);
    (void)g.write(v, make_value({0x07}));
    std::atomic<int> n{0};
    const delivery_policy_t p{.bits = delivery_policy_t::kOneShot |
                                      delivery_policy_t::kDurabilityRequest};
    check(g.subscribe(path_t("/l"), &count, &n, p).has_value(), "  subscribed");
    check(n.load() == 1 && g.own_subs(v) == 0, "  the latched value is its one delivery");
    (void)g.write(v, make_value({0x08}));
    check(n.load() == 1, "  the next write delivers nothing");
}

void one_shot_concurrent_writers() {
    std::printf("concurrent writers deliver a one-shot edge exactly once\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/c"), role_t::STORED_VALUE);
    for (int round = 0; round < 200; ++round) {
        std::atomic<int> n{0};
        (void)g.subscribe(path_t("/c"), &count, &n,
                          delivery_policy_t{.bits = delivery_policy_t::kOneShot});
        std::atomic<bool> go{false};
        std::vector<std::thread> writers;
        for (int t = 0; t < 4; ++t)
            writers.emplace_back([&] {
                while (!go.load(std::memory_order_acquire)) {
                }
                for (int i = 0; i < 4; ++i) (void)g.write(v, make_value({0x01}));
            });
        go.store(true, std::memory_order_release);
        for (std::thread& t : writers) t.join();
        if (n.load() != 1 || g.own_subs(v) != 0) {
            check(false, "  exactly one delivery and no entry left, every round");
            return;
        }
    }
    check(true, "  exactly one delivery and no entry left, every round");
}

// --- a local await -----------------------------------------------------------------------------

void local_await() {
    std::printf("a local await ends once with the first value\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/t"), role_t::STORED_VALUE);
    const auto p = g.make_path("/t");
    got_t got;
    await_t a{&on_got, &got};
    check(g.await(*p, a).has_value() && a.armed(), "  armed, at once");
    check(!g.await(*p, a).has_value(), "  an armed record is refused");
    (void)g.write(v, make_value(b_value_u32(11)));
    (void)g.write(v, make_value(b_value_u32(12)));
    check(got.calls.load() == 1 && got.value == 11u && !a.armed(), "  once, with the first value");
    check(g.own_subs(v) == 0, "  no entry left");

    got_t again;
    await_t c{&on_got, &again};
    check(g.await(*p, c).has_value(), "  armed again");
    check(c.cancel() == tr::graph::pending_t::cancel_t::CANCELLED && !c.armed(),
          "  a cancel before any write ends it");
    (void)g.write(v, make_value(b_value_u32(13)));
    check(again.calls.load() == 0 && g.own_subs(v) == 0, "  no sink ran, and no entry is left");
    check(c.cancel() == tr::graph::pending_t::cancel_t::NOT_ARMED, "  a second cancel finds none");
}

void local_await_retire() {
    std::printf("a retire ends a local await at once, with NOT_FOUND\n");
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/r"), role_t::STORED_VALUE);
    const auto p = g.make_path("/r");
    got_t got;
    await_t a{&on_got, &got};
    check(g.await(*p, a).has_value(), "  armed");
    check(g.retire(v).has_value(), "  retired");
    check(got.calls.load() == 1 && got.error == status_t::NOT_FOUND && !a.armed(),
          "  ended once, NOT_FOUND, with no write and no deadline");
}

// --- below a door ------------------------------------------------------------------------------

/** @brief A link that QUEUES every frame sent over it until the test pumps it. */
class queue_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        q_.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        bytes_t flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        q_.push_back(std::move(flat));
    }
    std::deque<bytes_t> q_; /**< @brief Frames sent and not yet delivered. */
};

/** @brief A and B joined by two queues; A mounts the link as `/net/mem/b`, B as `/net/mem/a`. */
struct pair_t {
    graph_t ga;
    graph_t gb;
    std::optional<fwd_router_t> a{std::in_place, ga, tr::net::boot_epoch_t{1}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{7}};
    queue_link_t a_to_b;
    queue_link_t b_to_a;
    vertex_handle_t temp = gb.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

    pair_t() {
        (void)a->attach_link("net/mem/b", a_to_b);
        (void)b.attach_link("net/mem/a", b_to_a);
    }
    void to_b() {
        while (!a_to_b.q_.empty()) {
            auto f = std::move(a_to_b.q_.front());
            a_to_b.q_.pop_front();
            b.on_frame("net/mem/a", f);
        }
    }
    void to_a() {
        while (!b_to_a.q_.empty()) {
            auto f = std::move(b_to_a.q_.front());
            b_to_a.q_.pop_front();
            if (a) a->on_frame("net/mem/b", f);
        }
    }
    void pump() {
        to_b();
        to_a();
    }
};

void remote_await() {
    std::printf("an await below a door: one entry at B, one end at A, no entry left\n");
    pair_t n;
    const auto p = n.ga.make_path("/net/mem/b/sensor/temp");
    got_t got;
    await_t a{&on_got, &got};
    check(n.ga.await(*p, a).has_value() && a.armed(), "  armed, and the append sent");
    n.pump();
    check(n.gb.own_subs(n.temp) == 1, "  B holds one entry");
    check(got.calls.load() == 0 && a.armed(), "  the append's answer ends nothing");
    (void)n.gb.write(n.temp, make_value(b_value_u32(21)));
    check(n.gb.own_subs(n.temp) == 0, "  B's first delivery ended the entry");
    (void)n.gb.write(n.temp, make_value(b_value_u32(22)));
    check(n.b_to_a.q_.size() == 1, "  a second write sends nothing");
    n.to_a();
    check(got.calls.load() == 1 && !got.error && got.value == 21u, "  A ended once, with 21");
    check(!a.armed(), "  and the record is free");
    check(n.a->drop_stats().reply_unmatched == 0, "  nothing unmatched");
    check(!n.ga.find(p->key()), "  no local vertex below the door");
}

void remote_await_cancel_clears() {
    std::printf("a cancelled await below a door clears its entry at B\n");
    pair_t n;
    const auto p = n.ga.make_path("/net/mem/b/sensor/temp");
    got_t got;
    await_t a{&on_got, &got};
    check(n.ga.await(*p, a).has_value(), "  armed");
    n.pump();  // the append, and its answer: the entry's identity
    check(n.gb.own_subs(n.temp) == 1, "  B holds one entry");
    check(a.cancel() == tr::graph::pending_t::cancel_t::CANCELLED && !a.armed(),
          "  the cancel ends it at once");
    n.to_b();  // the clear by identity
    check(n.gb.own_subs(n.temp) == 0, "  B's entry is cleared");
    (void)n.gb.write(n.temp, make_value(b_value_u32(31)));
    n.to_a();
    check(got.calls.load() == 0, "  no sink ran");
}

void remote_await_link_down() {
    std::printf("a link down ends an await below a door once; B evicts its entry\n");
    pair_t n;
    const auto p = n.ga.make_path("/net/mem/b/sensor/temp");
    got_t got;
    await_t a{&on_got, &got};
    check(n.ga.await(*p, a).has_value(), "  armed");
    n.pump();
    n.a->link_down("net/mem/b");
    check(got.calls.load() == 1 && got.error == status_t::TRANSPORT_DOWN && !a.armed(),
          "  ended once, TRANSPORT_DOWN");
    n.b.link_down("net/mem/a");
    check(n.gb.own_subs(n.temp) == 0, "  B evicted the entry with its link");
}

void remote_await_needs_the_apps_end() {
    std::printf("a remote await with no write stays armed until the application ends it\n");
    pair_t n;
    const auto p = n.ga.make_path("/net/mem/b/sensor/temp");
    got_t got;
    await_t a{&on_got, &got};
    check(n.ga.await(*p, a).has_value(), "  armed");
    n.pump();
    check(n.gb.retire(n.temp).has_value(), "  B retires the vertex");
    n.pump();
    check(a.armed() && got.calls.load() == 0,
          "  a retire at the producer ends nothing here: no library timer, no frame");
    check(a.cancel() == tr::graph::pending_t::cancel_t::CANCELLED && !a.armed(),
          "  the application's cancel (its deadline) ends it");
}

void remote_await_teardown() {
    std::printf("the router's teardown ends an await with no sink\n");
    pair_t n;
    const auto p = n.ga.make_path("/net/mem/b/sensor/temp");
    got_t got;
    await_t a{&on_got, &got};
    check(n.ga.await(*p, a).has_value(), "  armed");
    n.pump();
    n.a.reset();
    check(!a.armed() && got.calls.load() == 0, "  ended, no sink ran");
    n.b.link_down("net/mem/a");
    check(n.gb.own_subs(n.temp) == 0, "  the producer's entry goes with the link");
}

// --- a synchronous read through a door ---------------------------------------------------------

/** @brief A link that delivers each frame at once to @p peer as @p name, or drops it. */
class direct_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        if (to != nullptr) to->on_frame(name, frame);
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        bytes_t flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        send(std::span<const std::byte>(flat));
    }
    fwd_router_t* to = nullptr; /**< @brief Where frames go; null drops them. */
    std::string_view name;      /**< @brief The link name the far router knows this one by. */
};

void sync_read_waits_on_the_app_waiter() {
    std::printf("a synchronous read through a door: NOT_SUPPORTED, or the waiter's answer\n");
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{7}};
    direct_link_t a_to_b;
    direct_link_t b_to_a;
    (void)a.attach_link("net/mem/b", a_to_b);
    (void)b.attach_link("net/mem/a", b_to_a);
    a_to_b.to = &b;
    a_to_b.name = "net/mem/a";
    b_to_a.to = &a;
    b_to_a.name = "net/mem/b";
    const vertex_handle_t temp = gb.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, make_value(b_value_u32(41)));
    const auto p = ga.make_path("/net/mem/b/sensor/temp");

    const auto plain = ga.read(*p);
    check(!plain && plain.error() == status_t::NOT_SUPPORTED,
          "  without a waiter: NOT_SUPPORTED, and nothing sent");
    const auto none = ga.read(path_t("/nowhere"));
    check(!none && none.error() == status_t::NOT_FOUND, "  no door on the path: NOT_FOUND");

    tr::platform::posix_waiter_t w;
    const auto got = tr::platform::read_sync(ga, *p, w, std::chrono::steady_clock::now() + 5s);
    check(got.has_value() && u32_in((*got)->flatten().bytes()) == 41u,
          "  with the waiter: the remote value");

    a_to_b.to = nullptr;  // the request now goes nowhere
    const auto late = tr::platform::read_sync(ga, *p, w, std::chrono::steady_clock::now() + 20ms);
    check(!late && late.error() == status_t::TIMEOUT,
          "  a deadline the application passed ends it as expired");
    check(a.drop_stats().reply_unmatched == 0, "  nothing unmatched");
}

}  // namespace

int main() {
    one_shot_callback_edge();
    one_shot_wire_append();
    one_shot_latch();
    one_shot_concurrent_writers();
    local_await();
    local_await_retire();
    remote_await();
    remote_await_cancel_clears();
    remote_await_link_down();
    remote_await_needs_the_apps_end();
    remote_await_teardown();
    sync_read_waits_on_the_app_waiter();
    return tr::testing::summary("await");
}
