/**
 * @file
 * @brief CI preset: the instrumented test build on lwIP's Unix port (#3258), with the lwIP wait
 *        adapter's list link bound.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The `build-test-lwip-unix` job of `core-ci.yml` configures the linux platform with
 * `-DLIBTRACER_LINUX_LWIP=ON` and puts this directory on the include path
 * (`-DCMAKE_CXX_FLAGS=-I<this dir>`). That platform compiles `wait_lwip.cpp`, which needs
 * `kListedWaitSources` bound, as the ESP-IDF component binds it for a chip; so the build runs
 * no link thread, and every socket link waits on a module, as on a chip. The test build's
 * instrumented preset yields to this one, so it restates that preset's members the suites run
 * here read.
 */
#pragma once

#include <cstddef>

namespace tr::graph {

/** @brief The instrumented test configuration, with every wait source linked into the lwIP
 *         adapter's list. */
struct ci_lwip_unix_config_t : default_config_t {
    static constexpr bool kListedWaitSources = true;
    static constexpr bool kInstrumentCounters = true;
    static constexpr bool kFaultInjection = true;
    static constexpr bool kBusLinks = true;
    static constexpr bool kSelfHealLinks = true;
    static constexpr bool kCreationHooks = true;
    static constexpr bool kSessionAdmission = true;
    static constexpr std::size_t kLastingNames = 4;
    /** @brief A host receives a borrowed UDP datagram on the stack (#2142). */
    static constexpr std::size_t kUdpStackScratchBytes = 16384;
};

using config_t = ci_lwip_unix_config_t;

}  // namespace tr::graph
