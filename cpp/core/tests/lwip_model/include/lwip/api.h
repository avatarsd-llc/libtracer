/**
 * @file
 * @brief Host model: the netconn and its event callback (see lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include "lwip/sys.h"

/** @brief The events lwIP tells a netconn's callback about. */
enum netconn_evt {
    NETCONN_EVT_RCVPLUS,   /**< @brief Data or a connection arrived. */
    NETCONN_EVT_RCVMINUS,  /**< @brief A read took some. */
    NETCONN_EVT_SENDPLUS,  /**< @brief Send room freed. */
    NETCONN_EVT_SENDMINUS, /**< @brief A send filled it. */
    NETCONN_EVT_ERROR,     /**< @brief The connection failed. */
};

struct netconn;
/** @brief A netconn's event callback. */
using netconn_callback = void (*)(netconn*, netconn_evt, u16_t);

/** @brief A netconn: its callback and the socket index it belongs to. */
struct netconn {
    netconn_callback callback = nullptr; /**< @brief Told of each event. */
    /** @brief The socket's index, as sockets.c sets it. */
    union {
        int socket; /**< @brief The socket index. */
        void* ptr;  /**< @brief Unused by sockets. */
    } callback_arg{};
};
