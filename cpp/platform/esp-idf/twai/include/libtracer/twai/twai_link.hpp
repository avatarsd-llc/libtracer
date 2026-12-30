/**
 * @file
 * @brief `twai_link_t` — the ESP-IDF `can_link_t` over the on-chip TWAI
 *        controller.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * twai_link_t — the ESP-IDF implementation of libtracer's `can_link_t` seam
 * over the on-chip TWAI controller (ESP-IDF's CAN 2.0 peripheral, driven by the
 * `esp_driver_twai` node API). The seam is what makes `tr::net::can_transport_t`
 * portable: the framing / advertise / reassembly layers above it are pure and
 * host-tested (cpp/links/can/tests/transport_can_test.cpp over a fake link); this class
 * only moves raw classic-CAN frames. It is the esp-idf platform's `bus` seam, its own module
 * (cpp/platform/esp-idf/twai) because it needs IDF headers; the build system selects it for
 * chip targets (cpp/platform/esp-idf/platform.cmake), never a macro.
 *
 * TWAI is CLASSIC CAN only (no CAN-FD): pair it with a `can_transport_t` whose
 * `transport_can_config_t::mode` is `can_frame_mode_t::CLASSIC`. Frames flagged
 * `fd` are dropped on write (mirroring the link contract's best-effort drop).
 *
 * TX ownership (#383): `esp_driver_twai` transmits ASYNCHRONOUSLY — it queues
 * the `twai_frame_t` POINTER and formats the data field only when the frame
 * reaches the hardware, possibly from the tx-done ISR. The link therefore owns
 * every in-flight frame in a `can_tx_pool_t` slot until the driver's tx-done
 * callback hands it back; write_raw never gives the driver stack storage.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "esp_twai.h"
#include "esp_twai_onchip.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "libtracer/can/can_tx_pool.hpp"
#include "libtracer/can/transport_can.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::net {

/**
 * @brief Static configuration of a @ref twai_link_t — pins, bitrate, depths.
 */
struct twai_link_config_t {
    int tx_gpio = -1;                  /**< @brief TWAI TX pin (to the transceiver). */
    int rx_gpio = -1;                  /**< @brief TWAI RX pin (from the transceiver). */
    std::uint32_t bitrate = 500000;    /**< @brief Bus bitrate in bit/s (classic CAN). */
    std::uint32_t tx_queue_depth = 8;  /**< @brief Driver-side TX queue depth. */
    std::uint32_t rx_queue_depth = 16; /**< @brief ISR→dispatch RX queue depth (frames). */
    std::uint32_t tx_timeout_ms = 20;  /**< @brief Bounded wait for a free in-flight TX slot
                                            (the FULL policy's backpressure window, per
                                            frame); an expired wait is a COUNTED drop, @ref
                                            twai_link_t::tx_dropped. CLAMPED to the task
                                            watchdog period (`CONFIG_ESP_TASK_WDT_TIMEOUT_S`)
                                            — one frame's wait must not on its own outlast
                                            the window a task may go unfed (#962). */
    std::size_t stack_size = 0;        /**< @brief Dispatch-thread stack size in bytes, 0 =
                                            the global pthread default
                                            (`CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT`). The
                                            stack is drawn from `memory.stack` (#2288), so
                                            non-zero right-sizes this task alone — the RAM
                                            lever (libtracer #486). Size to the measured
                                            high-water mark plus margin. */
    /**
     * @brief The link's memory (@ref link_memory_t), the shape the WS links take (#1880).
     *
     * `state` and `stack` are read, and both MUST outlive the link. The TX pool
     * (`tx_queue_depth + 1` slots and their flags) and the ISR→dispatch queue's storage
     * (`rx_queue_depth` fixed records) are held for the link's life, so the constructor
     * draws both once from `state` (#3093); a `state` that refuses the TX pool is a sizing
     * bug that aborts there (`mem::exhausted_at_init`, ADR-0083). The dispatch thread's
     * stack and task block come from `stack`, drawn by @ref twai_link_t::start (#2288): the
     * RTOS creates both statically, so nothing comes from the platform heap. A refused
     * queue leaves the link not up (@ref twai_link_t::ok); a refused stack leaves it not
     * receiving. A null `state` means the process net sub-pool. `rx` and `io` are unused.
     */
    link_memory_t memory{};
};

/**
 * @brief The ESP TWAI `can_link_t` — classic CAN 2.0, 29-bit extended IDs.
 *
 * Mirrors `socketcan_link_t`'s contract: single-owner, per-frame writes
 * serialized under a lock, inbound frames delivered through the registered
 * @ref can_link_t::rx_fn_t on an internal dispatch thread. The driver's
 * RX-done callback runs in ISR context, so it only copies the frame into a
 * FreeRTOS queue; the dispatch thread (a static FreeRTOS task, @ref
 * tr::static_thread_t) pops and invokes the callback — user code never runs in
 * the ISR. @ref ok is false if the controller failed to come up.
 *
 * TX path (#383): each outbound frame is copied into a link-owned
 * @ref can_tx_pool_t slot that stays in flight until the driver's tx-done ISR
 * releases it — the driver only ever holds pointers into the pool, never the
 * caller's stack. The pool is sized `tx_queue_depth + 1` (the driver queue
 * plus the hardware slot), and a counting semaphore given back from the
 * tx-done ISR gates writers: a continuation burst deeper than the driver
 * queue BLOCKS (bounded by `tx_timeout_ms`) instead of silently losing
 * frames; only a wait that expires drops — counted, visible via
 * @ref tx_dropped. That semaphore is taken OUTSIDE the write lock, so the
 * bound is one frame's, never the sum of the frames queued ahead of it
 * (#962); the lock covers the submission — the node handle and the pool's
 * serialized acquire — and nothing that blocks.
 *
 * **Not on a build bound to `reclaim_strict_t`** (#3384): that policy rules out a second
 * thread inside a dispatch frame, and the dispatch thread is one, so a plane torn down while
 * it delivers would free the receiver under it. Such a build refuses the link at construction
 * (@ref ok false: no controller, no queue, no thread). The policy's own precondition (no
 * preemption) already excludes FreeRTOS, and the component binds `reclaim_qsbr_t`.
 */
class twai_link_t final : public can_link_t {
   public:
    /**
     * @brief Bring the on-chip TWAI controller up on @p config's pins/bitrate.
     *
     * Does not begin delivering: the dispatch thread is spawned by @ref start,
     * after the owner has registered its sink (#1186). On a build bound to
     * `reclaim_strict_t` it brings nothing up and @ref ok is false (#3384).
     * @param config Pins, bitrate, queue depths, and the TX FULL-policy window.
     */
    explicit twai_link_t(const twai_link_config_t& config);

    /**
     * @brief Drain in-flight TX (bounded), stop dispatch, delete the node.
     *
     * Does not inherit a backpressured writer's window: it releases every
     * writer parked on the slot semaphore and waits only for them to leave,
     * rather than queueing behind their timeouts (#962).
     */
    ~twai_link_t();

    twai_link_t(const twai_link_t&) = delete;
    twai_link_t& operator=(const twai_link_t&) = delete;

    /**
     * @brief Write one classic CAN frame to the bus (serialized, bounded wait).
     *
     * CAN-FD frames (`frame.fd == true`) and payloads over 8 bytes are dropped —
     * TWAI is classic-only; configure the owning `can_transport_t` as CLASSIC.
     * When every in-flight slot is taken the call blocks up to
     * `tx_timeout_ms` for the tx-done ISR to free one (backpressure); an
     * expired wait drops the frame and increments @ref tx_dropped.
     *
     * That window is PER FRAME, not per queue: concurrent writers park on the
     * slot semaphore side by side, not one behind the other, so a controller
     * that never completes a transmit costs each writer one window rather than
     * the sum of every earlier writer's (#962). The link's own serialization
     * covers the submission only.
     */
    void write_raw(const can_frame_data_t& frame) override;

    /** @brief Register the inbound-frame sink (invoked on the dispatch thread). */
    void on_receive(rx_fn_t rx) override;

    /**
     * @brief Spawn the dispatch thread — call after @ref on_receive (#1186).
     *
     * A no-op when the controller never came up or the thread is already running.
     * Nothing is lost by the split: the controller is enabled at construction, so
     * the rx-done ISR keeps filling the RX queue meanwhile — this is the ESP-side
     * counterpart of the kernel socket buffer `socketcan_link_t` relies on.
     */
    void start() override;

    /**
     * @brief The CAME-UP predicate: true if the controller enabled and the RX machinery
     *        came up — a construction fact, never reverting.
     *
     * `node_` is published by the constructor and cleared only by the destructor, so this
     * never answers live state (the #1203 defect on the client link). There is no
     * `link_up()` counterpart to add here: this type is a `can_link_t` driver seam, not a
     * `transport_t`, so it is not on the #1059 contract at all — and a BUS has no closure
     * concept anyway, which is exactly why that contract's base default is `true`. The
     * owning `can_transport_t` is the `transport_t` in this stack.
     */
    [[nodiscard]] bool ok() const noexcept { return node_ != nullptr; }

    /**
     * @brief True once @ref start has spawned the dispatch thread (#2288).
     *
     * `can_link_t::start` has no error channel, so a dispatch thread whose stack the link's
     * `memory.stack` refused shows here, false after a start, and in that source's census
     * (`stats().refused`), never as a link that is up and silently never delivers.
     */
    [[nodiscard]] bool receiving() const noexcept { return thread_.joinable(); }

    /**
     * @brief Frames dropped by the TX FULL policy since construction.
     *
     * Counts writes that timed out waiting for an in-flight slot plus writes
     * the driver rejected — the #383 observability guarantee: a saturated TX
     * path is never a SILENT loss.
     */
    [[nodiscard]] std::uint32_t tx_dropped() const noexcept {
        return tx_dropped_.load(std::memory_order_relaxed);
    }

   private:
    /**
     * @brief One link-owned in-flight TX frame: the driver-visible descriptor
     *        plus the payload it points at (see the #383 file-header note).
     */
    struct tx_slot_t {
        twai_frame_t frame{};   /**< @brief The descriptor handed to twai_node_transmit. */
        std::uint8_t data[8]{}; /**< @brief The payload `frame.buffer` points at. */
    };

    /** @brief ISR-context RX-done hook: copy the frame out of the driver and queue it. */
    static bool on_rx_done_isr(twai_node_handle_t node, const twai_rx_done_event_data_t* edata,
                               void* user_ctx);
    /** @brief ISR-context TX-done hook: return the finished frame's slot to the pool. */
    static bool on_tx_done_isr(twai_node_handle_t node, const twai_tx_done_event_data_t* edata,
                               void* user_ctx);
    /** @brief Dispatch thread: queue -> registered rx_fn_t. */
    void run();
    /** @brief The dispatch thread's entry: `run()` on the @ref twai_link_t @p self. */
    static void entry(void* self);

    mem::block_source_t* src_;       /**< @brief `memory.state`: the RX queue and the TX pool. */
    mem::block_source_t* stack_src_; /**< @brief `memory.stack`: the dispatch thread (#2288). */
    twai_node_handle_t node_ = nullptr;
    QueueHandle_t rx_queue_ = nullptr;        /**< @brief Of can_frame_data_t, ISR -> dispatch. */
    StaticQueue_t rx_queue_buf_{};            /**< @brief The queue's control block. */
    void* rx_queue_storage_ = nullptr;        /**< @brief Its records, drawn from @ref src_. */
    std::size_t rx_queue_bytes_ = 0;          /**< @brief Their size, for the release. */
    rx_fn_t rx_;                              /**< @brief Guarded by m_. */
    tr::mutex_t m_;                           /**< @brief Guards rx_. */
    tr::mutex_t write_m_;                     /**< @brief Serializes writes / teardown. */
    can_tx_pool_t<tx_slot_t> tx_pool_;        /**< @brief In-flight TX storage, freed on tx-done. */
    StaticSemaphore_t tx_free_sem_buf_{};     /**< @brief @ref tx_free_sem_'s control block. */
    SemaphoreHandle_t tx_free_sem_ = nullptr; /**< @brief Counts free pool slots; taken in
                                                   write_raw OUTSIDE write_m_ (#962), given
                                                   from the tx-done ISR. */
    std::atomic<std::uint32_t> tx_writers_{0}; /**< @brief Writers past the live-node check and
                                                    not yet done with tx_free_sem_. Raised under
                                                    write_m_, so the destructor's own critical
                                                    section fixes the set it must wait out
                                                    before deleting the semaphore (#962). */
    std::uint32_t tx_timeout_ms_ = 20;         /**< @brief The bounded backpressure window, ONE
                                                    frame's wait, clamped to the task-watchdog
                                                    period at construction (#962). */
    std::atomic<std::uint32_t> tx_dropped_{0}; /**< @brief FULL-policy drop counter. */
    std::size_t stack_size_ = 0;               /**< @brief Dispatch-thread stack hint, held from
                                                    construction and spent at start() (#1186). */
    std::atomic<bool> stop_{false};
    static_thread_t thread_; /**< @brief The dispatch thread, from @ref stack_src_ (#2288). */
};

}  // namespace tr::net
