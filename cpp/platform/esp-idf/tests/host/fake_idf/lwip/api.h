/**
 * @file
 * @brief Host stand-in for lwIP's netconn API: the types the wait adapter's socket half names
 * (#2261).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The TWAI suites compile the real wait_lwip.cpp, whose TWAI half (a source with no socket) is
 * under test and calls no lwIP function. Its socket half only has to compile: lwIP itself is
 * exercised by the lwip-sockets block's suites on lwIP's Unix port. fake_twai.cpp defines the two
 * functions declared across these headers, and counts the calls so a suite can assert there are
 * none.
 */
#pragma once

#include <stdint.h>

typedef int8_t err_t;   /**< @brief lwIP's error type. */
typedef uint16_t u16_t; /**< @brief lwIP's 16-bit count. */
#define ERR_OK 0        /**< @brief Success. */
#define ERR_ARG (-16)   /**< @brief Illegal argument. */

/** @brief lwIP's netconn events. */
enum netconn_evt {
    NETCONN_EVT_RCVPLUS,
    NETCONN_EVT_RCVMINUS,
    NETCONN_EVT_SENDPLUS,
    NETCONN_EVT_SENDMINUS,
    NETCONN_EVT_ERROR
};
struct netconn;
/** @brief A netconn's event callback. */
typedef void (*netconn_callback)(struct netconn*, enum netconn_evt, u16_t);
/** @brief The two fields of a netconn the adapter reads. */
struct netconn {
    netconn_callback callback; /**< @brief Its event callback. */
    struct {
        int socket; /**< @brief The descriptor. */
    } callback_arg; /**< @brief Its argument. */
};
