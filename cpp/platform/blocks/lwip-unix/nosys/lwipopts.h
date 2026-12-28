/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief lwIP's options for the Unix port with no OS (`NO_SYS` 1): the build a raw-pcb block
 *        is tested on from a Linux host (#3258, for the lwip-raw block of #2149).
 *
 * As a bare-metal target runs lwIP: no tcpip thread, no socket or netconn layer, no lock. The
 * application's main loop feeds lwIP (`netif_poll_all`, `sys_check_timeouts`) and calls the raw
 * API on the same thread. lwIP's memory is its own static heap and pools, as a microcontroller
 * has it, and a TCP write may go out by reference: `LWIP_NETIF_TX_SINGLE_PBUF` is 0, so
 * `tcp_write` without `TCP_WRITE_FLAG_COPY` queues the caller's bytes until they are
 * acknowledged (#3353). Both ends of a connection live in the process, over the loopback
 * interface at 127.0.0.1.
 */
#ifndef LIBTRACER_LWIP_UNIX_NOSYS_LWIPOPTS_H
#define LIBTRACER_LWIP_UNIX_NOSYS_LWIPOPTS_H

#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0

/* lwIP's own static heap and pools. */
#define MEM_LIBC_MALLOC 0
#define MEMP_MEM_MALLOC 0
#define MEM_ALIGNMENT 8
#define MEM_SIZE (64 * 1024)
#define MEMP_NUM_PBUF 32
#define MEMP_NUM_TCP_PCB 16
#define MEMP_NUM_TCP_PCB_LISTEN 4
#define MEMP_NUM_TCP_SEG 64
#define MEMP_NUM_UDP_PCB 8
#define PBUF_POOL_SIZE 32

/* A host build includes the C library's <arpa/inet.h> beside lwIP's headers (the lwip-raw block's
   socket seam, #2149): htons and friends are its, and lwIP's own are lwip_htons. */
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1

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

/* TCP as ESP-IDF's defaults size it; a write may go out by reference. */
#define TCP_MSS 1440
#define TCP_SND_BUF (4 * TCP_MSS)
#define TCP_WND (4 * TCP_MSS)
#define TCP_SND_QUEUELEN 32
#define TCP_OVERSIZE TCP_MSS
#define LWIP_NETIF_TX_SINGLE_PBUF 0

#define LWIP_STATS 0

/* Espressif's lwIP asks every lwipopts.h for its extension switches: all off, plain lwIP. */
#define ESP_LWIP 0
#define ESP_LWIP_IGMP_TIMERS_ONDEMAND 0
#define ESP_LWIP_MLD6_TIMERS_ONDEMAND 0
#define ESP_LWIP_DHCP_FINE_TIMERS_ONDEMAND 0
#define ESP_LWIP_DNS_TIMERS_ONDEMAND 0
#define DHCP_DOES_ARP_CHECK 0

#endif /* LIBTRACER_LWIP_UNIX_NOSYS_LWIPOPTS_H */
