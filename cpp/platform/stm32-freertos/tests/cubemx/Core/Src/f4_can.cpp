/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/** @file @brief CAN1 (bxCAN) as CubeMX sets it up, and the HAL callbacks it raises. */

#include "app_can.hpp"

static CAN_HandleTypeDef hcan1;

tr::net::hal_can::handle_t* can_init() {
    hcan1.Instance = CAN1;
    hcan1.Init.Prescaler = 6;
    hcan1.Init.Mode = CAN_MODE_NORMAL;
    hcan1.Init.SyncJumpWidth = CAN_SJW_1TQ;
    hcan1.Init.TimeSeg1 = CAN_BS1_11TQ;
    hcan1.Init.TimeSeg2 = CAN_BS2_2TQ;
    hcan1.Init.AutoRetransmission = ENABLE;
    hcan1.Init.TransmitFifoPriority = ENABLE;  // a message's frames leave in the order written
    if (HAL_CAN_Init(&hcan1) != HAL_OK) return nullptr;
    // One all-pass filter to FIFO 0: bxCAN receives nothing without a filter.
    CAN_FilterTypeDef filter{};
    filter.FilterMode = CAN_FILTERMODE_IDMASK;
    filter.FilterScale = CAN_FILTERSCALE_32BIT;
    filter.FilterFIFOAssignment = CAN_FILTER_FIFO0;
    filter.FilterActivation = CAN_FILTER_ENABLE;
    filter.SlaveStartFilterBank = 14;
    if (HAL_CAN_ConfigFilter(&hcan1, &filter) != HAL_OK) return nullptr;
    HAL_NVIC_SetPriority(CAN1_RX0_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(CAN1_RX0_IRQn);
    HAL_NVIC_SetPriority(CAN1_TX_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(CAN1_TX_IRQn);
    return &hcan1;
}

extern "C" {
void CAN1_RX0_IRQHandler() { HAL_CAN_IRQHandler(&hcan1); }
void CAN1_TX_IRQHandler() { HAL_CAN_IRQHandler(&hcan1); }
void HAL_CAN_RxFifo0MsgPendingCallback(CAN_HandleTypeDef*) { g_can->rx_isr(); }
void HAL_CAN_TxMailbox0CompleteCallback(CAN_HandleTypeDef*) { g_can->tx_isr(); }
void HAL_CAN_TxMailbox1CompleteCallback(CAN_HandleTypeDef*) { g_can->tx_isr(); }
void HAL_CAN_TxMailbox2CompleteCallback(CAN_HandleTypeDef*) { g_can->tx_isr(); }
}
