/**
 * @file
 * @brief `tr::random_fill` on a Linux host: `getrandom(2)`, the `random` seam of the linux
 *        platform (#3442).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A seam of its own beside `crypto`, because `crypto` is a Noise backend a build may leave out,
 * and a link that only needs bytes that vary (the WebSocket client's masking keys, RFC 6455
 * §5.3) is built without one.
 */
#pragma once

#include <sys/random.h>

#include <cstddef>
#include <span>

namespace tr {

/**
 * @brief Fill @p out from the platform's random number generator, without blocking.
 *
 * For bytes that only have to vary, such as a WebSocket client's masking keys. Not a
 * cryptographic source as far as the library is concerned: never key material. Noise keys and
 * nonces come from what the application injects (reference/23 §2).
 * @return Whether every byte was filled. False leaves @p out unspecified: the kernel has no
 *         entropy yet (early in boot) or no such call. A request of up to 256 bytes is never
 *         filled in part.
 */
[[nodiscard]] inline bool random_fill(std::span<std::byte> out) noexcept {
    return ::getrandom(out.data(), out.size(), GRND_NONBLOCK) == static_cast<::ssize_t>(out.size());
}

}  // namespace tr
