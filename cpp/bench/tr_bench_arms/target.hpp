/**
 * @file
 * @brief The per-target shim the shared arm sets are written against (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The arm sets under `cpp/bench/tr_bench_arms/` (`*_arms.cpp`) are written once and run on every
 * target: the x86 host (`host/`, the `bench_arms` executable) and the ESP32-C6 (the
 * `delivery_bench` example), and later an STM32 or Zephyr image. Everything that differs between
 * targets is in one header the target puts on the include path as `target_impl.hpp`, which this
 * file includes. A target provides, in `namespace tr::bench::target`:
 *
 *   - `std::uint32_t read() noexcept`: the counter one operation is bracketed with; always
 *     inline. Core cycles where the target can count them (RISC-V `mcycle` through
 *     `esp_cpu_get_cycle_count`, Cortex-M DWT `CYCCNT`, x86 PMU `cycles:u` through
 *     `pmu_read.hpp`), else a fixed-rate reference clock (x86 TSC). Differences are taken modulo
 *     2^32.
 *   - `const char* unit() noexcept`: the word the tables put after p50, p99 and max: `cyc` for
 *     core cycles, `tsc` for TSC ticks (a reference clock, not core cycles).
 *   - `std::uint32_t ticks_per_us() noexcept`: the counter's rate, for the ns columns; 0 when it
 *     has no fixed rate (core cycles on a host whose clock boosts), and the ns columns then
 *     print `-`.
 *   - `std::uint32_t cpu_mhz() noexcept`: the CPU clock in MHz, which the `cpu N MHz` headers
 *     and the `mhz=` field print and which turns a design budget in µs into cycles; 0 where the
 *     target has no trustworthy fixed clock (a host), and a budget row then reads
 *     `inconclusive`.
 *   - `const char* chip() noexcept`: the machine, e.g. `ESP32-C6`.
 *   - `const char* platform() noexcept`: the toolchain line, e.g. `ESP-IDF v6.0.3`.
 *   - `const char* heap_name() noexcept`: the platform heap behind `malloc`, e.g. `multi_heap`.
 *   - `void yield() noexcept`: let the rest of the system run between arms (an RTOS delay of one
 *     tick, `sched_yield`).
 *   - `bool heap_counted() noexcept`, `std::uint64_t heap_draws() noexcept`: whether the target
 *     counts platform-heap draws, and how many it has counted so far (the host replaces the
 *     global `operator new`; ESP-IDF uses its allocation hook under `CONFIG_HEAP_USE_HOOKS`).
 *     The control set's `no-heap` limit reads it.
 *   - `std::size_t heap_free() noexcept`, `heap_min_free()`: the platform heap's free bytes now
 *     and at its lowest; 0 where the target cannot say.
 *   - `const char* placement() noexcept`: where libtracer's code runs: `iram` or `flash` on an
 *     MCU (read from the address of one of its out-of-line functions), `n/a` on a host.
 *
 * The output sink is @ref tr::bench::table_t (table.hpp): every arm set writes Markdown into a
 * caller's buffer, and the target's entry point sends that buffer wherever the target sends text
 * (stdout, the console UART). The entry point is the target's own (`host/bench_arms.cpp`'s
 * `main`, the example's `app_main`).
 *
 * An instruction count per operation is not part of this shim yet: the ESP32-C6's performance
 * counter counts one event at a time, so reading instructions would stop it counting cycles,
 * and on the host the per-batch instruction count is `instr_count.hpp`'s, which the host
 * benches print. A target that can read both adds the read here and a column to the tables.
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "target_impl.hpp"
