/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The compile gate of the stm32-freertos platform (#3262): checks the bound configuration
 *        against the chip's facts, and instantiates the interrupt-masked pool so the header is
 *        compiled by every build.
 */

#include "freertos/FreeRTOS.h"
#include "libtracer/core/config.hpp"
#include "libtracer/platform/critical_pool.hpp"

#if defined(configNUMBER_OF_CORES) && configNUMBER_OF_CORES != 1
#error "the stm32-freertos platform runs the kernel on one core"
#endif

static_assert(!tr::graph::config_t::kSpinWaitSafe,
              "FreeRTOS is priority-preemptive: a spinner that outranks the lock's holder never "
              "ends. Inherit tr::graph::stm32_config_t in libtracer/config_override.hpp");
static_assert(configMAX_PRIORITIES > 5,
              "tr::static_thread_t starts its task at priority 5: raise configMAX_PRIORITIES");
static_assert(tr::guard<tr::critical_guard_t>,
              "the interrupt-masked guard must model the one critical-section trait");

/** @brief Explicit instantiation, so the pool header is compiled here. */
template class tr::mem::synchronized_pool_t<tr::critical_guard_t>;
