/**
 * @file
 * @brief A host model of the lwIP and FreeRTOS calls the wait module's lwIP adapter makes
 *        (`wait_lwip.cpp`, #2148), so its conformance suite runs on a Linux host until lwIP
 *        itself does (#3258).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * What it stands in for, and how:
 *
 * - **A socket's netconn and its event callback.** Every host descriptor is an lwIP socket of
 *   the same number (`LWIP_SOCKET_OFFSET` 0, `NUM_SOCKETS` `FD_SETSIZE`). A socket hooked under
 *   the core is watched by the model's tcpip thread, an edge-triggered `epoll` set: each edge
 *   the kernel reports (a segment or a connection arrived, send room freed, the socket failed)
 *   is one netconn event, delivered under the core lock as lwIP delivers it.
 * - **The socket's marks** (`rcvevent`, `sendevent`, `errevent`), which lwIP's `select` reads:
 *   read from the descriptor's level when the adapter reads them (`poll` with no wait).
 * - **The core lock** (`tcpip_api_call`), one mutex the tcpip thread holds while it delivers.
 * - **A FreeRTOS binary semaphore**, over a mutex and a condition variable, ticks in ms.
 *
 * The packet buffers stay in the kernel, as they stay on the socket in lwIP.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace tr::testing::lwip_model {

/** @brief Semaphore gives so far: one per doorbell the adapter rang. */
[[nodiscard]] std::size_t gives() noexcept;

/** @brief Deliver @p n receive events for socket @p fd under the core lock, as lwIP's input
 *         does for a burst of @p n segments. */
void receive_burst(int fd, int n) noexcept;

/** @brief Stop delivering the kernel's events for socket @p fd , so a test delivers its own
 *         (@ref receive_burst) and nothing else. */
void unwatch(int fd) noexcept;

/** @brief Enter lwIP's critical section, which the model makes the core lock: lwIP's tcpip
 *         task outranks the driver, so the driver never reads a socket's marks in the middle
 *         of an input burst. */
void protect() noexcept;
/** @brief Leave it. */
void unprotect() noexcept;

}  // namespace tr::testing::lwip_model
