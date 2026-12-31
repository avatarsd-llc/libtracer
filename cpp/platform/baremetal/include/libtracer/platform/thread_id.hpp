/**
 * @file
 * @brief `tr::detail::thread_id_t` with no OS: one context, one identity, the `thread_id` seam of
 *        the baremetal platform (#3260).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The contract is the linux platform's `thread_id.hpp`. An ownership stamp still tells "held" from
 * "free" here, which is what finds the one context entering a section it is already inside.
 */
#pragma once

namespace tr::detail {

/** @brief The identity: whether a context owns the stamp. */
using thread_id_t = bool;

/** @brief The one context's identity. */
[[nodiscard]] constexpr thread_id_t this_thread_id() noexcept { return true; }

/** @brief The "nobody owns it" value a stamp is cleared to. */
[[nodiscard]] constexpr thread_id_t unowned_thread_id() noexcept { return false; }

}  // namespace tr::detail
