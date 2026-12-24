/**
 * @file
 * @brief Host model: a call run under lwIP's core lock (see lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include "lwip/sys.h"

/** @brief A call's header. */
struct tcpip_api_call_data {
    err_t err = ERR_OK; /**< @brief Unused by the model. */
};
/** @brief A function run under the core. */
using tcpip_api_call_fn = err_t (*)(tcpip_api_call_data*);
/** @brief Run @p fn with @p call under the core lock, and return what it returned. */
err_t tcpip_api_call(tcpip_api_call_fn fn, tcpip_api_call_data* call);
