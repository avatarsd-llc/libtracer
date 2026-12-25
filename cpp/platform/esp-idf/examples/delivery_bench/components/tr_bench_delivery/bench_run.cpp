/**
 * @file
 * @brief @ref tr_bench_delivery_run: every registered arm set, in order, into one table.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#include "tr_bench_delivery.h"
#include "tr_bench_table.hpp"

namespace {

/**
 * @brief The arm sets, run in this order into the same table.
 *
 * ADD AN ARM SET HERE: write `void my_arms(tr::bench::table_t& out)` in its own source file of
 * this component (list it in CMakeLists.txt SRCS), declare it in tr_bench_table.hpp, and
 * append it below. It writes its own heading and rows through `out.put`, reads its clock only
 * in its own file, and keeps large objects (a router, a graph) in static storage, not on the
 * caller's stack (see `arm_graph_t` and tr_bench_delivery.h).
 */
constexpr tr::bench::arm_set_fn kArmSets[] = {
    &tr::bench::delivery_arms,    &tr::bench::spelling_arms, &tr::bench::field_write_arms,
    &tr::bench::plain_value_arms, &tr::bench::noise_arms,
};

}  // namespace

extern "C" size_t tr_bench_delivery_run(char* out_table, size_t cap) {
    tr::bench::table_t out(out_table, cap);
    for (const tr::bench::arm_set_fn run : kArmSets) run(out);
    return out.finish();
}
