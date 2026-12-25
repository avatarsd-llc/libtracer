/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/core/qsbr.hpp"

namespace tr::graph::detail_qsbr {

// The one out-of-line body of the QSBR read-side entry (#3283). Only a kHotPathIram build calls
// it; in any other it is empty and --gc-sections drops it. It has a file of its own so that no
// hot-path translation unit changes shape in a build that leaves the knob off.
[[gnu::noinline]] void enter_placed() noexcept {
    if constexpr (kHotPathIram) enter<false>();
}

}  // namespace tr::graph::detail_qsbr
