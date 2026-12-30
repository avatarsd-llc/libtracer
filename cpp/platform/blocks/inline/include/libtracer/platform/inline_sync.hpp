/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * inline_sync — the inline block's blocking primitives: one executor, so nothing ever blocks.
 */
#pragma once

#include <cassert>
#include <cstdlib>

/**
 * @file
 * @brief `tr::inline_sync_t`, the `config_t::sync_t` policy of a single-executor build
 *        (#2596): every lock is a no-op and a condition wait that would block asserts.
 *
 * A single-executor build runs every piece of libtracer work on one context: the
 * application's task drives the wait module, and delivery runs to completion inline (ADR-0087
 * §3). On such a build each `tr::mutex_t`, `tr::shared_mutex_t` and `tr::condvar_t` core holds
 * is uncontended by construction, so this policy makes them empty types whose operations
 * compile away. A build binds it in its override fragment:
 *
 * ```cpp
 * #include <libtracer/platform/inline_sync.hpp>
 * struct my_config_t : default_config_t {
 *     using sync_t = ::tr::inline_sync_t;
 *     static constexpr std::size_t kParkStripes = 0;  // the park table is not needed
 * };
 * ```
 *
 * A condition wait on one executor cannot be ended by anyone else: if its predicate is false,
 * no other context exists to make it true, so the wait would block forever. Core's drain and
 * contention waits find their predicate already true on one executor, so a false one is a bug,
 * and @ref tr::inline_condvar_t stops there in every build type rather than return with the
 * predicate still false. Core's one data wait, `graph_t::await` (and the synchronous AWAIT
 * of an `op_resolver_t` with no await-defer sink, which calls it), does not wait on such a
 * build: an unchanged vertex answers `TIMEOUT` at once.
 *
 * The policy declares `kSingleExecutor`, which `libtracer/core/sync.hpp` reads as
 * `tr::kSingleExecutor`: it lets the park table have no stripes (`kParkStripes = 0`) and turns
 * off the socket links' thread-per-link fallback (`tr::net::kLinkThreads`), whose thread
 * would be a second executor.
 *
 * Nothing here allocates or reads a clock. It includes only the standard library and no
 * libtracer header: an override fragment is included FROM `libtracer/core/config.hpp`, so a
 * libtracer include here would be a cycle.
 */

namespace tr {

/** @brief A lock with nothing to exclude: one executor never contends. Models both
 *         `Lockable` and `SharedLockable`, so the standard lock templates take it. */
struct inline_mutex_t {
    /** @brief Take the lock: nothing to do. */
    void lock() noexcept {}
    /** @brief Take the lock: always succeeds. */
    [[nodiscard]] bool try_lock() noexcept { return true; }
    /** @brief Give the lock back: nothing to do. */
    void unlock() noexcept {}
    /** @brief Take a shared hold: nothing to do. */
    void lock_shared() noexcept {}
    /** @brief Take a shared hold: always succeeds. */
    [[nodiscard]] bool try_lock_shared() noexcept { return true; }
    /** @brief Give a shared hold back: nothing to do. */
    void unlock_shared() noexcept {}
};

/**
 * @brief A condition variable on one executor: a notify has no one to wake, and a wait that
 *        would block is a bug.
 *
 * Waits on any lock, a `std::unique_lock<tr::mutex_t>` in core. A wait whose predicate is
 * already true returns at once; one whose predicate is false, or a wait without one, asserts,
 * and aborts where `assert` is compiled out.
 */
struct inline_condvar_t {
    /** @brief Nothing sleeps, so nothing to wake. */
    void notify_one() noexcept {}
    /** @brief Nothing sleeps, so nothing to wake. */
    void notify_all() noexcept {}

    /** @brief Return at once while @p pred holds; stop otherwise, as no other context exists
     *         to make it true. */
    template <class Lock, class Pred>
    void wait(Lock& /*lock*/, Pred pred) {
        if (!pred()) blocked();
    }
    /** @brief A wait with no predicate always sleeps, which one executor cannot end: stop. */
    template <class Lock>
    [[noreturn]] void wait(Lock& /*lock*/) noexcept {
        blocked();
    }

   private:
    /** @brief The single-executor contract broken: a wait that only another context could
     *         end. */
    [[noreturn]] static void blocked() noexcept {
        assert(false && "tr::inline_condvar_t: a wait would block on a single-executor build");
        std::abort();
    }
};

/** @brief The single-executor policy for `%config_t::sync_t`: empty lock and condition types
 *         whose operations compile away (#2596). */
struct inline_sync_t {
    using mutex_t = inline_mutex_t;        /**< @brief The blocking lock: a no-op. */
    using shared_mutex_t = inline_mutex_t; /**< @brief Shared readers, one writer: a no-op. */
    using condvar_t = inline_condvar_t;    /**< @brief Never sleeps; a blocking wait stops. */
    static constexpr bool kSingleExecutor = true; /**< @brief One context runs all the work. */
};

}  // namespace tr
