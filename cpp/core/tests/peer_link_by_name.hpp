/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The by-name @ref tr::net::bus_link_t::peer_link_of a test's bus double answers with:
 *        the handle's name, then @ref tr::net::bus_link_t::peer_link on it.
 *
 * The library keeps no such default (#2152): every production bus indexes its table by the
 * handle. A double whose table is keyed by name spells its one-line override with this.
 */
#pragma once

#include <array>
#include <string_view>

#include "libtracer/core/transport.hpp"

namespace tr::testing {

/** @brief @p bus 's endpoint for @p peer , resolved through the peer's name. */
template <class Bus>
[[nodiscard]] tr::net::transport_t* peer_link_by_name(Bus& bus, tr::net::peer_handle_t peer) {
    std::array<char, 64> scratch{};
    const std::string_view name = bus.peer_name(peer, scratch);
    return name.empty() ? nullptr : bus.peer_link(name);
}

}  // namespace tr::testing
