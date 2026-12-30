/**
 * @file
 * @brief Must NOT compile (#3353): the by-reference policy on with
 *        `LIBTRACER_SEND_BY_REF_MIN` while lwIP's options force every write to copy
 *        (`LWIP_NETIF_TX_SINGLE_PBUF=1`). Built with `-fsyntax-only` by ctest, which passes on
 *        the refusal's text.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "tcp_send.hpp"
