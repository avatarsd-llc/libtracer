/**
 * @file
 * @brief The ESP-IDF shim for the shared arm sets (cpp/bench/tr_bench_arms/target.hpp, #3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The counter is the core's cycle counter (`esp_cpu_get_cycle_count`, RISC-V `mcycle` on the
 * ESP32-C6), at the CPU clock the ROM reports for this boot, so the ns columns are exact. The
 * heap is ESP-IDF's `multi_heap`. Placement says whether libtracer's core code runs from IRAM
 * or from flash through the cache, read from the address of one of its out-of-line functions,
 * so an image that maps libtracer into IRAM with a linker fragment shows it in every line.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_memory_utils.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libtracer/core/frame.hpp"
#include "sdkconfig.h"

namespace tr::bench::target {

/** @brief The core's cycle counter. */
[[gnu::always_inline]] inline std::uint32_t read() noexcept { return esp_cpu_get_cycle_count(); }

/** @brief Core cycles. */
inline const char* unit() noexcept { return "cyc"; }

/** @brief The CPU clock in MHz, as the ROM reports it for this boot. */
inline std::uint32_t ticks_per_us() noexcept { return esp_rom_get_cpu_ticks_per_us(); }

/** @brief The CPU clock, fixed for this boot: the counter's rate. */
inline std::uint32_t cpu_mhz() noexcept { return esp_rom_get_cpu_ticks_per_us(); }

/** @brief The chip. */
inline const char* chip() noexcept {
#if CONFIG_IDF_TARGET_ESP32C6
    return "ESP32-C6";
#else
    return CONFIG_IDF_TARGET;
#endif
}

/** @brief `ESP-IDF <version>`. */
inline const char* platform() noexcept {
    static char line[48];
    if (line[0] == '\0') {
        const char* const v = esp_get_idf_version();
        std::size_t n = 0;
        for (const char* p = "ESP-IDF "; *p != '\0'; ++p) line[n++] = *p;
        for (const char* p = v; *p != '\0' && n + 1 < sizeof line; ++p) line[n++] = *p;
        line[n] = '\0';
    }
    return line;
}

/** @brief ESP-IDF's heap. */
inline const char* heap_name() noexcept { return "multi_heap"; }

/** @brief One RTOS tick, so the idle task runs. */
inline void yield() noexcept { vTaskDelay(1); }

/** @brief Platform-heap draws so far, counted by the `esp_heap_trace_alloc_hook` esp-idf/run.cpp
 *         defines when the image sets `CONFIG_HEAP_USE_HOOKS`. */
inline std::atomic<std::uint32_t> g_heap_draws{0};
/** @brief Whether this image counts platform-heap draws (`CONFIG_HEAP_USE_HOOKS=y`). */
inline bool heap_counted() noexcept {
#if CONFIG_HEAP_USE_HOOKS
    return true;
#else
    return false;
#endif
}
/** @brief Platform-heap draws since boot; 0 when @ref heap_counted is false. */
inline std::uint64_t heap_draws() noexcept { return g_heap_draws.load(std::memory_order_relaxed); }

/** @brief Free bytes of the default heap now. */
inline std::size_t heap_free() noexcept { return heap_caps_get_free_size(MALLOC_CAP_DEFAULT); }
/** @brief Free bytes of the default heap at its lowest. */
inline std::size_t heap_min_free() noexcept {
    return heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT);
}

/** @brief `iram` or `flash`: where libtracer's core code (`tlv_node_t::over`, frame.cpp) runs. */
inline const char* placement() noexcept {
    using over_fn = std::expected<tr::wire::tlv_node_t, tr::wire::err_t> (*)(
        std::span<const std::byte>, tr::mem::block_source_t&);
    const auto fn = static_cast<over_fn>(&tr::wire::tlv_node_t::over);
    return esp_ptr_in_iram(reinterpret_cast<const void*>(fn)) ? "iram" : "flash";
}

}  // namespace tr::bench::target
