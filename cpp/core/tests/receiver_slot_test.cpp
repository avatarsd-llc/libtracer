/**
 * @file
 * @brief #3413 — `tr::net::receiver_slot_t` guarded by one word and one mutex all slots share:
 *        installs that race deliveries and each other hand every frame to a whole `{fn, ctx}`
 *        pair and lose none.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 *  1. Two threads swap the span sink between two pairs while a third delivers. Each sink checks
 *     that the context it got is its own; every frame reaches exactly one sink.
 *  2. A sink that reinstalls its own slot from inside a delivery returns: a delivery holds
 *     nothing while it runs the sink.
 *  3. Two links deliver at once, and each sink installs on its own slot and on the other's, under
 *     a lock of the application's that installs on a third slot also take. All of it ends: the
 *     shared mutex is held around no sink and no other lock.
 *  4. The slot is five words at most, on every target (also asserted in the header).
 */

#include "libtracer/core/receiver_slot.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <span>
#include <thread>

#include "test_support.hpp"

namespace {

using slot_t = tr::net::receiver_slot_t<>;
using tr::testing::check;

/** @brief One sink's context, which knows the sink it belongs to. */
struct sink_ctx_t {
    int owner = 0;                       /**< @brief The sink this context was installed with. */
    std::atomic<std::uint64_t> took{0};  /**< @brief Frames that arrived with the right pair. */
    std::atomic<std::uint64_t> wrong{0}; /**< @brief Frames that arrived at the other sink. */
};

/** @brief Sink number @p Owner. */
template <int Owner>
void sink(void* c, std::span<const std::byte>) {
    auto* const ctx = static_cast<sink_ctx_t*>(c);
    (ctx->owner == Owner ? ctx->took : ctx->wrong).fetch_add(1, std::memory_order_relaxed);
}

void racing_installs_tear_and_lose_nothing() {
    constexpr int kInstalls = 50'000;
    slot_t slot;
    sink_ctx_t a{.owner = 1};
    sink_ctx_t b{.owner = 2};
    slot.set(&sink<1>, &a);
    std::atomic<int> running{2};
    const auto swap = [&] {
        for (int i = 0; i < kInstalls; ++i) {
            slot.set(&sink<2>, &b);
            slot.set(&sink<1>, &a);
        }
        running.fetch_sub(1, std::memory_order_release);
    };
    std::thread first(swap);
    std::thread second(swap);
    const std::array<std::byte, 1> frame{};
    std::uint64_t frames = 0;
    // Deliver for as long as either thread installs, so the two always overlap.
    while (running.load(std::memory_order_acquire) != 0) {
        slot.deliver_borrowed(frame);
        ++frames;
    }
    first.join();
    second.join();
    std::printf("  %llu frames to sink 1, %llu to sink 2\n",
                static_cast<unsigned long long>(a.took.load()),
                static_cast<unsigned long long>(b.took.load()));
    check(a.wrong.load() == 0 && b.wrong.load() == 0,
          "no delivery saw one pair's fn and the "
          "other's ctx");
    check(a.took.load() + b.took.load() == frames, "no frame was lost to an install");
}

void sink_may_reinstall_from_a_delivery() {
    struct self_t {
        slot_t slot;
        int first = 0;
        int second = 0;
    } s;
    s.slot.set(
        [](void* c, std::span<const std::byte>) {
            auto* const self = static_cast<self_t*>(c);
            ++self->first;
            self->slot.set(
                [](void* d, std::span<const std::byte>) { ++static_cast<self_t*>(d)->second; },
                self);
        },
        &s);
    const std::array<std::byte, 1> frame{};
    s.slot.deliver_borrowed(frame);
    s.slot.deliver_borrowed(frame);
    check(s.first == 1 && s.second == 1, "a sink replaced its slot's sink from inside a delivery");
    s.slot.set(nullptr, nullptr);
    s.slot.deliver_borrowed(frame);
    check(!s.slot.has_any() && s.second == 1, "a cleared slot delivers to nobody");
}

/** @brief Two slots whose sinks install on both, under the application's lock. */
struct crossed_t {
    std::array<slot_t, 2> slots;
    slot_t third;
    std::mutex app; /**< @brief The application's own lock, held around installs. */
    std::atomic<int> took{0};
};

void crossed_sink(void* c, std::span<const std::byte>) {
    auto* const x = static_cast<crossed_t*>(c);
    x->took.fetch_add(1, std::memory_order_relaxed);
    const std::lock_guard lock(x->app);
    for (slot_t& s : x->slots) s.set(&crossed_sink, x);
}

void sinks_may_install_on_each_others_slots() {
    constexpr int kFrames = 20'000;
    crossed_t x;
    for (slot_t& s : x.slots) s.set(&crossed_sink, &x);
    const std::array<std::byte, 1> frame{};
    const auto deliver = [&](const slot_t& s) {
        for (int i = 0; i < kFrames; ++i) s.deliver_borrowed(frame);
    };
    std::thread first([&] { deliver(x.slots[0]); });
    std::thread second([&] { deliver(x.slots[1]); });
    for (int i = 0; i < kFrames; ++i) {
        const std::lock_guard lock(x.app);
        x.third.set(&crossed_sink, &x);
    }
    first.join();
    second.join();
    check(x.took.load() == 2 * kFrames, "sinks that install on each other's slots all return");
}

}  // namespace

int main() {
    std::printf("receiver_slot_test (#3413): slot %zu B\n", sizeof(slot_t));
    check(sizeof(slot_t) <= 5 * sizeof(void*), "the slot is five words at most");
    racing_installs_tear_and_lose_nothing();
    sink_may_reinstall_from_a_delivery();
    sinks_may_install_on_each_others_slots();
    return tr::testing::summary("receiver_slot_test");
}
