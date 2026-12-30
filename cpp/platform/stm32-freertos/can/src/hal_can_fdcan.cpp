/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `hal_can` over the FDCAN HAL driver (STM32 H5, H7, G4 and the like).
 */

#include <array>
#include <cstddef>
#include <cstdint>

#include "libtracer/stm32_can/hal_can.hpp"

namespace tr::net::hal_can {

namespace {

/** @brief Every transmit buffer of the FIFO: 32 on an H7, three on an H5 or G4. */
#if defined(FDCAN_TX_BUFFER31)
constexpr std::uint32_t kTxBuffers = 0xFFFFFFFFU;
#else
constexpr std::uint32_t kTxBuffers = FDCAN_TX_BUFFER0 | FDCAN_TX_BUFFER1 | FDCAN_TX_BUFFER2;
#endif

/** @brief One DLC: its data length and the HAL's spelling of it, which moved between releases. */
struct dlc_t {
    std::uint8_t len;   /**< @brief Bytes. */
    std::uint32_t code; /**< @brief `FDCAN_DLC_BYTES_*`. */
};
constexpr std::array<dlc_t, 16> kDlc{{{0, FDCAN_DLC_BYTES_0},
                                      {1, FDCAN_DLC_BYTES_1},
                                      {2, FDCAN_DLC_BYTES_2},
                                      {3, FDCAN_DLC_BYTES_3},
                                      {4, FDCAN_DLC_BYTES_4},
                                      {5, FDCAN_DLC_BYTES_5},
                                      {6, FDCAN_DLC_BYTES_6},
                                      {7, FDCAN_DLC_BYTES_7},
                                      {8, FDCAN_DLC_BYTES_8},
                                      {12, FDCAN_DLC_BYTES_12},
                                      {16, FDCAN_DLC_BYTES_16},
                                      {20, FDCAN_DLC_BYTES_20},
                                      {24, FDCAN_DLC_BYTES_24},
                                      {32, FDCAN_DLC_BYTES_32},
                                      {48, FDCAN_DLC_BYTES_48},
                                      {64, FDCAN_DLC_BYTES_64}}};

}  // namespace

bool start(handle_t& h) noexcept {
    return HAL_FDCAN_ActivateNotification(&h, FDCAN_IT_TX_COMPLETE, kTxBuffers) == HAL_OK &&
           HAL_FDCAN_Start(&h) == HAL_OK;
}

bool start_rx(handle_t& h) noexcept {
    return HAL_FDCAN_ActivateNotification(&h, FDCAN_IT_RX_FIFO0_NEW_MESSAGE, 0) == HAL_OK;
}

void stop(handle_t& h) noexcept {
    (void)HAL_FDCAN_DeactivateNotification(&h,
                                           FDCAN_IT_RX_FIFO0_NEW_MESSAGE | FDCAN_IT_TX_COMPLETE);
    (void)HAL_FDCAN_Stop(&h);
}

bool has_room(handle_t& h) noexcept { return HAL_FDCAN_GetTxFifoFreeLevel(&h) != 0; }

bool send(handle_t& h, const can_frame_data_t& frame) noexcept {
    // The smallest DLC that holds the frame: exact for every length the framing layer emits.
    std::size_t i = 0;
    while (kDlc[i].len < frame.len) ++i;
    FDCAN_TxHeaderTypeDef hdr{};
    hdr.Identifier = frame.id;
    hdr.IdType = FDCAN_EXTENDED_ID;
    hdr.TxFrameType = FDCAN_DATA_FRAME;
    hdr.DataLength = kDlc[i].code;
    hdr.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
    // The HAL's own frame format decides: a bit-rate switch is asked for exactly where the
    // application configured the controller for one.
    hdr.BitRateSwitch =
        frame.fd && h.Init.FrameFormat == FDCAN_FRAME_FD_BRS ? FDCAN_BRS_ON : FDCAN_BRS_OFF;
    hdr.FDFormat = frame.fd ? FDCAN_FD_CAN : FDCAN_CLASSIC_CAN;
    hdr.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
    return HAL_FDCAN_AddMessageToTxFifoQ(
               &h, &hdr, reinterpret_cast<const std::uint8_t*>(frame.data.data())) == HAL_OK;
}

bool receive(handle_t& h, can_frame_data_t& out, bool& admit) noexcept {
    FDCAN_RxHeaderTypeDef hdr{};
    if (HAL_FDCAN_GetRxFifoFillLevel(&h, FDCAN_RX_FIFO0) == 0 ||
        HAL_FDCAN_GetRxMessage(&h, FDCAN_RX_FIFO0, &hdr,
                               reinterpret_cast<std::uint8_t*>(out.data.data())) != HAL_OK)
        return false;
    // The controller queues no error frame, so that leg is false by construction.
    admit =
        can_rx_admissible(hdr.IdType == FDCAN_EXTENDED_ID, hdr.RxFrameType == FDCAN_REMOTE_FRAME,
                          /*error=*/false);
    out.id = hdr.Identifier;
    out.fd = hdr.FDFormat == FDCAN_FD_CAN;
    out.len = 0;
    for (const dlc_t& d : kDlc)
        if (d.code == hdr.DataLength) out.len = d.len;
    // A classic frame may carry a DLC of 9 to 15, which means 8 bytes.
    if (const std::uint8_t cap = can_max_len(out.fd); out.len > cap) out.len = cap;
    return true;
}

}  // namespace tr::net::hal_can
