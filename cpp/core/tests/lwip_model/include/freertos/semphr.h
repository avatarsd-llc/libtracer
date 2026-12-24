/**
 * @file
 * @brief Host model: a static binary semaphore (see lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <condition_variable>
#include <mutex>

#include "freertos/FreeRTOS.h"

/** @brief A binary semaphore's storage. */
struct StaticSemaphore_t {
    std::mutex m;               /**< @brief Guards @ref given. */
    std::condition_variable cv; /**< @brief Where a take waits. */
    bool given = false;         /**< @brief The one token. */
};
/** @brief A semaphore's handle: its storage. */
using SemaphoreHandle_t = StaticSemaphore_t*;

/** @brief Make @p buf an empty binary semaphore. */
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* buf);
/** @brief Take the token, waiting up to @p ticks ms (`portMAX_DELAY`: forever). */
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);
/** @brief Give the token, and count the give. */
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
/** @brief Nothing to release: the storage is the caller's. */
inline void vSemaphoreDelete(SemaphoreHandle_t /*s*/) {}
