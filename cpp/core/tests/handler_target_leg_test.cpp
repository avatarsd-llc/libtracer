/**
 * @file
 * @brief The HANDLER-target delivery leg over a trusted edge (#3287): no fan-in judgement, the
 *        registration check kept.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * An owner-wired `subscribe(src, target)` stores the empty caller context, the trusted local
 * owner. Its delivery to a HANDLER target is the slot deref, the registration check and
 * `on_write`; the fan-in gate, the store's role dispatch and the store-drop accounting do not
 * apply to it. Five cases:
 *
 *  1. **Trusted, not judged.** A subject hook is installed and counts its calls. N deliveries
 *     over the trusted edge run `on_write` N times with the empty subject, call the hook zero
 *     times and count no drop.
 *  2. **Control: a peer-wired edge is judged.** The same target, subscribed by a peer: every
 *     delivery calls the hook, so case 1's zero is a fact about the trusted edge and not about
 *     an instrument nobody calls.
 *  3. **The handler's refusal is still counted.** `on_write` refusing a delivery counts it as
 *     DENIED, as the store's refusals are.
 *  4. **Retired, then re-registered.** A retired target counts NO_TARGET and runs nothing; a
 *     new registration at the path takes the deliveries, and the retired owner's `on_write`
 *     never runs again (drop-never-misroute, RFC-0009 §B.6.1).
 *  5. **Concurrent retire.** One thread writes the source the whole time; another retires and
 *     re-registers the target. Each cycle holds the target retired until the writer has made
 *     two whole writes there, and those never reach a handler. The other writes overlap the
 *     retire and the registration freely, which is where the leg's `same_registration` test
 *     answers. Run under TSan (the `tsan` CI job), it is the data-race check of that leg.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/path_element.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::result_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::value_t;
using tr::graph::vertex_handle_t;
using tr::graph::write_ctx_t;
using tr::testing::check;

/** @brief Deliveries per arm: enough that an off-by-one cannot hide. */
constexpr std::size_t kDeliveries = 64;

/** @brief Retire cycles case 5 runs. */
constexpr int kCycles = 2000;

/** @brief One value byte, the payload every arm writes. */
[[nodiscard]] tr::view::rope_t one_byte() {
    return tr::testing::make_value(std::vector<std::byte>{std::byte{0x2A}});
}

/** @brief A subject hook that names the caller and counts how often it ran. */
std::expected<void, tr::wire::err_t> counting_lookup(void* ctx, std::string_view caller,
                                                     tr::mem::bytes_t& out, std::uint64_t&) {
    static_cast<std::atomic<std::size_t>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
    return tr::testing::subject_into(out, caller);
}

/** @brief A handler that counts its calls and records whether every subject was empty. */
struct handler_probe_t {
    std::atomic<std::size_t> calls{0};     /**< @brief `on_write` calls. */
    std::atomic<std::size_t> subjected{0}; /**< @brief Calls with a non-empty subject. */
    bool refuse = false;                   /**< @brief Answer `TYPE_MISMATCH` when set. */

    /** @brief The `on_write` body. */
    result_t<void> operator()(const value_t& /*value*/, const write_ctx_t& ctx) {
        calls.fetch_add(1, std::memory_order_acq_rel);
        if (!ctx.subject.empty()) subjected.fetch_add(1, std::memory_order_relaxed);
        if (refuse) return std::unexpected(status_t::TYPE_MISMATCH);
        return {};
    }
};

/** @brief Register @p at as a HANDLER whose `on_write` is @p probe. */
vertex_handle_t register_handler(graph_t& g, const path_t& at, handler_probe_t& probe) {
    tr::graph::handlers_t h;
    h.on_write = tr::graph::thunk(probe);
    return g.register_vertex(at, role_t::HANDLER, std::move(h));
}

/** @brief Write @ref kDeliveries values into @p src. */
void drive(graph_t& g, vertex_handle_t src) {
    for (std::size_t i = 0; i < kDeliveries; ++i) (void)g.write(src, one_byte());
}

/** @brief True iff no delivery-drop counter moved. */
[[nodiscard]] bool no_drops(const graph_t& g) {
    const auto d = g.delivery_drops();
    return d.no_target == 0 && d.denied == 0 && d.out_of_memory == 0 && d.fan_out_truncated == 0;
}

/** @brief Case 1: a trusted edge's HANDLER delivery never reads the subject hook. */
void test_trusted_edge_is_not_judged() {
    std::printf("a trusted edge's HANDLER delivery runs no fan-in judgement:\n");
    graph_t g;
    std::atomic<std::size_t> lookups{0};
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {counting_lookup, &lookups});
    handler_probe_t probe;
    (void)register_handler(g, path_t("/t"), probe);
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), path_t("/t")).has_value(), "owner-wired edge admitted");
    lookups.store(0);
    drive(g, src);
    check(probe.calls.load() == kDeliveries, "on_write ran once per delivery");
    check(probe.subjected.load() == 0, "every delivery carried the empty (trusted) subject");
    check(lookups.load() == 0, "the subject hook was never called");
    check(no_drops(g), "no delivery drop was counted");
}

/** @brief Case 2, the control: a peer-wired edge's delivery is judged every time. */
void test_peer_edge_is_judged() {
    std::printf("a peer-wired edge's HANDLER delivery is judged (control):\n");
    graph_t g;
    std::atomic<std::size_t> lookups{0};
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {counting_lookup, &lookups});
    handler_probe_t probe;
    (void)register_handler(g, path_t("/t"), probe);
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    std::vector<std::byte> segment;
    (void)tr::wire::emit_path_segment(segment, "t");
    std::vector<std::byte> path;
    tr::wire::emit_tlv(path, tr::wire::type_t::PATH, tr::wire::opt_t{}, segment);
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, tr::wire::type_t::SUBSCRIBER, tr::wire::opt_t{.pl = true}, path);
    check(g.write(src, path_t::parse("/src:subscribers[]")->field(), tr::testing::make_value(sub),
                  "p0")
              .has_value(),
          "peer-wired edge admitted");
    lookups.store(0);
    drive(g, src);
    std::printf("  (%zu lookups over %zu deliveries, %zu reached on_write)\n", lookups.load(),
                kDeliveries, probe.calls.load());
    check(lookups.load() >= kDeliveries, "the subject hook ran on every delivery");
    check(probe.subjected.load() == probe.calls.load(), "each delivery carried the peer subject");
}

/** @brief Case 3: the handler's own refusal of a delivery is counted. */
void test_handler_refusal_is_counted() {
    std::printf("a HANDLER target refusing a trusted delivery counts it:\n");
    graph_t g;
    handler_probe_t probe;
    probe.refuse = true;
    (void)register_handler(g, path_t("/t"), probe);
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), path_t("/t")).has_value(), "owner-wired edge admitted");
    drive(g, src);
    check(probe.calls.load() == kDeliveries, "on_write ran once per delivery");
    check(g.delivery_drops().denied == kDeliveries, "each refusal counted as DENIED");
}

/** @brief Case 4: a retired target runs nothing; its successor takes the deliveries. */
void test_retired_then_reregistered() {
    std::printf("a retired HANDLER target runs nothing; its successor takes the deliveries:\n");
    graph_t g;
    handler_probe_t first;
    const vertex_handle_t t = register_handler(g, path_t("/t"), first);
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), path_t("/t")).has_value(), "owner-wired edge admitted");
    drive(g, src);
    check(first.calls.load() == kDeliveries, "the first registration took every delivery");
    check(g.retire(t).has_value(), "retire(/t)");
    drive(g, src);
    check(first.calls.load() == kDeliveries, "the retired registration ran nothing more");
    check(g.delivery_drops().no_target == kDeliveries, "each delivery counted as NO_TARGET");
    handler_probe_t second;
    (void)register_handler(g, path_t("/t"), second);
    drive(g, src);
    check(second.calls.load() == kDeliveries, "the new registration took every delivery");
    check(first.calls.load() == kDeliveries, "and the retired one still ran nothing");
}

/** @brief Case 5: a delivery racing a retire never reaches a retired handler. */
void test_no_delivery_inside_a_retire() {
    std::printf("a trusted HANDLER delivery racing a retire never reaches a retired handler:\n");
    graph_t g;
    const path_t at("/t");
    handler_probe_t probe;  // every registration shares it: a call is a call
    (void)register_handler(g, at, probe);
    const vertex_handle_t src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), at).has_value(), "owner-wired edge admitted");
    std::atomic<std::uint32_t> seq{0};  // odd from a retire's return to the next registration
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> inside{0};
    std::atomic<std::size_t> bad{0};
    std::thread writer([&] {
        while (!stop.load(std::memory_order_acquire)) {
            const std::uint32_t s0 = seq.load(std::memory_order_acquire);
            const std::size_t n0 = probe.calls.load(std::memory_order_acquire);
            (void)g.write(src, one_byte());
            const std::size_t n1 = probe.calls.load(std::memory_order_acquire);
            const std::uint32_t s1 = seq.load(std::memory_order_acquire);
            if (s0 == s1 && (s0 & 1U) != 0) {
                inside.fetch_add(1, std::memory_order_relaxed);
                if (n1 != n0) bad.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    for (int i = 0; i < kCycles; ++i) {
        const auto h = g.find(at.key());
        if (!h) break;
        (void)g.retire(*h);
        const std::size_t before = inside.load(std::memory_order_acquire);
        seq.fetch_add(1, std::memory_order_acq_rel);  // odd: retired
        // Two whole writes against the retired path: the second began after the first ended.
        while (inside.load(std::memory_order_acquire) < before + 2) std::this_thread::yield();
        seq.fetch_add(1, std::memory_order_acq_rel);  // even: about to register again
        (void)register_handler(g, at, probe);
        // Each retire parks a seam and the park is bounded (kParkEntries): wait for room.
        for (g.collect(); g.parked_seam_count() > tr::graph::kParkEntries / 2; g.collect())
            std::this_thread::yield();
    }
    stop.store(true, std::memory_order_release);
    writer.join();
    std::printf("  (%zu writes made against a retired target, %zu reached a handler)\n",
                inside.load(), bad.load());
    check(inside.load() >= 2U * kCycles, "every cycle made two writes against the retired target");
    check(bad.load() == 0, "no write against a retired target reached a handler");
}

}  // namespace

int main() {
    test_trusted_edge_is_not_judged();
    test_peer_edge_is_judged();
    test_handler_refusal_is_counted();
    test_retired_then_reregistered();
    test_no_delivery_inside_a_retire();
    return tr::testing::summary("handler_target_leg");
}
