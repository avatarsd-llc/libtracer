/**
 * @file
 * @brief A stand-in for lwIP's `lwip/opt.h` in the lwip-raw block's host tests (#3353): only
 *        the option the TCP write reads. A test that needs the option set passes it with `-D`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#ifndef LWIP_NETIF_TX_SINGLE_PBUF
/** @brief lwIP's default: a write's segments may chain pbufs that reference its data. */
#define LWIP_NETIF_TX_SINGLE_PBUF 0
#endif
