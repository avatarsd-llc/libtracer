/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief The control loop of cpp/core/examples/control_loop.hpp on two FreeRTOS tasks: one runs
 *        a pass per tick, and app_main, below it, drains the capture and reads it. Page:
 *        docs/examples/control-loop.md.
 *
 * The plant is simulated, so the board needs nothing attached. Real time is the difference from
 * the host twin: the pass task never waits for the drain, and a drain that falls a whole ring
 * behind makes the run invalid, which the report says.
 *
 * Chip targets only. On the ESP-IDF `linux` target a libtracer lock is a pthread mutex, which the
 * FreeRTOS simulator's scheduler does not see: the pass task would wait for ever on a lock the
 * suspended drain holds. The host twin is the run without a board.
 */

#include <cstdint>
#include <cstdio>

#include "control_loop.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

static_assert(std::uint64_t{configTICK_RATE_HZ} * control_loop::kPassNs == 1'000'000'000,
              "one tick is one pass: set CONFIG_FREERTOS_HZ to match kPassNs");

/** @brief The pass task's priority: above app_main's, which drains. */
constexpr UBaseType_t kPassPriority = configMAX_PRIORITIES - 2;
/** @brief The pass task's stack. The four edges nest, so it holds four fan-out frames. */
constexpr std::uint32_t kPassStackBytes = 12288;

/** @brief What the pass task needs. */
struct pass_args_t {
    control_loop::loop_t* loop; /**< @brief The wired loop. */
    TaskHandle_t drain;         /**< @brief The task to signal: app_main's. */
};

/** @brief Run every pass on its own tick, signalling the drain once a batch and at the end. */
void pass_task(void* arg) {
    const pass_args_t& args = *static_cast<const pass_args_t*>(arg);
    TickType_t last = xTaskGetTickCount();
    for (std::uint32_t k = 1; k <= control_loop::kPasses; ++k) {
        vTaskDelayUntil(&last, 1);
        args.loop->pass();
        if (k % control_loop::kBatch == 0) xTaskNotifyGive(args.drain);
    }
    std::printf("pass task: %u bytes of its stack never used\n",
                static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    xTaskNotifyGive(args.drain);
    vTaskDelete(nullptr);
}

/** @brief Run the loop once; true when the capture is complete and the response is right. */
bool run() {
    static control_loop::loop_t loop(tr::mem::default_root());
    if (!loop.wire()) return false;
    static control_loop::drain_t drain(loop);
    static control_loop::analysis_t analysis;
    static pass_args_t args{&loop, xTaskGetCurrentTaskHandle()};
    if (xTaskCreate(pass_task, "passes", kPassStackBytes, &args, kPassPriority, nullptr) != pdPASS)
        return false;

    // One signal per batch and one at the end. A late wake takes several batches at once and the
    // signals still outstanding then find the ring empty.
    constexpr std::uint32_t kSignals = control_loop::kPasses / control_loop::kBatch + 1;
    for (std::uint32_t i = 0; i < kSignals; ++i) {
        ulTaskNotifyTake(pdFALSE, portMAX_DELAY);
        drain.drain(analysis);
    }
    return control_loop::report(loop, drain, analysis);
}

}  // namespace

extern "C" void app_main(void) { std::printf("RESULT %s\n", run() ? "ok" : "FAIL"); }
