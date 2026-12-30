/**
 * @file
 * @brief `tr::graph::stm32_config_t` — what the stm32-freertos platform binds of the build
 *        configuration (#3262): the chip facts, and the types the platform provides.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Included by a `libtracer/config_override.hpp`, never on its own. The platform ships one that
 * binds this type as it stands, last on the include path. An application with knobs of its own puts
 * its fragment beside its `FreeRTOSConfig.h`, inherits this type and states only those:
 *
 * @code
 * #include <libtracer/platform/stm32_config.hpp>
 * namespace tr::graph {
 * struct node_config_t : stm32_config_t {
 *     static constexpr bool kBusLinks = true;  // the CAN link
 * };
 * using config_t = node_config_t;
 * }
 * @endcode
 */
#pragma once

#include <cstddef>

#include "libtracer/platform/critical_guard.hpp"
#include "libtracer/platform/sync.hpp"

namespace tr::graph {

/** @brief Core's defaults for a node of FreeRTOS tasks on one Cortex-M core with lwIP's sockets. */
struct stm32_config_t : default_config_t {
    using guard_t = ::tr::critical_guard_t;  /**< @brief Interrupts masked: a reader never spins. */
    using lkv_slot_t = single_writer_slot_t; /**< @brief The one slot that does not spin. */
    using sync_t = ::tr::static_sync_t;      /**< @brief Blocking locks with inline storage. */
    static constexpr bool kSingleCore = true;    /**< @brief One core: no hardware fence. */
    static constexpr bool kSpinWaitSafe = false; /**< @brief A spinner can outrank the holder. */
    static constexpr std::size_t kCacheLineBytes = 0; /**< @brief Nothing to false-share with. */
    static constexpr std::size_t kInlineFanout = 2;   /**< @brief Stack per publish, as on ESP. */
    static constexpr std::size_t kEdgePinSlots = 8;   /**< @brief Tasks that publish at once. */
    static constexpr std::size_t kQsbrParticipants = kEdgePinSlots; /**< @brief One per task. */
    static constexpr bool kListedWaitSources = true; /**< @brief What wait_lwip.cpp links with. */
    static constexpr bool kSlabPool = false;         /**< @brief A static arena, not the heap. */
    static constexpr bool kCxxExceptions = false;    /**< @brief CubeMX builds without them. */
};

}  // namespace tr::graph
