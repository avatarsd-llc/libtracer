/**
 * @file
 * @brief The x86 host's shim for the shared arm sets (target.hpp, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The counter is the PMU's user-mode `cycles` event read with `rdpmc` (`pmu_read.hpp`): core
 * cycles, no syscall per sample. Where the host refuses user `rdpmc` (a guest without a virtual
 * PMU, `perf_event_paranoid` 3), it falls back to the TSC read of `bench_common.hpp`. TSC ticks
 * are a reference clock, not core cycles (the bench host boosts while the TSC does not), so the
 * tables then say `tsc`, never `cyc`. Core cycles have no fixed rate here, so their ns columns
 * print `-`; TSC ticks convert at the calibrated reference rate.
 */
#pragma once

#include <linux/perf_event.h>
#include <sched.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "bench_common.hpp"
#include "pmu_read.hpp"

namespace tr::bench::target {

/** @brief The user-mode cycle counter, opened once per process; unavailable falls back. */
inline const ::bench::pmu_counter_t& cycle_counter() {
    static const ::bench::pmu_counter_t c(PERF_COUNT_HW_CPU_CYCLES);
    return c;
}

/** @brief Core cycles when the PMU allows user `rdpmc`, else TSC ticks. */
[[gnu::always_inline]] inline std::uint32_t read() noexcept {
    const ::bench::pmu_counter_t& c = cycle_counter();
    return static_cast<std::uint32_t>(c.available() ? c.read() : ::bench::detail::tsc());
}

/** @brief `cyc` for PMU cycles, `tsc` for the fallback. */
inline const char* unit() noexcept { return cycle_counter().available() ? "cyc" : "tsc"; }

/**
 * @brief Always 0: the host prints no ns, and its rows are reported only.
 *
 * PMU cycles have no fixed rate. The TSC has one, but turning ticks into ns would run #3558's
 * clock verification (`tsc_scale()`), which ends the process when the clock is refused, and a
 * host ns figure from a shared runner is not one anything may read. So the ns
 * columns print `-` and the bench never reads the wall clock: what `bench_arms` gates in
 * core-ci is only the zero-alloc and zero-copy rows.
 */
inline std::uint32_t ticks_per_us() noexcept { return 0; }

/** @brief No trustworthy CPU clock: the core boosts, and the TSC rate is not it. */
inline std::uint32_t cpu_mhz() noexcept { return 0; }

/** @brief The machine. */
inline const char* chip() noexcept { return "x86_64-host"; }

/** @brief The heap behind `malloc`. */
inline const char* heap_name() noexcept { return "malloc"; }

/** @brief The toolchain line. */
inline const char* platform() noexcept { return "x86-64 host, " __VERSION__; }

/** @brief Give the CPU away once. */
inline void yield() noexcept { (void)sched_yield(); }

/** @brief Code placement does not apply on the host. */
inline const char* placement() noexcept { return "n/a"; }

/** @brief Platform-heap draws so far: every global `operator new`, counted by the replacement
 *         `host/bench_arms.cpp` defines (the library's heap root draws through it on a host). */
inline std::atomic<std::uint64_t> g_heap_draws{0};
/** @brief The host counts them. */
inline bool heap_counted() noexcept { return true; }
/** @brief Platform-heap draws since the process started. */
inline std::uint64_t heap_draws() noexcept { return g_heap_draws.load(std::memory_order_relaxed); }

/** @brief Not tracked on the host. */
inline std::size_t heap_free() noexcept { return 0; }
/** @brief Not tracked on the host. */
inline std::size_t heap_min_free() noexcept { return 0; }

}  // namespace tr::bench::target
