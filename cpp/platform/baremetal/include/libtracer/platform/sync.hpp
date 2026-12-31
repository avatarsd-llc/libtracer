/**
 * @file
 * @brief The `sync` seam with no OS (#3260): the inline block's primitives, and an execution model
 *        of one context, the application's main loop.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The primitives are `tr::inline_sync_t` (`inline_sync.hpp`). What this header adds answers the
 * rest of the seam where there is nobody to yield to: a yield and a nap return, the single-thread
 * probe is true, so a reference count is a plain load and store, there is no `membarrier`, and
 * a thread is refused.
 *
 * An interrupt handler is a second context, and none of this protects against one: it sets the
 * application's own flag, and the main loop calls libtracer.
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <mutex>
#include <shared_mutex>

#include "libtracer/platform/inline_sync.hpp"

namespace tr::mem {
class block_source_t;
}  // namespace tr::mem

namespace tr {

/** @brief Nobody to yield to. */
inline void yield_thread() noexcept {}

/** @brief Nothing to wait for: no other context can release what a nap waits on. */
template <class Rep, class Period>
inline void nap_thread(const std::chrono::duration<Rep, Period>&) noexcept {}

/** @brief Always: the build has one context. */
[[nodiscard]] constexpr bool process_single_threaded() noexcept { return true; }

/** @brief No kernel, so no `membarrier(2)`. */
inline constexpr bool kHaveMembarrier = false;
/** @brief False: there is no `membarrier` to register for. */
[[nodiscard]] constexpr bool membarrier_register() noexcept { return false; }
/** @brief False: there is no `membarrier` to run. */
[[nodiscard]] constexpr bool membarrier_fence() noexcept { return false; }

/**
 * @brief The thread a link would run on, refused: @ref start always answers false.
 *
 * A socket link never asks for one here (`%tr::net::kLinkThreads` is false); it names the node's
 * wait module or it is refused.
 */
class static_thread_t {
   public:
    /** @brief The thread body: a plain function taking the argument @ref start was given. */
    using entry_t = void (*)(void* arg);

    /** @brief Refuse: nothing runs and nothing is held. */
    [[nodiscard]] bool start(entry_t, void*, std::size_t, const char*,
                             mem::block_source_t&) noexcept {
        return false;
    }
    /** @brief Nothing to wait for. */
    void join() noexcept {}
    /** @brief Nothing to let go. */
    void detach() noexcept {}
    /** @brief Never. */
    [[nodiscard]] bool joinable() const noexcept { return false; }
};

}  // namespace tr
