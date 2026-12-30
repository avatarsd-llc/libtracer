/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief What the kernel, the HAL and newlib ask the project for: the idle task's memory, one time
 *        base for all three, the kernel's tick, a C heap that tasks can share, and the chip's
 * random number generator.
 */

#include <FreeRTOS.h>
#include <errno.h>
#include <malloc.h>
#include <stddef.h>
#include <string.h>
#include <sys/time.h>
#include <task.h>

#include "main.h"

/* SysTick is the kernel's, which starts it with the scheduler. CubeMX gives the HAL a timer of its
 * own instead; reading the kernel's tick does the same without one. */
HAL_StatusTypeDef HAL_InitTick(uint32_t priority) {
    (void)priority;
    return HAL_OK;
}
uint32_t HAL_GetTick(void) { return xTaskGetTickCount(); }

/** @brief `std::chrono`'s clock, which the CAN link reads: the time since the scheduler started. */
int _gettimeofday(struct timeval* now, void* zone) {
    const uint64_t us = (uint64_t)xTaskGetTickCount() * (1000000U / configTICK_RATE_HZ);
    (void)zone;
    now->tv_sec = (time_t)(us / 1000000U);
    now->tv_usec = (suseconds_t)(us % 1000000U);
    return 0;
}

/** @brief newlib's heap: from the end of .bss up to the room kept for the interrupt stack. The
 *         toolchain's own `_sbrk` measures against the stack pointer, which in a task is lower. */
void* _sbrk(ptrdiff_t bytes) {
    extern char end[], _estack[];
    static char* top = end;
    if (bytes > (_estack - 1024) - top) {
        errno = ENOMEM;
        return (void*)-1;
    }
    top += bytes;
    return top - bytes;
}
/** @brief Two tasks may allocate at once, and newlib's lock is empty until a project fills it. */
void __malloc_lock(struct _reent* reent) {
    (void)reent;
    vTaskSuspendAll();
}
void __malloc_unlock(struct _reent* reent) {
    (void)reent;
    (void)xTaskResumeAll();
}

/** @brief newlib's entropy, which libtracer's `random` seam reads: the RNG peripheral. CubeMX's
 *         clock setup, which this project has none of, gives it its 48 MHz. */
int _getentropy(void* out, size_t size) {
    static RNG_HandleTypeDef hrng;
    char* to = out;
    if (hrng.Instance == NULL) {
        __HAL_RCC_RNG_CLK_ENABLE();
        hrng.Instance = RNG;
        if (HAL_RNG_Init(&hrng) != HAL_OK) hrng.Instance = NULL;
    }
    while (size != 0) {
        uint32_t word;
        const size_t part = size < sizeof(word) ? size : sizeof(word);
        /* The HAL refuses a second caller while one is inside, and so does this. */
        if (hrng.Instance == NULL || HAL_RNG_GenerateRandomNumber(&hrng, &word) != HAL_OK) {
            errno = EIO;
            return -1;
        }
        memcpy(to, &word, part);
        to += part;
        size -= part;
    }
    return 0;
}

void vApplicationGetIdleTaskMemory(StaticTask_t** tcb, StackType_t** stack, StackType_t* depth) {
    static StaticTask_t idle_tcb;
    static StackType_t idle_stack[configMINIMAL_STACK_SIZE];
    *tcb = &idle_tcb;
    *stack = idle_stack;
    *depth = configMINIMAL_STACK_SIZE;
}
