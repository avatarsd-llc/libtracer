/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The FreeRTOS types the lwip-sockets block's wait adapter names, on a Linux host
 *        (#3258): ticks of one millisecond. With `freertos/semphr.h`, all of FreeRTOS that
 *        `wait_lwip.cpp` calls; lwIP itself runs on the Unix port's threads.
 */
#ifndef LIBTRACER_LWIP_UNIX_FREERTOS_H
#define LIBTRACER_LWIP_UNIX_FREERTOS_H

#include <stdint.h>

/** @brief A tick count. */
typedef uint32_t TickType_t;
/** @brief FreeRTOS's result. */
typedef long BaseType_t;
/** @brief One tick a millisecond. */
#define configTICK_RATE_HZ 1000U
/** @brief No bound on a wait. */
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFU)
/** @brief Success. */
#define pdTRUE ((BaseType_t)1)
/** @brief Failure. */
#define pdFALSE ((BaseType_t)0)

#endif /* LIBTRACER_LWIP_UNIX_FREERTOS_H */
