/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief lwIP's options for the Unix port with an OS (`NO_SYS` 0), the build the lwip-sockets
 *        block runs on a Linux host (#3258).
 *
 * The socket layer is set as ESP-IDF sets it for a chip, so the host meets the rules a chip's
 * stack applies: the tcpip thread with the core lock taken by the calling thread
 * (`LWIP_TCPIP_CORE_LOCKING`, and `_INPUT` for the input path), a semaphore per thread and full
 * duplex sockets, every TCP write copied into one pbuf (`LWIP_NETIF_TX_SINGLE_PBUF`), and
 * ESP-IDF's default TCP sizes and mailboxes. What differs is the host's:
 *
 * - **The C library's socket types and constants.** The socket layer is built against the
 *   host's `<sys/socket.h>` (`LWIP_SOCKET_EXTERNAL_HEADERS`, the Unix port's `posixlib`
 *   headers), so a link compiled against the POSIX headers calls lwIP with the same
 *   `sockaddr`, `msghdr` and `MSG_*` values. The calls reach lwIP through the block's
 *   descriptor dispatch (`socket_dispatch.c`).
 * - **Descriptors from 2048 up** (`LWIP_SOCKET_OFFSET`), clear of the process's own, which the
 *   dispatch tells apart by number, as ESP-IDF's VFS does.
 * - **128 sockets**, so one process holds both ends of every connection a suite makes.
 * - **The C library's heap** for lwIP's memory and pools, so a sanitizer sees it.
 * - **The loopback interface** at 127.0.0.1: both ends of a connection live in the process,
 *   and no TAP device or privilege is needed.
 * - **The core-lock check** (`LWIP_ASSERT_CORE_LOCKED`, with the tcpip thread marked by
 *   `LWIP_MARK_TCPIP_THREAD`): a call into lwIP's core without the lock fails an assertion,
 *   which a chip's default configuration does not check (ESP-IDF's
 *   `CONFIG_LWIP_CHECK_THREAD_SAFETY` turns it on).
 */
#ifndef LIBTRACER_LWIP_UNIX_SYS_LWIPOPTS_H
#define LIBTRACER_LWIP_UNIX_SYS_LWIPOPTS_H

#define NO_SYS 0
#define LWIP_TCPIP_CORE_LOCKING 1
#define LWIP_TCPIP_CORE_LOCKING_INPUT 1
#define LWIP_NETCONN_SEM_PER_THREAD 1
#define LWIP_NETCONN_FULLDUPLEX 1

/* The socket layer, on the host's socket types. */
#define LWIP_SOCKET 1
#define LWIP_NETCONN 1
#define LWIP_COMPAT_SOCKETS 0
#define LWIP_POSIX_SOCKETS_IO_NAMES 0
#define LWIP_SOCKET_OFFSET 2048
#define LWIP_SOCKET_SELECT 0
#define LWIP_SOCKET_POLL 1
#define LWIP_SOCKET_EXTERNAL_HEADERS 1
#define LWIP_SOCKET_EXTERNAL_HEADER_SOCKETS_H "posix/sockets.h"
#define LWIP_SOCKET_EXTERNAL_HEADER_INET_H "posix/inet.h"
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1
#define MEMP_NUM_NETCONN 128
#define LWIP_SO_SNDTIMEO 1
#define LWIP_SO_RCVTIMEO 1
#define LWIP_SO_RCVBUF 1
#define SO_REUSE 1
#define SO_REUSE_RXTOALL 1

/* Memory: the C library's heap. */
#define MEM_LIBC_MALLOC 1
#define MEMP_MEM_MALLOC 1
#define MEM_ALIGNMENT 8

/* IPv4 over the loopback interface only. */
#define LWIP_IPV4 1
#define LWIP_IPV6 0
#define LWIP_ARP 0
#define LWIP_ETHERNET 0
#define LWIP_ICMP 1
#define LWIP_RAW 0
#define LWIP_DHCP 0
#define LWIP_AUTOIP 0
#define LWIP_IGMP 0
#define LWIP_DNS 0
#define LWIP_UDP 1
#define LWIP_TCP 1
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_HAVE_LOOPIF 1
#define LWIP_LOOPBACK_MAX_PBUFS 0

/* TCP and the mailboxes as ESP-IDF's defaults set them. */
#define TCP_MSS 1440
#define TCP_SND_BUF (4 * TCP_MSS)
#define TCP_WND (4 * TCP_MSS)
#define TCP_OVERSIZE TCP_MSS
#define LWIP_NETIF_TX_SINGLE_PBUF 1
#define LWIP_TCP_KEEPALIVE 1
#define TCPIP_MBOX_SIZE 32
#define DEFAULT_TCP_RECVMBOX_SIZE 6
#define DEFAULT_UDP_RECVMBOX_SIZE 6
#define DEFAULT_ACCEPTMBOX_SIZE 6

#define LWIP_STATS 0

/* Espressif's lwIP asks every lwipopts.h for its extension switches: all off, plain lwIP. */
#define ESP_LWIP 0
#define ESP_LWIP_IGMP_TIMERS_ONDEMAND 0
#define ESP_LWIP_MLD6_TIMERS_ONDEMAND 0
#define ESP_LWIP_DHCP_FINE_TIMERS_ONDEMAND 0
#define ESP_LWIP_DNS_TIMERS_ONDEMAND 0
#define DHCP_DOES_ARP_CHECK 0

/* A call into the core without the lock fails an assertion (the Unix port's check). The check
   is live only once the tcpip thread is marked, so the mark is stated here too, not left to
   the port's sys_arch.h. */
#ifdef __cplusplus
extern "C" {
#endif
void sys_check_core_locking(void);
void sys_mark_tcpip_thread(void);
#ifdef __cplusplus
}
#endif
#define LWIP_ASSERT_CORE_LOCKED() sys_check_core_locking()
#define LWIP_MARK_TCPIP_THREAD() sys_mark_tcpip_thread()

#endif /* LIBTRACER_LWIP_UNIX_SYS_LWIPOPTS_H */
