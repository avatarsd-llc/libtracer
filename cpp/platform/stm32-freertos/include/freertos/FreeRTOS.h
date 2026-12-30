/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The plain FreeRTOS kernel under ESP-IDF's names (#3262): the `freertos/` header path and
 *        the portMUX critical section the freertos and lwip-sockets blocks are written against.
 *
 * A Cortex-M STM32 runs the kernel on one core, so a portMUX has nothing to exclude another core
 * with: a section is the kernel's own nested critical section, which masks interrupts up to
 * `configMAX_SYSCALL_INTERRUPT_PRIORITY`. An interrupt above that priority must not call libtracer,
 * as it must not call FreeRTOS.
 */
#pragma once

#include <FreeRTOS.h>

#if !defined(configSUPPORT_STATIC_ALLOCATION) || configSUPPORT_STATIC_ALLOCATION != 1
#error "libtracer needs configSUPPORT_STATIC_ALLOCATION 1: every kernel object it makes is static"
#endif
#if !defined(configUSE_MUTEXES) || configUSE_MUTEXES != 1
#error "libtracer needs configUSE_MUTEXES 1 (tr::static_mutex_t)"
#endif
#if !defined(INCLUDE_vTaskSuspend) || INCLUDE_vTaskSuspend != 1
#error "libtracer needs INCLUDE_vTaskSuspend 1: portMAX_DELAY must wait without a bound"
#endif
#if !defined(INCLUDE_vTaskDelete) || INCLUDE_vTaskDelete != 1 || !defined(INCLUDE_vTaskDelay) || \
    INCLUDE_vTaskDelay != 1 || !defined(INCLUDE_eTaskGetState) || INCLUDE_eTaskGetState != 1
#error "libtracer needs INCLUDE_vTaskDelete, INCLUDE_vTaskDelay and INCLUDE_eTaskGetState 1"
#endif

#if !defined(LIBTRACER_STM32_TLS_H)
#error "libtracer needs thread_local per task: include libtracer_stm32_tls.h in FreeRTOSConfig.h"
#endif

/** @brief ESP-IDF's lock token. Here it only remembers the interrupt mask of a section entered from
 *         an interrupt, where the kernel hands the mask to the caller to keep. */
typedef struct {
    UBaseType_t isr_mask;  /**< @brief The mask to restore, valid while @ref isr_depth is not 0. */
    UBaseType_t isr_depth; /**< @brief Nesting of the section inside an interrupt. */
} portMUX_TYPE;
/** @brief A free token. */
#define portMUX_INITIALIZER_UNLOCKED \
    { 0, 0 }

/* The port's own macros take no argument; ESP-IDF's take the token. Both spellings work. */
#undef portENTER_CRITICAL
#undef portEXIT_CRITICAL
/** @brief Enter the kernel's critical section, from a task. */
#define portENTER_CRITICAL(...) vPortEnterCritical()
/** @brief Leave it. */
#define portEXIT_CRITICAL(...) vPortExitCritical()

/** @brief Enter a critical section from a task or an interrupt. */
static inline void portENTER_CRITICAL_SAFE(portMUX_TYPE* mux) {
    if (xPortIsInsideInterrupt() == pdFALSE) {
        vPortEnterCritical();
        return;
    }
    const UBaseType_t mask = portSET_INTERRUPT_MASK_FROM_ISR();
    if (mux->isr_depth++ == 0) mux->isr_mask = mask;
}
/** @brief Leave a section @ref portENTER_CRITICAL_SAFE entered, in the same context. */
static inline void portEXIT_CRITICAL_SAFE(portMUX_TYPE* mux) {
    if (xPortIsInsideInterrupt() == pdFALSE) {
        vPortExitCritical();
        return;
    }
    if (--mux->isr_depth == 0) portCLEAR_INTERRUPT_MASK_FROM_ISR(mux->isr_mask);
}
