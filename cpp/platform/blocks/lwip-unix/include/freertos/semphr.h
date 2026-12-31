/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief A FreeRTOS static binary semaphore on a Linux host (#3258), over a POSIX mutex and
 *        condition variable: the doorbell the lwip-sockets block's wait adapter gives from
 *        lwIP's context and takes on the driving thread. Defined in `freertos_semaphore.c`.
 */
#ifndef LIBTRACER_LWIP_UNIX_SEMPHR_H
#define LIBTRACER_LWIP_UNIX_SEMPHR_H

#include <pthread.h>

#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A binary semaphore's storage, the caller's. */
typedef struct StaticSemaphore_t {
    pthread_mutex_t m; /**< @brief Guards @ref given. */
    pthread_cond_t cv; /**< @brief Where a take waits. */
    int given;         /**< @brief The one token. */
} StaticSemaphore_t;
/** @brief A semaphore's handle: its storage. */
typedef StaticSemaphore_t* SemaphoreHandle_t;

/** @brief Make @p buf an empty binary semaphore. */
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* buf);
/** @brief Take the token, waiting up to @p ticks ms (`portMAX_DELAY`: forever); pdTRUE once
 *         taken, pdFALSE at the bound. */
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);
/** @brief Give the token. */
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
/** @brief Give the token as an interrupt does; @p woken gets pdFALSE, as a host has no switch to
 *         ask for. */
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t* woken);
/** @brief Release what the semaphore holds (its storage stays the caller's). */
void vSemaphoreDelete(SemaphoreHandle_t s);

#ifdef __cplusplus
}
#endif

#endif /* LIBTRACER_LWIP_UNIX_SEMPHR_H */
