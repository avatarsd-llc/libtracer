/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `stm32_can_link_t` over the `hal_can` functions of the controller the build selects.
 */

#include "libtracer/stm32_can/stm32_can_link.hpp"

#include <algorithm>
#include <mutex>
#include <new>
#include <utility>

#include "libtracer/core/reclaim.hpp"
#include "libtracer/platform/wait.hpp"

namespace tr::net {

namespace {
/** @brief The frame length no received frame has: the destructor's word to the dispatch task. */
constexpr std::uint8_t kStop = 0xFF;
}  // namespace

stm32_can_link_t::record_t stm32_can_link_t::pack(const can_frame_data_t& frame) noexcept {
    record_t record{frame.id, frame.len, frame.fd, {}};
    std::copy_n(frame.data.begin(), record.data.size(), record.data.begin());
    return record;
}

can_frame_data_t stm32_can_link_t::unpack(const record_t& record) noexcept {
    can_frame_data_t frame;
    frame.id = record.id;
    frame.fd = record.fd;
    frame.len = record.len;
    std::copy_n(record.data.begin(), record.data.size(), frame.data.begin());
    return frame;
}

stm32_can_link_t::stm32_can_link_t(hal_can::handle_t& controller,
                                   const stm32_can_link_config_t& config)
    : hal_(&controller),
      src_(&config.memory.state_or_default()),
      stack_src_(&config.memory.stack_or_default()),
      rx_depth_(config.rx_queue_depth),
      tx_depth_(config.tx_queue_depth),
      stack_size_(config.stack_size) {
    if constexpr (!graph::reclaim_policy_t::kDefersToDispatchExit) return;
    records_ = static_cast<record_t*>(src_->try_alloc(queue_bytes(), alignof(record_t)));
    if (records_ == nullptr) return;
    rx_queue_ = xQueueCreateStatic(rx_depth_, sizeof(record_t),
                                   reinterpret_cast<std::uint8_t*>(records_), &rx_queue_buf_);
    ok_ = rx_queue_ != nullptr && hal_can::start(*hal_);
}

stm32_can_link_t::~stm32_can_link_t() {
    {
        // Past this section no writer and no tx_isr calls the HAL. Stopping waits on the
        // controller by the HAL's tick, so it is outside.
        const std::lock_guard lock(tx_guard_);
        closing_.store(true, std::memory_order_relaxed);
    }
    if (ok_) hal_can::stop(*hal_);
    if (thread_.joinable()) {
        const record_t last{0, kStop, false, {}};
        (void)xQueueSend(rx_queue_, &last, portMAX_DELAY);
        thread_.join();
    }
    if (rx_queue_ != nullptr) vQueueDelete(rx_queue_);
    if (records_ != nullptr) src_->release(records_, queue_bytes(), alignof(record_t));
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
    record_t record;
    while (xQueueReceive(rx_queue_, &record, portMAX_DELAY) == pdTRUE && record.len != kStop)
        if (rx_ && !closing_.load(std::memory_order_relaxed)) rx_(unpack(record));
}

void stm32_can_link_t::write_raw(const can_frame_data_t& frame) {
    if (!ok_ || (frame.fd && !hal_can::kFd) || !can_tx_admissible(frame)) return;
    // Interrupts are masked for one hand-over to the HAL or one copy, and for what an earlier
    // completion left queued.
    const std::lock_guard lock(tx_guard_);
    drain();
    const bool closing = closing_.load(std::memory_order_relaxed);
    if (!closing && tx_count_ == 0 && hal_can::send(*hal_, frame)) return;
    if (closing || tx_count_ == tx_depth_) {
        tx_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ::new (&records_[rx_depth_ + (tx_head_ + tx_count_) % tx_depth_]) record_t(pack(frame));
    ++tx_count_;
}

void stm32_can_link_t::drain() noexcept {
    while (tx_count_ != 0 && !closing_.load(std::memory_order_relaxed) &&
           hal_can::send(*hal_, unpack(records_[rx_depth_ + tx_head_]))) {
        tx_head_ = (tx_head_ + 1) % tx_depth_;
        --tx_count_;
    }
}

void stm32_can_link_t::tx_isr() noexcept {
    const std::lock_guard lock(tx_guard_);
    drain();
}

void stm32_can_link_t::rx_isr() noexcept {
    BaseType_t woken = pdFALSE;
    can_frame_data_t frame;
    bool admit = false;
    while (hal_can::receive(*hal_, frame, admit))
        if (const record_t record = pack(frame);
            admit && xQueueSendFromISR(rx_queue_, &record, &woken) != pdTRUE)
            rx_dropped_.fetch_add(1, std::memory_order_relaxed);
    portYIELD_FROM_ISR(woken);
}

}  // namespace tr::net
