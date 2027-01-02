/**
 * @file
 * @brief `tr::platform::release_router`: the two-phase router teardown, polled with the POSIX
 *        sleep, for hosts and tests (#3564).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Core sleeps for nothing: `tr::net::fwd_router_t::released` is a query the owner polls at its
 * own pace. A host that has nothing better to do while deliveries drain calls this before it
 * destroys the router. A target with its own scheduler polls `released` from its own loop.
 */
#pragma once

#include <time.h>

#include "libtracer/core/fwd_router.hpp"

namespace tr::platform {

/**
 * @brief Disarm @p router and return once it is released, sleeping @p nap_ns between polls.
 *
 * @p nap_ns is clamped to [0, 999'999'999], the range `nanosleep` accepts, so a nap of a second
 * or more sleeps just under one second per poll instead of failing at once.
 *
 * @pre Not called from inside a callback the graph or the router runs: that callback's own
 *      bracket keeps the router from being released, so this would not return.
 */
inline void release_router(net::fwd_router_t& router, long nap_ns = 20'000) noexcept {
    constexpr long kMaxNap = 999'999'999;
    const long nap_clamped = nap_ns < 0 ? 0 : (nap_ns > kMaxNap ? kMaxNap : nap_ns);
    router.disarm();
    while (!router.released()) {
        const timespec nap{.tv_sec = 0, .tv_nsec = nap_clamped};
        (void)::nanosleep(&nap, nullptr);
    }
}

/**
 * @brief A `tr::net::fwd_router_t` that releases itself before it goes: its destructor runs
 *        @ref release_router first, so an owner whose transports may still be delivering on
 *        other threads can let it go out of scope. For hosts and tests.
 */
struct released_router_t : net::fwd_router_t {
    using net::fwd_router_t::fwd_router_t;
    released_router_t(const released_router_t&) = delete;
    released_router_t& operator=(const released_router_t&) = delete;
    released_router_t(released_router_t&&) = delete;
    released_router_t& operator=(released_router_t&&) = delete;
    /** @brief Release the router (@ref release_router), then destroy it. */
    ~released_router_t() { release_router(*this); }
};

}  // namespace tr::platform
