/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `<sys/socket.h>` on a target with no OS (#3260): the BSD socket types and calls as lwIP
 *        declares them, over a stack built `NO_SYS` 1.
 *
 * lwIP hides its socket types when `LWIP_SOCKET` is 0, as it must be with `NO_SYS` 1, because its
 * own socket layer needs threads. Only the declarations are wanted here, so the option reads 1
 * for this one include and the project's `lwipopts.h` stays as it is. The calls are defined by
 * the lwip-raw block's descriptor table, through `src/bsd_calls.cpp`.
 */
#pragma once

#include <fcntl.h>  // IWYU pragma: keep — first, so lwIP takes newlib's O_NONBLOCK
#include <lwip/opt.h>
#include <sys/time.h>

#if !NO_SYS
#error \
    "libtracer: the baremetal platform runs lwIP with NO_SYS 1; an RTOS has a platform of its own"
#endif

#pragma push_macro("LWIP_SOCKET")
#pragma push_macro("LWIP_COMPAT_SOCKETS")
#pragma push_macro("LWIP_POSIX_SOCKETS_IO_NAMES")
#pragma push_macro("LWIP_TIMEVAL_PRIVATE")
#undef LWIP_SOCKET
#undef LWIP_COMPAT_SOCKETS
#undef LWIP_POSIX_SOCKETS_IO_NAMES
#undef LWIP_TIMEVAL_PRIVATE
#define LWIP_SOCKET 1
#define LWIP_COMPAT_SOCKETS 2          // functions with the POSIX names, not macros
#define LWIP_POSIX_SOCKETS_IO_NAMES 0  // newlib declares close and fcntl
#define LWIP_TIMEVAL_PRIVATE 0         // and timeval
#include <lwip/sockets.h>
#pragma pop_macro("LWIP_SOCKET")
#pragma pop_macro("LWIP_COMPAT_SOCKETS")
#pragma pop_macro("LWIP_POSIX_SOCKETS_IO_NAMES")
#pragma pop_macro("LWIP_TIMEVAL_PRIVATE")

#if !defined(AF_INET)
#error "libtracer: include <sys/socket.h> before <lwip/sockets.h>, which declares nothing by itself"
#endif

/** @brief lwIP keeps a listener's backlog in a byte, and names no bound. */
#define SOMAXCONN 255
/** @brief Taken and ignored by `socket`: every descriptor is nonblocking. */
#define SOCK_NONBLOCK O_NONBLOCK
/** @brief Taken and ignored by `socket`: nothing is ever executed. */
#define SOCK_CLOEXEC 0x80000
