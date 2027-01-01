/**
 * @file
 * @brief bench_arms: the shared arm sets on the host, through the host shim (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Prints the same tables and `TRB1` result lines the ESP32-C6 image prints (sampler.hpp), timed
 * on PMU `cycles:u` where the kernel lets user space read it, on TSC ticks otherwise (the
 * `unit` field says which). Exits 1 when a row fails its limit, so a CI leg running it is a
 * check of the deterministic limits; its cycle figures are not gated.
 */
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>

#include "sampler.hpp"
#include "table.hpp"

// The platform-heap draw count the control set's `no-heap` limit reads (target_impl.hpp): every
// global `operator new` of this process is replaced by one that counts and serves from
// `malloc` / `aligned_alloc`. A delete is not a draw.
namespace {
void* counted_new(std::size_t n, std::size_t align) noexcept {
    tr::bench::target::g_heap_draws.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) n = 1;
    if (align <= __STDCPP_DEFAULT_NEW_ALIGNMENT__) return std::malloc(n);
    return std::aligned_alloc(align, (n + align - 1) & ~(align - 1));
}
void* counted_new_or_throw(std::size_t n, std::size_t align) {
    void* const p = counted_new(n, align);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
constexpr std::size_t kPlain = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
}  // namespace

void* operator new(std::size_t n) { return counted_new_or_throw(n, kPlain); }
void* operator new[](std::size_t n) { return counted_new_or_throw(n, kPlain); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return counted_new(n, kPlain); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    return counted_new(n, kPlain);
}
void* operator new(std::size_t n, std::align_val_t a) {
    return counted_new_or_throw(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) {
    return counted_new_or_throw(n, static_cast<std::size_t>(a));
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_new(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_new(n, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }

int main() {
    // The whole run's text; sized in cpp/bench/README.md ("The text buffer").
    static char text[80 * 1024];
    tr::bench::table_t out(text, sizeof text);
    tr::bench::shared_arm_sets(out);
    tr::bench::put_end(out);
    const std::size_t need = out.finish();
    std::fwrite(text, 1, need < sizeof text ? need : sizeof text - 1, stdout);
    std::putchar('\n');
    return out.fails() == 0 && need < sizeof text ? EXIT_SUCCESS : EXIT_FAILURE;
}
