/**
 * @file
 * @brief `twai_link_t` implementation — see include/libtracer/twai/twai_link.hpp.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Chip-target-only TU, selected by the component CMakeLists (never an
 * in-source #ifdef).
 */

#include "libtracer/twai/twai_link.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

#include "driver/gpio.h"
#include "libtracer/core/park.hpp"

namespace tr::net {

namespace {

/**
 * @brief ms → RTOS ticks, floored to ONE tick for any non-zero timeout.
 *
 * pdMS_TO_TICKS truncates: at the default 100 Hz tick a 1–9 ms timeout rounds
 * to 0 ticks — a silent non-blocking take that would void the backpressure
 * window entirely.
 */
TickType_t tx_wait_ticks(std::uint32_t ms) {
    const TickType_t ticks = pdMS_TO_TICKS(ms);
    return (ticks == 0 && ms != 0) ? 1 : ticks;
}

/**
 * @brief The task-watchdog period, seconds — the ceiling on ONE frame's TX wait.
 *
 * Not a number of ours: `CONFIG_ESP_TASK_WDT_TIMEOUT_S` is the system's own
 * normative statement of how long a task may go unfed. IDF defines it through
 * `sdkconfig.h` (pulled in by FreeRTOS.h); the fallback is IDF's own Kconfig
 * default for that symbol, for a build with the task watchdog compiled out and
 * for the host test build, so the derivation has one provenance on every
 * target.
 */
#ifdef CONFIG_ESP_TASK_WDT_TIMEOUT_S
constexpr std::uint32_t kTaskWdtSeconds = CONFIG_ESP_TASK_WDT_TIMEOUT_S;
#else
constexpr std::uint32_t kTaskWdtSeconds = 5;
#endif

/**
 * @brief Clamp @p want, one frame's backpressure window, to the watchdog period.
 *
 * `twai_link_config_t::tx_timeout_ms` is caller-supplied and was previously
 * taken verbatim, so a config could ask a writing task to park longer than the
 * watchdog tolerates and reboot the board instead of dropping the frame (#962).
 * The bound this states is exactly the one it can state: ONE frame's wait fits
 * inside one watchdog window. A caller that writes a burst on one task still
 * sums its own frames' waits — that product is the caller's, not this knob's.
 */
[[nodiscard]] constexpr std::uint32_t clamp_tx_timeout_ms(std::uint32_t want) noexcept {
    constexpr std::uint32_t ceiling = kTaskWdtSeconds * 1000U;
    return want < ceiling ? want : ceiling;
}

}  // namespace

twai_link_t::twai_link_t(const twai_link_config_t& config)
    // Pool = the driver's maximum in-flight frame count: its queue plus the
    // hardware TX slot. A free pool slot therefore implies driver-side room,
    // so twai_node_transmit below never needs the driver's own (queue-full)
    // wait — the pool semaphore is the ONE backpressure point.
    : src_(&config.memory.state_or_default()),
      wait_(config.wait),
      rx_depth_(config.rx_queue_depth),
      tx_pool_(config.tx_queue_depth + 1, *src_),
      tx_timeout_ms_(clamp_tx_timeout_ms(config.tx_timeout_ms)) {
    wait_src_.fire = &twai_link_t::on_ready;
    wait_src_.ctx = this;
    wait_src_.fd.store(wait_source_t::kNoSocket);
    // Delivery is the node's wait module's, as every link's is on a chip (#2148, #2261).
    if (wait_ == nullptr) return;
    rx_ring_ = static_cast<rx_record_t*>(
        src_->try_alloc(std::size_t{rx_depth_} * sizeof(rx_record_t), alignof(rx_record_t)));
    if (rx_ring_ == nullptr) return;

    // Free-slot gate for the TX pool, given back from the tx-done ISR.
    const auto slots = static_cast<UBaseType_t>(tx_pool_.capacity());
    tx_free_sem_ = xSemaphoreCreateCountingStatic(slots, slots, &tx_free_sem_buf_);
    if (tx_free_sem_ == nullptr) return;

    twai_onchip_node_config_t node_config = {};
    node_config.io_cfg.tx = static_cast<gpio_num_t>(config.tx_gpio);
    node_config.io_cfg.rx = static_cast<gpio_num_t>(config.rx_gpio);
    node_config.bit_timing.bitrate = config.bitrate;
    node_config.tx_queue_depth = config.tx_queue_depth;

    twai_node_handle_t node = nullptr;
    if (twai_new_node_onchip(&node_config, &node) != ESP_OK) return;

    twai_event_callbacks_t cbs = {};
    cbs.on_rx_done = &twai_link_t::on_rx_done_isr;
    cbs.on_tx_done = &twai_link_t::on_tx_done_isr;
    if (twai_node_register_event_callbacks(node, &cbs, this) != ESP_OK ||
        twai_node_enable(node) != ESP_OK) {
        (void)twai_node_delete(node);
        return;
    }

    node_ = node;
    // Nothing is delivered yet (#1186). The controller is enabled, so the rx-done ISR is
    // already filling the ring, but nothing reads it, and hence nothing invokes rx_, until
    // start(). The ring is the same holding buffer the kernel socket buffer is on the
    // SocketCAN port: the split costs no frames.
}

void twai_link_t::start() {
    // Silent on a controller that never came up: the seam has no error channel and ok()
    // already answers that question. A source with no socket is refused only while it is
    // already attached, so a second start changes nothing.
    if (node_ != nullptr) (void)wait_->attach(wait_src_);
}

twai_link_t::~twai_link_t() {
    assert(!on_callback_thread() && "a link's destructor runs off every callback thread");
    // Waits out a delivery in flight; a no-op for a link never started.
    if (wait_ != nullptr) wait_->detach(wait_src_);
    // Reset the node under the write lock before teardown so an in-flight
    // write_raw never touches a disabled/deleted controller.
    twai_node_handle_t doomed = nullptr;
    {
        const std::lock_guard lock(write_m_);
        doomed = node_;
        node_ = nullptr;
    }
    // Releasing that lock FIXES the set of writers that can still touch
    // tx_free_sem_ (#962): each of them raised tx_writers_ inside the same
    // critical section that just saw a live node_, and every later arrival
    // takes the lock, sees nullptr, and leaves without going near the
    // semaphore. Wake the ones already parked, a token for each: node_ is gone,
    // so each lowers the tally and wakes this. The last one does so under
    // write_m_, so taking that once more sees it out.
    for (std::uint32_t n = tx_writers_.load(); n != 0; n = tx_writers_.load()) {
        (void)xSemaphoreGive(tx_free_sem_);
        tr::park_wait(tx_writers_, n, std::memory_order_seq_cst);
    }
    { const std::lock_guard last_writer_out(write_m_); }
    if (doomed != nullptr) {
        // Bounded drain: let queued frames reach the wire (and their tx-done
        // releases fire) before the controller — and the pool slots the
        // driver still points into — go away.
        (void)twai_node_transmit_wait_all_done(doomed, /*timeout_ms=*/100);
        (void)twai_node_disable(doomed);
        (void)twai_node_delete(doomed);
    }
    if (tx_free_sem_ != nullptr) vSemaphoreDelete(tx_free_sem_);
    if (rx_ring_ != nullptr)
        src_->release(rx_ring_, std::size_t{rx_depth_} * sizeof(rx_record_t), alignof(rx_record_t));
}

void twai_link_t::on_receive(rx_fn_t rx) { rx_ = std::move(rx); }

void twai_link_t::write_raw(const can_frame_data_t& frame) {
    // TWAI is classic CAN only, so an FD frame is dropped best-effort here; the
    // LENGTH bound is not this port's opinion but the seam's shared egress rule
    // (#931), the same tr::net::can_tx_admissible socketcan_link_t applies.
    if (frame.fd || !can_tx_admissible(frame)) return;

    // Announce this writer while the node is known live, then LEAVE the lock
    // before parking (#962). write_m_ serializes the submission — the pool's
    // acquire contract and the node handle — and nothing else; holding it
    // across the wait made the window per-QUEUE instead of per-frame, so K
    // writers on a bus-off controller spent K x tx_timeout_ms_ in series and
    // teardown queued behind all of them. The tally is what lets the
    // destructor delete tx_free_sem_ without pulling it out from under a
    // writer parked on it.
    {
        const std::lock_guard lock(write_m_);
        if (node_ == nullptr) return;
        tx_writers_.fetch_add(1);
    }

    // FULL policy (#383): bounded backpressure, then a COUNTED drop. A
    // continuation burst deeper than the driver queue parks here until the
    // tx-done ISR frees a slot — it no longer silently loses frames; only a
    // wait that outlives tx_timeout_ms_ drops, and that drop is observable
    // via tx_dropped().
    const bool token = xSemaphoreTake(tx_free_sem_, tx_wait_ticks(tx_timeout_ms_)) == pdTRUE;

    const std::lock_guard lock(write_m_);
    tx_writers_.fetch_sub(1);
    // Re-checked, not re-read for tidiness: teardown may have run while this
    // writer was parked, and the handle it nulled is about to be deleted. Tell the
    // destructor this one is out; the token stays taken, as the semaphore goes too.
    if (node_ == nullptr) {
        tr::park_wake(tx_writers_);
        return;
    }
    if (!token) {
        tx_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    tx_slot_t* slot = tx_pool_.try_acquire();
    if (slot == nullptr) {  // unreachable: the semaphore counts free slots
        (void)xSemaphoreGive(tx_free_sem_);
        tx_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // The driver holds the frame POINTER until the transmit completes (the
    // data field is formatted when the frame reaches hardware, possibly from
    // the tx-done ISR), so the descriptor and payload live in the link-owned
    // pool slot — never on this call's stack (#383). on_tx_done_isr releases
    // the slot.
    std::memset(slot->data, 0, sizeof(slot->data));
    std::memcpy(slot->data, frame.data.data(), frame.len);
    slot->frame = {};
    slot->frame.header.id = frame.id;  // 29-bit extended id (the CAN-ID IS the path, ADR-0022)
    slot->frame.header.ide = true;
    slot->frame.buffer = slot->data;
    slot->frame.buffer_len = frame.len;
    // A held pool slot implies driver-side room (pool = queue + hw slot), so
    // no driver-side wait; a rejection here is a driver/state error, not
    // queue-full — hand the slot straight back and count the drop.
    if (twai_node_transmit(node_, &slot->frame, /*timeout_ms=*/0) != ESP_OK) {
        (void)tx_pool_.release(slot);
        (void)xSemaphoreGive(tx_free_sem_);
        tx_dropped_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool twai_link_t::on_rx_done_isr(twai_node_handle_t node, const twai_rx_done_event_data_t* edata,
                                 void* user_ctx) {
    (void)edata;
    auto* self = static_cast<twai_link_t*>(user_ctx);

    // A full ring drops the frame, counted (backpressure, never a block in ISR): the driver
    // reuses its buffer for the next one, so a frame not fetched here is gone.
    if (self->rx_count_.load(std::memory_order_acquire) == self->rx_depth_) {
        self->rx_dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Fetch the frame inside the ISR window (required by the node API), its data straight into
    // the free record, and queue it for the driving task: no user code here.
    auto& record = *::new (&self->rx_ring_[self->rx_tail_]) rx_record_t{};
    twai_frame_t rx = {};
    rx.buffer = reinterpret_cast<std::uint8_t*>(record.data.data());
    rx.buffer_len = record.data.size();
    if (twai_node_receive_from_isr(node, &rx) != ESP_OK) return false;
    // The seam's shared ingress rule (#931): 29-bit data frames only. The node
    // driver surfaces no error-frame flag on this path, so that leg is false by
    // construction — a bus-off/error condition arrives as a state callback, not
    // as a frame.
    if (!can_rx_admissible(rx.header.ide != 0, rx.header.rtr != 0, /*error=*/false)) return false;
    record.id = rx.header.id & 0x1FFFFFFFu;
    // The same cap the socketcan sibling applies: the width this frame's own mode carries
    // (classic here, since TWAI has no other).
    record.len = std::min(static_cast<std::uint8_t>(twaifd_dlc2len(rx.header.dlc)),
                          can_max_len(/*fd=*/false));

    // The ring follows the count, so a pass that misses this frame is followed by one that
    // has it.
    self->rx_tail_ = (self->rx_tail_ + 1) % self->rx_depth_;
    self->rx_count_.fetch_add(1, std::memory_order_release);
    return self->wait_->wake_from_isr();
}

bool twai_link_t::on_tx_done_isr(twai_node_handle_t node, const twai_tx_done_event_data_t* edata,
                                 void* user_ctx) {
    (void)node;
    // The cast below recovers the owning slot from the driver's frame pointer;
    // it is only valid while `frame` is the first member of a standard-layout
    // slot (pointer-interconvertible).
    static_assert(std::is_standard_layout_v<tx_slot_t>);
    static_assert(offsetof(tx_slot_t, frame) == 0);
    auto* self = static_cast<twai_link_t*>(user_ctx);

    // done_tx_frame IS &slot->frame of the pool slot write_raw submitted;
    // success or not, the driver is finished with it — return it and wake one
    // backpressured writer. No allocation, no locks: the pool release is a
    // single compare-exchange, ISR-safe by construction.
    //
    // The pointer is the DRIVER's, so the release is validated (#932): a
    // completion for a frame this pool never handed out (or a duplicated
    // completion) is refused, and we must NOT give the semaphore for it — that
    // would hand out a write permit for a slot that is still in flight.
    auto* slot = reinterpret_cast<tx_slot_t*>(const_cast<twai_frame_t*>(edata->done_tx_frame));
    if (!self->tx_pool_.release(slot)) return false;

    BaseType_t hp_task_woken = pdFALSE;
    (void)xSemaphoreGiveFromISR(self->tx_free_sem_, &hp_task_woken);
    return hp_task_woken == pdTRUE;
}

void twai_link_t::on_ready(void* ctx, wait_source_t& /*self*/, std::uint8_t /*ready*/) {
    auto* self = static_cast<twai_link_t*>(ctx);
    // What was queued when the pass came: a frame landing meanwhile rang for the next one, so
    // a busy bus never keeps the other links waiting. Each record is freed before its
    // delivery, which may take a while.
    for (std::uint32_t n = self->rx_count_.load(std::memory_order_acquire); n != 0; --n) {
        const can_frame_data_t frame = self->rx_ring_[self->rx_head_].unpack();
        self->rx_head_ = (self->rx_head_ + 1) % self->rx_depth_;
        self->rx_count_.fetch_sub(1, std::memory_order_release);
        if (self->rx_) self->rx_(frame);
    }
}

}  // namespace tr::net
