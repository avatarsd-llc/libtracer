/**
 * @file
 * @brief The plain-value read arms (#3286) on every target: what reading one plain `VALUE` TLV's
 *        payload from a span costs through `wire::plain_value_payload` and through
 *        `wire::tlv_node_t::over`, per read, on the shim's counter.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The reads are plain_value_scene.hpp's, the same functions `bench_plain_value` times on the
 * host in batches. One timed read takes the payload of one trailer-less `VALUE` TLV held in a
 * heap buffer. Rows: the `over` arm, the accessor arm and an A/A repeat of the `over` arm, at
 * 4 B, 1 KiB, 4 KiB and 16 KiB payloads. Each figure is the best p50 and p99 of the rounds; the
 * arms alternate within a round. A row is REFUSED unless its arm returned the frame's own
 * payload before the timed reads. The counter is the shim's (target.hpp); the library reads no
 * clock.
 *
 * Every row ships the hard limit `zero-alloc-copy` (sampler.hpp): the read returns a span into
 * the frame (checked by address, so 0 copies), and it allocates nothing (the `over` read is
 * repeated with `mem::null_source()`, which refuses every draw; the accessor takes no source).
 */

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "plain_value_scene.hpp"
#include "sampler.hpp"
#include "table.hpp"

namespace {

using tr::bench::plain_value::bytes_view;

/** @brief Timed reads per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed reads before them. */
constexpr std::size_t kWarm = 200;
/** @brief Rounds; each figure is the best of them. */
constexpr int kRounds = 5;

/** @brief The `over` read again with a source that refuses every draw: it succeeds only when
 *         the read allocates nothing. */
bool over_draws_nothing(bytes_view in) {
    return tr::wire::tlv_node_t::over(in, tr::mem::null_source()).has_value();
}

/** @brief The accessor takes no source and returns a span into its input: it cannot allocate. */
bool accessor_draws_nothing(bytes_view) { return true; }

/** @brief One arm. */
struct arm_t {
    const char* name;
    bytes_view (*read)(bytes_view);
    bool (*draws_nothing)(bytes_view); /**< @brief The zero-alloc proof, outside the timed reads. */
};

constexpr arm_t kArms[] = {
    {"over", &tr::bench::plain_value::via_over, &over_draws_nothing},
    {"accessor", &tr::bench::plain_value::via_accessor, &accessor_draws_nothing},
    {"over-aa", &tr::bench::plain_value::via_over, &over_draws_nothing},
};
constexpr std::size_t kArmCount = sizeof(kArms) / sizeof(kArms[0]);
constexpr std::size_t kSizes[] = {4, 1024, 4096, 16384};
constexpr std::size_t kSizeCount = sizeof(kSizes) / sizeof(kSizes[0]);

/** @brief Run one arm once over @p frame; no spread unless it reads the frame's payload. */
bool run_row(const arm_t& arm, bytes_view frame, std::size_t payload,
             std::vector<std::uint32_t>& lat, std::uint32_t bracket, tr::bench::spread_t& out) {
    if (!tr::bench::plain_value::reads_payload(frame, arm.read(frame), payload)) return false;
    for (std::size_t i = 0; i < kWarm; ++i) (void)arm.read(frame);
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t t0 = tr::bench::target::read();
        const bytes_view p = arm.read(frame);
        const std::uint32_t t1 = tr::bench::target::read();
        asm volatile("" : : "r"(p.data()) : "memory");
        lat.push_back(t1 - t0 - bracket);
    }
    out = tr::bench::spread_of(lat);
    return true;
}

}  // namespace

void tr::bench::plain_value_arms(table_t& out) {
    const std::uint32_t bracket = measure_bracket();
    const char* const u = target::unit();

    static best_t best[kSizeCount][kArmCount];
    static bool refused[kSizeCount][kArmCount];
    static bool draws[kSizeCount][kArmCount];
    std::fill(&best[0][0], &best[0][0] + kSizeCount * kArmCount, best_t{});
    std::fill(&refused[0][0], &refused[0][0] + kSizeCount * kArmCount, false);
    std::fill(&draws[0][0], &draws[0][0] + kSizeCount * kArmCount, false);
    std::vector<std::uint32_t> lat;
    lat.reserve(kIters);
    for (std::size_t s = 0; s < kSizeCount; ++s) {
        tr::mem::bytes_t frame(tr::mem::heap_source());
        const bool built = tr::bench::plain_value::value_frame(frame, kSizes[s]);
        for (int r = 0; r < kRounds; ++r) {
            for (std::size_t a = 0; a < kArmCount; ++a) {
                spread_t sp;
                draws[s][a] =
                    draws[s][a] || !built || !kArms[a].draws_nothing(tr::mem::as_span(frame));
                if (built &&
                    run_row(kArms[a], tr::mem::as_span(frame), kSizes[s], lat, bracket, sp))
                    best[s][a].fold(sp);
                else
                    refused[s][a] = true;
            }
            target::yield();  // let the rest of the system run between rounds
        }
    }

    out.put("\n## Plain VALUE payload read (#3286): plain_value_payload vs tlv_node_t::over\n\n");
    out.put(
        "cpu %u MHz, trailer-less VALUE, %d rounds x %u timed reads per row (best of rounds), "
        "cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(target::ticks_per_us()), kRounds, static_cast<unsigned>(kIters),
        bracket);
    out.put("| arm | payload B | p50 %s | p99 %s | p50 ns | p99 ns |\n", u, u);
    out.put("|---|--:|--:|--:|--:|--:|\n");
    char n50[16], n99[16];
    for (std::size_t s = 0; s < kSizeCount; ++s) {
        for (std::size_t a = 0; a < kArmCount; ++a) {
            const best_t& c = best[s][a];
            if (refused[s][a]) {
                out.put("| %s | %u | REFUSED: the arm did not read the frame's payload | | | |\n",
                        kArms[a].name, static_cast<unsigned>(kSizes[s]));
                continue;
            }
            out.put("| %s | %u | %" PRIu32 " | %" PRIu32 " | %s | %s |\n", kArms[a].name,
                    static_cast<unsigned>(kSizes[s]), c.p50, c.p99, ns_cell(n50, c.p50),
                    ns_cell(n99, c.p99));
        }
    }
    out.put("\n");
    for (std::size_t s = 0; s < kSizeCount; ++s) {
        for (std::size_t a = 0; a < kArmCount; ++a) {
            char row[32];
            std::snprintf(row, sizeof row, "%s-%u", kArms[a].name,
                          static_cast<unsigned>(kSizes[s]));
            result_t r;
            r.set = "plain-value";
            r.row = row;
            r.refused = refused[s][a];
            r.best = best[s][a];
            r.allocs_x100 = draws[s][a] ? -1 : 0;
            r.frees_x100 = draws[s][a] ? -1 : 0;
            r.copies_x100 = 0;  // reads_payload checked the span lies inside the frame
            r.limit = limit_t::ZERO_ALLOC_COPY;
            put_result(out, r);
        }
    }
}
