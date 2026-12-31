/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief What a chip's own startup code gives a project: the vectors, the memory set up before
 *        `main`, a millisecond tick, and lwIP's clock and random numbers. Every part of it is the
 *        architecture's, so one file serves any Cortex-M.
 */
#include <lwip/sys.h>

#include <algorithm>
#include <cstdint>

extern "C" {
extern std::uint32_t _stack_top[], _data[], _edata[], _data_image[], _bss[], _ebss[];
extern void (*const __init_array_start[])();
extern void (*const __init_array_end[])();
int main();
[[noreturn]] void exit(int);

static volatile std::uint32_t g_ms = 0;

/** @brief The C++ world before `main`; what `main` returns ends the program. */
[[noreturn]] void reset() {
    std::copy_n(_data_image, _edata - _data, _data);
    std::fill(_bss, _ebss, 0U);
    std::for_each(__init_array_start, __init_array_end, [](auto* init) { init(); });
    // SysTick: every millisecond of a 25 MHz core.
    auto* const systick = reinterpret_cast<volatile std::uint32_t*>(0xE000E010U);
    systick[1] = 25000 - 1;
    systick[2] = 0;
    systick[0] = 7;
    exit(main());
}

[[noreturn]] static void fault() {
    for (;;) {
    }
}
static void tick() { g_ms = g_ms + 1; }

[[gnu::section(".vectors"), gnu::used]] static void (*const g_vectors[16])() = {
    reinterpret_cast<void (*)()>(_stack_top),
    reset,
    fault,
    fault,
    fault,
    fault,
    fault,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    fault,
    fault,
    nullptr,
    fault,
    tick};

/** @brief The clock lwIP's own timers read. libtracer reads none. */
u32_t sys_now() { return g_ms; }

/** @brief Numbers that vary (xorshift32). A real board seeds this from its generator: the same
 *         sequence after every reset lets an outsider guess a TCP connection's numbers. */
std::uint32_t board_random() {
    static std::uint32_t state = 0x9E3779B9U;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}
}
