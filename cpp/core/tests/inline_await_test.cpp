/**
 * @file
 * @brief On a single-executor build an await does not wait (#2596): `graph_t::await` and the
 *        synchronous AWAIT arm of `op_resolver_t` answer `TIMEOUT` at once on an unchanged
 *        vertex.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * An await is a data wait: on one executor nothing else can write the vertex or call
 * `graph_t::expire_awaits` while it runs, so a wait could never end. Both doors therefore
 * answer as an expired deadline does. Each case runs in this process: had either door waited,
 * `tr::inline_condvar_t` would have stopped the test. A build with another sync policy waits
 * as before, which the threaded await suites cover, so this one reports a skip there.
 */

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/tlv.hpp"
#include "libtracer/core/tlv_arena.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::op_resolver_t;
using tr::graph::path_t;
using tr::graph::reply_kind_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::testing::check;
using tr::wire::opt_t;
using tr::wire::tlv_t;
using tr::wire::type_t;

/** @brief The `PATH` TLV of @p segs. */
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief The registered u16 error code of a `STATUS{ ERROR{ VALUE u16 } }`, or 0. */
std::uint16_t status_error_code(const tlv_t& status) {
    if (status.type != type_t::STATUS || status.children.size() != 1) return 0;
    const tlv_t& err = status.children[0];
    if (err.type != type_t::ERROR || err.children.empty()) return 0;
    const tlv_t& id = err.children[0];
    if (id.type != type_t::VALUE || id.payload.size() != 2) return 0;
    return tr::detail::load_le<std::uint16_t>(id.payload);
}

/** @brief A local await on a vertex nobody writes answers `TIMEOUT`, whatever its deadline. */
void test_graph_await() {
    graph_t g;
    const auto path = path_t::parse("/sensor/temp");
    const tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);
    const auto never = g.await(v, 0, tr::graph::kNoDeadline);
    check(!never && never.error() == status_t::TIMEOUT,
          "graph_t::await with no deadline answers TIMEOUT at once on one executor");
    const auto later = g.await(v, 10, 1000);
    check(!later && later.error() == status_t::TIMEOUT,
          "graph_t::await with a future deadline answers TIMEOUT at once on one executor");
}

/** @brief A resolver with no await-defer sink answers a remote AWAIT with `tr::flow::timeout`. */
void test_resolver_await() {
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);
    const auto fwd =
        tr::testing::b_fwd(fwd_op_t::AWAIT, b_path({"sensor", "temp"}), b_path({"reply-ep"}));
    const auto arena = tr::wire::decode_into(fwd, tr::mem::heap_source());
    check(arena.has_value(), "the AWAIT frame decodes");
    if (!arena) return;
    const auto reply = resolver.resolve(*arena, {});
    check(reply.has_value(), "the synchronous AWAIT arm returns");
    if (!reply) return;
    const tr::view::view_t flat = reply->flatten();
    const auto dec = tr::wire::decode(flat.bytes());
    check(dec.has_value() && dec->children.size() == 5, "the reply decodes");
    if (!dec || dec->children.size() != 5) return;
    check(tr::detail::load_le<std::uint8_t>(dec->children[3].payload) ==
              static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "the AWAIT reply is an ERROR");
    check(status_error_code(dec->children[4]) == 0x0041 /*tr::flow::timeout*/,
          "... carrying tr::flow::timeout, answered without a wait");
}

}  // namespace

int main() {
    if constexpr (!tr::kSingleExecutor)
        return tr::testing::skipped("inline_await",
                                    "the build's sync policy waits; see the "
                                    "threaded await suites");
    test_graph_await();
    test_resolver_await();
    return tr::testing::summary("inline_await");
}
