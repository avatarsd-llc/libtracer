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
 * @pre Not called from inside a callback the graph or the router runs: that callback's own
 *      bracket keeps the router from being released, so this would not return.
 */
inline void release_router(net::fwd_router_t& router, long nap_ns = 20'000) noexcept {
    router.disarm();
    while (!router.released()) {
        const timespec nap{.tv_sec = 0, .tv_nsec = nap_ns};
        (void)::nanosleep(&nap, nullptr);
    }
}

}  // namespace tr::platform
