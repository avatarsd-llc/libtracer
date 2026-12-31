/**
 * @file
 * @brief `driven_wait_t` — the node's wait module with the thread that drives it, as the TWAI
 *        suites' application (#2261).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The module is the real one, `wait_lwip.cpp`, over fake_twai.cpp's semaphore. Declare it before
 * the link it is given to: the link detaches as it is destroyed, and must outlive nothing here.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <thread>

#include "libtracer/platform/wait.hpp"

/** @brief A wait module and its driving thread. */
struct driven_wait_t {
    tr::net::wait_module_t module; /**< @brief What a link's config names. */
    std::atomic<std::size_t> passes{
        0}; /**< @brief Finished passes: what a quiet bus must not add. */
    std::thread driver{[this] {
        while (module.run_once(tr::net::wait_module_t::kWaitForever)) passes.fetch_add(1);
    }}; /**< @brief The application's task. */

    driven_wait_t() = default;
    driven_wait_t(const driven_wait_t&) = delete;
    driven_wait_t& operator=(const driven_wait_t&) = delete;
    ~driven_wait_t() {
        module.stop();
        driver.join();
    }
};
