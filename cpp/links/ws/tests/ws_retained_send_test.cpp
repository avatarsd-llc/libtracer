/**
 * @file
 * @brief The WebSocket server's retained send (#3170): one gather table, filled straight from
 *        the head and the value's links.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Over a loopback connection, the message a client receives is `head ++ links`, byte-exact,
 * and an idle session costs the link's store:
 * - no block when the gather fits the stack table: sixteen spans behind the frame header;
 * - one block, the table itself, when it does not.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ctor_egress.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "pumped_io.hpp"
#include "test_support.hpp"

namespace {

using tr::graph::value_ref_t;
using tr::testing::check;
using tr::testing::pump;
using span_t = std::span<const std::byte>;

/** @brief A value of @p links links of 1, 2, 3, ... bytes, the second one empty; its bytes are
 *         appended to @p want. */
[[nodiscard]] value_ref_t value_of(std::size_t links, std::vector<std::byte>& want) {
    tr::view::rope_t r;
    for (std::size_t i = 0; i < links; ++i) {
        tr::view::segment_ptr_t seg = tr::view::heap_alloc(i + 1);
        std::memset(seg->bytes.data(), static_cast<int>(0x40 + i), i + 1);
        const tr::view::view_t whole = tr::view::view_t::over(std::move(seg));
        r.append(i == 1 ? whole.subview(0, 0) : whole);
        if (i != 1) want.insert(want.end(), i + 1, static_cast<std::byte>(0x40 + i));
    }
    return value_ref_t::composed(std::move(r));
}

/** @brief Send @p links links behind a two-span head; expect it whole, for @p draws blocks. */
void send_one_value(tr::net::wait_module_t& io, tr::net::ws_server_transport_t& server,
                    const tr::testing::counted_io_t& store, const std::vector<std::byte>& got,
                    std::size_t& frames, std::size_t links, std::size_t draws) {
    std::printf("a value of %zu links behind a head of two spans:\n", links);
    const std::array<std::byte, 3> h0{std::byte{1}, std::byte{2}, std::byte{3}};
    const std::array<std::byte, 1> h1{std::byte{4}};
    const std::array<span_t, 2> head{span_t(h0), span_t(h1)};
    std::vector<std::byte> want{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    const value_ref_t v = value_of(links, want);
    check(v->link_count() == links, "  the value has that many links");

    const std::size_t before = store.served();
    const std::size_t seen = frames;
    server.send(std::span<const span_t>(head), *v, tr::graph::delivery_lane_t{});
    check(store.served() - before == draws, "  the send drew the blocks it should");
    check(pump(io, [&] { return frames != seen; }), "  the message arrived");
    check(got == want, "  it is head ++ links, byte-exact");
    check(v->use_count() == 1, "  the link kept nothing");
}

}  // namespace

int main() {
    tr::testing::counted_io_t store;
    tr::net::wait_module_t io;
    tr::net::ws_server_transport_t server(0, {.memory = {.io = &store}, .wait = &io});
    check(server.ok(), "the server is listening");
    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(), {.wait = &io});
    std::vector<std::byte> got;
    std::size_t frames = 0;
    auto rx = [&](span_t f) {
        got.assign(f.begin(), f.end());
        ++frames;
    };
    client.set_receiver(rx);
    client.start_receiving();
    const auto open = [&] {
        std::size_t n = 0;
        server.enumerate_peers([&](std::string_view) { ++n; });
        return n == 1 && client.link_up();
    };
    check(pump(io, open), "the session is open");

    send_one_value(io, server, store, got, frames, 1, 0);
    send_one_value(io, server, store, got, frames, 14, 0);  // the widest that fits
    send_one_value(io, server, store, got, frames, 15, 1);
    send_one_value(io, server, store, got, frames, 40, 1);  // past the 125 B header too
    check(server.drop_stats().dropped_tx == 0, "nothing was shed");
    return tr::testing::summary("ws_retained_send");
}
