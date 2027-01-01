/**
 * @file
 * @brief @ref tr_bench_delivery_run: the shared arm sets, then the ESP-only Noise set, into one
 *        table (#3185, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "sampler.hpp"
#include "table.hpp"
#include "tr_bench_delivery.h"

#if CONFIG_HEAP_USE_HOOKS
// The platform-heap draw count the control set's `no-heap` limit reads (target_impl.hpp). The
// heap calls these from IRAM, so they live there too; a free is not a draw.
extern "C" IRAM_ATTR void esp_heap_trace_alloc_hook(void*, size_t, uint32_t) {
    tr::bench::target::g_heap_draws.fetch_add(1, std::memory_order_relaxed);
}
extern "C" IRAM_ATTR void esp_heap_trace_free_hook(void*) {}
#endif

extern "C" size_t tr_bench_delivery_run(char* out_table, size_t cap) {
    tr::bench::table_t out(out_table, cap);
    tr::bench::shared_arm_sets(out);
    tr::bench::noise_arms(out);
    tr::bench::put_end(out);
    return out.finish();
}
