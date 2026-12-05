/**
 * @file
 * @brief The config of the test executables built without exceptions: the defaults, with
 *        `kCxxExceptions` false, so `tr::mem::heap_source_t` takes the C allocation functions.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Such an executable links no libtracer objects (they are built with exceptions and the
 * default `true`), so every inline heap draw and its free in it come from the same arm.
 */
#pragma once

namespace tr::graph {

/** @brief The defaults, drawing from the C allocation functions. */
struct no_exceptions_config_t : default_config_t {
    static constexpr bool kCxxExceptions = false;
};

using config_t = no_exceptions_config_t;

}  // namespace tr::graph
