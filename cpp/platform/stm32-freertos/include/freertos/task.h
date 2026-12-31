/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The plain kernel's `task.h` under ESP-IDF's header path (#3262), with the pinned static
 *        creator the freertos block's static thread calls. One core: the core argument is ignored.
 */
#pragma once

#include "freertos/FreeRTOS.h"
/* After FreeRTOS.h. */
#include <task.h>

#if tskKERNEL_VERSION_MAJOR < 11
#error "libtracer needs FreeRTOS 11: older kernels end the wrong task's thread_local objects"
#endif

#if !defined(tskNO_AFFINITY)
/** @brief No core preference; the kernel defines it from v11 on. */
#define tskNO_AFFINITY ((UBaseType_t) - 1)
#endif

/** @brief `xTaskCreateStatic`; @p depth is in `StackType_t` elements, words on this kernel. */
static inline TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t fn, const char* name,
                                                         uint32_t depth, void* arg,
                                                         UBaseType_t priority, StackType_t* stack,
                                                         StaticTask_t* tcb, BaseType_t core) {
    (void)core;
    return xTaskCreateStatic(fn, name, depth, arg, priority, stack, tcb);
}
