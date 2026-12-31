/**
 * @file
 * @brief Host stand-in for lwIP's call into its core (see api.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include "lwip/api.h"

/** @brief The call header, the first member of what a caller passes. */
struct tcpip_api_call_data {
    int unused; /**< @brief Placeholder; never read. */
};
/** @brief What runs under the core. */
typedef err_t (*tcpip_api_call_fn)(struct tcpip_api_call_data* call);

/** @brief Run @p fn under lwIP's core. fake_twai.cpp: runs it here, counted. */
err_t tcpip_api_call(tcpip_api_call_fn fn, struct tcpip_api_call_data* call);
