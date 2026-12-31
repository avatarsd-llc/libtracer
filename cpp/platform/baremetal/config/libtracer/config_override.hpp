/**
 * @file
 * @brief The baremetal platform's default configuration fragment (ADR-0068, #3260): a build that
 *        supplies no `libtracer/config_override.hpp` of its own binds `baremetal_config_t`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <libtracer/platform/baremetal_config.hpp>

namespace tr::graph {

using config_t = baremetal_config_t;

}  // namespace tr::graph
