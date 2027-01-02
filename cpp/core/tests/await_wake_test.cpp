/**
 * @file
 * @brief `await` ending on every write a publish can take, and both `rmw_counter_t` bindings
 *        counting exactly (#1621, #2655, #3713).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * An await is a one-shot subscription (RFC-0030 §10.4). This test pins:
 *
 *  - the END on a STORED_VALUE vertex and on a `retention_t::NONE` value vertex, which stores
 *    nothing: the await ends with the written value either way, since it is a delivery, not a
 *    read;
 *  - BOTH `rmw_counter_t` bindings count every bump exactly under concurrent bumpers: the
 *    native `fetch_add`, and the guarded load + store a core with no atomic RMW (ESP32-C3,
 *    Cortex-M0) compiles to, driven here on the host by naming that binding, across the wrap.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <string_view>
#include <thread>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/guard.hpp"
#include "libtracer/core/guard_mutex.hpp"
#include "libtracer/tracer.hpp"
#include "test_await.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace tr {

/** @brief The test-only door `guard.hpp` declares (#1719): presets an `rmw_counter_t`. */
struct rmw_counter_test_door_t {
    /** @brief Store @p value into @p c outright (`seq_cst`, like the bump). */
    template <class T, class G, bool kNative>
    static void preset(rmw_counter_t<T, G, kNative>& c, T value) noexcept {
        c.preset(value);
    }
};

}  // namespace tr

namespace {

using namespace std::chrono_literals;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::retention_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::graph::vertex_t;
using tr::testing::check;
using tr::testing::make_value;

/** @brief The guarded binding, named on a host that has atomic RMW so CI can drive it. */
using guarded_counter_t = tr::rmw_counter_t<std::uint32_t, tr::mutex_guard_t, false>;
/** @brief The native binding, named explicitly so the pair below reads side by side. */
using native_counter_t = tr::rmw_counter_t<std::uint32_t, tr::mutex_guard_t, true>;
static_assert(!guarded_counter_t::is_native && native_counter_t::is_native);

/**
 * @brief Four threads bump one counter 100,000 times each; the count must come out exact.
 *
 * A lost update is what a guarded bump without its guard would produce (a preempted writer
 * stores a stale `n + 1`), so an exact total is the property, on either binding. Starting two
 * bumps short of the wrap also drives the guarded store's arithmetic through 0.
 */
template <class Counter>
void bump_concurrently(const char* binding) {
    constexpr unsigned kThreads = 4;
    constexpr unsigned kBumps = 100'000;
    Counter c;
    tr::rmw_counter_test_door_t::preset(c, std::uint32_t{0xFFFFFFFEu});
    std::vector<std::thread> bumpers;
    for (unsigned t = 0; t < kThreads; ++t) {
        bumpers.emplace_back([&c] {
            for (unsigned i = 0; i < kBumps; ++i) c.bump();
        });
    }
    for (auto& b : bumpers) b.join();
    const std::uint32_t want = static_cast<std::uint32_t>(0xFFFFFFFEu + kThreads * kBumps);
    std::printf("  %s binding: got %u, want %u\n", binding, static_cast<unsigned>(c.load()),
                static_cast<unsigned>(want));
    check(c.load() == want, "every bump counted exactly once, across the wrap");
}

/** @brief Both `rmw_counter_t` bindings lose no bump under contention. */
void test_both_bindings_count_exactly() {
    std::printf("rmw_counter_t: concurrent bumps on both bindings:\n");
    bump_concurrently<native_counter_t>("native");
    bump_concurrently<guarded_counter_t>("guarded");
}

/**
 * @brief `await` on @p v, while a concurrent writer publishes to it.
 *
 * Re-arms from the writer until the awaiter is out: `await` sees a write ordered after its arm,
 * so a single write that beats the awaiter into `await` would be missed (#1418).
 */
[[nodiscard]] tr::graph::result_t<tr::graph::value_ref_t> await_with_writer(graph_t& g,
                                                                            vertex_handle_t v) {
    std::atomic<bool> awaited{false};
    std::thread writer([&] {
        const auto deadline = std::chrono::steady_clock::now() + 30s;  // backstop
        while (!awaited.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            (void)g.write(v, make_value({0x5A}));
            std::this_thread::sleep_for(2ms);
        }
    });
    auto r = tr::testing::await_within(g, v, 5s);
    awaited.store(true, std::memory_order_release);
    writer.join();
    return r;
}

/** @brief `await` ends on a stored write and on a write that retains nothing. */
void test_await_wakes_every_role() {
    std::printf("await ends on STORED_VALUE and retention NONE:\n");
    graph_t g;

    const vertex_handle_t stored = g.register_vertex(path_t("/wake/stored"), role_t::STORED_VALUE);
    const auto rs = await_with_writer(g, stored);
    check(rs.has_value() && std::to_integer<int>((*rs)->only().bytes()[0]) == 0x5A,
          "STORED_VALUE: ended with the written value");

    // A NONE vertex retains nothing, and its write is still delivered: the await is a
    // subscription, so it ends with the value written, not with what a read would find.
    const vertex_handle_t none = g.register_vertex(path_t("/wake/none"), role_t::STORED_VALUE);
    check(g.set_policy(none, {.retention = retention_t::NONE}).has_value(), "a NONE vertex");
    const auto rn = await_with_writer(g, none);
    check(rn.has_value() && std::to_integer<int>((*rn)->only().bytes()[0]) == 0x5A,
          "retention NONE: ended with the written value, though nothing was retained");
}

}  // namespace

int main() {
    test_both_bindings_count_exactly();
    test_await_wakes_every_role();
    return tr::testing::summary("await_wake");
}
