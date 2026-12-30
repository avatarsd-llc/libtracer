/**
 * @file
 * @brief `tr::random_fill` on an ESP-IDF chip: the hardware generator through
 *        `esp_fill_random`, the `random` seam of the esp-idf platform (#3442).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The contract is the linux platform's `random.hpp`. The component's `linux` target is a Linux
 * host and takes that file, not this one.
 */
#pragma once

#include <cstddef>
#include <span>

#include "esp_random.h"

namespace tr {

/**
 * @brief Fill @p out from the chip's random number generator, without blocking.
 * @return Always true: the generator always answers. ESP-IDF documents its output as
 *         cryptographically random only while the radio or its internal entropy source is on.
 */
[[nodiscard]] inline bool random_fill(std::span<std::byte> out) noexcept {
    ::esp_fill_random(out.data(), out.size());
    return true;
}

}  // namespace tr
