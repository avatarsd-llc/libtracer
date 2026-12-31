/**
 * @file
 * @brief Runs one transport factory over the config of a creation SPEC and reports the refusal
 *        it answers (#3551): shared by every kind's test.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/config_reader.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "test_support.hpp"

namespace tr::testing {

/** @brief Settings with nothing missing for @p role: loopback, port 1. A refusal comes before
 *         any socket, so the port is never dialled or bound. */
[[nodiscard]] inline net::conn_settings_t whole_settings(net::conn_role_t role) {
    net::conn_settings_t s;
    s.role = role;
    s.addr = "127.0.0.1";
    s.port = 1;
    s.port_set = true;
    return s;
}

/**
 * @brief Check that @p factory refuses @p spec's config under @p s with @p status, naming
 *        @p key (empty: naming none).
 */
inline void check_refusal(const net::transport_factory_t& factory, const net::conn_settings_t& s,
                          const net::conn_spec_t& spec, graph::status_t status,
                          std::string_view key) {
    std::string label = key.empty() ? "a refusal no key caused names none"
                                    : "the refusal names `" + std::string(key) + "`";
    if (!factory) return check(false, label + " (no factory)");
    const view::view_t bytes = spec.view();
    const auto node = wire::tlv_node_t::over(bytes);
    if (!node) return check(false, label + " (the SPEC does not decode)");
    // config-keys: the SPEC envelope, not a connection config.
    const std::optional<wire::tlv_node_t> config = wire::config_reader_t(&*node).settings("config");
    const net::transport_result_t made =
        factory(s, config ? &*config : nullptr, mem::heap_source());
    if (made) return check(false, label + " (the link was built)");
    if (made.error().key != key || made.error().status != status)
        std::printf("    got status %d, key `%.*s`\n", static_cast<int>(made.error().status),
                    static_cast<int>(made.error().key.size()), made.error().key.data());
    check(made.error().status == status && made.error().key == key, label);
}

}  // namespace tr::testing
