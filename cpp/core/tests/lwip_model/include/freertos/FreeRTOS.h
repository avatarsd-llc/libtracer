/**
 * @file
 * @brief Host model: FreeRTOS's ticks (see lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <cstdint>

using TickType_t = std::uint32_t; /**< @brief A tick count. */
using BaseType_t = int;           /**< @brief FreeRTOS's result. */
/** @brief The model's tick rate: one tick a millisecond. */
#define configTICK_RATE_HZ 1000U
/** @brief No bound on a wait. */
#define portMAX_DELAY 0xFFFF'FFFFU
/** @brief Success. */
#define pdTRUE 1
