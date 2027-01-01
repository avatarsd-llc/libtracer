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
 * `HAL_CAN_TxMailbox*CompleteCallback`, and `Init.TransmitFifoPriority` is `ENABLE`, so frames
 * leave in the order written and not by identifier. The interrupt's priority must be one FreeRTOS
 * calls are allowed from
 * (`configMAX_SYSCALL_INTERRUPT_PRIORITY`).
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "libtracer/can/transport_can.hpp"
#include "libtracer/platform/critical_guard.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/stm32_can/hal_can.hpp"

namespace tr::net {

/** @brief Static configuration of a @ref stm32_can_link_t. */
struct stm32_can_link_config_t {
    std::uint32_t rx_queue_depth = 16; /**< @brief Interrupt to dispatch queue depth, frames. */
    /** @brief Frames that wait for a full controller. A queued frame takes 72 B where the
     *         controller carries CAN-FD and 16 B where it does not, so a classic one queues more
     *         in less: 56, with the receive queue 1,152 B. */
    std::uint32_t tx_queue_depth = hal_can::kFd ? 16 : 56;
    std::size_t stack_size = 0; /**< @brief The dispatch task's stack in bytes, 0 for the
                                     static thread's default. */
    link_memory_t memory{};     /**< @brief `state` holds both queues, `stack` the dispatch
                                     task; both must outlive the link. `rx` and `io` are unused. */
};

/**
 * @brief The STM32 `can_link_t`: 29-bit data frames, CAN-FD where the controller has it.
 *
 * A write copies its frame into the controller, so nothing of the caller's outlives the call.
 * It never waits: a frame that finds the controller full goes to the link's transmit queue, which
 * the transmit-complete interrupt empties, and one that finds the queue full too is dropped and
 * counted (@ref tx_dropped). So a burst must fit `tx_queue_depth` and the controller's own
 * transmit buffers together: three on a bxCAN, and on an FDCAN what the application gave its FIFO.
 * The controller's automatic retransmission is on (`Init.AutoRetransmission = ENABLE`): with it
 * off, a frame that fails on the bus frees its buffer without a transmit-complete interrupt.
 * An inbound frame is copied to a queue in the interrupt and delivered on the link's own dispatch
 * task, so no user code runs in the interrupt.
 *
 * **Not on a build bound to `reclaim_strict_t`** (#3384): the link delivers on a second task,
 * which that policy rules out, so it is refused there and @ref ok is false.
 */
class stm32_can_link_t final : public can_link_t {
   public:
    /**
     * @brief Draw both queues and start @p controller , initialised by the application.
     * @param controller The HAL handle; it must outlive the link.
     * @param config     The queues' depths, the task's stack and the link's memory.
     */
    explicit stm32_can_link_t(hal_can::handle_t& controller,
                              const stm32_can_link_config_t& config = {});

    /** @brief Stop the controller and join the dispatch task. A frame still queued is
     *         abandoned. No interrupt of this controller may call @ref rx_isr or @ref tx_isr
     *         afterwards. */
    ~stm32_can_link_t();

    stm32_can_link_t(const stm32_can_link_t&) = delete;
    stm32_can_link_t& operator=(const stm32_can_link_t&) = delete;

    /** @brief Write one frame, or drop it: an FD frame on a classic controller, and, counted, one
     *         that finds the controller and the transmit queue full, or the link closing. */
    void write_raw(const can_frame_data_t& frame) override;

    /** @brief Register the inbound-frame sink, before @ref start. */
    void on_receive(rx_fn_t rx) override;

    /** @brief Start the dispatch task and the receive interrupt. What arrived since construction
     *         waits in the controller's FIFO, so set the pointer the HAL callbacks forward
     *         through before this. */
    void start() override;

    /** @brief True when the queues were drawn and the controller started. */
    [[nodiscard]] bool ok() const noexcept { return ok_; }

    /** @brief True once @ref start has started the dispatch task. */
    [[nodiscard]] bool receiving() const noexcept { return thread_.joinable(); }

    /** @brief Frames neither the controller nor the transmit queue had room for. */
    [[nodiscard]] std::uint32_t tx_dropped() const noexcept {
        return tx_dropped_.load(std::memory_order_relaxed);
    }

    /** @brief Inbound frames dropped because the receive queue was full. */
    [[nodiscard]] std::uint32_t rx_dropped() const noexcept {
        return rx_dropped_.load(std::memory_order_relaxed);
    }

    /** @brief Drain RX FIFO 0; call from the HAL's RX FIFO 0 callback. */
    void rx_isr() noexcept;

    /** @brief A transmit completed: queued frames move on to the controller. Call it from the HAL's
     *         transmit-complete callback. */
    void tx_isr() noexcept;

   private:
    /** @brief A queued frame, with room for the data this controller carries and no more. */
    struct record_t {
        std::uint32_t id; /**< @brief `can_frame_data_t::id`. */
        std::uint8_t len; /**< @brief `can_frame_data_t::len`. */
        bool fd;          /**< @brief `can_frame_data_t::fd`. */
        std::array<std::byte, can_max_len(hal_can::kFd)> data; /**< @brief The data field. */
    };
    /** @brief @p frame as a record. */
    [[nodiscard]] static record_t pack(const can_frame_data_t& frame) noexcept;
    /** @brief @p record as a frame. */
    [[nodiscard]] static can_frame_data_t unpack(const record_t& record) noexcept;
    /** @brief The size of the one block both queues are drawn as. */
    [[nodiscard]] std::size_t queue_bytes() const noexcept {
        return (std::size_t{rx_depth_} + tx_depth_) * sizeof(record_t);
    }

    /** @brief The dispatch task: the queue to the registered sink. */
    void run();
    /** @brief Hand queued frames to the controller while it takes them, under @ref tx_guard_. */
    void drain() noexcept;

    hal_can::handle_t* hal_;           /**< @brief The controller. */
    mem::block_source_t* src_;         /**< @brief `memory.state`: both queues. */
    mem::block_source_t* stack_src_;   /**< @brief `memory.stack`: the dispatch task. */
    std::uint32_t rx_depth_;           /**< @brief The receive queue's records. */
    std::uint32_t tx_depth_;           /**< @brief The transmit queue's records. */
    record_t* records_ = nullptr;      /**< @brief The receive records, then the transmit. */
    StaticQueue_t rx_queue_buf_{};     /**< @brief @ref rx_queue_ 's control block. */
    QueueHandle_t rx_queue_ = nullptr; /**< @brief Interrupt to dispatch task. */
    rx_fn_t rx_;                       /**< @brief The sink, set before @ref start. */
    std::uint32_t tx_head_ = 0;        /**< @brief The oldest queued transmit. */
    std::uint32_t tx_count_ = 0;       /**< @brief How many are queued. */
    critical_guard_t tx_guard_;        /**< @brief Writers against each other and tx_isr. */
    std::atomic<std::uint32_t> tx_dropped_{0}; /**< @brief @ref tx_dropped . */
    std::atomic<std::uint32_t> rx_dropped_{0}; /**< @brief @ref rx_dropped . */
    std::size_t stack_size_;                   /**< @brief The dispatch task's stack. */
    bool ok_ = false;                          /**< @brief @ref ok . */
    std::atomic<bool> closing_{false};         /**< @brief Set by the destructor. */
    static_thread_t thread_;                   /**< @brief The dispatch task. */
};

}  // namespace tr::net
