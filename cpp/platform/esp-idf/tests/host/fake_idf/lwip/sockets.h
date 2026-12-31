/**
 * @file
 * @brief Host stand-in for lwIP's descriptor range (see api.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#define NUM_SOCKETS 10        /**< @brief ESP-IDF's CONFIG_LWIP_MAX_SOCKETS default. */
#define LWIP_SOCKET_OFFSET 54 /**< @brief ESP-IDF's: FD_SETSIZE - CONFIG_LWIP_MAX_SOCKETS. */
