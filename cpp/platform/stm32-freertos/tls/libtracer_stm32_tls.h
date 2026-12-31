/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The plain kernel's thread-local storage for GCC's `thread_local` and newlib's `errno`
 *        (#3262). The project's `FreeRTOSConfig.h` includes it.
 *
 * libtracer keeps per-task state in `thread_local` objects, and the kernel on its own gives every
 * task the same ones. This header fills in the kernel's C-runtime TLS hooks (FreeRTOS 11;
 * `freertos/task.h` refuses an older kernel): each task's block is carved off the top of its own stack and initialised from the
 * linker script's image, and a context switch points `__aeabi_read_tp` (`src/tls.cpp`) at it. It
 * takes over newlib's `struct _reent` as well, so `configUSE_NEWLIB_REENTRANT` stays 0.
 *
 * The linker script defines `__tls_base`, `__tls_size`, `__tls_align`, `__tdata_source`,
 * `__tdata_size` and `__arm32_tls_tcb_offset`, the names picolibc uses.
 *
 * A task's `thread_local` destructors run when the kernel deletes the task, which is how a task
 * that ended gives its places in libtracer's per-thread tables back (`src/tls.cpp`). They run with
 * the scheduler suspended, so one must not block.
 */
#ifndef LIBTRACER_STM32_TLS_H
#define LIBTRACER_STM32_TLS_H

#include <reent.h>
#include <stdint.h>
#include <string.h>

#if defined(configUSE_NEWLIB_REENTRANT) && configUSE_NEWLIB_REENTRANT == 1
#error "libtracer_stm32_tls.h switches newlib's _reent: set configUSE_NEWLIB_REENTRANT to 0"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief One task's C-runtime state, in its control block. */
typedef struct {
    void* storage;       /**< @brief Its `thread_local` objects, on its own stack. */
    struct _reent reent; /**< @brief newlib's per-task state, `errno` included. */
} libtracer_stm32_tls_t;

/** @brief The running task's `thread_local` objects; the image in RAM before the first task. */
extern void* volatile libtracer_stm32_tls_storage;

/* Linker-script symbols: the value is the address. */
extern char __tdata_source[], __tdata_size[], __tls_size[], __tls_align[];

/** @brief Run the ended task's `thread_local` destructors and free its newlib state. */
extern void libtracer_stm32_tls_deinit(libtracer_stm32_tls_t* tls);

/** @brief Carve @p tls's storage off the stack that ends at @p top; returns the new top. */
static inline void* libtracer_stm32_tls_init(libtracer_stm32_tls_t* tls, void* top) {
    const uintptr_t align = (uintptr_t)__tls_align < 8U ? 8U : (uintptr_t)__tls_align;
    char* const storage =
        (char*)(((uintptr_t)top - (uintptr_t)__tls_size) & ~(uintptr_t)(align - 1U));
    const size_t image = (size_t)__tdata_size;
    memcpy(storage, __tdata_source, image);
    memset(storage + image, 0, (size_t)__tls_size - image);
    tls->storage = storage;
    _REENT_INIT_PTR(&tls->reent);
    return storage;
}

#ifdef __cplusplus
}
#endif

#define configUSE_C_RUNTIME_TLS_SUPPORT 1
#define configTLS_BLOCK_TYPE libtracer_stm32_tls_t
#define configINIT_TLS_BLOCK(tls, top) \
    ((top) = (StackType_t*)libtracer_stm32_tls_init(&(tls), (top)))
#define configSET_TLS_BLOCK(tls)                     \
    do {                                             \
        libtracer_stm32_tls_storage = (tls).storage; \
        _impure_ptr = &(tls).reent;                  \
    } while (0)
#define configDEINIT_TLS_BLOCK(tls) libtracer_stm32_tls_deinit(&(tls))

#endif /* LIBTRACER_STM32_TLS_H */
