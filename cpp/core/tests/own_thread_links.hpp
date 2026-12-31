/**
 * @file
 * @brief The one skip a suite states when its build refuses a socket link a thread of its own
 *        (#3383).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A build bound to `reclaim_strict_t` compiles the thread-per-link fallback out
 * (`%tr::net::kLinkThreads` false, maintainer decision 2026-12-26, #3383), so a suite that
 * builds a TCP, WebSocket or UDP link with no wait module, or drives a module from a second
 * thread, has no subject there. Until it moves to a wait module driven on the test's own thread,
 * it opens `main` with
 *
 *     if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
 *
 * and its `add_test` site calls `libtracer_skips_own_thread_links(<test>)`, which sets the one
 * `SKIP_RETURN_CODE`. Every other build compiles the suite unchanged. The line printed here is
 * what each CI leg's census counts (core-ci.yml, "Census: suites skipped for #3383"), so the
 * coverage gap is stated on every leg. A suite's migration (#3489) drives its links with
 * pumped_io.hpp and deletes its two lines.
 */
#pragma once

#include <cstdio>

#include "libtracer/platform/wait.hpp"
#include "test_support.hpp"

namespace tr::testing {

/**
 * @brief Report the suite as SKIPPED because this build refuses an own-thread socket link.
 * @return @ref kSkipExitCode, for `return` straight out of `main`.
 */
[[nodiscard]] inline int skip_own_thread_links() {
    std::puts("SKIP: own-thread link refused under strict reclaim (#3383)");
    return kSkipExitCode;
}

}  // namespace tr::testing
