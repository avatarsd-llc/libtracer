/**
 * @file
 * @brief Host stand-in for lwIP's socket record (see api.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include "lwip/api.h"

/** @brief The fields the adapter's readiness check reads. */
struct lwip_sock {
    struct netconn* conn; /**< @brief Its netconn. */
    union {
        void* pbuf;     /**< @brief Data a read left behind. */
    } lastdata;         /**< @brief See @ref lastdata. */
    int16_t rcvevent;   /**< @brief Receive events. */
    uint16_t sendevent; /**< @brief Send room. */
    uint16_t errevent;  /**< @brief Failed. */
};

#ifdef __cplusplus
extern "C"
#endif
    /** @brief The record of socket @p fd . fake_twai.cpp: always null, counted. */
    struct lwip_sock*
    lwip_socket_dbg_get_socket(int fd);
