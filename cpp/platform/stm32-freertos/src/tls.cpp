/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `__aeabi_read_tp`, which every `thread_local` access of a bare-metal ARM build calls: the
 *        running task's storage, which `tls/libtracer_stm32_tls.h` switches with the task (#3262).
 *        And `__cxa_thread_atexit`, which registers a `thread_local` object's destructor: the
 *        toolchain's own runs them at program exit and allocates, this one when the task goes.
 */

#include <reent.h>

#include <cstddef>

#include "freertos/FreeRTOS.h"  // IWYU pragma: keep — ordering: FreeRTOS.h before task.h
#include "freertos/task.h"
#include "libtracer_stm32_tls.h"

namespace {

/** @brief One registered destructor. */
struct exit_t {
    void (*run)(void*); /**< @brief The destructor. */
    void* object;       /**< @brief The object it destroys. */
};
/** @brief Destructors one task may register: libtracer's three, and one of the application's. */
constexpr std::size_t kExits = 4;
thread_local constinit exit_t g_exits[kExits]{};     /**< @brief This task's, oldest first. */
thread_local constinit std::size_t g_exit_count = 0; /**< @brief How many are set. */

/** @brief Run what the task whose storage is current registered, newest first. Out of line, so
 *         the thread pointer is read after the caller has changed it. */
[[gnu::noipa]] void run_exits() {
    while (g_exit_count != 0) {
        const exit_t last = g_exits[--g_exit_count];
        last.run(last.object);
    }
}

}  // namespace

extern "C" {

extern char __tls_base[];

void* volatile libtracer_stm32_tls_storage = __tls_base;

/** @brief The thread pointer. The ABI lets it change r0, ip, lr and the flags, and nothing else. */
[[gnu::naked, gnu::used]] void __aeabi_read_tp(void) {
    __asm__ volatile(
        "ldr r0, =libtracer_stm32_tls_storage\n\t"
        "ldr r0, [r0]\n\t"
        "ldr ip, =__arm32_tls_tcb_offset\n\t"
        "subs r0, r0, ip\n\t"
        "bx lr\n\t"
        ".ltorg");
}

/** @brief Register @p run for @p object at the end of this task. A full table is the project's
 *         `configASSERT`: raise `kExits`. Without one it answers -1, and @p run never runs. */
int __cxa_thread_atexit(void (*run)(void*), void* object, void*) noexcept {
    configASSERT(g_exit_count < kExits);
    if (g_exit_count == kExits) return -1;
    g_exits[g_exit_count++] = {run, object};
    return 0;
}

void libtracer_stm32_tls_deinit(libtracer_stm32_tls_t* tls) {
    // The kernel calls this from the task that deletes, or the idle task, and the destructors
    // read their own task's objects: point the thread pointer there, and let no switch move it.
    vTaskSuspendAll();
    void* const own = libtracer_stm32_tls_storage;
    libtracer_stm32_tls_storage = tls->storage;
    run_exits();
    libtracer_stm32_tls_storage = own;
    (void)xTaskResumeAll();
    _reclaim_reent(&tls->reent);
}

}  // extern "C"
