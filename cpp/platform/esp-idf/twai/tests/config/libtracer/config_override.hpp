/**
 * @file
 * @brief The TWAI host suites' configuration: a chip's wait module (#2261).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The TWAI link waits on the lwip-sockets adapter's module, which a host build of the library does
 * not compile, so these suites build the few core sources they need themselves, with this fragment.
 * It is searched ahead of whatever preset the CI leg binds, and says what the ESP-IDF component's
 * generated fragment says on a chip.
 */
#pragma once

namespace tr::graph {

/** @brief The defaults on lwIP's wait adapter. */
struct twai_host_config_t : default_config_t {
    static constexpr bool kListedWaitSources = true;
    static constexpr bool kBusLinks = true;
};

using config_t = twai_host_config_t;

}  // namespace tr::graph
