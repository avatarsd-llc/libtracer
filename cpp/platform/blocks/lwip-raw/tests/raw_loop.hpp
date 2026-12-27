/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The application's main loop over the lwip-raw block (#2149), as a bare-metal target
 *        runs it, and the probe the block's suites attach to the wait module.
 *
 * One turn of the loop feeds lwIP (`netif_poll_all` delivers what the interfaces received,
 * `sys_check_timeouts` runs lwIP's own timers from the application's clock, `sys_now`), then
 * runs one pass of the node's wait module, which fires every socket that is ready, and then
 * the application does its own work and sleeps until its next turn. libtracer runs no thread,
 * keeps no timer and reads no clock: every deadline is the application's.
 */
#pragma once

#include <lwip/netif.h>
#include <lwip/timeouts.h>

#include <chrono>
#include <cstdint>
#include <thread>

#include "libtracer/platform/wait.hpp"

namespace tr::testing {

/** @brief One turn of the application's main loop. */
inline void turn(tr::net::wait_module_t& waits) {
    netif_poll_all();
    sys_check_timeouts();
    (void)waits.run_once(0);
    // The application's own sleep (a bare-metal target waits for its next interrupt): lwIP's
    // timers, a delayed ACK among them, run from its clock.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

/** @brief Turn the loop until @p done holds, for up to about 5 s. @p done is asked once a
 *         turn and never again once it held, so it may take what it found (a connection, a
 *         datagram). */
template <class Pred>
bool pump(tr::net::wait_module_t& waits, Pred done) {
    for (int i = 0; i < 5000; ++i) {
        if (done()) return true;
        turn(waits);
    }
    return false;
}

/** @brief A wait source that records what it was fired with. */
struct probe_t {
    tr::net::wait_source_t src{}; /**< @brief The registration. */
    std::uint8_t seen = 0;        /**< @brief Every ready bit fired since the last reset. */
    int fires = 0;                /**< @brief Fires since the last reset. */

    /** @brief A probe on socket @p fd , writing to nothing but its own record. */
    explicit probe_t(int fd) {
        src.fire = [](void* ctx, tr::net::wait_source_t& /*self*/, std::uint8_t ready) {
            auto& p = *static_cast<probe_t*>(ctx);
            p.seen = static_cast<std::uint8_t>(p.seen | ready);
            ++p.fires;
        };
        src.ctx = this;
        src.fd.store(fd);
    }
    probe_t(const probe_t&) = delete;
    probe_t& operator=(const probe_t&) = delete;

    /** @brief Forget what was fired. */
    void reset() noexcept {
        seen = 0;
        fires = 0;
    }
    /** @brief Whether bit @p r was fired since the last reset. */
    [[nodiscard]] bool saw(tr::net::ready_t r) const noexcept {
        return (seen & static_cast<std::uint8_t>(r)) != 0;
    }
};

}  // namespace tr::testing
