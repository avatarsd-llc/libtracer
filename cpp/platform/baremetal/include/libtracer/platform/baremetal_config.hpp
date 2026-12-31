/**
 * @file
 * @brief `tr::graph::baremetal_config_t` — what the baremetal platform binds of the build
 *        configuration (#3260): one context, one core, no thread, no heap of its own.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Included by a `libtracer/config_override.hpp`, never on its own. The platform ships one that
 * binds this type as it stands, last on the include path. An application with knobs of its own puts
 * its fragment beside its `lwipopts.h`, inherits this type and states only those, `kArenaBytes`
 * first of all: it is the largest single item of the node's static RAM.
 */
#pragma once

#include <cstddef>

#include "libtracer/platform/inline_sync.hpp"

namespace tr {
struct silent_fault_sink_t;  // init_fault.hpp
}  // namespace tr

namespace tr::graph {

/** @brief Core's defaults for a node that runs from one main loop. */
struct baremetal_config_t : default_config_t {
    using sync_t = ::tr::inline_sync_t;             /**< @brief Every lock is a no-op. */
    using guard_t = ::tr::no_guard_t;               /**< @brief No section to guard. */
    using lkv_slot_t = single_writer_slot_t;        /**< @brief One context writes. */
    using reclaim_policy_t = reclaim_strict_t;      /**< @brief Free at once: no reader is left. */
    using fault_sink_t = ::tr::silent_fault_sink_t; /**< @brief No stdio in the image. */
    static constexpr bool kSingleCore = true;       /**< @brief No hardware fence. */
    static constexpr std::size_t kCacheLineBytes = 0;    /**< @brief Nothing to false-share. */
    static constexpr std::size_t kVertexLockStripes = 1; /**< @brief Its lock is empty. */
    static constexpr std::size_t kParkStripes = 0;       /**< @brief Nothing parks. */
    static constexpr std::size_t kEdgePinSlots = 1;      /**< @brief One context publishes. */
    static constexpr std::size_t kQsbrParticipants = 1;  /**< @brief And delivers. */
    static constexpr std::size_t kInlineFanout = 2;      /**< @brief Stack per publish. */
    static constexpr std::size_t kParkEntries = 64;      /**< @brief Retirements held at once. */
    static constexpr std::size_t kCrc32cSlices = 1;      /**< @brief 1 KiB of table, not 8. */
    static constexpr bool kListedWaitSources = true; /**< @brief What wait_lwip_raw.cpp needs. */
    static constexpr bool kSlabPool = false;         /**< @brief A static arena, not the heap. */
    static constexpr std::size_t kArenaBytes = 8192; /**< @brief The node's whole memory. */
    static constexpr bool kCxxExceptions = false;    /**< @brief Built without them. */
};

}  // namespace tr::graph
