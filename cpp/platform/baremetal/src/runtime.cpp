/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The runtime calls the `arm-none-eabi` toolchain leaves to the platform (#3260): the
 *        thread pointer, the atomics a Cortex-M has no instruction for, and a failed lock that
 *        ends the program without the C++ library's error text.
 *
 * GCC calls a library for a 64-bit atomic on every Cortex-M, and for every read-modify-write on a
 * Cortex-M0, and the toolchain ships none. libtracer needs no exclusion here, but the names are the
 * whole image's: an application's own flag, set by an interrupt, reaches the same functions. So
 * each one runs with interrupts masked. The linker keeps those the image calls.
 */

#include <cstdint>
#include <cstdlib>
#include <mutex>

namespace {

/** @brief Interrupts masked for one scope, and put back as they were. */
class masked_t {
   public:
    masked_t() noexcept {
        __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(was_) : : "memory");
    }
    ~masked_t() { __asm__ volatile("msr primask, %0" : : "r"(was_) : "memory"); }
    masked_t(const masked_t&) = delete;
    masked_t& operator=(const masked_t&) = delete;

   private:
    std::uint32_t was_;
};

/** @brief Replace what is at @p at with @p f of it; the value before. */
template <class T, class F>
T update(volatile void* at, F f) noexcept {
    const masked_t masked;
    auto* const p = static_cast<volatile T*>(at);
    const T old = *p;
    *p = static_cast<T>(f(old));
    return old;
}

/** @brief Store @p next at @p at if it holds what @p expected does, else read it there. */
template <class T>
bool replace(volatile void* at, void* expected, T next) noexcept {
    const masked_t masked;
    auto* const p = static_cast<volatile T*>(at);
    const T old = *p;
    const bool same = old == *static_cast<T*>(expected);
    if (same)
        *p = next;
    else
        *static_cast<T*>(expected) = old;
    return same;
}

}  // namespace

// The compiler declares the real names as its own builtins, so these are bound by their symbols.
extern "C" {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
u64 lt_load_8(const volatile void* at, int) __asm__("__atomic_load_8");
void lt_store_8(volatile void* at, u64 v, int) __asm__("__atomic_store_8");
u8 lt_exchange_1(volatile void* at, u8 v, int) __asm__("__atomic_exchange_1");
u32 lt_exchange_4(volatile void* at, u32 v, int) __asm__("__atomic_exchange_4");
u8 lt_fetch_and_1(volatile void* at, u8 v, int) __asm__("__atomic_fetch_and_1");
u8 lt_fetch_or_1(volatile void* at, u8 v, int) __asm__("__atomic_fetch_or_1");
u32 lt_fetch_add_4(volatile void* at, u32 v, int) __asm__("__atomic_fetch_add_4");
u32 lt_fetch_sub_4(volatile void* at, u32 v, int) __asm__("__atomic_fetch_sub_4");
bool lt_cas_1(volatile void* at, void* expected, u8 v, int,
              int) __asm__("__atomic_compare_exchange_1");
bool lt_cas_4(volatile void* at, void* expected, u32 v, int,
              int) __asm__("__atomic_compare_exchange_4");

/** @brief The thread pointer every `thread_local` access reads: the image's one copy of them, which
 *         the linker script places. The ABI lets this change r0, ip, lr and the flags alone. */
[[gnu::naked, gnu::used]] void __aeabi_read_tp(void) {
    __asm__ volatile(
        "ldr r0, =__libtracer_tp\n\t"
        "bx lr\n\t"
        ".ltorg");
}
}

u64 lt_load_8(const volatile void* at, int) {
    const masked_t masked;
    return *static_cast<const volatile u64*>(at);
}
void lt_store_8(volatile void* at, u64 v, int) {
    const masked_t masked;
    *static_cast<volatile u64*>(at) = v;
}
u8 lt_exchange_1(volatile void* at, u8 v, int) {
    return update<u8>(at, [v](u8) { return v; });
}
u32 lt_exchange_4(volatile void* at, u32 v, int) {
    return update<u32>(at, [v](u32) { return v; });
}
u8 lt_fetch_and_1(volatile void* at, u8 v, int) {
    return update<u8>(at, [v](u8 old) { return old & v; });
}
u8 lt_fetch_or_1(volatile void* at, u8 v, int) {
    return update<u8>(at, [v](u8 old) { return old | v; });
}
u32 lt_fetch_add_4(volatile void* at, u32 v, int) {
    return update<u32>(at, [v](u32 old) { return old + v; });
}
u32 lt_fetch_sub_4(volatile void* at, u32 v, int) {
    return update<u32>(at, [v](u32 old) { return old - v; });
}
bool lt_cas_1(volatile void* at, void* expected, u8 v, int, int) {
    return replace(at, expected, v);
}
bool lt_cas_4(volatile void* at, void* expected, u32 v, int, int) {
    return replace(at, expected, v);
}

/** @brief What `std::unique_lock` calls when it is misused. The library's own builds an exception,
 *         which a build without them cannot throw, and brings the locale tables to do it. */
void std::__throw_system_error(int) { std::abort(); }
