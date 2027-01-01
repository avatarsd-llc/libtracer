/**
 * @file
 * @brief The stm32-freertos platform's default configuration fragment (ADR-0068, #3262): a build
 *        that supplies no `libtracer/config_override.hpp` of its own binds `stm32_config_t`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <libtracer/platform/stm32_config.hpp>

namespace tr::graph {

using config_t = stm32_config_t;

}  // namespace tr::graph
