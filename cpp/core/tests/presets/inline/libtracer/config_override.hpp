/**
 * @file
 * @brief CI preset: the single-executor sync policy, `tr::inline_sync_t`, with no park table
 *        (#2596).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The `sync=inline` leg of `core-ci.yml`'s build-test matrix puts this directory on the include
 * path (`-DCMAKE_CXX_FLAGS=-I<this dir>`). It builds the whole tree with every lock a no-op and
 * `kParkStripes = 0`, and runs every test that starts no thread of its own, core's and the links'
 * (`ctest -LE threads -E ^example_`; the examples show the default build): a test that starts a
 * second thread has no meaning under a policy whose promise is one executor, and the `threads`
 * label (cpp/core/tests/CMakeLists.txt) deselects every such test. A core wait that would block
 * stops the test, so code that waits on another context fails here and does not hang a device.
 */
#pragma once

#include <cstddef>
#include <libtracer/platform/inline_sync.hpp>

namespace tr::graph {

/** @brief The defaults, with the single-executor sync policy and no park table. */
struct ci_inline_config_t : default_config_t {
    using sync_t = ::tr::inline_sync_t;
    static constexpr std::size_t kParkStripes = 0;
    // The two link modules are opt-in since v0.17.0 (#1670); the leg builds them so the whole
    // tree compiles under the policy.
    static constexpr bool kBusLinks = true;
    static constexpr bool kSelfHealLinks = true;
    /** @brief A POSIX host receives a borrowed UDP datagram on the stack (#2142). */
    static constexpr std::size_t kUdpStackScratchBytes = 16384;
    // The instrumented and fault-injection tests run here too, as in the other legs (#3261).
    static constexpr bool kInstrumentCounters = true;
    static constexpr bool kFaultInjection = true;
    static constexpr bool kCreationHooks = true;
};

using config_t = ci_inline_config_t;

}  // namespace tr::graph
