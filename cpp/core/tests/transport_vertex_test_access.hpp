/**
 * @file
 * @brief Test-only access to `transport_vertex_t`'s unbracketed owned-link lookup.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The app reaches an owned link through `transport_vertex_t::with_link`, inside a frame
 * bracket. Tests that only need the pointer, on links nothing removes under them, use this.
 */
#ifndef LIBTRACER_TESTS_TRANSPORT_VERTEX_TEST_ACCESS_HPP
#define LIBTRACER_TESTS_TRANSPORT_VERTEX_TEST_ACCESS_HPP

#include <cstdint>
#include <string_view>

#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/platform/posix_endpoint.hpp"
#include "libtracer/udp/transport_udp.hpp"

namespace tr::net {

/** @brief The friend `transport_vertex_t` names for its test-only accessor. */
struct transport_vertex_test_access {
    /** @brief `transport_vertex_t::link_of`: the owned link of @p name, or nullptr. */
    static transport_t* link_of(const transport_vertex_t& net, std::string_view name) {
        return net.link_of(name);
    }
};

}  // namespace tr::net

namespace tr::testing {

/** @brief The owned link of connection @p name, unbracketed: for tests only. */
inline net::transport_t* link_of(const net::transport_vertex_t& net, std::string_view name) {
    return net::transport_vertex_test_access::link_of(net, name);
}

/**
 * @brief The port the `udp`, `tcp` or `ws` listener of connection @p name bound, or 0.
 *
 * A test's listener SPEC asks for port 0 and reads the OS-granted port back here, so no other
 * process can take the port between choosing it and binding it.
 */
inline std::uint16_t listen_port(const net::transport_vertex_t& net, std::string_view name) {
    const net::transport_t* const link = link_of(net, name);
    if (const auto* const s = dynamic_cast<const net::slot_server_t*>(link)) return s->local_port();
    if (const auto* const u = dynamic_cast<const net::udp_transport_t*>(link))
        return u->local_port();
    return 0;
}

}  // namespace tr::testing

#endif  // LIBTRACER_TESTS_TRANSPORT_VERTEX_TEST_ACCESS_HPP
