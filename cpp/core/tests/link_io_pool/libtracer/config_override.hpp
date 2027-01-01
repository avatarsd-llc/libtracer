/**
 * @file
 * @brief The link I/O pool preset (#3093): a static arena with `kLinkIoBytes` carved off its
 *        front, so `tr::mem::io_source()` is the bounded pool and not the net sub-pool.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `cpp/core/tests/CMakeLists.txt` builds one copy of the core over this directory and links
 * `link_io_pool_test` against it. Nothing else links it.
 */
#pragma once

#include <cstddef>

namespace tr::graph {

/** @brief The defaults on a static arena of 64 KiB, the front 4 KiB of it the link I/O pool. */
struct link_io_pool_config_t : default_config_t {
    static constexpr bool kSlabPool = false;
    static constexpr std::size_t kArenaBytes = 65536;
    static constexpr std::size_t kLinkIoBytes = 4096;
    /** @brief With the seal seam (#2296), so a sealed frame is written from the pool too. */
    static constexpr bool kWsSeal = true;
};

using config_t = link_io_pool_config_t;

}  // namespace tr::graph
