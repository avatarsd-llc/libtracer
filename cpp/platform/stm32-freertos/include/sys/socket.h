/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `<sys/socket.h>` answered by lwIP's socket layer (#3262), as functions with
 *        their POSIX names.
 */
#pragma once

#include <lwip/sockets.h>

#if LWIP_COMPAT_SOCKETS != 2 || !LWIP_POSIX_SOCKETS_IO_NAMES
#error \
    "libtracer needs LWIP_COMPAT_SOCKETS 2 and LWIP_POSIX_SOCKETS_IO_NAMES 1 in lwipopts.h: 1, \
the default, makes the socket calls macros, which rewrite every member named send or close"
#endif

#if !defined(SOMAXCONN)
/** @brief lwIP keeps a listener's backlog in a byte, and names no bound. */
#define SOMAXCONN 255
#endif
