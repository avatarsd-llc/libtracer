/**
 * @file
 * @brief `tr::random_fill` with no OS: the project's `_getentropy`, the `random` seam of the
 *        baremetal platform (#3260).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The contract is the linux platform's `random.hpp`. Which generator a chip has is the project's
 * to know; `_getentropy` is newlib's own hook for it, as on the stm32-freertos platform.
 */
#pragma once

#include <reent.h>

#include <cstddef>
#include <span>

namespace tr {

/**
 * @brief Fill @p out from the project's `_getentropy`.
 *
 * For bytes that only have to vary, such as a WebSocket client's masking keys: never key material
 * (reference/23 §2).
 * @return Whether every byte was filled. False leaves @p out unspecified: the generator had no
 *         value, or the project has no `_getentropy` and the toolchain's own, which always fails,
 *         was linked (the linker warns).
 */
[[nodiscard]] inline bool random_fill(std::span<std::byte> out) noexcept {
    return ::_getentropy_r(_REENT, out.data(), out.size()) == 0;
}

}  // namespace tr
