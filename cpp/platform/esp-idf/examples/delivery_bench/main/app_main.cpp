/**
 * @file
 * @brief delivery_bench: the thin console wrapper around @ref tr_bench_delivery_run (#3185).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The bench itself is the `tr_bench_arms` component (cpp/bench/tr_bench_arms), which any image
 * can link and call. This app calls it once from the main task, prints the table, and prints how
 * much of the main task's stack the call used, so the stack a caller's task needs is measured
 * on the chip rather than guessed.
 */

#include <cstddef>
#include <cstdio>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "tr_bench_delivery.h"

namespace {
/** @brief The text, in static storage. Sized in cpp/bench/README.md ("The text buffer"). */
char g_table[49152];
}  // namespace

extern "C" void app_main() {
    const std::size_t need = tr_bench_delivery_run(g_table, sizeof g_table);
    std::fputs(g_table, stdout);
    // The high-water mark is the least stack this task has had free since it started, in
    // bytes on this port; the bench's own use is the main task's size minus it.
    const unsigned free_min = static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr));
    std::printf("caller stack: task %u B, least free %u B, so at most %u B used; table %u B%s\n",
                static_cast<unsigned>(CONFIG_ESP_MAIN_TASK_STACK_SIZE), free_min,
                static_cast<unsigned>(CONFIG_ESP_MAIN_TASK_STACK_SIZE) - free_min,
                static_cast<unsigned>(need), need < sizeof g_table ? "" : " (TRUNCATED)");
}
