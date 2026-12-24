/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * sync — the model checker's stand-in for the platform's `sync` seam (#3253).
 */
#pragma once

/**
 * @file
 * @brief The `sync` seam as the GenMC run of qsbr.hpp provides it (tools/genmc_qsbr.sh): no
 *        thread library and no `membarrier`.
 *
 * The model checker compiles qsbr.hpp under its own pthread model, so this stand-in answers the
 * seam names qsbr.hpp and its includes read without the standard thread headers. It has no
 * `membarrier`, which GenMC does not model (the IPI), so the MEMBARRIER flavour is not built
 * here, as the script says.
 */

namespace tr {

/** @brief No `membarrier` under the model checker. */
inline constexpr bool kHaveMembarrier = false;

/** @brief No registration without `membarrier`. */
[[nodiscard]] inline bool membarrier_register() noexcept { return false; }

/** @brief No fence without `membarrier`. */
[[nodiscard]] inline bool membarrier_fence() noexcept { return false; }

/** @brief The model's threads are always more than one. */
[[nodiscard]] inline bool process_single_threaded() noexcept { return false; }

/** @brief Nothing to yield to outside the model's own scheduling. */
inline void yield_thread() noexcept {}

/** @brief Nothing to sleep on in the model; takes any duration without `<chrono>`, which pulls
 *         the standard thread headers in through `<sstream>` on libstdc++ 13. */
template <class Duration>
inline void nap_thread(const Duration& /*d*/) noexcept {}

}  // namespace tr
