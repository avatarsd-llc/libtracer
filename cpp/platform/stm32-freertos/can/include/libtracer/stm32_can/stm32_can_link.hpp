/**
 * @file
 * @brief `stm32_can_link_t` — the STM32 `can_link_t` over ST's HAL, on an FDCAN or a bxCAN
 *        controller (#3262).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The stm32-freertos platform's `bus` seam. It moves raw CAN frames only; the framing,
 * advertisement and reassembly above it are `can_transport_t`'s. Which controller it drives is
 * the platform's `LIBTRACER_STM32_CAN` (`fdcan` or `bxcan`), chosen by which source compiles.
 *
 * **The application owns the controller's setup**, as CubeMX generates it: pins, clocks, bit
 * timing, message RAM and filters (`MX_FDCAN1_Init`, `HAL_CAN_ConfigFilter`), with extended data
 * frames routed to RX FIFO 0. It also owns the HAL's callbacks, which are global functions, and
 * forwards two of them, through a pointer set before @ref tr::net::stm32_can_link_t::start :
 *
 * @code
 * extern "C" void HAL_FDCAN_RxFifo0Callback(FDCAN_HandleTypeDef*, uint32_t) { link->rx_isr(); }
 * extern "C" void HAL_FDCAN_TxBufferCompleteCallback(FDCAN_HandleTypeDef*, uint32_t) {
 *     link->tx_isr();
 * }
 * @endcode
 *
 * On bxCAN they are `HAL_CAN_RxFifo0MsgPendingCallback` and the three
 * `HAL_CAN_TxMailbox*CompleteCallback`. The interrupt's priority must be one FreeRTOS calls are
 * allowed from (`configMAX_SYSCALL_INTERRUPT_PRIORITY`).
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "libtracer/can/transport_can.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/stm32_can/hal_can.hpp"

namespace tr::net {

/** @brief Static configuration of a @ref stm32_can_link_t. */
struct stm32_can_link_config_t {
    std::uint32_t rx_queue_depth = 16; /**< @brief Interrupt to dispatch queue depth, frames. */
    std::uint32_t tx_timeout_ms = 20;  /**< @brief How long a write waits for the controller to
                                            finish a frame before it drops its own, counted. */
    std::size_t stack_size = 0;        /**< @brief The dispatch task's stack in bytes, 0 for the
                                            static thread's default. */
    link_memory_t memory{}; /**< @brief `state` holds the receive queue, `stack` the dispatch
                                 task; both must outlive the link. `rx` and `io` are unused. */
};

/**
 * @brief The STM32 `can_link_t`: 29-bit data frames, CAN-FD where the controller has it.
 *
 * A write copies its frame into the controller, so nothing of the caller's outlives the call.
 * When the controller is full the writer waits for a transmit to complete; one that waits
 * `tx_timeout_ms` without any completing drops its frame and counts it (@ref tx_dropped). The
 * wait holds no lock. An inbound frame is copied to a queue in the interrupt and delivered on the
 * link's own dispatch task, so no user code runs in the interrupt.
 *
 * **Not on a build bound to `reclaim_strict_t`** (#3384): the link delivers on a second task,
 * which that policy rules out, so it is refused there and @ref ok is false.
 */
class stm32_can_link_t final : public can_link_t {
   public:
    /**
     * @brief Draw the queue and start @p controller , initialised by the application.
     * @param controller The HAL handle; it must outlive the link.
     * @param config     Depths, the backpressure window and the link's memory.
     */
    explicit stm32_can_link_t(hal_can::handle_t& controller,
                              const stm32_can_link_config_t& config = {});

    /** @brief Stop the controller, wait out any writer and the dispatch task. No interrupt of
     *         this controller may call @ref rx_isr or @ref tx_isr afterwards. */
    ~stm32_can_link_t();

    stm32_can_link_t(const stm32_can_link_t&) = delete;
    stm32_can_link_t& operator=(const stm32_can_link_t&) = delete;

    /** @brief Write one frame; drops an FD frame on a classic controller. See the class. */
    void write_raw(const can_frame_data_t& frame) override;

    /** @brief Register the inbound-frame sink, before @ref start. */
    void on_receive(rx_fn_t rx) override;

    /** @brief Start the dispatch task and the receive interrupt. What arrived since construction
     *         waits in the controller's FIFO, so set the pointer the HAL callbacks forward
     *         through before this. */
    void start() override;

    /** @brief True when the queue was drawn and the controller started. */
    [[nodiscard]] bool ok() const noexcept { return ok_; }

    /** @brief True once @ref start has started the dispatch task. */
    [[nodiscard]] bool receiving() const noexcept { return thread_.joinable(); }

    /** @brief Frames a full or stopped controller did not take. */
    [[nodiscard]] std::uint32_t tx_dropped() const noexcept {
        return tx_dropped_.load(std::memory_order_relaxed);
    }

    /** @brief Inbound frames dropped because the queue was full. */
    [[nodiscard]] std::uint32_t rx_dropped() const noexcept {
        return rx_dropped_.load(std::memory_order_relaxed);
    }

    /** @brief Drain RX FIFO 0; call from the HAL's RX FIFO 0 callback. */
    void rx_isr() noexcept;

    /** @brief A transmit completed; call from the HAL's transmit-complete callback. */
    void tx_isr() noexcept;

   private:
    /** @brief The dispatch task: the queue to the registered sink. */
    void run();
    /** @brief Try to hand @p frame over under the write lock; @p full tells why it was not. */
    [[nodiscard]] bool submit(const can_frame_data_t& frame, bool& full) noexcept;

    hal_can::handle_t* hal_;                   /**< @brief The controller. */
    mem::block_source_t* src_;                 /**< @brief `memory.state`: the receive queue. */
    mem::block_source_t* stack_src_;           /**< @brief `memory.stack`: the dispatch task. */
    std::size_t rx_bytes_;                     /**< @brief The receive queue's size. */
    void* rx_storage_ = nullptr;               /**< @brief Its records. */
    StaticQueue_t rx_queue_buf_{};             /**< @brief @ref rx_queue_ 's control block. */
    QueueHandle_t rx_queue_ = nullptr;         /**< @brief Interrupt to dispatch task. */
    StaticSemaphore_t tx_room_buf_{};          /**< @brief @ref tx_room_ 's control block. */
    SemaphoreHandle_t tx_room_;                /**< @brief Given when a transmit completes. */
    rx_fn_t rx_;                               /**< @brief The sink, set before @ref start. */
    tr::mutex_t write_m_;                      /**< @brief Serializes submission and teardown. */
    std::atomic<std::uint32_t> writers_{0};    /**< @brief Writers inside @ref write_raw . */
    std::atomic<std::uint32_t> tx_dropped_{0}; /**< @brief @ref tx_dropped . */
    std::atomic<std::uint32_t> rx_dropped_{0}; /**< @brief @ref rx_dropped . */
    TickType_t tx_window_;                     /**< @brief `tx_timeout_ms` in ticks. */
    std::size_t stack_size_;                   /**< @brief The dispatch task's stack. */
    bool ok_ = false;                          /**< @brief @ref ok . */
    std::atomic<bool> closing_{false};         /**< @brief Set by the destructor. */
    static_thread_t thread_;                   /**< @brief The dispatch task. */
};

}  // namespace tr::net
