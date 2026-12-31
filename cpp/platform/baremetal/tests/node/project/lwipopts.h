/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief lwIP's options for a small node with no OS. The baremetal platform asks for `NO_SYS` 1
 *        with the socket and netconn layers off; the rest is this project's sizing.
 */
#pragma once

#define NO_SYS 1
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0
/* Interrupts call nothing of lwIP's here: a driver's hands its frame to the main loop. */
#define SYS_LIGHTWEIGHT_PROT 0

#define MEM_ALIGNMENT 4
#define MEM_SIZE 3072
#define MEMP_NUM_PBUF 4
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_TCP_PCB 3
#define MEMP_NUM_TCP_PCB_LISTEN 1
#define MEMP_NUM_TCP_SEG 8
#define PBUF_POOL_SIZE 4
#define TCP_MSS 536
#define TCP_WND (2 * TCP_MSS)
#define TCP_SND_BUF (2 * TCP_MSS)
#define TCP_SND_QUEUELEN 8

/* No Ethernet driver in this project: the loopback interface alone. */
#define LWIP_HAVE_LOOPIF 1
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_ARP 0
#define LWIP_ETHERNET 0
#define LWIP_RAW 0
#define LWIP_STATS 0
#define LWIP_NOASSERT 1
