/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The 64-bit atomic load and store (#3262). A Cortex-M has no such instruction, so GCC calls
 *        a library, and the `arm-none-eabi` toolchain ships none. On one core a critical section is
 *        the whole of it, and it orders at least as strongly as any order asked for.
 */

#include <cstdint>

#include "libtracer/platform/critical_guard.hpp"

// The compiler declares the real names as its own builtins, so these are bound by their symbols.
extern "C" {
std::uint64_t libtracer_atomic_load_8(const volatile void* from,
                                      int order) __asm__("__atomic_load_8");
void libtracer_atomic_store_8(volatile void* to, std::uint64_t value,
                              int order) __asm__("__atomic_store_8");
}

namespace {
/** @brief Masks interrupts for the two words. */
constinit tr::critical_guard_t g_guard;
}  // namespace

std::uint64_t libtracer_atomic_load_8(const volatile void* from, int) {
    g_guard.lock();
    const std::uint64_t value = *static_cast<const volatile std::uint64_t*>(from);
    g_guard.unlock();
    return value;
}

void libtracer_atomic_store_8(volatile void* to, std::uint64_t value, int) {
    g_guard.lock();
    *static_cast<volatile std::uint64_t*>(to) = value;
    g_guard.unlock();
}
