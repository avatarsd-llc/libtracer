/**
 * @file
 * @brief The re-accept check of the one-peer msquic listeners (#3031): each peer leaves, the
 *        next one dials the same listener, and every connect is one up.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Shared by the quic and webtransport module tests.
 */

#pragma once

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <thread>

#include "link_edge_log.hpp"
#include "test_support.hpp"

namespace tr::testing {

/** @brief Peers that follow each other on one listener in @ref check_reaccept. More than one
 *         re-accept, because the stall this pins hit only a redial that landed on the msquic
 *         worker of the connection it replaced. */
inline constexpr int kReacceptPeers = 6;

/**
 * @brief @ref kReacceptPeers peers in turn connect to @p listener and leave it.
 *
 * Each dials as soon as the listener reports the one before it down, while that connection may
 * still be closing. The listener refuses a dial it takes in that window, so a refused dial is
 * made again, as an app does; what it must never do is leave a dial unanswered.
 *
 * @param listener A started one-peer listener that no peer has reached yet.
 * @param dial     Emplaces a new dialer to @p listener into the slot it is given.
 */
template <class Link, class Dial>
void check_reaccept(Link& listener, Dial dial) {
    using namespace std::chrono_literals;
    const link_edge_log_t log(listener);
    std::string edges;
    int refused = 0;
    for (int peer = 0; peer < kReacceptPeers; ++peer) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        std::optional<Link> link;
        dial(link);
        while (!link->link_up() && std::chrono::steady_clock::now() < deadline) {
            if (link->dial_ended()) {
                ++refused;
                dial(link);
            }
            std::this_thread::sleep_for(1ms);
        }
        const bool came_up = link->link_up();
        edges += 'U';
        const bool one_up = came_up && log.wait_for(edges, 3000ms);
        link.reset();
        edges += 'D';
        const bool one_down = one_up && log.wait_for(edges, 5000ms);
        check(came_up, "the peer's dial comes up");
        check(one_up, "it is one new up on the listener, and link_up() agrees");
        check(one_down, "its leaving is one down");
        if (!one_down) break;
    }
    std::printf("  %d peers, %d dials refused while the last connection closed, edges %s\n",
                kReacceptPeers, refused, log.seq().c_str());
}

}  // namespace tr::testing
