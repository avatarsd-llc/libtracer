/**
 * @file
 * @brief The plain-value read arms (#3286): what reading one plain `VALUE` TLV's payload from a
 *        span costs through `wire::plain_value_payload` and through `wire::tlv_node_t::over`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The on-target twin of `cpp/bench/bench_plain_value.cpp`. One timed read takes the payload of
 * one trailer-less `VALUE` TLV held in a heap buffer, the way an application's write handler
 * reads the value it was handed. Rows: the `over` arm, the accessor arm and an A/A repeat of
 * the `over` arm, at 4 B, 1 KiB, 4 KiB and 16 KiB payloads. Each figure is the best p50 and p99
 * of the rounds; the arms alternate within a round. A row is REFUSED unless its arm returned
 * the frame's own payload before the timed reads.
 *
 * The cycle counter is read in this file only; the library reads no clock.
 */

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "tr_bench_table.hpp"

namespace {

using bytes_view = std::span<const std::byte>;

/** @brief Timed reads per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed reads before them. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them. */
constexpr int kRounds = 5;

/** @brief The cycle counter (this file's only clock). */
[[gnu::always_inline]] inline std::uint32_t cycles() { return esp_cpu_get_cycle_count(); }

/** @brief Cycles two back-to-back counter reads cost (the minimum of many). */
std::uint32_t measure_bracket() {
    std::uint32_t best = UINT32_MAX;
    for (int i = 0; i < 1000; ++i) {
        const std::uint32_t t0 = cycles();
        const std::uint32_t t1 = cycles();
        best = std::min(best, t1 - t0);
    }
    return best;
}

/** @brief The `over` arm: validate the frame as a node, then take its payload. */
[[gnu::noinline]] bytes_view via_over(bytes_view in) {
    const auto node = tr::wire::tlv_node_t::over(in, tr::mem::heap_source());
    return node ? node->payload() : bytes_view{};
}

/** @brief The accessor arm. */
[[gnu::noinline]] bytes_view via_accessor(bytes_view in) {
    const auto p = tr::wire::plain_value_payload(in);
    return p ? *p : bytes_view{};
}

/** @brief One arm. */
struct arm_t {
    const char* name;
    bytes_view (*read)(bytes_view);
};

constexpr arm_t kArms[] = {
    {"over", &via_over},
    {"accessor", &via_accessor},
    {"over-aa", &via_over},
};
constexpr std::size_t kArmCount = sizeof(kArms) / sizeof(kArms[0]);
constexpr std::size_t kSizes[] = {4, 1024, 4096, 16384};
constexpr std::size_t kSizeCount = sizeof(kSizes) / sizeof(kSizes[0]);

/** @brief One row's best figures, in cycles. */
struct cell_t {
    bool ran = false;
    std::uint32_t p50 = 0, p99 = 0;
};

/** @brief Run one arm once over @p frame; refused unless it reads the frame's payload. */
cell_t run_row(const arm_t& arm, bytes_view frame, std::size_t payload,
               std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    const bytes_view got = arm.read(frame);
    if (got.size() != payload || got.data() != frame.data() + (frame.size() - payload)) return c;
    for (std::size_t i = 0; i < kWarm; ++i) (void)arm.read(frame);
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t0 = cycles();
        const bytes_view p = arm.read(frame);
        const std::uint32_t t1 = cycles();
        asm volatile("" : : "r"(p.data()) : "memory");
        lat.push_back(t1 - t0 - bracket);
    }
    std::sort(lat.begin(), lat.end());
    c.p50 = lat[lat.size() / 2];
    c.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
    c.ran = true;
    return c;
}

}  // namespace

void tr::bench::plain_value_arms(table_t& out) {
    const std::uint32_t mhz = esp_rom_get_cpu_ticks_per_us();
    const std::uint32_t bracket = measure_bracket();
    const auto ns = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc * 1000 / mhz); };

    static cell_t best[kSizeCount][kArmCount];
    static bool refused[kSizeCount][kArmCount];
    std::fill(&best[0][0], &best[0][0] + kSizeCount * kArmCount, cell_t{});
    std::fill(&refused[0][0], &refused[0][0] + kSizeCount * kArmCount, false);
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (std::size_t s = 0; s < kSizeCount; ++s) {
        const std::vector<std::byte> body(kSizes[s], std::byte{0xAB});
        std::vector<std::byte> frame;
        tr::wire::emit_tlv(frame, tr::wire::type_t::VALUE, {}, body);
        for (int r = 0; r < kRounds; ++r) {
            for (std::size_t a = 0; a < kArmCount; ++a) {
                const cell_t c = run_row(kArms[a], frame, kSizes[s], lat, bracket);
                cell_t& b = best[s][a];
                refused[s][a] = refused[s][a] || !c.ran;
                b.p50 = b.ran ? std::min(b.p50, c.p50) : c.p50;
                b.p99 = b.ran ? std::min(b.p99, c.p99) : c.p99;
                b.ran = b.ran || c.ran;
            }
            vTaskDelay(1);  // let the idle task run between rounds
        }
    }

    out.put("\n## Plain VALUE payload read (#3286): plain_value_payload vs tlv_node_t::over\n\n");
    out.put(
        "cpu %u MHz, trailer-less VALUE, %d rounds x %u timed reads per row (best of rounds), "
        "cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(mhz), kRounds, static_cast<unsigned>(kIters), bracket);
    out.put("| arm | payload B | p50 cyc | p99 cyc | p50 ns | p99 ns |\n");
    out.put("|---|--:|--:|--:|--:|--:|\n");
    for (std::size_t s = 0; s < kSizeCount; ++s) {
        for (std::size_t a = 0; a < kArmCount; ++a) {
            const cell_t& c = best[s][a];
            if (refused[s][a]) {
                out.put("| %s | %u | REFUSED: the arm did not read the frame's payload | | | |\n",
                        kArms[a].name, static_cast<unsigned>(kSizes[s]));
                continue;
            }
            out.put("| %s | %u | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", kArms[a].name,
                    static_cast<unsigned>(kSizes[s]), c.p50, c.p99, ns(c.p50), ns(c.p99));
        }
    }
}
