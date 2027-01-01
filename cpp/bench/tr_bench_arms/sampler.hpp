/**
 * @file
 * @brief The per-operation sampling every shared arm set uses: the bracket, the spread of one
 *        round, the best-of-rounds fold and the ns cell (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One operation is bracketed by two reads of the shim's counter (target.hpp) and the cost of
 * the bracket itself, measured once, is subtracted. A round's samples give p50, p99 and max;
 * the figures a row prints are the best of its rounds (contamination is one-sided), except
 * `max, all rounds`, which keeps the worst single sample: the tail a deadline has to hold.
 *
 * @section result_line The result line
 *
 * Besides its Markdown table (the human view), every set prints one line per row in one format
 * on every target, so two runs compare line by line and a reader parses nothing else:
 *
 *     TRB1 target=<chip> rev=<libtracer revision> placement=<iram|flash|n/a> mhz=<n|->
 *          set=<set> row=<row> unit=<cyc|tsc> p50=<n> p99=<n> max=<n> allocs=<x.xx|->
 *          frees=<x.xx|-> copies=<x.xx|-> heap=<x.xx|-> limit=<limit>
 *          verdict=<pass|fail|report|inconclusive>
 *
 * (one line; wrapped here). `max` is `max, all rounds`. `allocs`, `frees` and `copies` are per
 * operation, `-` where the set does not measure them; `heap` is platform-heap draws per
 * operation (`target::heap_draws()`), `-` where the set or the target does not count them.
 * `limit` is the limits the row ships with, joined by `+`, or `-` for none (reported only, until
 * the row has a history): `zero-alloc` or `zero-alloc-copy` (hard: anything but 0, or not
 * measured, fails), `no-heap` (hard: a platform-heap draw fails; not counted reads
 * inconclusive), `budget-<N>cyc` (a design budget on `max` in CPU cycles: the row's budget in µs
 * times the CPU clock, computed by the run, since perf is reported in cycles, not time). `mhz` is
 * the CPU clock (`target::cpu_mhz()`), `-` where the target has no trustworthy one. A budget is
 * judged only where `unit=cyc` and `mhz` is known; otherwise it prints as `budget-<N>us` with
 * `verdict=inconclusive` rather than a fabricated cycle figure (TSC ticks are not cycles, and a
 * host's PMU cycles have no fixed clock). A refused row always fails. The run ends with `TRB1-END
 * target=<chip> rev=<rev> mhz=<n, 0 when unknown> rows=<n> fail=<n>` (@ref put_end).
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "table.hpp"
#include "target.hpp"

namespace tr::bench {

/** @brief Cost of two back-to-back counter reads, the minimum of many. */
inline std::uint32_t measure_bracket() {
    std::uint32_t best = UINT32_MAX;
    for (int i = 0; i < 1000; ++i) {
        const std::uint32_t t0 = target::read();
        const std::uint32_t t1 = target::read();
        best = std::min(best, t1 - t0);
    }
    return best;
}

/** @brief One round's spread, in counter units. */
struct spread_t {
    std::uint32_t p50 = 0; /**< @brief Median sample. */
    std::uint32_t p99 = 0; /**< @brief 99th-percentile sample. */
    std::uint32_t max = 0; /**< @brief Slowest sample. */
};

/** @brief Sort @p lat and read its spread; @p lat must not be empty. */
inline spread_t spread_of(std::vector<std::uint32_t>& lat) {
    std::sort(lat.begin(), lat.end());
    return {lat[lat.size() / 2], lat[std::min(lat.size() - 1, lat.size() * 99 / 100)], lat.back()};
}

/** @brief A row's figures over its rounds. */
struct best_t {
    bool ran = false;           /**< @brief Some round produced samples. */
    std::uint32_t p50 = 0;      /**< @brief Lowest round p50. */
    std::uint32_t p99 = 0;      /**< @brief Lowest round p99. */
    std::uint32_t max_best = 0; /**< @brief Lowest round max: `max, best round`. */
    std::uint32_t max_all = 0;  /**< @brief Highest sample of every round: `max, all rounds`. */

    /** @brief Fold one round in. */
    void fold(const spread_t& s) noexcept {
        max_all = std::max(max_all, s.max);
        if (!ran) {
            p50 = s.p50, p99 = s.p99, max_best = s.max, ran = true;
            return;
        }
        p50 = std::min(p50, s.p50);
        p99 = std::min(p99, s.p99);
        max_best = std::min(max_best, s.max);
    }
};

/** @brief @p count counter units as ns in @p out, or `-` when the counter has no fixed rate. */
inline const char* ns_cell(char (&out)[16], std::uint64_t count) {
    const std::uint32_t rate = target::ticks_per_us();
    if (rate == 0)
        std::snprintf(out, sizeof out, "-");
    else
        std::snprintf(out, sizeof out, "%llu",
                      static_cast<unsigned long long>(count * 1000 / rate));
    return out;
}

/** @brief The counter's unit in words: `cycles`, or `TSC ticks (reference clock)`, never both. */
inline const char* unit_words() noexcept {
    return target::unit()[0] == 'c' ? "cycles" : "TSC ticks (reference clock)";
}

/** @brief `cpu <N> MHz`, or `cpu MHz -` where the target has no trustworthy CPU clock. */
inline const char* cpu_text() noexcept {
    static char text[24];
    const std::uint32_t mhz = target::cpu_mhz();
    if (mhz == 0)
        std::snprintf(text, sizeof text, "cpu MHz -");
    else
        std::snprintf(text, sizeof text, "cpu %lu MHz", static_cast<unsigned long>(mhz));
    return text;
}

/** @brief The limit a row ships with (@ref result_line). */
enum class limit_t : std::uint8_t {
    REPORT,          /**< @brief None: reported only. */
    ZERO_ALLOC,      /**< @brief 0 allocations and 0 frees per operation. */
    ZERO_ALLOC_COPY, /**< @brief That, and 0 copies per operation. */
};

/**
 * @brief @p count events over @p ops operations, per operation x100, ROUNDED UP: 0 only when
 *        @p count is 0, so a limit judged on it is judged on the raw count (one draw in 2000
 *        writes prints 0.01 and fails `zero-alloc`, where truncation printed 0.00 and passed).
 */
[[nodiscard]] constexpr std::int32_t per_op_x100(std::uint64_t count, std::uint64_t ops) noexcept {
    return ops == 0 ? -1 : static_cast<std::int32_t>((count * 100 + ops - 1) / ops);
}

/** @brief One row's result, for @ref put_result. Counts are x100 (@ref per_op_x100); -1 is not
 *         measured. */
struct result_t {
    const char* set = "";
    const char* row = "";
    bool refused = false;
    best_t best;
    std::int32_t allocs_x100 = -1;
    std::int32_t frees_x100 = -1;
    std::int32_t copies_x100 = -1;
    std::int32_t heap_x100 = -1; /**< @brief Platform-heap draws per operation, x100. */
    limit_t limit = limit_t::REPORT;
    bool no_heap = false; /**< @brief Ships `no-heap`: 0 platform-heap draws per operation. */
    std::uint32_t budget_us = 0; /**< @brief A design budget on `max`, in µs; 0 for none. */
};

/** @brief The libtracer revision the build stamps in; `unknown` when it could not. */
#ifndef LIBTRACER_BENCH_REV
#define LIBTRACER_BENCH_REV "unknown"
#endif

/** @brief Print @p r's result line into @p out and count it (@ref result_line). */
inline void put_result(table_t& out, const result_t& r) {
    const auto x100 = [](char(&o)[16], std::int32_t v) -> const char* {
        if (v < 0)
            std::snprintf(o, sizeof o, "-");
        else
            std::snprintf(o, sizeof o, "%d.%02d", static_cast<int>(v / 100),
                          static_cast<int>(v % 100));
        return o;
    };
    bool fail = r.refused || !r.best.ran;
    // `zero-alloc-copy+no-heap+budget-` + 20 digits + `cyc`, with room.
    char limit[64] = "";
    std::size_t at = 0;
    const auto add = [&](const char* part) {
        const int n =
            std::snprintf(limit + at, sizeof limit - at, "%s%s", at != 0 ? "+" : "", part);
        at = std::min(sizeof limit - 1, at + static_cast<std::size_t>(n));
    };
    if (r.limit != limit_t::REPORT) {
        const bool copy = r.limit == limit_t::ZERO_ALLOC_COPY;
        add(copy ? "zero-alloc-copy" : "zero-alloc");
        fail = fail || r.allocs_x100 != 0 || r.frees_x100 != 0 || (copy && r.copies_x100 != 0);
    }
    bool judged = r.limit != limit_t::REPORT || r.no_heap;
    bool inconclusive = false;
    if (r.no_heap) {
        add("no-heap");
        inconclusive = r.heap_x100 < 0;
        fail = fail || r.heap_x100 > 0;
    }
    const std::uint32_t mhz = target::cpu_mhz();
    char mhz_s[16] = "-";
    if (mhz != 0) std::snprintf(mhz_s, sizeof mhz_s, "%lu", static_cast<unsigned long>(mhz));
    if (r.budget_us != 0) {
        // Judged in cycles, only where the counter IS core cycles at a known clock; TSC ticks
        // are not cycles, and host PMU cycles have no fixed clock: those read inconclusive.
        if (mhz != 0 && target::unit()[0] == 'c') {
            const std::uint64_t budget = static_cast<std::uint64_t>(r.budget_us) * mhz;
            char b[32];
            std::snprintf(b, sizeof b, "budget-%llucyc", static_cast<unsigned long long>(budget));
            add(b);
            judged = true;
            fail = fail || r.best.max_all > budget;
        } else {
            char b[32];
            std::snprintf(b, sizeof b, "budget-%luus", static_cast<unsigned long>(r.budget_us));
            add(b);
            inconclusive = true;
        }
    }
    if (at == 0) add("-");
    char a[16], f[16], c[16], h[16];
    if (r.refused || !r.best.ran)
        out.put(
            "TRB1 target=%s rev=%s placement=%s mhz=%s set=%s row=%s unit=%s p50=- p99=- "
            "max=- allocs=- frees=- copies=- heap=- limit=%s verdict=fail\n",
            target::chip(), LIBTRACER_BENCH_REV, target::placement(), mhz_s, r.set, r.row,
            target::unit(), limit);
    else
        out.put(
            "TRB1 target=%s rev=%s placement=%s mhz=%s set=%s row=%s unit=%s p50=%lu "
            "p99=%lu max=%lu allocs=%s frees=%s copies=%s heap=%s limit=%s verdict=%s\n",
            target::chip(), LIBTRACER_BENCH_REV, target::placement(), mhz_s, r.set, r.row,
            target::unit(), static_cast<unsigned long>(r.best.p50),
            static_cast<unsigned long>(r.best.p99), static_cast<unsigned long>(r.best.max_all),
            x100(a, r.allocs_x100), x100(f, r.frees_x100), x100(c, r.copies_x100),
            x100(h, r.heap_x100), limit,
            fail ? "fail" : (inconclusive ? "inconclusive" : (judged ? "pass" : "report")));
    out.count_row(fail);
}

/** @brief Close the run: `TRB1-END ... mhz=<n> rows=<n> fail=<n>`, the line a reader takes as the
 * verdict. */
inline void put_end(table_t& out) {
    out.put("TRB1-END target=%s rev=%s mhz=%lu rows=%u fail=%u\n", target::chip(),
            LIBTRACER_BENCH_REV, static_cast<unsigned long>(target::cpu_mhz()), out.rows(),
            out.fails());
}

}  // namespace tr::bench
