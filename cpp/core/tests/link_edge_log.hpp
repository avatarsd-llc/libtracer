/**
 * @file
 * @brief A link-state notifier that logs each edge and whether `link_up()` agreed with it
 *        when it fired (#2835).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The log is one character per edge, `U` for an up and `D` for a down, with a `!` after an
 * edge that `link_up()` disagreed with at the moment it fired. A transport whose notifier
 * follows its state reads `U`, `UD`, `UDU`, … and never shows a `!`, two `D`s in a row or two
 * `U`s in a row. The notifier may fire on any thread; the log is read under its mutex.
 */

#pragma once

#include <chrono>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "libtracer/core/transport.hpp"

namespace tr::testing {

/** @brief The edges one link's notifier reported, in order. */
class link_edge_log_t {
   public:
    /** @brief Log the edges of @p link, whose notifier this becomes. */
    explicit link_edge_log_t(tr::net::transport_t& link) : link_(&link) {
        (void)link.set_link_state_notifier(&link_edge_log_t::fire, this);
    }

    /** @brief The edges so far. */
    [[nodiscard]] std::string seq() const {
        const std::lock_guard lock(m_);
        return seq_;
    }

    /** @brief True once the log reads @p want, within @p budget of the test's own clock. */
    [[nodiscard]] bool wait_for(std::string_view want, std::chrono::milliseconds budget) const {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (seq() != want) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

   private:
    /** @brief The notifier body. */
    static void fire(void* ctx, bool up) {
        auto* const self = static_cast<link_edge_log_t*>(ctx);
        const bool agrees = self->link_->link_up() == up;
        const std::lock_guard lock(self->m_);
        self->seq_ += up ? 'U' : 'D';
        if (!agrees) self->seq_ += '!';
    }

    tr::net::transport_t* link_; /**< @brief The link it records. */
    mutable std::mutex m_;       /**< @brief Guards @ref seq_. */
    std::string seq_;            /**< @brief The edges so far. */
};

}  // namespace tr::testing
