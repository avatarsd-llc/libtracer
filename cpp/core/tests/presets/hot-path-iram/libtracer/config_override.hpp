/**
 * @file
 * @brief CI preset — the hot path placed by a linker fragment (#3283).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `core-ci.yml`'s `install-consume` job puts this directory on the include path
 * (`-DCMAKE_CXX_FLAGS=-I<this dir>`) for a core-only build, and checks with `nm` that every
 * function a hot-path fragment places has exactly one definition there.
 */
#pragma once

namespace tr::graph {

/** @brief The defaults, with the hot path built for placement. */
struct hot_path_iram_config_t : default_config_t {
    static constexpr bool kHotPathIram = true;
};

using config_t = hot_path_iram_config_t;

}  // namespace tr::graph
