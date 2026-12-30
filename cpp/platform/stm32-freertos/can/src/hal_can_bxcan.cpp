/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `hal_can` over the bxCAN HAL driver (STM32 F1, F4, F7, L4 and the like). Classic CAN.
 */

#include <cstdint>

#include "libtracer/stm32_can/hal_can.hpp"

namespace tr::net::hal_can {

bool start(handle_t& h) noexcept {
    return HAL_CAN_Start(&h) == HAL_OK &&
           HAL_CAN_ActivateNotification(&h, CAN_IT_TX_MAILBOX_EMPTY) == HAL_OK;
}

bool start_rx(handle_t& h) noexcept {
    return HAL_CAN_ActivateNotification(&h, CAN_IT_RX_FIFO0_MSG_PENDING) == HAL_OK;
}

void stop(handle_t& h) noexcept {
    (void)HAL_CAN_DeactivateNotification(&h, CAN_IT_RX_FIFO0_MSG_PENDING | CAN_IT_TX_MAILBOX_EMPTY);
    (void)HAL_CAN_Stop(&h);
}

bool has_room(handle_t& h) noexcept { return HAL_CAN_GetTxMailboxesFreeLevel(&h) != 0; }

bool send(handle_t& h, const can_frame_data_t& frame) noexcept {
    CAN_TxHeaderTypeDef hdr{};
    hdr.ExtId = frame.id;
    hdr.IDE = CAN_ID_EXT;
    hdr.RTR = CAN_RTR_DATA;
    hdr.DLC = frame.len;
    hdr.TransmitGlobalTime = DISABLE;
    std::uint32_t mailbox = 0;
    return HAL_CAN_AddTxMessage(&h, &hdr, reinterpret_cast<const std::uint8_t*>(frame.data.data()),
                                &mailbox) == HAL_OK;
}

bool receive(handle_t& h, can_frame_data_t& out, bool& admit) noexcept {
    CAN_RxHeaderTypeDef hdr{};
    if (HAL_CAN_GetRxFifoFillLevel(&h, CAN_RX_FIFO0) == 0 ||
        HAL_CAN_GetRxMessage(&h, CAN_RX_FIFO0, &hdr,
                             reinterpret_cast<std::uint8_t*>(out.data.data())) != HAL_OK)
        return false;
    // The controller queues no error frame, so that leg is false by construction.
    admit = can_rx_admissible(hdr.IDE == CAN_ID_EXT, hdr.RTR == CAN_RTR_REMOTE, /*error=*/false);
    out.id = hdr.ExtId;
    out.fd = false;
    out.len = static_cast<std::uint8_t>(hdr.DLC);  // the HAL cuts it to 8
    return true;
}

}  // namespace tr::net::hal_can
