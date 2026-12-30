/**
 * @file
 * @brief CI preset: the lwip-raw block on lwIP's Unix port built `NO_SYS` 1 (#2149), with the
 *        single-executor sync policy and the wait adapter's list link bound.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The `build-test-lwip-unix` job of `core-ci.yml` configures the linux platform with
 * `-DLIBTRACER_LINUX_LWIP_RAW=ON` and puts this directory on the include path
 * (`-DCMAKE_CXX_FLAGS=-I<this dir>`). `NO_SYS` 1 is one executor, the application's main loop,
 * so the build binds `tr::inline_sync_t` with no park table (#2596), and with it runs no link
 * thread; `wait_lwip_raw.cpp` links its sources through their own records, so the build binds
 * `kListedWaitSources`, as a bare-metal platform's fragment does.
 */
#pragma once

#include <cstddef>
#include <libtracer/platform/inline_sync.hpp>

namespace tr::graph {

/** @brief The defaults, on one executor with every wait source in the lwip-raw adapter's
 *         list. */
struct ci_lwip_raw_config_t : default_config_t {
    using sync_t = ::tr::inline_sync_t;
    static constexpr std::size_t kParkStripes = 0;
    static constexpr bool kListedWaitSources = true;
    // The two link modules are opt-in since v0.17.0 (#1670); the build compiles them, as the
    // inline preset's does.
    static constexpr bool kBusLinks = true;
    static constexpr bool kSelfHealLinks = true;
    /** @brief A host receives a borrowed UDP datagram on the stack (#2142). */
    static constexpr std::size_t kUdpStackScratchBytes = 16384;
};

using config_t = ci_lwip_raw_config_t;

}  // namespace tr::graph
