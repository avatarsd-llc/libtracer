/**
 * @file
 * @brief Test fixture — the stm32-freertos configuration with `hazard_slot_t` bound, which
 *        `vertex.hpp` must refuse (#3262).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * newlib's libstdc++ has no `atomic_flag::wait`, which the hazard domain's overflow lock blocks
 * in. .github/workflows/stm32-freertos.yml compiles core's spin_slot_guard probe with this
 * directory first on the include path and requires the build to FAIL on that assertion.
 */
#pragma once

#include <libtracer/platform/stm32_config.hpp>

namespace tr::graph {

/** @brief The platform's configuration with the hazard slot bound in place of the default. */
struct hazard_refused_config_t : stm32_config_t {
    using lkv_slot_t = hazard_slot_t;
};

using config_t = hazard_refused_config_t;

}  // namespace tr::graph
