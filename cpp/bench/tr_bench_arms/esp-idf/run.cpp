/**
 * @file
 * @brief @ref tr_bench_delivery_run: the shared arm sets, then the ESP-only Noise set, into one
 *        table (#3185, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "sampler.hpp"
#include "table.hpp"
#include "tr_bench_delivery.h"

namespace tr::bench {
/** @brief The Noise-over-UDP set (noise_arms.cpp): ESP-only, over lwIP loopback and PSA. */
void noise_arms(table_t& out);
}  // namespace tr::bench

extern "C" size_t tr_bench_delivery_run(char* out_table, size_t cap) {
    tr::bench::table_t out(out_table, cap);
    tr::bench::shared_arm_sets(out);
    tr::bench::noise_arms(out);
    tr::bench::put_end(out);
    return out.finish();
}
