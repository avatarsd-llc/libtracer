/**
 * @file
 * @brief The FDCAN controller through ST's HAL, as `stm32_can_link_t` calls it (#3262).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The platform's `LIBTRACER_STM32_CAN` puts one of two folders with this header name on the
 * include path (`fdcan` or `bxcan`) and compiles the matching `hal_can_fdcan.cpp`. The HAL header
 * is per family, so it comes through the `main.h` CubeMX generates.
 */
#pragma once

#include "libtracer/can/transport_can.hpp"
#include "main.h"

namespace tr::net::hal_can {

/** @brief The HAL handle the application's `MX_*_Init` filled. */
using handle_t = FDCAN_HandleTypeDef;

/** @brief Whether this controller carries CAN-FD frames. */
inline constexpr bool kFd = true;

/** @brief Start the controller and its transmit-complete interrupt. */
[[nodiscard]] bool start(handle_t& h) noexcept;
/** @brief Enable the RX FIFO 0 interrupt; frames the FIFO already holds raise it at once. */
[[nodiscard]] bool start_rx(handle_t& h) noexcept;
/** @brief Stop both interrupts and the controller; a pending frame is abandoned. */
void stop(handle_t& h) noexcept;
/** @brief Whether the controller can take a frame now. */
[[nodiscard]] bool has_room(handle_t& h) noexcept;
/** @brief Copy @p frame into the controller; false when it did not take it. */
[[nodiscard]] bool send(handle_t& h, const can_frame_data_t& frame) noexcept;
/**
 * @brief Take the oldest frame of RX FIFO 0.
 * @param h     The controller.
 * @param out   Filled when @p admit is true.
 * @param admit Whether the frame may cross the seam (@ref tr::net::can_rx_admissible).
 * @return false when the FIFO is empty.
 */
[[nodiscard]] bool receive(handle_t& h, can_frame_data_t& out, bool& admit) noexcept;

}  // namespace tr::net::hal_can
