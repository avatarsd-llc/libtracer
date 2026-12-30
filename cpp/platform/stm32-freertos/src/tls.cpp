/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `__aeabi_read_tp`, which every `thread_local` access of a bare-metal ARM build calls: the
 *        running task's storage, which `tls/libtracer_stm32_tls.h` switches with the task (#3262).
 */

#include "freertos/FreeRTOS.h"
#include "libtracer_stm32_tls.h"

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

}  // extern "C"
