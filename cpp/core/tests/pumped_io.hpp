/**
 * @file
 * @brief Drive a wait module on the test's own thread (#3489): a suite's links name one
 *        `tr::net::wait_module_t` through their config's `wait` member and own no thread, and
 *        the test runs the module's passes between its own steps.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every callback of those links runs on the calling thread, inside one of the calls below and
 * nowhere else, so a suite written on them runs on every build, a `reclaim_strict_t` one
 * included (#3383), and what it waits for is awaited by doing the work, not by sleeping while
 * another thread may or may not have done it.
 *
 * Declare the module before the links on it: it must outlive them. A blocking call the links
 * have to answer (a raw peer's read, a handshake) either goes through @ref pump_readable or
 * runs in @ref pump_beside, or it waits for work nobody is doing.
 */
#pragma once

#include <poll.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <utility>

#include "libtracer/platform/wait.hpp"

namespace tr::testing {

/** @brief The longest one pass waits, in milliseconds: how soon a predicate fed by something
 *         off the module (a raw socket, another thread) is looked at again. */
inline constexpr std::uint32_t kPumpPassMs = 1;

/**
 * @brief Run @p io 's passes on this thread until @p pred holds, for at most @p limit.
 *
 * @p pred is read before the first pass, so one that already holds dispatches nothing. The
 * default limit is generous on purpose: it bounds a failure, a passing case never waits it out.
 * @return True once @p pred holds; false when @p limit passed first.
 */
template <class Pred>
[[nodiscard]] bool pump(tr::net::wait_module_t& io, Pred&& pred,
                        std::chrono::milliseconds limit = std::chrono::seconds(10)) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= until) return false;
        (void)io.run_once(kPumpPassMs);
    }
    return true;
}

/** @brief Run @p io 's passes on this thread for the whole of @p span: for a claim that
 *         something does NOT happen, which needs the links driven while it does not. */
inline void pump_for(tr::net::wait_module_t& io, std::chrono::milliseconds span) {
    (void)pump(io, [] { return false; }, span);
}

/** @brief @ref pump until the raw socket @p fd has something to read (bytes, or its end). */
[[nodiscard]] inline bool pump_readable(tr::net::wait_module_t& io, int fd,
                                        std::chrono::milliseconds limit) {
    return pump(
        io,
        [fd] {
            pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
            return ::poll(&p, 1, 0) > 0;
        },
        limit);
}

/**
 * @brief Run @p work on a thread of its own while this thread drives @p io, and return once it
 *        has finished: for blocking peers and for senders that race the driving thread.
 *
 * Unbounded, as the join it stands for: @p work that never ends is named by the test's timeout.
 */
template <class Work>
void pump_beside(tr::net::wait_module_t& io, Work&& work) {
    std::atomic<bool> done{false};
    std::thread beside([&] {
        std::forward<Work>(work)();
        done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire)) (void)io.run_once(kPumpPassMs);
    beside.join();
}

}  // namespace tr::testing
