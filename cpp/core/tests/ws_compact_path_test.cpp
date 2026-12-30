/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief #3186 (WS writer fast path): a WebSocket session writes by the compact PATH element
 *        `(index, generation)` it learned from a reply, and falls back on `NOT_FOUND`
 *        (RFC-0029 §6.2, §6.3).
 *
 * The node is the one a browser client meets: a `graph_t` behind a `fwd_router_t`, with a
 * `ws_server_transport_t` attached as its only link. The client is the core WebSocket client,
 * so every frame crosses a real socket, masked one way and unmasked the other. Three cases:
 *
 * - **accepted**: a canonical write's acknowledgement carries the target's PAIR in its `src`;
 *   a write whose `dst` is that one PAIR is applied and acknowledged, and a read reads it back;
 * - **stale generation**: once the vertex is retired and the same path registered again, the
 *   learned PAIR names the old tenancy: the write answers `NOT_FOUND`, applies nothing, and the
 *   canonical write that follows re-teaches the new PAIR;
 * - **unknown index**: a PAIR whose index no vertex holds answers `NOT_FOUND`.
 *
 * Every refusal is an addressed reply routed by the request's own `src`, so the client's reply
 * token comes home on it. The server session is the transport only: the PAIR arm is the
 * router's (`fwd_router_t::route_pair_forward`), reached from whichever WebSocket server
 * delivers the frame.
 */

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/error.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using namespace std::chrono_literals;

using tr::graph::fwd_op_t;
using tr::graph::reply_kind_t;
using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::b_path_pair;
using tr::testing::check;
using tr::wire::type_t;

/** @brief `tr::path::not_found`'s registered wire code (RFC-0002 §C), from the library. */
constexpr auto kNotFound = static_cast<std::uint16_t>(tr::wire::err_t::PATH_NOT_FOUND);

/** @brief Every frame the client receives, in arrival order, with a deadline wait. */
struct reply_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::vector<std::byte>> frames;

    /** @brief The receiver callable (bound by address). */
    void operator()(std::span<const std::byte> f) {
        {
            const std::lock_guard lock(m);
            frames.emplace_back(f.begin(), f.end());
        }
        cv.notify_all();
    }
    /** @brief Frame @p n (0-based), once it arrived within 2 s; else nothing. */
    std::optional<std::vector<std::byte>> at(std::size_t n) {
        std::unique_lock lock(m);
        if (!cv.wait_for(lock, 2s, [&] { return frames.size() > n; })) return std::nullopt;
        return frames[n];
    }
};

/** @brief What one reply says: its kind, its error code, its `src` PAIR and token, its value. */
struct reply_t {
    bool decoded = false;
    reply_kind_t kind = reply_kind_t::RESULT;
    std::uint16_t code = 0;
    std::optional<tr::wire::path_pair_t> pair;
    std::vector<std::byte> dst_body;
    std::vector<std::byte> value;
};

reply_t read_reply(const std::optional<std::vector<std::byte>>& frame) {
    reply_t out;
    if (!frame) return out;
    const auto dec = tr::wire::decode(*frame);
    if (!dec || dec->type != type_t::FWD || dec->children.size() < 4) return out;
    out.decoded = true;
    const auto& c = dec->children;
    out.dst_body.assign(c[1].payload.begin(), c[1].payload.end());
    out.kind = static_cast<reply_kind_t>(tr::detail::load_le<std::uint8_t>(c[3].payload));
    // RFC-0029 §6.2: over one hop the reply's `src` is the terminus's PAIR and nothing else.
    if (c[2].type == type_t::PATH && c[2].payload.size() == tr::wire::kPathPairRecordBytes)
        out.pair = tr::wire::path_pair_at(c[2].payload, 0);
    if (c.size() < 5) return out;
    if (c[4].type == type_t::VALUE) out.value.assign(c[4].payload.begin(), c[4].payload.end());
    if (c[4].type == type_t::STATUS && !c[4].children.empty() &&
        c[4].children[0].type == type_t::ERROR && !c[4].children[0].children.empty())
        out.code = tr::detail::load_le<std::uint16_t>(c[4].children[0].children[0].payload);
    return out;
}

/** @brief A VALUE TLV over one byte. */
std::vector<std::byte> b_value(std::uint8_t v) {
    std::vector<std::byte> out;
    const std::byte b{v};
    tr::wire::emit_tlv(out, type_t::VALUE, tr::wire::opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief The packed body of the request `src` `client/<token>`. */
std::vector<std::byte> token_body(std::string_view token) {
    std::vector<std::byte> body;
    (void)tr::wire::emit_path_segment(body, "client");
    (void)tr::wire::emit_path_segment(body, token);
    return body;
}

/** @brief The node and one connected client, as a browser session meets it. */
struct rig_t {
    tr::graph::graph_t graph;
    tr::net::fwd_router_t router{graph};
    tr::net::ws_server_transport_t server{0};
    reply_sink_t sink;
    std::optional<tr::net::ws_client_transport_t> client;
    std::size_t sent = 0;

    rig_t() {
        check(server.ok(), "the WebSocket server bound");
        check(router.attach_link("session", server), "the server is the node's link");
        client.emplace("127.0.0.1", server.local_port());
        client->set_receiver(sink);
        client->start_receiving();
        // A send before the dial completes is a counted drop (#2857): the session is up first.
        check(tr::testing::wait_until_up(*client), "the client completed the opening handshake");
    }

    /** @brief Send one request from `client/<token>` and return its reply. */
    reply_t ask(fwd_op_t op, std::span<const std::byte> dst, std::string_view token,
                std::span<const std::byte> payload = {}) {
        const auto src = b_path({"client", token});
        (void)client->send(b_fwd(op, dst, src, {}, payload));
        const reply_t r = read_reply(sink.at(sent++));
        check(r.decoded && r.dst_body == token_body(token),
              "the reply is routed home by the request's own src");
        return r;
    }
};

void test_accepted_element() {
    std::printf("ws session: a learned PAIR addresses a write (RFC-0029 §6.2):\n");
    rig_t rig;
    const auto v = rig.graph.register_vertex(tr::graph::path_t("/sensor/temp"),
                                             tr::graph::role_t::STORED_VALUE);
    const auto canonical = b_path({"sensor", "temp"});

    const reply_t first = rig.ask(fwd_op_t::WRITE, canonical, "q1", b_value(0x11));
    check(first.kind == reply_kind_t::RESULT && first.pair.has_value(),
          "the canonical write's acknowledgement carries the target's PAIR");
    const auto slot = rig.graph.vertex_slot(v);
    check(first.pair && slot && first.pair->index == slot->index &&
              first.pair->generation == rig.graph.retire_generation(v),
          "and it is the vertex's own (index, generation)");
    if (!first.pair) return;

    const auto compact = b_path_pair(first.pair->index, first.pair->generation);
    check(compact.size() < canonical.size(), "the compact dst is the shorter spelling");
    const reply_t second = rig.ask(fwd_op_t::WRITE, compact, "q2", b_value(0x22));
    check(second.kind == reply_kind_t::RESULT, "the write by the PAIR is acknowledged");
    check(second.pair && second.pair->index == first.pair->index &&
              second.pair->generation == first.pair->generation,
          "and its acknowledgement re-teaches the same PAIR");

    const reply_t back = rig.ask(fwd_op_t::READ, canonical, "q3");
    check(back.kind == reply_kind_t::RESULT && back.value == std::vector{std::byte{0x22}},
          "the canonical read sees the value the PAIR wrote");
}

void test_stale_generation() {
    std::printf(
        "ws session: a stale generation answers NOT_FOUND, the canonical write re-teaches "
        "(RFC-0029 §6.3):\n");
    rig_t rig;
    const tr::graph::path_t path("/sensor/temp");
    const auto v = rig.graph.register_vertex(path, tr::graph::role_t::STORED_VALUE);
    const auto canonical = b_path({"sensor", "temp"});
    const reply_t learned = rig.ask(fwd_op_t::WRITE, canonical, "q1", b_value(0x11));
    check(learned.pair.has_value(), "the PAIR is learned");
    if (!learned.pair) return;

    (void)rig.graph.retire(v);
    const auto revived = rig.graph.register_vertex(path, tr::graph::role_t::STORED_VALUE);
    (void)rig.graph.write(revived, tr::testing::make_value(b_value(0x33)));
    const auto revived_slot = rig.graph.vertex_slot(revived);
    check(revived_slot && revived_slot->index == learned.pair->index,
          "the path's new tenancy reuses the same slot index");
    check(rig.graph.retire_generation(revived) != learned.pair->generation,
          "the path's new tenancy has a new generation");

    const reply_t stale =
        rig.ask(fwd_op_t::WRITE, b_path_pair(learned.pair->index, learned.pair->generation), "q2",
                b_value(0x44));
    check(stale.kind == reply_kind_t::ERROR && stale.code == kNotFound,
          "the write by the stale PAIR answers NOT_FOUND");
    // The refusal's `src` echoes the refused spelling, as every addressed refusal does, so the
    // sender can tell which request was refused; it is an ERROR, so nothing is learned from it.
    check(stale.pair && stale.pair->generation == learned.pair->generation,
          "and its src echoes the refused PAIR");
    const reply_t untouched = rig.ask(fwd_op_t::READ, canonical, "q3");
    check(untouched.value == std::vector{std::byte{0x33}}, "and it applied nothing");

    const reply_t retry = rig.ask(fwd_op_t::WRITE, canonical, "q4", b_value(0x55));
    check(retry.kind == reply_kind_t::RESULT && retry.pair &&
              retry.pair->generation == rig.graph.retire_generation(revived),
          "the canonical fallback is applied and re-teaches the current PAIR");
}

void test_unknown_index() {
    std::printf("ws session: an index no vertex holds answers NOT_FOUND (RFC-0029 §6.3):\n");
    rig_t rig;
    const auto v = rig.graph.register_vertex(tr::graph::path_t("/sensor/temp"),
                                             tr::graph::role_t::STORED_VALUE);
    (void)rig.graph.write(v, tr::testing::make_value(b_value(0x33)));
    const reply_t r = rig.ask(fwd_op_t::WRITE, b_path_pair(0x00FF'FFF0u, 1), "q1", b_value(0x11));
    check(r.kind == reply_kind_t::ERROR && r.code == kNotFound,
          "the write by an unknown index answers NOT_FOUND");
    check(r.pair && r.pair->index == 0x00FF'FFF0u, "and its src echoes the refused PAIR");
    const reply_t untouched = rig.ask(fwd_op_t::READ, b_path({"sensor", "temp"}), "q2");
    check(untouched.value == std::vector{std::byte{0x33}}, "and it applied nothing");
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    test_accepted_element();
    test_stale_generation();
    test_unknown_index();
    return tr::testing::summary("ws_compact_path");
}
