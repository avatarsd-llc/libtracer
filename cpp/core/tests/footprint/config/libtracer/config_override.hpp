/**
 * @file
 * @brief The footprint sentinels' configuration — a single-threaded bare-metal node (#1722).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `tools/cortexm0_footprint.py` and `tools/rv32_footprint.py` put this directory ahead of
 * `cpp/core/include`. It states the promise the removed `-DLIBTRACER_NO_ATOMIC` used to: the
 * sentinel node runs on one thread with no interrupt touching libtracer state, so the build's
 * one critical-section type guards nothing. On a core with no atomic read-modify-write
 * (Cortex-M0, rv32imc) the segment refcount then compiles to a plain load and store, as it did
 * under the macro; on one with it (rv32imac) the refcount stays one hardware RMW.
 *
 * A node with a second task, or an ISR that touches libtracer, binds an interrupt-masked
 * section here instead.
 *
 * The default root is the MCU one (`kSlabPool = false`): a static arena of `kArenaBytes`, which
 * the sentinel's RAM figure therefore includes. 2 KiB is what the fixture needs, not a
 * recommendation.
 *
 * The CRC-32C fold reads one table (`kCrc32cSlices = 1`, #2116): this is the NARROW node, whose
 * 16 KiB flash budget cannot carry slice-by-8's 8 KiB of tables. The library default stays 8.
 *
 * The same one-thread promise binds the single-executor sync policy (`tr::inline_sync_t`,
 * #2596): every blocking lock is a no-op, and the park table has no stripes.
 */
#pragma once

#include <cstddef>
#include <libtracer/platform/inline_sync.hpp>

namespace tr::graph {

/** @brief The defaults, for a single-threaded MCU node with the MCU default root: a static
 *         arena, no heap (#1783). */
struct footprint_config_t : default_config_t {
    using guard_t = ::tr::no_guard_t;
    using sync_t = ::tr::inline_sync_t;
    static constexpr std::size_t kParkStripes = 0;
    static constexpr bool kSlabPool = false;
    static constexpr std::size_t kArenaBytes = 2048;
    static constexpr std::size_t kCrc32cSlices = 1;
    static constexpr bool kCxxExceptions = false;
};

using config_t = footprint_config_t;

}  // namespace tr::graph
