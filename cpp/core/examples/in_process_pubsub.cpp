/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief In-process publish/subscribe over the L4 graph — the M3 P0 node, end to end.
 *
 * No transport, no wire bytes leave the process. A publisher writes
 * `/sensor/temp`; three subscribers receive the value three different ways:
 *   1. a direct in-process callback  — `subscribe(src, callback)` sugar;
 *   2. a spec-faithful target vertex — `subscribe(src, target)` → a handler sink;
 *   3. a thread blocking in `await()` — the single-shot primitive.
 * Delivery to (1) and (2) is a refcount-bump clone of the same rope value — no
 * byte copy.
 *
 * Runs under ctest as `example_in_process_pubsub`: it @ref check "checks" every
 * delivered value and returns non-zero on any mismatch, so the smoke test guards
 * behavior (each subscriber sees the write) rather than merely exiting cleanly.
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <thread>

#include "libtracer/tracer.hpp"

namespace {

using tr::graph::path_t;
using tr::graph::role_t;

/** @brief A 4-byte little-endian VALUE view over @p v (one heap segment). */
tr::view::view_t value_u32(std::uint32_t v) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(4);
    for (int i = 0; i < 4; ++i)
        seg->bytes[static_cast<std::size_t>(i)] = static_cast<std::byte>((v >> (8 * i)) & 0xFF);
    return tr::view::view_t::over(std::move(seg));
}

/** @brief Decode a little-endian u32 from @p view's first (≤4) bytes. */
std::uint32_t as_u32(const tr::view::view_t& view) {
    const auto b = view.bytes();
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < b.size() && i < 4; ++i)
        v |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(b[i])) << (8 * i);
    return v;
}

/** @brief Record a failed expectation on @p ok and report it; leaves @p ok false on failure. */
void check(bool& ok, bool cond, const char* what) {
    if (!cond) {
        std::printf("  [FAIL] %s\n", what);
        ok = false;
    }
}

/** @brief This application's clock, in milliseconds: the `now` it hands the graph. */
std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

/**
 * @brief The application's side of an await's deadline: pass `now` to expire_awaits until
 *        @p done is set. libtracer reads no clock, so this loop is what ends a wait that is due.
 */
void drive_until(tr::graph::graph_t& g, const std::atomic<bool>& done) {
    while (!done.load(std::memory_order_acquire)) {
        (void)g.expire_awaits(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}  // namespace

int main() {
    constexpr std::uint32_t kSent = 23;
    tr::graph::graph_t g;

    const tr::graph::vertex_handle_t temp =
        g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

    // Values captured from each delivery path, verified at the end.
    std::uint32_t cb_got = 0;     // subscriber 1 (callback)
    std::uint32_t sink_got = 0;   // subscriber 2 (target vertex handler)
    std::uint32_t await_got = 0;  // subscriber 3 (await)

    // A "sink" vertex backed by a callback handler — the target of a spec-faithful
    // SUBSCRIBER (subscriber 2 below re-dispatches to it).
    // Its `on_write` is a `{fn, ctx}` hook: `ctx` is `&sink_got`, which outlives the graph's
    // use of it, and the value arrives by reference — the very block /sensor/temp published.
    tr::graph::handlers_t sink;
    sink.on_write = {[](void* ctx, const tr::graph::value_t& in,
                        const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
                         auto& got = *static_cast<std::uint32_t*>(ctx);
                         got = as_u32(in.only());
                         std::printf("  [sink vertex /log/temp] received %u\n", got);
                         return {};
                     },
                     &sink_got};
    (void)g.register_vertex(path_t("/log/temp"), role_t::HANDLER, sink);

    // subscriber_t 1 — direct in-process callback.
    auto on_temp = [&cb_got](const tr::graph::value_t& v) {
        cb_got = as_u32(v.only());
        std::printf("  [callback sub] received %u\n", cb_got);
    };
    (void)g.subscribe(path_t("/sensor/temp"), on_temp);
    // subscriber_t 2 — spec-faithful target-path subscription -> /log/temp.
    (void)g.subscribe(path_t("/sensor/temp"), path_t("/log/temp"));

    // subscriber_t 3 — a thread blocking in await().
    // Its deadline is 2 s on this app's clock (libtracer reads none), so a write that never
    // comes costs a TIMEOUT, never a hang.
    std::atomic<bool> answered{false};
    std::thread waiter([&] {
        const std::uint64_t now = now_ms();
        auto r = g.await(temp, now, now + 2000);
        if (r) {
            await_got = as_u32((*r)->only());
            std::printf("  [await sub] received %u\n", await_got);
        }
        answered.store(true, std::memory_order_release);
    });
    // Write only once that await has begun: from then on it answers any write. `expire_awaits`
    // returns the earliest deadline still pending, 0 while there is none, and a `now` of 0 is
    // past no deadline, so here it only asks.
    while (g.expire_awaits(0) == 0 && !answered.load(std::memory_order_acquire))
        std::this_thread::yield();

    std::printf("publisher: write /sensor/temp = %u\n", kSent);
    (void)g.write(temp, value_u32(kSent));
    drive_until(g, answered);
    waiter.join();  // joins-after-write: every delivery is complete + visible here

    // Read back the last-known-value (a clone — keeps the segment alive for us).
    auto rb = g.read(temp);
    const std::uint32_t rb_got = rb ? as_u32((*rb)->only()) : 0u;
    std::printf("read-back /sensor/temp = %u\n", rb_got);

    // Declare the STREAM ring depth OWNER-SIDE (RFC-0022 §3.C — it has no wire surface),
    // then discover the vertex shape via :schema.
    (void)g.set_policy(temp, {.retention = tr::graph::retention_t::N, .depth = 8});
    auto schema = g.read(path_t("/sensor/temp:schema"));
    std::size_t schema_children = 0;
    if (schema) {
        if (auto point = tr::wire::tlv_node_t::over((*schema)->only()))
            schema_children = static_cast<std::size_t>(std::ranges::distance(point->children()));
    }
    std::printf(":schema is a POINT with %zu children\n", schema_children);

    // Guard the semantics, not just a clean exit: every path must see the write.
    bool ok = true;
    check(ok, cb_got == kSent, "callback subscriber received the written value");
    check(ok, sink_got == kSent, "target-vertex subscriber received the written value");
    check(ok, await_got == kSent, "await subscriber received the written value");
    check(ok, rb_got == kSent, "read-back returns the last-known-value");
    check(ok, schema_children == 2, ":schema resolves to a 2-child POINT");
    return ok ? 0 : 1;
}
