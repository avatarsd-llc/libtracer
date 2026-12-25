/**
 * @file
 * @brief Host model: lwIP's types and its critical section (see lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <cstdint>

using u8_t = std::uint8_t;   /**< @brief lwIP's byte. */
using u16_t = std::uint16_t; /**< @brief lwIP's 16-bit word. */
using s16_t = std::int16_t;  /**< @brief lwIP's signed 16-bit word. */
using err_t = std::int8_t;   /**< @brief lwIP's error code. */

/** @brief Success. */
constexpr err_t ERR_OK = 0;
/** @brief An illegal argument. */
constexpr err_t ERR_ARG = -16;

#include "lwip_model.hpp"

/** @brief The critical section's saved state: none, the section is the model's core lock. */
#define SYS_ARCH_DECL_PROTECT(lev) int lev = 0
/** @brief Enter the critical section (`tr::testing::lwip_model::protect`). */
#define SYS_ARCH_PROTECT(lev) ((void)(lev), tr::testing::lwip_model::protect())
/** @brief Leave the critical section. */
#define SYS_ARCH_UNPROTECT(lev) ((void)(lev), tr::testing::lwip_model::unprotect())
