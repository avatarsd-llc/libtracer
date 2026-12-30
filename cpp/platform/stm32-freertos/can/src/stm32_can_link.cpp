/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `stm32_can_link_t` over the `hal_can` functions of the controller the build selects.
 */

#include "libtracer/stm32_can/stm32_can_link.hpp"

#include <mutex>
#include <utility>

#include "freertos/task.h"
#include "libtracer/core/reclaim.hpp"
#include "libtracer/platform/wait.hpp"

namespace tr::net {

namespace {
/** @brief The frame length no received frame has: the destructor's word to the dispatch task. */
constexpr std::uint8_t kStop = 0xFF;
}  // namespace

stm32_can_link_t::stm32_can_link_t(hal_can::handle_t& controller,
                                   const stm32_can_link_config_t& config)
    : hal_(&controller),
      src_(&config.memory.state_or_default()),
      stack_src_(&config.memory.stack_or_default()),
      rx_bytes_(std::size_t{config.rx_queue_depth} * sizeof(can_frame_data_t)),
      tx_room_(xSemaphoreCreateBinaryStatic(&tx_room_buf_)),
      // Up to the next tick: a window below one tick would not wait at all.
      tx_window_(static_cast<TickType_t>(
          (std::uint64_t{config.tx_timeout_ms} * configTICK_RATE_HZ + 999U) / 1000U)),
      stack_size_(config.stack_size) {
    if constexpr (!graph::reclaim_policy_t::kDefersToDispatchExit) return;
    rx_storage_ = src_->try_alloc(rx_bytes_, alignof(can_frame_data_t));
    if (rx_storage_ == nullptr) return;
    rx_queue_ = xQueueCreateStatic(config.rx_queue_depth, sizeof(can_frame_data_t),
                                   static_cast<std::uint8_t*>(rx_storage_), &rx_queue_buf_);
    ok_ = rx_queue_ != nullptr && hal_can::start(*hal_);
}

stm32_can_link_t::~stm32_can_link_t() {
    {
        // Every writer past this lock sees the close; the ones before it are in writers_.
        const std::lock_guard lock(write_m_);
        closing_.store(true, std::memory_order_relaxed);
        if (ok_) hal_can::stop(*hal_);
    }
    while (writers_.load(std::memory_order_acquire) != 0) {
        (void)xSemaphoreGive(tx_room_);
        vTaskDelay(1);
    }
    if (thread_.joinable()) {
        can_frame_data_t last;
        last.len = kStop;
        (void)xQueueSend(rx_queue_, &last, portMAX_DELAY);
        thread_.join();
    }
    vSemaphoreDelete(tx_room_);
    if (rx_queue_ != nullptr) vQueueDelete(rx_queue_);
    if (rx_storage_ != nullptr) src_->release(rx_storage_, rx_bytes_, alignof(can_frame_data_t));
}

void stm32_can_link_t::on_receive(rx_fn_t rx) { rx_ = std::move(rx); }

void stm32_can_link_t::start() {
    if (!ok_ || thread_.joinable()) return;
    if (thread_.start([](void* self) { static_cast<stm32_can_link_t*>(self)->run(); }, this,
                      stack_size_, "can_rx", *stack_src_))
        (void)hal_can::start_rx(*hal_);
}

void stm32_can_link_t::run() {
    const callback_thread_scope_t delivering;  // a removal delivered here waits for nothing
    can_frame_data_t frame;
    while (xQueueReceive(rx_queue_, &frame, portMAX_DELAY) == pdTRUE && frame.len != kStop)
        if (rx_ && !closing_.load(std::memory_order_relaxed)) rx_(frame);
}

bool stm32_can_link_t::submit(const can_frame_data_t& frame, bool& full) noexcept {
    const std::lock_guard lock(write_m_);
    full = false;
    if (closing_.load(std::memory_order_relaxed)) return false;
    if (!hal_can::has_room(*hal_)) {
        full = true;
        return false;
    }
    const bool sent = hal_can::send(*hal_, frame);
    // One give may stand for several completed transmits: pass the room on to the next writer.
    if (hal_can::has_room(*hal_)) (void)xSemaphoreGive(tx_room_);
    return sent;
}

void stm32_can_link_t::write_raw(const can_frame_data_t& frame) {
    if (!ok_ || (frame.fd && !hal_can::kFd) || !can_tx_admissible(frame)) return;
    writers_.fetch_add(1, std::memory_order_relaxed);
    bool full = false;
    bool sent = submit(frame, full);
    while (!sent && full && xSemaphoreTake(tx_room_, tx_window_) == pdTRUE)
        sent = submit(frame, full);
    if (!sent) tx_dropped_.fetch_add(1, std::memory_order_relaxed);
    writers_.fetch_sub(1, std::memory_order_release);
}

void stm32_can_link_t::rx_isr() noexcept {
    BaseType_t woken = pdFALSE;
    can_frame_data_t frame;
    bool admit = false;
    while (hal_can::receive(*hal_, frame, admit))
        if (admit && xQueueSendFromISR(rx_queue_, &frame, &woken) != pdTRUE)
            rx_dropped_.fetch_add(1, std::memory_order_relaxed);
    portYIELD_FROM_ISR(woken);
}

void stm32_can_link_t::tx_isr() noexcept {
    BaseType_t woken = pdFALSE;
    (void)xSemaphoreGiveFromISR(tx_room_, &woken);
    portYIELD_FROM_ISR(woken);
}

}  // namespace tr::net
