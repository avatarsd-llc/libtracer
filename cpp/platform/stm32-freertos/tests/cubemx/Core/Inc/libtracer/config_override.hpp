/**
 * @file
 * @brief This application's libtracer configuration (ADR-0068): the platform's, plus the CAN link.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <cstddef>
#include <libtracer/platform/stm32_config.hpp>

namespace tr::graph {

/** @brief The node's knobs. */
struct app_config_t : stm32_config_t {
    static constexpr bool kBusLinks = true;                      // a CAN link names its peers
    static constexpr std::size_t kThreadStackArenaBytes = 4096;  // the CAN link's one task
};

using config_t = app_config_t;

}  // namespace tr::graph
