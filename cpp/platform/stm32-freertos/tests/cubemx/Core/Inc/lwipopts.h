/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief lwIP's options for a node on FreeRTOS, with the socket layer libtracer's links call.
 *
 * Two of them are what the stm32-freertos platform asks for: `LWIP_COMPAT_SOCKETS` 2 and
 * `LWIP_POSIX_SOCKETS_IO_NAMES` 1 give the socket calls their POSIX names as functions. CubeMX's
 * default, 1, makes them macros, which rewrite every class member called `send` or `close`.
 */
#pragma once

#define NO_SYS 0
#define LWIP_SOCKET 1
#define LWIP_NETCONN 1
#define LWIP_COMPAT_SOCKETS 2
#define LWIP_POSIX_SOCKETS_IO_NAMES 1
#define LWIP_TCPIP_CORE_LOCKING 1
#define LWIP_TIMEVAL_PRIVATE 0
#define LWIP_SO_RCVTIMEO 1
#define LWIP_SO_SNDTIMEO 1
#define SO_REUSE 1
#define LWIP_TCP_KEEPALIVE 1

#define MEM_ALIGNMENT 4
#define MEM_SIZE (16 * 1024)
#define TCPIP_THREAD_STACKSIZE 1024
#define TCPIP_THREAD_PRIO 24
#define TCPIP_MBOX_SIZE 16
#define DEFAULT_THREAD_STACKSIZE 512
#define DEFAULT_TCP_RECVMBOX_SIZE 6
#define DEFAULT_UDP_RECVMBOX_SIZE 6
#define DEFAULT_ACCEPTMBOX_SIZE 6

/* No Ethernet driver in this project: the loopback interface alone. */
#define LWIP_HAVE_LOOPIF 1
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_STATS 0
