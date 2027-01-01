/**
 * @file
 * @brief `tr::random_fill` on an STM32: the project's `_getentropy`, the `random` seam of the
 *        stm32-freertos platform (#3262).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The contract is the linux platform's `random.hpp`. The generator is hardware the application
 * sets up, as it does the CAN controller: its clock, its handle, and an STM32 that has none, are
 * the project's to know. `_getentropy` is the C library's own hook for it, which the project
 * fills in with a few lines over `HAL_RNG_GenerateRandomNumber` (README.md, `tests/cubemx`).
 */
#pragma once

#include <reent.h>

#include <cstddef>
#include <span>

namespace tr {

/**
 * @brief Fill @p out from the project's `_getentropy`.
 *
 * For bytes that only have to vary, such as a WebSocket client's masking keys. Not a
 * cryptographic source as far as the library is concerned: never key material. Noise keys and
 * nonces come from what the application injects (reference/23 §2).
 * @return Whether every byte was filled. False leaves @p out unspecified: the generator had no
 *         value, or the project has no `_getentropy` and the toolchain's own, which always
 *         fails, was linked (the linker warns).
 */
[[nodiscard]] inline bool random_fill(std::span<std::byte> out) noexcept {
    return ::_getentropy_r(_REENT, out.data(), out.size()) == 0;
}

}  // namespace tr
