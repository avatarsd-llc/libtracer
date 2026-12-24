/**
 * @file
 * @brief `tr::detail::thread_id_t` on a hosted platform: `std::thread::id`, the `thread_id`
 *        seam of the linux platform (#3253).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Two ownership self-checks in this tree stamp "which thread is inside this critical section"
 * and compare it later: `transport_vertex_t`'s RFC-0014 S6 control-plane seam, and
 * `self_heal_link_t`'s driver seat. Both need an identity that exists wherever the code can
 * run, which is why it is a platform seam: a hosted platform answers
 * `std::this_thread::get_id()`, and the FreeRTOS block answers the running task's handle,
 * because ESP-IDF's `pthread_self()` asserts in a task it did not create (#1532, the FreeRTOS
 * block's `thread_id.hpp` says why).
 *
 * **The sentinel and every live value are distinguishable, by construction**:
 * `this_thread_id()` never returns `unowned_thread_id()`.
 */
#pragma once

#include <thread>

namespace tr::detail {

/** @brief The hosted identity: `std::thread::id`. */
using thread_id_t = std::thread::id;

/** @brief The running context's identity. Never equal to @ref unowned_thread_id — a running
 *         thread's `std::thread::id` is never the default-constructed one. */
[[nodiscard]] inline thread_id_t this_thread_id() noexcept { return std::this_thread::get_id(); }

/** @brief The "nobody owns it" value a stamp is cleared to. Distinct from every value
 *         @ref this_thread_id can answer. */
[[nodiscard]] inline thread_id_t unowned_thread_id() noexcept { return thread_id_t{}; }

}  // namespace tr::detail
