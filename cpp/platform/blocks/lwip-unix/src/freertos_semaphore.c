/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The FreeRTOS static binary semaphore of `freertos/semphr.h`, over a POSIX mutex and a
 *        condition variable on the monotonic clock (#3258).
 *
 * The timed take reads the host's clock: it stands in for FreeRTOS's tick count, which a chip's
 * scheduler keeps. libtracer itself reads none.
 */
#include <errno.h>
#include <time.h>

#include "freertos/semphr.h"

SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* buf) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_mutex_init(&buf->m, NULL);
    pthread_cond_init(&buf->cv, &attr);
    pthread_condattr_destroy(&attr);
    buf->given = 0;
    return buf;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    struct timespec until;
    if (ticks != portMAX_DELAY) {
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += (time_t)(ticks / 1000U);
        until.tv_nsec += (long)(ticks % 1000U) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec += 1;
            until.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&s->m);
    int r = 0;
    while (!s->given && r != ETIMEDOUT)
        r = ticks == portMAX_DELAY ? pthread_cond_wait(&s->cv, &s->m)
                                   : pthread_cond_timedwait(&s->cv, &s->m, &until);
    const BaseType_t taken = s->given ? pdTRUE : pdFALSE;
    s->given = 0;
    pthread_mutex_unlock(&s->m);
    return taken;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    /* Signalled under the lock: the taker's semaphore lives on its stack, and it may leave the
       moment it sees the token, so nothing here may touch it once the lock is let go. */
    pthread_mutex_lock(&s->m);
    s->given = 1;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->m);
    return pdTRUE;
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t* woken) {
    *woken = pdFALSE;
    return xSemaphoreGive(s);
}

void vSemaphoreDelete(SemaphoreHandle_t s) {
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->m);
}
