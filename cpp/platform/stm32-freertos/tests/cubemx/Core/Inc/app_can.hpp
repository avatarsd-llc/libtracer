/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/** @file @brief The one line the node shares with its family's CAN setup: the controller. */
#pragma once

#include "libtracer/stm32_can/stm32_can_link.hpp"

/** @brief Set up the CAN controller, as CubeMX's `MX_*_Init` does; null when the HAL refuses. */
tr::net::hal_can::handle_t* can_init();

/** @brief The link the HAL's CAN callbacks forward to, set before the link starts. */
extern tr::net::stm32_can_link_t* g_can;
