/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * park — sleep until an atomic word moves, without libstdc++'s shared waiter table.
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "libtracer/core/config.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/platform/sync.hpp"

/**
 * @file
 * @brief `%tr::park_wait` and `%tr::park_wake`: `std::atomic::wait` and `notify_all` spelled
 *        over a small address-striped table of mutex + condition-variable pairs (#2507), and
 *        `%tr::park_lock_t`, a one-word lock that sleeps on them (#3550).
 *
 * `std::atomic::wait` is free on a futex host, but libstdc++ builds it on every target over
 * one shared waiter table, `std::__detail::__waiter_pool_base::_S_for::__w`, 2,048 B of
 * static RAM on esp32c6 the moment any translation unit instantiates a wait or a notify.
 * These two functions keep the same contract (block while the word still holds the value
 * the caller read, wake every sleeper on the word) at the cost of `detail::kParkStripes`
 * pairs (`default_config_t::kParkStripes`): 100 B of static RAM a pair on esp32c6, where each is
 * a `tr::static_mutex_t` holding its FreeRTOS semaphore inline and a 16 B
 * `tr::static_condvar_t`, and no heap at all (#2454).
 *
 * Only contended or teardown paths reach either function; an uncontended caller never
 * touches the table. A word sharing a stripe with another costs a spurious wake and a
 * re-check, never a lost one. The table is its own, not the graph's vertex stripes, so a
 * caller holding a vertex stripe lock can still park and wake.
 *
 * A single-executor build (`tr::kSingleExecutor`, #2596) may set `kParkStripes = 0`: no table
 * is reserved beyond one stripe of empty types, a wake does nothing, and a wait returns at once
 * on a word that has moved and stops on one that has not, which no other context could move.
 */

namespace tr {

namespace detail {

/** @brief Stripes in the park table (`default_config_t::kParkStripes`); a collision is a
 *         spurious wake, never a missed one. 0 only on a single-executor build. */
inline constexpr std::size_t kParkStripes = graph::config_t::kParkStripes;
static_assert(kParkStripes >= 1 || kSingleExecutor,
              "kParkStripes = 0 needs a single-executor sync_t (tr::inline_sync_t, #2596): with "
              "a second context, a park must be able to sleep");

/** @brief One stripe of the park table: the lock a sleeper re-checks its word under, and
 *         the condition variable it sleeps on. */
struct park_stripe_t {
    tr::mutex_t m;    /**< @brief Orders a sleeper's re-check against a wake. */
    tr::condvar_t cv; /**< @brief Where sleepers on this stripe's words wait. */
};

/** @brief The table's length: @ref kParkStripes, or one stripe where that is 0. On a
 *         single-executor build that one stripe is two empty types, constant-initialized: no
 *         guard, no lock, and a wait on an unmoved word stops in `tr::inline_condvar_t`. */
inline constexpr std::size_t kParkTableLength = kParkStripes != 0 ? kParkStripes : 1;

/** @brief The stripe @p word parks on. A guarded function-local static: the condition
 *         variable is never constant-initialized, and only a sleeper or a wake reaches it. */
inline park_stripe_t& park_stripe_of(const void* word) {
    static std::array<park_stripe_t, kParkTableLength> stripes;
    auto h = reinterpret_cast<std::uintptr_t>(word);
    h ^= h >> 9;  // fold higher entropy into the allocation-aligned low bits
    return stripes[(h >> 4) % kParkTableLength];
}

}  // namespace detail

/**
 * @brief Block until @p word no longer holds @p old, the `std::atomic::wait` contract.
 *
 * Returns at once if the word already moved. The re-check runs under the stripe lock, and
 * @ref park_wake takes that lock after the store it announces, so a store landing between
 * the caller's read and this call is never slept through.
 */
template <class T>
void park_wait(const std::atomic<T>& word, T old, std::memory_order order) {
    detail::park_stripe_t& s = detail::park_stripe_of(&word);
    std::unique_lock<tr::mutex_t> lock(s.m);
    s.cv.wait(lock, [&] { return word.load(order) != old; });
}

/**
 * @brief Wake every sleeper on @p word, the `notify_all` contract. Call it after the store
 *        the sleepers wait for.
 *
 * @note Reads and writes nothing at @p word: its address only picks the stripe. The owner of
 *       the word may therefore free it the moment the store lands, while this call is still
 *       running, which is what a teardown drain needs from its last sender's wake.
 */
template <class T>
void park_wake(const std::atomic<T>& word) {
    detail::park_stripe_t& s = detail::park_stripe_of(&word);
    { const std::lock_guard<tr::mutex_t> lock(s.m); }
    s.cv.notify_all();
}

/**
 * @brief A lock in one 4-byte word that sleeps on the park table when it is held (#3550).
 *
 * A `BasicLockable` for an object that is built many times and needs its own lock, where the
 * build's `tr::mutex_t` would cost each object a whole RTOS semaphore (84 B on esp32c6). An
 * uncontended lock and unlock are one atomic read-modify-write each. A contended locker marks
 * the word and sleeps on it with @ref park_wait. It never spins, so a holder preempted while it
 * holds the lock gets the CPU back from a higher-priority locker. The unlock wakes only when the
 * word was marked.
 *
 * The word's three states: 0 free, 1 held, 2 held with a sleeper possible.
 *
 * @note Unlike a FreeRTOS mutex it does not lend the holder a sleeper's priority. Hold it for
 *       bounded steps only.
 */
class park_lock_t {
   public:
    /** @brief Take the lock, sleeping while another holder has it. */
    void lock() noexcept {
        std::uint32_t was = 0;
        if (word_.compare_exchange_strong(was, 1, std::memory_order_acquire,
                                          std::memory_order_relaxed))
            return;
        // Contended: mark the word, so the holder's unlock wakes, and sleep until it is free.
        while (word_.exchange(2, std::memory_order_acquire) != 0)
            park_wait(word_, std::uint32_t{2}, std::memory_order_relaxed);
    }

    /** @brief Release the lock, and wake the sleepers if a locker marked the word. */
    void unlock() noexcept {
        if (word_.exchange(0, std::memory_order_release) == 2) park_wake(word_);
    }

   private:
    std::atomic<std::uint32_t> word_{0}; /**< @brief 0 free, 1 held, 2 held and marked. */
};

}  // namespace tr
